// smash/src/core/bootstrap_alloc.h - Bump allocator for internal metadata
//
// All smash metadata (span descriptors, bitmaps, page map tables, thread caches)
// is allocated from here. This avoids any dependency on the managed heap.
// Memory is never freed — just bump-allocated from mmap'd regions.
#pragma once

#include "smash/config.h"
#include "../vm/platform_mem.h"
#include "../util/spinlock.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>
#ifdef __linux__
#include <sys/syscall.h>
#include <unistd.h>
#endif

// SMASH_DEBUG_STATS=1 (CMake -DSMASH_DEBUG_STATS=ON): per-item accounting of
// smash's own metadata, reported in the metrics file as
// smash_debug_meta_bytes{item=...}. Every BootstrapAlloc call names what it
// allocates (a string literal; compared by pointer); the debug build counts
// requests per name and remembers each direct map and each bump allocation
// >= 4 KiB so the report can attribute resident pages to them. Off by default:
// the names are then dead arguments and nothing is recorded.
#ifndef SMASH_DEBUG_STATS
#define SMASH_DEBUG_STATS 0
#endif

namespace smash {

class BootstrapAlloc {
    struct Region {
        char* base;
        size_t capacity;
        std::atomic<size_t> offset;
        std::atomic<size_t> committed;  // high-water of committed bytes (page-aligned)
    };

    Region regions_[kBootstrapMaxRegions];
    std::atomic<size_t> num_regions_{0};
    Spinlock expand_lock_;

    // Address bounds covering all regions added so far.  Lets owns()
    // reject the common case (a non-bootstrap pointer) with a single
    // pair of relaxed atomic loads, instead of iterating regions_.
    // Region ranges may have gaps inside [lo, hi] so a hit still falls
    // through to the precise loop below — but every free() in the
    // postgres workload reaches owns() with a slab pointer outside
    // bootstrap memory, and the bounds check rejects in 4 instructions.
    std::atomic<uintptr_t> bounds_lo_{UINTPTR_MAX};
    std::atomic<uintptr_t> bounds_hi_{0};

    // Direct mmaps from allocateZeroed() (>= 64 KiB: the per-page state
    // arrays), recorded only so resident() can account them. Never unmapped.
    static constexpr size_t kMaxDirect = 256;
    struct Direct { std::atomic<char*> base{nullptr}; size_t len = 0; const char* what = nullptr; };
    Direct direct_[kMaxDirect];
    std::atomic<size_t> num_direct_{0};

    void noteDirect(void* p, size_t len, const char* what) {
        size_t i = num_direct_.fetch_add(1, std::memory_order_relaxed);
        if (i >= kMaxDirect) return;
        direct_[i].len = len;
        direct_[i].what = what;
        direct_[i].base.store(static_cast<char*>(p), std::memory_order_release);
    }

#if SMASH_DEBUG_STATS
    // Requests per item name (bump and direct), and every bump allocation of
    // at least a page so its resident pages can be attributed. Lock-free:
    // allocate() may run with any smash lock held.
    static constexpr int kMaxItems = 128;
    struct Item {
        std::atomic<const char*> what{nullptr};
        std::atomic<size_t> count{0}, bytes{0};
    };
    Item items_[kMaxItems];
    static constexpr size_t kMaxBig = 2048;
    struct Big { std::atomic<char*> base{nullptr}; size_t len = 0; const char* what = nullptr; };
    Big big_[kMaxBig];
    std::atomic<size_t> num_big_{0};
    // Non-bootstrap smash mappings (flat page tables, scratch areas) named by
    // their owners via noteForeign(); reported, not counted in resident().
    Direct foreign_[64];
    std::atomic<size_t> num_foreign_{0};

