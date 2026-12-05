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
#include <pthread.h>
#if defined(__APPLE__)
#include <mach/mach.h>  // pthread_mach_thread_np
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
    size_t num_pages_;

public:
    void init(size_t num_pages) {
        num_pages_ = num_pages;
        states_ = bootstrapArray<std::atomic<uint8_t>>(num_pages, "pp_state");
    }

    PageState get(size_t page_idx) const {
        return static_cast<PageState>(states_[page_idx].load(std::memory_order_acquire));
    }

    void set(size_t page_idx, PageState state) {
        if (pstats::g_stamp) [[unlikely]] pstatsHook(page_idx, state);
        states_[page_idx].store(static_cast<uint8_t>(state), std::memory_order_release);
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
        if (state == PageState::COMPRESSED) [[unlikely]]
            g_any_page_compressed.store(true, std::memory_order_relaxed);
    }

    // CAS transition. Returns true on success.
    bool transition(size_t page_idx, PageState expected, PageState desired) {
        auto exp = static_cast<uint8_t>(expected);
        return states_[page_idx].compare_exchange_strong(
            exp, static_cast<uint8_t>(desired),
            std::memory_order_acq_rel, std::memory_order_acquire);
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

// Owner token of the calling thread for PageLockTable: nonzero, unique among
// live threads, and readable in a signal handler without allocating.
//   Linux: a per-thread counter value in initial-exec TLS (a fixed offset
//     from the thread pointer; no __tls_get_addr), assigned on first use.
//   macOS: the thread's Mach port name (unique within the task while the
//     thread lives). Apple's linker cannot give a DYLD_INSERT_LIBRARIES dylib
//     initial-exec TLS (see vm/fault_handler.h), so no thread_local here.
//     A fork child's thread gets a NEW port name, which may equal the token
//     of a parent thread that held a lock at fork: see
//     PageLockTable::releaseForeignForFork for why that is handled there.
#ifdef SMASH_TEST_HOOKS
// Tests: when nonzero, every thread's token (simulates a token collision).
inline std::atomic<uint32_t> g_test_page_lock_token{0};
#endif
#if defined(__APPLE__)
inline uint32_t pageLockToken() {
#ifdef SMASH_TEST_HOOKS
    if (const uint32_t o = g_test_page_lock_token.load(std::memory_order_relaxed)) return o;
#endif
    const uint32_t t = static_cast<uint32_t>(pthread_mach_thread_np(pthread_self()));
    return t ? t : 1u;
}
#else
inline std::atomic<uint32_t> g_page_lock_next_token{0};
inline __attribute__((tls_model("initial-exec"))) thread_local uint32_t t_page_lock_token = 0;
inline uint32_t pageLockToken() {
#ifdef SMASH_TEST_HOOKS
    if (const uint32_t o = g_test_page_lock_token.load(std::memory_order_relaxed)) return o;
#endif
    uint32_t t = t_page_lock_token;
    if (__builtin_expect(t == 0, 0)) {
        do t = g_page_lock_next_token.fetch_add(1, std::memory_order_relaxed) + 1; while (t == 0);
        t_page_lock_token = t;
    }
    return t;
}
#endif

// Per-page spinlock table for compression synchronization.
// One 32-bit word per page: 0 = free, else the holder's pageLockToken(), so
// the fault handler can detect when the current thread already holds the
// lock (and bail out instead of self-deadlocking on the spinlock). This
// replaced a 1-byte flag plus an 8-byte pthread_t owner per page (9 -> 4
// bytes per page; the owner array alone was 0.6 MiB resident under Redis).
class PageLockTable {
    std::atomic<uint32_t>* locks_;
    size_t num_pages_;
    std::atomic<uint32_t> fork_token_{0};  // forking thread's token (noteForkPrepare)

public:
    void init(size_t num_pages) {
        num_pages_ = num_pages;
        // bootstrap returns zeroed memory (= all free)
        locks_ = static_cast<std::atomic<uint32_t>*>(
            BootstrapAlloc::instance().allocateZeroed(
                num_pages * sizeof(std::atomic<uint32_t>),
                alignof(std::atomic<uint32_t>), "pp_lock"));
    }

    void lock(size_t page_idx) {
        const uint32_t me = pageLockToken();
        for (;;) {
            uint32_t expected = 0;
            if (locks_[page_idx].compare_exchange_weak(expected, me, std::memory_order_acquire,
                                                       std::memory_order_relaxed))
                return;
            while (locks_[page_idx].load(std::memory_order_relaxed) != 0) {
#if defined(__x86_64__)
                __builtin_ia32_pause();
#elif defined(__aarch64__)
                asm volatile("yield");
#endif
            }
        }
    }

    // Non-blocking lock attempt. Returns true if lock was acquired.
    bool tryLock(size_t page_idx) {
        if (locks_[page_idx].load(std::memory_order_relaxed) != 0) return false;
        uint32_t expected = 0;
        return locks_[page_idx].compare_exchange_strong(expected, pageLockToken(),
                                                        std::memory_order_acquire,
                                                        std::memory_order_relaxed);
    }

    void unlock(size_t page_idx) {
        locks_[page_idx].store(0, std::memory_order_release);
    }

    // fork() prepare, on the forking thread: remember its token, the one its
    // locks carry in the parent.
    void noteForkPrepare() { fork_token_.store(pageLockToken(), std::memory_order_relaxed); }

    // fork() child only: release every lock in [lo, hi) not held by the
    // forking (= only surviving) thread. A lock another parent thread held
    // at the instant of fork (a fault handler mid-restore, an interposer
    // detaching an external page) has no owner left in the child and would
    // deadlock the child's first access to that page.
    //
    // "Held by the forking thread" is judged by the token it had in the
    // PARENT (noteForkPrepare), not by its token now: on macOS the child's
    // thread has a new Mach port name, which can equal the token of a parent
    // thread that held a lock at fork. Comparing against the current token
    // would then keep that foreign lock as "ours" (heldByThisThread true: the
    // fault handler bails, the child crashes; lock() spins forever) and drop
    // the forking thread's own. So: the forking thread's locks are re-owned
    // under its current token, every other lock is cleared, and no word with
    // a parent-thread token survives. On Linux the token is TLS and survives
    // fork, so the re-own is a no-op. Without a prepare (fork_token_ 0) the
    // current token is used, as before.
    void releaseForeignForFork(size_t lo, size_t hi) {
        if (hi > num_pages_) hi = num_pages_;
        const uint32_t self = pageLockToken();
        uint32_t forker = fork_token_.load(std::memory_order_relaxed);
        if (forker == 0) forker = self;
        for (size_t i = lo; i < hi; ++i) {
            const uint32_t v = locks_[i].load(std::memory_order_relaxed);
            if (v == 0) continue;
            locks_[i].store(v == forker ? self : 0, std::memory_order_release);
        }
    }

    // Used by the fault handler to detect self-recursion. compressPage
    // holds the lock while doing memcpy after PROT_READ; if the memcpy
    // SIGSEGVs (TLB inconsistency or smash state-machine bug), the
    // signal is delivered to the same thread, and handleFault must NOT
    // call lock() again — that would self-deadlock on the non-recursive
    // spinlock. Returns true if THIS thread is the current lock owner.
    bool heldByThisThread(size_t page_idx) const {
        return locks_[page_idx].load(std::memory_order_relaxed) == pageLockToken();
    }
};

} // namespace smash
