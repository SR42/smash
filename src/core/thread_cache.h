// smash/src/core/thread_cache.h - Per-thread allocation cache
//
// Stores pointers in arrays (NOT inline freelists) to avoid writing
// metadata into user data pages — critical for compression.
#pragma once

#include "smash/config.h"
#include "bootstrap_alloc.h"
#include "size_classes.h"
#include "../util/spinlock.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

namespace smash {

// Forward declarations
class Slab;
class PageMap;

// ── Fresh blocks the kernel can write (CompressorThread::settleAllocPage) ──
// A slot handed out by a refill can lie on a page smash has made
// inaccessible: COMPRESSED (PROT_NONE, or uffd MISSING), COMPRESSING,
// COMPRESSED_SHADOW or a PROT_READ / PROT_NONE monitoring arm. The
// application's first user-mode access faults and is served, but a first
// write issued by the kernel from inside libc (glibc's pthread_getattr_np
// reallocs a cpuset buffer and fills it with an internal sched_getaffinity)
// gets EFAULT: no interposer runs and the fault handler only sees user-mode
// faults. ThreadCache::refill settles every page of the batch it hands out
// through g_alloc_settle_page (installed by SmashHeap once the compressor
// exists; null with SMASH_ALLOC_SETTLE=0), and only once the compressor has
// run a phase that can change a page's protection (g_alloc_settle_armed).
// Slots already in a lane are covered by the stale bit (kStaleBit below).
inline std::atomic<bool> g_alloc_settle_armed{false};
inline void (*g_alloc_settle_page)(uintptr_t) = nullptr;

class ThreadCache {
    // Per-(lane, size-class) cache. The cache has kCacheLanes independent lanes;
    // each arena maps to a lane via (arena % kCacheLanes). With kCacheLanes=4
    // and typical runtime arenas=4-8, most arenas get a dedicated lane (or share
    // with at most one other). This enforces page-level segregation by call site
    // while keeping total footprint bounded.
    //
    // Depth per lane = kThreadCacheMaxPerClass / kCacheLanes (= 4 with defaults).
    // Total = kCacheLanes * kNumClasses * depth * 8 = 16 * 52 * 16 * 8 = 104 KB
    // of pointers (+ 2 bytes of count per lane), whatever the lane split.
    // Shallow depth (4) trades refill frequency for segregation quality.
    // Overridable: fewer lanes → deeper per-lane cache → far fewer slab-lock
    // acquisitions per allocation (glibc's tcache is ~64 deep and refills rarely;
    // smash's default depth-4 hits the slab lock every 4 allocs — 16× more lock
    // traffic, the structural reason smash scales ~2.7× where glibc scales ~12×).
    //
    // Default 16 lanes x depth 16: one lane per arena up to 16 arenas (the
    // default arena count up to 16 CPUs), and a depth that refills/drains
    // every 16 operations instead of every 4. Measured on x86-64 (Xeon
    // 8175M): batch 1.58x -> 1.40x glibc, random replace 1.21x -> 0.88x,
    // 8-thread random 1.34x -> 1.04x; 64 lanes (depth 4) kept arenas apart on
    // machines with up to 256 CPUs at that cost. Beyond 16 arenas, arenas
    // a, a+16, ... share a lane: a recycled object can then go to a sibling
    // arena's call site; slab placement is still per arena.
#ifdef SMASH_CACHE_LANES
    static constexpr int kCacheLanes = SMASH_CACHE_LANES;
#else
    static constexpr int kCacheLanes = 16;
#endif
    static constexpr int kPerLaneDepth = kThreadCacheMaxPerClass / kCacheLanes;
    static_assert(kPerLaneDepth >= 4, "per-lane cache too shallow");
    static_assert((kCacheLanes & (kCacheLanes - 1)) == 0, "kCacheLanes must be power of 2");

    // Pointers and counts live in separate arrays, indexed by
    // idx(arena, sc) = lane * kNumClasses + sc. The counts are touched on
    // every malloc and free and are compact (2 bytes per lane: ~1 KB, stays
    // in L1); the pointer arrays (~74 KB) are not. Interleaving them put
    // each count on its own cache line next to 128 bytes of pointers, so a
    // random-access workload paid a miss on the count AND on the slot.
    void* ptrs_[kCacheLanes * kNumClasses][kPerLaneDepth];
    uint16_t counts_[kCacheLanes * kNumClasses];
    static_assert(kPerLaneDepth <= 0xFFFF, "lane count must fit uint16_t");

    struct Lane {
        void** ptrs;
        uint16_t& count;
    };
    Lane lane(int i) { return Lane{ptrs_[i], counts_[i]}; }
    uint16_t laneCount(int i) const { return __atomic_load_n(&counts_[i], __ATOMIC_RELAXED) & kCountMask; }