    void noteItem(const char* what, size_t size, void* p, bool bump) {
        if (!what) what = "other";
        for (int i = 0; i < kMaxItems; ++i) {
            const char* w = items_[i].what.load(std::memory_order_acquire);
            if (!w) {
                const char* expected = nullptr;
                if (!items_[i].what.compare_exchange_strong(expected, what, std::memory_order_acq_rel) &&
                    expected != what)
                    continue;
                w = what;
            }
            if (w != what) continue;
            items_[i].count.fetch_add(1, std::memory_order_relaxed);
            items_[i].bytes.fetch_add(size, std::memory_order_relaxed);
            break;
        }
        if (bump && size >= pageSize()) {
            size_t b = num_big_.fetch_add(1, std::memory_order_relaxed);
            if (b < kMaxBig) {
                big_[b].len = size;
                big_[b].what = what;
                big_[b].base.store(static_cast<char*>(p), std::memory_order_release);
            }
        }
    }
#endif

    static size_t pageSize() {
        static const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
        return ps;
    }

    static size_t roundUpToPage(size_t n) {
        size_t ps = pageSize();
        return (n + ps - 1) & ~(ps - 1);
    }

    // Commit [committed, roundUp(end)) of r. Caller must hold expand_lock_.
    void commitLocked(Region& r, size_t end) SMASH_NO_TS_ANALYSIS {
        size_t target = roundUpToPage(end);
        if (target > r.capacity) target = r.capacity;
        size_t cur = r.committed.load(std::memory_order_relaxed);
        if (cur >= target) return;
        vm::commitPages(r.base + cur, target - cur);
        r.committed.store(target, std::memory_order_release);
    }

    void ensureCommitted(Region& r, size_t end, bool lock_held) {
        if (end <= r.committed.load(std::memory_order_acquire)) return;
        // Serialize commits: mprotect must complete before any thread
        // may write to the newly-committed range. The lock is only
        // contended when multiple threads cross a page boundary
        // simultaneously (rare — bump allocator is fast).
        //
        // expandAndAllocate() already holds expand_lock_ (Spinlock is not
        // recursive). Taking it again there self-deadlocked the thread that
        // grew the bootstrap allocator -- a brand-new region always needs a
        // commit -- and then every other thread needing a commit (a new
        // thread's thread cache, span descriptors, TLV setup ...).
        if (lock_held) { commitLocked(r, end); return; }
        LockGuard guard(expand_lock_);
        commitLocked(r, end);
    }

    void* tryAllocFrom(Region& r, size_t size, size_t align, bool lock_held = false) {
        size_t off = r.offset.load(std::memory_order_relaxed);
        for (;;) {
            size_t aligned = (off + align - 1) & ~(align - 1);
            size_t end = aligned + size;
            if (end > r.capacity) return nullptr;
            if (r.offset.compare_exchange_weak(off, end, std::memory_order_relaxed)) {
                ensureCommitted(r, end, lock_held);
                return r.base + aligned;
            }
        }
    }

    bool addRegion(size_t size) {
        void* mem = vm::reservePages(size);
        if (!mem) return false;
        size_t idx = num_regions_.load(std::memory_order_relaxed);
        if (idx >= kBootstrapMaxRegions) {
            vm::unmapPages(mem, size);
            return false;
        }
        regions_[idx].base = static_cast<char*>(mem);
        regions_[idx].capacity = size;
        regions_[idx].offset.store(0, std::memory_order_relaxed);
        regions_[idx].committed.store(0, std::memory_order_relaxed);
        num_regions_.store(idx + 1, std::memory_order_release);

        // Extend [lo, hi] envelope so owns() can fast-reject pointers
        // that don't fall in any bootstrap region.  Atomicity matters
        // only for monotonicity; a stale bound just causes an extra
        // (correct) loop iteration in owns().
        uintptr_t base = reinterpret_cast<uintptr_t>(mem);
        uintptr_t end = base + size;
        for (uintptr_t lo = bounds_lo_.load(std::memory_order_relaxed); base < lo; ) {
            if (bounds_lo_.compare_exchange_weak(lo, base, std::memory_order_relaxed))
                break;
        }
        for (uintptr_t hi = bounds_hi_.load(std::memory_order_relaxed); end > hi; ) {
            if (bounds_hi_.compare_exchange_weak(hi, end, std::memory_order_relaxed))
                break;
        }
        return true;
    }

