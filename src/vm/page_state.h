// smash/src/vm/page_state.h - Per-page state machine
//
// Tracks the lifecycle of every page in the VmRegion:
//   EMPTY → ACTIVE → ACTIVE_MONITORING → COMPRESSING → COMPRESSED → ACTIVE
//   Deferred-reclaim mode adds: COMPRESSING → COMPRESSED_SHADOW → COMPRESSED
#pragma once

#include "smash/config.h"
#include "../core/bootstrap_alloc.h"

#include <atomic>
#include "../util/pressure_stats.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "../util/park.h"
#include "../util/relaxed.h"
#include "../util/spinlock.h"
#include <pthread.h>
#if defined(__linux__)
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace smash {

enum class PageState : uint8_t {
    EMPTY             = 0,  // Virtual reservation only, not committed
    ACTIVE            = 1,  // Committed, PROT_READ|PROT_WRITE
    COMPRESSED        = 2,  // Data compressed, page is PROT_NONE
    COMPRESSING       = 3,  // Compressor thread is working on this page
    ACTIVE_MONITORING = 4,  // PROT_READ for write-fault access tracking
    COMPRESSED_SHADOW = 5,  // Compressed copy stored; page still PROT_RW (deferred reclaim)
};

// What a free finds out about a run of arena pages: the release hook's answer
// (CompressorThread::releaseCompressedPages), the worst page of the run.
enum class RunAccess : uint8_t {
    kWritable   = 0,  // every page is plain read-write memory
    kProtected  = 1,  // some page may be PROT_READ or PROT_NONE (watched, armed
                      // by the read check, in shadow); every page has its frame
    kCompressed = 2,  // some page was COMPRESSED: no access and no frame
};

// Set the first time any page is driven to COMPRESSED. The span bitmap walk
// (Span::pickActiveBit / classifySlotPage) reads a per-slot page-state byte
// to avoid handing out chunks on COMPRESSED pages — but until the compressor
// has actually compressed something (and always, when compression is disabled
// via SMASH_NO_COMPRESSOR) no page can be COMPRESSED, so that per-slot atomic
// load is pure overhead on the allocation hot path. This flag lets the walk
// short-circuit it: false → no page is COMPRESSED → skip the check entirely.
// One monotonic 0→1 transition, only ever set on the (comparatively rare)
// compression path, only ever read (relaxed) on the alloc path.
inline std::atomic<bool> g_any_page_compressed{false};

class PageStateTable {
    std::atomic<uint8_t>* states_;
    // One bit per page: the allocator handed out a block on the page while
    // the compressor held it (see markAllocReopened).
    std::atomic<uint64_t>* alloc_reopened_ = nullptr;
    // One bit per page: its state is not EMPTY. Kept here, by every store,
    // so the compressor's tick can walk the pages that exist instead of
    // reading every state byte up to the high-water mark first
    // (rebuildChunkBitmap: 134M bytes a tick on a 512 GiB arena, on the
    // coordinator alone). Advisory: a phase re-reads the state of each page
    // the bitmap names, as it always had to (pages free mid-tick).
    std::atomic<uint64_t>* live_ = nullptr;
    size_t num_pages_;
    // What every slab span of the heap needs besides the states: where the
    // region starts (a page's index is its distance from there) and the
    // compressor's cold counts. One copy here, not one in each span
    // descriptor (Span::firstPageVmIdx, Span::coldCounts). Written by
    // Slab::init with the same values for every slab of a heap.
    std::atomic<uintptr_t> span_base_{0};
    std::atomic<Relaxed<uint8_t>*> span_cold_{nullptr};

    void noteState(size_t i, PageState st) {
        auto& w = live_[i >> 6];
        const uint64_t bit = uint64_t{1} << (i & 63);
        const bool set = w.load(std::memory_order_relaxed) & bit;
        if (st == PageState::EMPTY) { if (set) w.fetch_and(~bit, std::memory_order_relaxed); }
        else if (!set) w.fetch_or(bit, std::memory_order_relaxed);
    }

public:
    void init(size_t num_pages) {
        num_pages_ = num_pages;
        states_ = bootstrapArray<std::atomic<uint8_t>>(num_pages, "states");
        alloc_reopened_ = bootstrapArray<std::atomic<uint64_t>>((num_pages + 63) / 64, "alloc_reopened");
        live_ = bootstrapArray<std::atomic<uint64_t>>((num_pages + 63) / 64, "live");
    }

    // 64 pages per word, bit b of word w: page 64w + b is not EMPTY.
    const std::atomic<uint64_t>* liveWords() const { return live_; }

    // Stored only where it changes: every slab of a heap calls this with the
    // same values, and the line is read by every allocation from a span.
    void setSpanView(uintptr_t region_base, Relaxed<uint8_t>* cold_counts) {
        if (span_base_.load(std::memory_order_relaxed) != region_base)
            span_base_.store(region_base, std::memory_order_relaxed);
        if (cold_counts && span_cold_.load(std::memory_order_relaxed) != cold_counts)
            span_cold_.store(cold_counts, std::memory_order_relaxed);
    }
    uintptr_t spanBase() const { return span_base_.load(std::memory_order_relaxed); }
    Relaxed<uint8_t>* spanColdCounts() const { return span_cold_.load(std::memory_order_relaxed); }

    PageState get(size_t page_idx) const {
        return static_cast<PageState>(states_[page_idx].load(std::memory_order_acquire));
    }

    // For the allocation path, where a stale value is harmless (see
    // SmashHeap::noteBlockOnHeldPages).
    PageState getRelaxed(size_t page_idx) const {
        return static_cast<PageState>(states_[page_idx].load(std::memory_order_relaxed));
    }

    // Is every page of [i, i + n) ACTIVE? Eight states a load.
    bool allActiveRelaxed(size_t i, size_t n) const {
        const auto* p = reinterpret_cast<const uint8_t*>(states_ + i);
        const uint8_t* const e = p + n;
        constexpr uint64_t kAll = 0x0101010101010101ull * static_cast<uint8_t>(PageState::ACTIVE);
        for (; p < e && (reinterpret_cast<uintptr_t>(p) & 7); ++p)
            if (__atomic_load_n(p, __ATOMIC_RELAXED) != static_cast<uint8_t>(PageState::ACTIVE)) return false;
        for (; p + 8 <= e; p += 8)
            if (__atomic_load_n(reinterpret_cast<const uint64_t*>(p), __ATOMIC_RELAXED) != kAll) return false;
        for (; p < e; ++p)
            if (__atomic_load_n(p, __ATOMIC_RELAXED) != static_cast<uint8_t>(PageState::ACTIVE)) return false;
        return true;
    }

    // The allocator may hand out a block on a page the compressor holds
    // (COMPRESSED, COMPRESSED_SHADOW or COMPRESSING): the thread cache
    // returns a slot freed into it before the page went cold, and the slab
    // falls back to one when a span has no warmer free slot. The program's
    // first write to the block then restores the page, and that restore says
    // nothing about whether the page was compressed too early: the
    // recompression back-off must not count it, or the page waited 4x the
    // cold timeout before it was compressed again and every fresh page of its
    // call site 2x (test_alloc_reopen). The allocator marks the page; the
    // fault handler takes the mark. A mark left by a block never written
    // makes the page's next restore go uncounted -- once.
    void markAllocReopened(size_t page_idx) {
        alloc_reopened_[page_idx >> 6].fetch_or(uint64_t{1} << (page_idx & 63), std::memory_order_relaxed);
    }
    bool takeAllocReopened(size_t page_idx) {
        const uint64_t bit = uint64_t{1} << (page_idx & 63);
        auto& w = alloc_reopened_[page_idx >> 6];
        if (!(w.load(std::memory_order_relaxed) & bit)) return false;
        return (w.fetch_and(~bit, std::memory_order_relaxed) & bit) != 0;
    }

    void set(size_t page_idx, PageState state) {
        if (pstats::g_stamp) [[unlikely]] pstatsHook(page_idx, state);
        states_[page_idx].store(static_cast<uint8_t>(state), std::memory_order_release);
        noteState(page_idx, state);
        // Latch the global "some page is compressed" flag so the alloc-path
        // bitmap walk can skip its per-slot COMPRESSED check until this fires.
        if (state == PageState::COMPRESSED) [[unlikely]]
            g_any_page_compressed.store(true, std::memory_order_relaxed);
    }

    // Set a contiguous run of pages to the same state in one pass. Used by the
    // span-create path (every page of a fresh span → ACTIVE) so the per-page
    // store loop isn't re-entered through set()'s COMPRESSED-latch branch each
    // iteration. Semantically identical to looping set().
    void setRange(size_t first_page_idx, size_t num_pages, PageState state) {
        const auto v = static_cast<uint8_t>(state);
        if (pstats::g_stamp) [[unlikely]] {
            for (size_t i = 0; i < num_pages; ++i) pstatsHook(first_page_idx + i, state);
        }
        for (size_t i = 0; i < num_pages; ++i)
            states_[first_page_idx + i].store(v, std::memory_order_release);
        // The live bits, a word at a time.
        for (size_t i = first_page_idx, end = first_page_idx + num_pages; i < end;) {
            const size_t word_end = (i | 63) + 1;
            const size_t stop = word_end < end ? word_end : end;
            uint64_t mask = ~uint64_t{0};
            if (stop - i < 64) mask = ((uint64_t{1} << (stop - i)) - 1) << (i & 63);
            auto& w = live_[i >> 6];
            if (state == PageState::EMPTY) {
                if (w.load(std::memory_order_relaxed) & mask) w.fetch_and(~mask, std::memory_order_relaxed);
            } else if ((w.load(std::memory_order_relaxed) & mask) != mask) {
                w.fetch_or(mask, std::memory_order_relaxed);
            }
            i = stop;
        }
        if (state == PageState::COMPRESSED) [[unlikely]]
            g_any_page_compressed.store(true, std::memory_order_relaxed);
    }

    // CAS transition. Returns true on success.
    bool transition(size_t page_idx, PageState expected, PageState desired) {
        auto exp = static_cast<uint8_t>(expected);
        const bool ok = states_[page_idx].compare_exchange_strong(
            exp, static_cast<uint8_t>(desired),
            std::memory_order_acq_rel, std::memory_order_acquire);
        if (ok) noteState(page_idx, desired);
        return ok;
    }

    // transition() for a change that set() would report to the pressure log
    // (into COMPRESSING, into EMPTY).
    bool transitionLogged(size_t page_idx, PageState expected, PageState desired) {
        if (!transition(page_idx, expected, desired)) return false;
        if (pstats::g_stamp) [[unlikely]] pstatsHook(page_idx, desired);
        return true;
    }

    size_t numPages() const { return num_pages_; }

private:
    // SMASH_PRESSURE_LOG accounting (util/pressure_stats.h). Runs before the
    // store so a page's stamp is set before any reader can see it compressed.
    static void pstatsHook(size_t page_idx, PageState state) {
        pstats::onTransition(page_idx,
            state == PageState::COMPRESSED || state == PageState::COMPRESSED_SHADOW,
            state == PageState::COMPRESSING, state == PageState::EMPTY);
    }
};

// The calling thread's token for PageLockTable: not zero, at most 31 bits,
// unique among the threads alive, and readable in a signal handler without
// allocating (the idea from upstream #153).
//   Linux: the thread's kernel id, kept in initial-exec TLS (a fixed offset
//     from the thread pointer, no __tls_get_addr) from the first use on.
//     Upstream hands out a counter's values, which repeat once 2^32 threads
//     have taken a lock; the id is never shared by two living threads, and a
//     lock word names its holder to whoever looks at a stuck process. The
//     forking thread has a new id in the child and asks again there
//     (pageLockTokenResetForFork): the id it had can be given to a thread
//     the child creates once the parent's thread is gone.
//   macOS: the thread's Mach port name, unique in the task while the thread
//     lives (an inserted dylib gets no initial-exec TLS there). Not compiled
//     on this branch.
#if !defined(__linux__)
inline uint32_t pageLockToken() {
    const uint32_t t = static_cast<uint32_t>(pthread_mach_thread_np(pthread_self())) & 0x7fffffffu;
    return t ? t : 1u;
}
inline void pageLockTokenResetForFork() {}
#else
inline __attribute__((tls_model("initial-exec"))) constinit thread_local uint32_t t_page_lock_token = 0;
inline uint32_t pageLockToken() {
    uint32_t t = t_page_lock_token;
    if (t == 0) [[unlikely]] {
        t = static_cast<uint32_t>(::syscall(SYS_gettid));
        t_page_lock_token = t;
    }
    return t;
}
inline void pageLockTokenResetForFork() { t_page_lock_token = 0; }
#endif

// Per-page lock table for compression synchronization.
// Fine-grained: one 32-bit word per page (0 free; otherwise the holder's
// token, and a bit that says a waiter has parked). The token is how the
// fault handler detects that the current thread already holds the lock (and
// bails out instead of self-deadlocking).
//
// A waiter spins for about the microseconds a normal hold lasts (a restore:
// decompress, a write through /proc/self/mem, an mprotect) and then parks on
// a futex: the wait words are a small hashed table (util/park.h), the unlock
// of a lock whose word has the parked bit bumps the page's wait word and
// wakes everyone on it. Before, the lock was a test-and-set spun on for ever,
// and it is faulting application threads that wait on it: a thread waiting a
// second for a stalled holder burnt a CPU for that second, 128 of them 128
// CPUs. The protocol is the three-state mutex with the futex word kept
// apart: a waiter reads the wait word, then sets the parked bit in the lock
// word while that is held (a lock found free it takes instead), and sleeps
// while the wait word is unchanged. An unlock that ran in between either
// saw the bit, so it changed the wait word and the sleep returns at once, or
// came before the bit was set, and then the waiter's CAS fails and it looks
// again. Waiters parked on a colliding word wake spuriously and re-check.
// Whoever takes the lock after a wake takes it without the bit, while
// others may have gone back to sleep on the same wait word: they set the
// bit again before they sleep, each of them, so no sleeper is without it.
class PageLockTable {
    // One word per page: 0 is free; otherwise the holder's token in bits
    // 1-31, and bit 0 set once a waiter has parked (or is about to). It was
    // a byte with those three states and beside it a pthread_t for the
    // owner, in an array of its own: 9 bytes a page and two cache lines a
    // lock; 4 and one now (from upstream #153, whose lock spins; the parked
    // bit is this branch's). The owner is what the fault handler asks for
    // (heldByThisThread).
    std::atomic<uint32_t>* locks_;
    size_t num_pages_;
    static constexpr uint32_t kParked = 1;
    static constexpr size_t kWaitWords = 1024;
    std::atomic<uint32_t>* wait_words_;
    // About 20 us of read-spinning before parking (pause/yield is tens of
    // nanoseconds): longer than a restore, shorter than anything worth a
    // CPU.
    static constexpr unsigned kSpinBeforePark = 1000;

    std::atomic<uint32_t>& waitWord(size_t page_idx) {
        return wait_words_[(page_idx * 0x9E3779B97F4A7C15ull >> 54) & (kWaitWords - 1)];
    }

public:
    void init(size_t num_pages) {
        num_pages_ = num_pages;
        // bootstrap returns zeroed memory (= free state)
        locks_ = static_cast<std::atomic<uint32_t>*>(
            BootstrapAlloc::instance().allocateZeroed(
                num_pages * sizeof(std::atomic<uint32_t>),
                alignof(std::atomic<uint32_t>), "page_lock"));
        wait_words_ = static_cast<std::atomic<uint32_t>*>(
            BootstrapAlloc::instance().allocateZeroed(
                kWaitWords * sizeof(std::atomic<uint32_t>),
                alignof(std::atomic<uint32_t>)));
    }

    // A fork child: every page lock held at the clone -- by a worker mid-tick,
    // or by a thread inside the fault handler (lock, decompress, write,
    // mprotect, unlock: microseconds, but 2 of 200 forks under 8 faulting
    // threads landed inside) -- belongs to a thread that does not exist here.
    // Only the forking thread does, and it holds none, so every held word is
    // cleared, whoever's token it holds: a thread the child creates can be
    // given the id a parent thread had, and heldByThisThread would then take
    // that thread's stale lock for its own. (Upstream keeps the forking
    // thread's locks and so has to tell the tokens apart, c2b2f86.) Reads a
    // word per 2 pages over [0, n) and writes only the held ones, so the
    // lock table's untouched pages stay shared with the parent. Returns how
    // many were held. No thread is parked in the child, so the wait words
    // need nothing. The forking thread's token is asked for again.
    size_t resetForFork(size_t n) {
        static_assert(sizeof(std::atomic<uint32_t>) == 4, "the word scan reads two page locks per word");
        pageLockTokenResetForFork();
        if (n > num_pages_) n = num_pages_;
        size_t reset = 0;
        const unsigned char* raw = reinterpret_cast<const unsigned char*>(locks_);
        size_t i = 0;
        for (; i + 2 <= n; i += 2) {
            uint64_t w;
            std::memcpy(&w, raw + i * 4, sizeof w);
            if (w == 0) continue;
            reset += resetOneForFork(i) + resetOneForFork(i + 1);
        }
        for (; i < n; ++i) reset += resetOneForFork(i);
        return reset;
    }

    // Out of line, always: the spin and the park are a wait, and whether
    // the compiler put them into a caller's loop went by how large the rest
    // of the library was. A merge step that added code elsewhere had them
    // inlined into the free path's page loop (SmashHeap::releaseHook), and
    // larson read 137.9 M ops/s against 141.0 before and 140.6 with this
    // (15 interleaved runs; agents/performance.md, "A window from a price").
    [[gnu::noinline]] void lock(size_t page_idx) {
        std::atomic<uint32_t>& b = locks_[page_idx];
        const uint32_t me = pageLockToken() << 1;
        if (tryAcquire(b, me)) return;
        for (;;) {
            // Read-spin (no RMW: the line stays shared while it is held).
            for (unsigned i = 0; i < kSpinBeforePark; ++i) {
                if (b.load(std::memory_order_relaxed) == 0 && tryAcquire(b, me)) return;
                spinRelax();
            }
            // Park. The wait word is read before the lock word is marked: an
            // unlock between the two sees the mark and changes the wait
            // word, and one before the mark makes the CAS fail, because the
            // lock word is then 0 or another holder's.
            std::atomic<uint32_t>& w = waitWord(page_idx);
            const uint32_t seq = w.load(std::memory_order_acquire);
            uint32_t cur = b.load(std::memory_order_relaxed);
            if (cur == 0) {
                if (tryAcquire(b, me)) return;
                continue;
            }
            if (!(cur & kParked) &&
                !b.compare_exchange_strong(cur, cur | kParked, std::memory_order_acquire, std::memory_order_relaxed))
                continue;
            park(w, seq);
        }
    }

    // Non-blocking lock attempt. Returns true if lock was acquired.
    bool tryLock(size_t page_idx) { return tryAcquire(locks_[page_idx], pageLockToken() << 1); }

    size_t resetOneForFork(size_t i) {
        if (locks_[i].load(std::memory_order_relaxed) == 0) return 0;
        locks_[i].store(0, std::memory_order_relaxed);
        return 1;
    }

    void unlock(size_t page_idx) {
        if (locks_[page_idx].exchange(0, std::memory_order_release) & kParked) {
            std::atomic<uint32_t>& w = waitWord(page_idx);
            w.fetch_add(1, std::memory_order_release);
            unpark(w, 0x7fffffff);
        }
    }

    // Used by the fault handler to detect self-recursion. compressPage
    // holds the lock while doing memcpy after PROT_READ; if the memcpy
    // SIGSEGVs (TLB inconsistency or smash state-machine bug), the
    // signal is delivered to the same thread, and handleFault must NOT
    // call lock() again -- that would self-deadlock on the non-recursive
    // lock. Returns true if THIS thread is the current lock owner.
    bool heldByThisThread(size_t page_idx) const {
        return (locks_[page_idx].load(std::memory_order_acquire) >> 1) == pageLockToken();
    }

private:
    static bool tryAcquire(std::atomic<uint32_t>& b, uint32_t me) {
        uint32_t expected = 0;
        return b.compare_exchange_strong(expected, me, std::memory_order_acquire, std::memory_order_relaxed);
    }
};

} // namespace smash