    // Every store to a lane's slots or count, by the owner and by refill /
    // drain / reset, is a single atomic store (relaxed: the same plain
    // `mov` / `str` on x86-64 and arm64). The compressor's scan reads them
    // from another thread (markCachedLanes); a plain store there was a C++
    // data race, which the compiler may tear or split, and a torn or
    // invented slot value the scan reads in a tick in which the owner also
    // drops the stale bit leaves a cached slot unheld (model/
    // SmashAllocScan.tla, `_tornread_buggy`).
    static void putSlot(void** slot, void* p) { __atomic_store_n(slot, p, __ATOMIC_RELAXED); }
    static void putCount(uint16_t& count, uint16_t n) { __atomic_store_n(&count, n, __ATOMIC_RELAXED); }

    // Stale lane: the compressor's cached-slot scan sets this bit in a lane's
    // count (an atomic OR from the coordinator thread) to say "the pages of
    // these slots may be compressed from the next tick on". With the bit set
    // the count is >= kPerLaneDepth, so the lean allocate and deallocate both
    // fail their usual compare and take the slow path (refill / drain), which
    // settles every slot of the lane (settleStaleLane) and clears the bit. No
    // extra instruction on the lean paths.
    static constexpr uint16_t kStaleBit = 0x8000;
    static constexpr uint16_t kCountMask = 0x7FFF;
    static_assert(kPerLaneDepth < kStaleBit, "lane depth must leave the stale bit free");
    // Owner thread, slow path: settle the slots of a stale lane, clear the
    // bit. Returns the lane's count. (smash_heap.cpp)
    uint16_t settleStaleLane(Lane c, uint8_t sc);

    static int idx(uint8_t arena, uint8_t sc) {
        int lane = arena & (kCacheLanes - 1);
        return lane * kNumClasses + sc;
    }

public:
    ThreadCache* pool_next;
    // Every cache ever created, linked once and never unlinked (a cache
    // returned to the pool is reset, so it lists nothing). Read by the
    // compressor's cached-slot scan (markCachedLanes).
    ThreadCache* reg_next = nullptr;

    ThreadCache() {
        __builtin_memset(counts_, 0, sizeof(counts_));
        pool_next = nullptr;
    }

    static std::atomic<ThreadCache*>& registry() {
        static std::atomic<ThreadCache*> head{nullptr};
        return head;
    }
    static void registerCache(ThreadCache* tc) {
        ThreadCache* h = registry().load(std::memory_order_relaxed);
        do {
            tc->reg_next = h;
        } while (!registry().compare_exchange_weak(h, tc, std::memory_order_release,
                                                   std::memory_order_relaxed));
    }

    // Compressor thread, each tick: for every non-empty lane of every
    // thread's cache that is not stale, set the lane's stale bit and call
    // f(ptr, object_size) for each slot it holds. A slot sits in a cache
    // marked allocated in its span's bitmap while its page can cool and be
    // compressed, and the lean malloc hands it out with no check; with the
    // bit set the owner's next use of the lane settles its slots first.
    // f holds the slots' pages for the tick (CompressorThread::
    // holdCachedRange): an owner operation that read the count before the
    // OR and stores it after loses the bit, and the next tick sees the lane
    // as not stale again and holds it again. A lane still stale a tick later
    // is skipped, so its pages can be compressed while the owner leaves it
    // alone. Reads the owners' arrays without synchronization: a stale
    // count or pointer only names a page that need not be held (harmless);
    // a slot pushed after the read is seen on the next tick (the residual
    // windows are in model/README.md, SmashAllocSettle; the interleavings of
    // this loop with the owner's loads and stores are checked in
    // SmashAllocScan). Every access on both sides is atomic, so a slot
    // value read here is one some store wrote, never a torn one.
    template <class F>
    static void markCachedLanes(F&& f) {
        for (ThreadCache* tc = registry().load(std::memory_order_acquire); tc; tc = tc->reg_next) {
            for (int i = 0; i < kCacheLanes * kNumClasses; ++i) {
                uint16_t n = __atomic_load_n(&tc->counts_[i], __ATOMIC_RELAXED);
                if (!n || (n & kStaleBit)) continue;
                __atomic_fetch_or(&tc->counts_[i], kStaleBit, __ATOMIC_SEQ_CST);
                if (n > kPerLaneDepth) n = kPerLaneDepth;
                const size_t sz = kSizeClasses[i % kNumClasses].size;
                for (uint16_t k = 0; k < n; ++k) {
                    void* p = __atomic_load_n(&tc->ptrs_[i][k], __ATOMIC_RELAXED);
                    if (p) f(reinterpret_cast<uintptr_t>(p), sz);
                }
            }
        }
    }

    // Allocate from the arena-specific bucket for this size class.
    // count - 1 < depth: false for an empty lane and for a stale one.
    void* allocate(uint8_t sc, uint8_t arena) {
        auto c = lane(idx(arena, sc));
        const uint16_t n = __atomic_load_n(&c.count, __ATOMIC_RELAXED);  // once: see kStaleBit
        if (static_cast<uint16_t>(n - 1) < kPerLaneDepth) [[likely]] {
            __atomic_store_n(&c.count, static_cast<uint16_t>(n - 1), __ATOMIC_RELAXED);
            return c.ptrs[n - 1];
        }
        return nullptr;
    }