    void* expandAndAllocate(size_t size, size_t align) {
        LockGuard guard(expand_lock_);
        // Double-check: another thread may have expanded while we waited
        size_t n = num_regions_.load(std::memory_order_acquire);
        if (n > 0) {
            void* p = tryAllocFrom(regions_[n - 1], size, align, /*lock_held=*/true);
            if (p) return p;
        }
        size_t region_size = kBootstrapExpandSize;
        if (size + align > region_size) region_size = size + align;
        if (!addRegion(region_size)) return nullptr;
        n = num_regions_.load(std::memory_order_acquire);
        return tryAllocFrom(regions_[n - 1], size, align, /*lock_held=*/true);
    }

    BootstrapAlloc() {
        addRegion(kBootstrapInitialSize);
    }

public:
    // fork() safety: expand_lock_ serializes lazy page commits (and region
    // growth). If another thread holds it when a thread calls fork(), the
    // child inherits it locked with no owner, and the child's next commit --
    // e.g. the compressor restarting on its first new thread -- spins forever.
    // Called from smash's pthread_atfork handlers: prepare takes the lock LAST
    // (after everything that might allocate from here), parent/child release it.
    void atforkPrepare() SMASH_NO_TS_ANALYSIS { expand_lock_.lock(); }
    void atforkParent() SMASH_NO_TS_ANALYSIS { expand_lock_.unlock(); }
    void atforkChild() SMASH_NO_TS_ANALYSIS { expand_lock_.unlock(); }

public:
    // Singleton instance, accessed on every free() via owns().  Profiling
    // showed this as 6.5% of free()'s CPU when not inlined; mark hot+inline
    // so the post-init fast path becomes a single relaxed-load + branch.
    [[gnu::always_inline, gnu::hot]]
    static BootstrapAlloc& instance() {
        // Manual singleton to avoid __cxa_guard (which might call malloc on some platforms)
        alignas(BootstrapAlloc) static char buf[sizeof(BootstrapAlloc)];
        static std::atomic<int> state{0};  // 0=uninit, 1=initializing, 2=ready
        int s = state.load(std::memory_order_acquire);
        if (s == 2) [[likely]]
            return *reinterpret_cast<BootstrapAlloc*>(buf);
        if (s == 0 && state.compare_exchange_strong(s, 1, std::memory_order_acq_rel)) {
            new (buf) BootstrapAlloc();
            state.store(2, std::memory_order_release);
            return *reinterpret_cast<BootstrapAlloc*>(buf);
        }
        // Another thread initializing — spin
        while (state.load(std::memory_order_acquire) != 2) {
#if defined(__x86_64__)
            __builtin_ia32_pause();
#elif defined(__aarch64__)
            asm volatile("yield");
#endif
        }
        return *reinterpret_cast<BootstrapAlloc*>(buf);
    }

    // `what` names the item for SMASH_DEBUG_STATS accounting (a string
    // literal); ignored otherwise.
    void* allocate(size_t size, size_t align = 16, const char* what = nullptr) {
        if (size == 0) size = 1;
        void* p = allocateBump(size, align);
#if SMASH_DEBUG_STATS
        if (p) noteItem(what, size, p, true);
#else
        (void)what;
#endif
        return p;
    }

private:
    void* allocateBump(size_t size, size_t align) {
        // Try most recent region first (most likely to have space)
        size_t n = num_regions_.load(std::memory_order_acquire);
        for (size_t i = n; i > 0; --i) {
            void* p = tryAllocFrom(regions_[i - 1], size, align);
            if (p) return p;
        }
        return expandAndAllocate(size, align);
    }

public:

    // Zero-initialized allocation. For small sizes, bump-allocate and memset.
    // For large sizes (>= 64 KB), use direct mmap which provides zero pages
    // on-demand without touching memory upfront.
    void* allocateZeroed(size_t size, size_t align = 16, const char* what = nullptr) {
        // Threshold: direct mmap for large allocations to avoid memset cost
        constexpr size_t kDirectMmapThreshold = 64 * 1024;  // 64 KB
        if (size >= kDirectMmapThreshold) {
            // Round up to page size for mmap
            size_t page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
            size_t rounded = (size + page_size - 1) & ~(page_size - 1);
            // Use syscall directly to bypass our mmap interposer. This is
            // internal smash metadata that must NOT be tracked as external
            // pages (would cause infinite recursion or corruption).
#ifdef __linux__
            void* p = reinterpret_cast<void*>(
                syscall(SYS_mmap, nullptr, rounded, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANON, -1, 0));
            if (p == MAP_FAILED) return nullptr;
#else
            // macOS: use vm::mapPages which doesn't go through our interposer
            void* p = vm::mapPages(rounded);
            if (!p) return nullptr;
#endif
            noteDirect(p, rounded, what);
#if SMASH_DEBUG_STATS
            noteItem(what, rounded, p, false);
#endif
            return p;
        }
        // Small allocation: bump-allocate and memset
        void* p = allocate(size, align, what);
        if (p) __builtin_memset(p, 0, size);
        return p;
    }