    // Legacy: allocate without arena (scans all arenas, returns first hit).
    // Used only by paths that don't have arena context.
    void* allocate(uint8_t sc) {
        for (int a = 0; a < kMaxArenas; ++a) {
            auto c = lane(idx(a, sc));
            const uint16_t n = __atomic_load_n(&c.count, __ATOMIC_RELAXED);
            if (static_cast<uint16_t>(n - 1) < kPerLaneDepth) {
                __atomic_store_n(&c.count, static_cast<uint16_t>(n - 1), __ATOMIC_RELAXED);
                return c.ptrs[n - 1];
            }
        }
        return nullptr;
    }

    // Free to the correct arena bucket. Returns false if full or stale (the
    // caller then drains, which settles a stale lane).
    bool deallocate(uint8_t sc, uint8_t arena, void* ptr) {
        auto c = lane(idx(arena, sc));
        // One load: a reload after the compressor set kStaleBit would index
        // past the lane.
        const uint16_t n = __atomic_load_n(&c.count, __ATOMIC_RELAXED);
        if (n < kPerLaneDepth) [[likely]] {
            putSlot(&c.ptrs[n], ptr);
            __atomic_store_n(&c.count, static_cast<uint16_t>(n + 1), __ATOMIC_RELAXED);
            return true;
        }
        return false;
    }

    // Legacy deallocate without arena (uses arena 0).
    bool deallocate(uint8_t sc, void* ptr) {
        return deallocate(sc, 0, ptr);
    }

    bool isFull(uint8_t sc, uint8_t arena) const {
        return laneCount(idx(arena, sc)) >= kPerLaneDepth;
    }

    bool isFull(uint8_t sc) const {
        return isFull(sc, 0);
    }

    bool isEmpty(uint8_t sc, uint8_t arena) const {
        return laneCount(idx(arena, sc)) == 0;
    }

    bool isEmpty(uint8_t sc) const {
        for (int a = 0; a < kMaxArenas; ++a)
            if (laneCount(idx(a, sc)) > 0) return false;
        return true;
    }

    // Refill this cache for (arena, sc) by batch-allocating from the slab.
    void* refill(uint8_t sc, uint8_t arena, Slab* slab);

    // Legacy refill (for callers that pass the slab directly)
    void* refill(uint8_t sc, Slab* slab) {
        // Determine arena from slab index — not available here, use arena 0
        return refill(sc, 0, slab);
    }

    // Drain the (arena, sc) lane, routing pointers to their arena's slab.
    // The arena is required: pointers live in lane idx(arena, sc), so
    // draining without it (the old lane-0-only form) emptied lane 0 while the
    // caller's full lane was untouched — the retry deallocate then failed and
    // the pointer was silently dropped (leak).
    void drain(uint8_t sc, uint8_t arena, Slab* all_slabs, PageMap* page_map);

    // Drain all classes, routing pointers to their arena's slab.
    void drainAll(Slab* all_slabs, PageMap* page_map);

    // Reset for reuse from pool. Per-lane atomic stores, not a memset: the
    // scan may OR a stale bit into a count meanwhile (it then reads as a
    // stale empty lane, which the next refill or drain clears).
    void reset() {
        for (auto& n : counts_) putCount(n, 0);
        pool_next = nullptr;
    }

    // Expose per-arena depth for batch sizing
    static constexpr int perLaneDepth() { return kPerLaneDepth; }
};

// Pool of thread caches for reuse across threads
class ThreadCachePool {
    ThreadCache* freelist_ = nullptr;
    Spinlock lock_;

public:
    static ThreadCachePool& instance() {
        alignas(ThreadCachePool) static char buf[sizeof(ThreadCachePool)];
        static ThreadCachePool* inst = new (buf) ThreadCachePool;
        return *inst;
    }

    // fork(): see SmashHeap::lock().
    void lockForFork() SMASH_NO_TS_ANALYSIS { lock_.lock(); }
    void unlockForFork() SMASH_NO_TS_ANALYSIS { lock_.unlock(); }

    ThreadCache* acquire() {
        LockGuard guard(lock_);
        ThreadCache* tc = freelist_;
        if (tc) {
            freelist_ = tc->pool_next;
            tc->pool_next = nullptr;
        }
        return tc;
    }

    void release(ThreadCache* tc) {
        LockGuard guard(lock_);
        tc->pool_next = freelist_;
        freelist_ = tc;
    }
};

// Allocate a new ThreadCache from bootstrap memory
inline ThreadCache* newThreadCache() {
    // Try pool first
    ThreadCache* tc = ThreadCachePool::instance().acquire();
    if (tc) return tc;

    // Allocate from bootstrap
    void* mem = BootstrapAlloc::instance().allocate(sizeof(ThreadCache), alignof(ThreadCache), "thread_cache");
    ThreadCache* fresh = new (mem) ThreadCache();
    ThreadCache::registerCache(fresh);
    return fresh;
}

// Return ThreadCache to pool for reuse
inline void returnThreadCache(ThreadCache* tc) {
    tc->reset();
    ThreadCachePool::instance().release(tc);
}

} // namespace smash