    // Resident bytes of all bootstrap memory (bump regions + direct maps).
    // Diagnostics only (rssBreakdown); no allocation.
    size_t resident() const {
        vm::ResidentScan rs;
        size_t total = 0;
        size_t n = num_regions_.load(std::memory_order_acquire);
        for (size_t i = 0; i < n; ++i)
            total += rs.residentBytes(regions_[i].base, regions_[i].committed.load(std::memory_order_acquire));
        size_t d = num_direct_.load(std::memory_order_relaxed);
        if (d > kMaxDirect) d = kMaxDirect;
        for (size_t i = 0; i < d; ++i)
            if (char* b = direct_[i].base.load(std::memory_order_acquire)) total += rs.residentBytes(b, direct_[i].len);
        return total;
    }

    // SMASH_DEBUG_STATS: name a smash-private mapping that is not bootstrap
    // memory (e.g. VmRegion's flat page tables) so the metadata report
    // covers it. No-op otherwise.
    void noteForeign(const void* p, size_t len, const char* what) {
#if SMASH_DEBUG_STATS
        size_t i = num_foreign_.fetch_add(1, std::memory_order_relaxed);
        if (i >= sizeof(foreign_) / sizeof(foreign_[0]) || !p) return;
        foreign_[i].len = len;
        foreign_[i].what = what;
        foreign_[i].base.store(static_cast<char*>(const_cast<void*>(p)), std::memory_order_release);
#else
        (void)p; (void)len; (void)what;
#endif
    }

#if SMASH_DEBUG_STATS
    // Per-item metadata report: fn(item, where, stat, value) with where in
    // {bump, direct, foreign, total} and stat in {count, requested, virtual,
    // resident}. Bump items under a page are reported by request size only;
    // their resident share is the bump total minus the attributed big items
    // ("bump_small_residual"). Resident counts a page shared by two big bump
    // items for both (at most one page per item boundary). Diagnostics only.
    template <class Fn>
    void forEachMetaStat(Fn&& fn) const {
        vm::ResidentScan rs;
        const size_t ps = rs.pageSize();
        auto res = [&](const char* b, size_t len) -> size_t {
            uintptr_t lo = reinterpret_cast<uintptr_t>(b) & ~(uintptr_t)(ps - 1);
            uintptr_t hi = (reinterpret_cast<uintptr_t>(b) + len + ps - 1) & ~(uintptr_t)(ps - 1);
            return rs.residentBytes(reinterpret_cast<void*>(lo), hi - lo);
        };
        // Bump: requests per item, plus resident of the big ones.
        size_t nb = num_big_.load(std::memory_order_acquire);
        if (nb > kMaxBig) nb = kMaxBig;
        size_t big_res_total = 0;
        for (int i = 0; i < kMaxItems; ++i) {
            const char* w = items_[i].what.load(std::memory_order_acquire);
            if (!w) break;
            size_t big_n = 0, big_bytes = 0, big_res = 0;
            for (size_t b = 0; b < nb; ++b) {
                char* base = big_[b].base.load(std::memory_order_acquire);
                if (!base || big_[b].what != w) continue;
                ++big_n; big_bytes += big_[b].len; big_res += res(base, big_[b].len);
            }
            size_t dn = 0, dvirt = 0, dres = 0;
            size_t d = num_direct_.load(std::memory_order_relaxed);
            if (d > kMaxDirect) d = kMaxDirect;
            for (size_t k = 0; k < d; ++k) {
                char* base = direct_[k].base.load(std::memory_order_acquire);
                if (!base || direct_[k].what != w) continue;
                ++dn; dvirt += direct_[k].len; dres += res(base, direct_[k].len);
            }
            const size_t cnt = items_[i].count.load(std::memory_order_relaxed);
            const size_t req = items_[i].bytes.load(std::memory_order_relaxed);
            if (cnt > dn) {
                fn(w, "bump", "count", cnt - dn);
                fn(w, "bump", "requested", req - dvirt);
                if (big_n) fn(w, "bump", "resident", big_res);
                if (big_n && big_n != cnt - dn) fn(w, "bump", "resident_items", big_n);
            }
            if (dn) {
                fn(w, "direct", "count", dn);
                fn(w, "direct", "virtual", dvirt);
                fn(w, "direct", "resident", dres);
            }
            big_res_total += big_res;
        }
        size_t bump_res = 0, bump_used = 0;
        size_t n = num_regions_.load(std::memory_order_acquire);
        for (size_t i = 0; i < n; ++i) {
            bump_res += rs.residentBytes(regions_[i].base, regions_[i].committed.load(std::memory_order_acquire));
            bump_used += regions_[i].offset.load(std::memory_order_relaxed);
        }
        fn("bump_total", "bump", "requested", bump_used);
        fn("bump_total", "bump", "resident", bump_res);
        fn("bump_small_residual", "bump", "resident", bump_res > big_res_total ? bump_res - big_res_total : 0);
        size_t nf = num_foreign_.load(std::memory_order_relaxed);
        if (nf > sizeof(foreign_) / sizeof(foreign_[0])) nf = sizeof(foreign_) / sizeof(foreign_[0]);
        for (size_t k = 0; k < nf; ++k) {
            char* base = foreign_[k].base.load(std::memory_order_acquire);
            if (!base) continue;
            fn(foreign_[k].what ? foreign_[k].what : "other", "foreign", "virtual", foreign_[k].len);
            fn(foreign_[k].what ? foreign_[k].what : "other", "foreign", "resident", res(base, foreign_[k].len));
        }
        fn("bootstrap_total", "total", "resident", resident());
    }
#endif

    [[gnu::always_inline, gnu::hot]]
    bool owns(const void* ptr) const {
        auto p = reinterpret_cast<uintptr_t>(ptr);
        // Fast-reject: ptr outside any bootstrap region's envelope.
        // The two relaxed loads are 2 instructions on aarch64; the
        // alternative (the loop below) is 5+ per region.
        if (p < bounds_lo_.load(std::memory_order_relaxed)) return false;
        if (p >= bounds_hi_.load(std::memory_order_relaxed)) return false;
        // Inside envelope but possibly in a gap between regions — fall
        // through to the precise scan.
        size_t n = num_regions_.load(std::memory_order_acquire);
        for (size_t i = 0; i < n; ++i) {
            auto base = reinterpret_cast<uintptr_t>(regions_[i].base);
            if (p >= base && p < base + regions_[i].capacity) return true;
        }
        return false;
    }
};

// Convenience: allocate a zeroed array of T from bootstrap
template<typename T>
T* bootstrapArray(size_t count, const char* what = nullptr) {
    size_t bytes = count * sizeof(T);
    return static_cast<T*>(BootstrapAlloc::instance().allocateZeroed(bytes, alignof(T), what));
}

// getenv(name) copied into bootstrap memory, or nullptr if unset/empty. Use
// for any env string kept past init: getenv returns a pointer into the
// original environment block, which setproctitle-style code (redis, nginx,
// postgres) overwrites with the process title after moving environ, so a
// kept pointer later reads as "" (SMASH_METRICS_FILE wrote ".tmp.<pid>").
inline const char* bootstrapEnv(const char* name) {
    const char* v = std::getenv(name);
    if (!v || !*v) return nullptr;
    const size_t n = std::strlen(v) + 1;
    char* c = static_cast<char*>(BootstrapAlloc::instance().allocate(n, 1, "env_string"));
    if (!c) return nullptr;
    std::memcpy(c, v, n);
    return c;
}

} // namespace smash
