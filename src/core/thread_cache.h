// smash/src/core/thread_cache.h - Per-thread allocation cache
//
// Stores pointers in arrays (NOT inline freelists) to avoid writing
// metadata into user data pages — critical for compression.
#pragma once

#include "smash/config.h"
#include "bootstrap_alloc.h"
#include "size_classes.h"
#include "../util/spinlock.h"
#include "../util/fork_locks.h"
#include "../util/double_free.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

namespace smash {

// Forward declarations
class Slab;
class PageMap;

// ── Blocks the kernel can write (from upstream #201) ───────────────────────
// A small block malloc hands out can lie on a page that is not plain memory:
// compressed, in shadow, or armed for the read check or the PROT_READ watch.
// The program's first store there is a fault that smash answers. A first
// write by the kernel, made inside libc with no wrapper of smash's in between
// (glibc's pthread_getattr_np reallocs a buffer and has sched_getaffinity fill
// it), is refused with EFAULT: every HotSpot thread start died of it once the
// heap had gone cold.
//
// g_alloc_settle_page (CompressorThread::settleAllocPage, set by SmashHeap
// once the compressor exists; null with SMASH_ALLOC_SETTLE=0) holds the page
// of a byte against the compressor for three ticks and makes it writable.
// ThreadCache::refill calls it for the pages of a batch, the owner of a lane
// the compressor's scan has marked stale (kStaleBit) for the pages of the
// slots the lane holds, and the hand-out's own look at the page
// (SmashHeap::noteBlockOnHeldPages) for a block on a page that is not ACTIVE.
// g_alloc_settle_armed: a page has reached its cold floor, or the PROT_READ
// watch runs, so a page may be other than plain memory from here on. Until
// then nothing is settled and no hand-out looks at a page.
inline constinit std::atomic<bool> g_alloc_settle_armed{false};
inline constinit void (*g_alloc_settle_page)(uintptr_t) = nullptr;

class alignas(64) ThreadCache {
    // Per-(lane, size-class) pointer stacks. One lane per arena: the lane
    // count is the process's arena count (getTotalArenas(): hot and cold
    // arenas both, with SMASH_COLD_ARENA_FEEDBACK), fixed at startup. Every
    // stack holds up to 16 pointers (kLaneDepth), at every arena count: a
    // lane is 8 KiB of address space (64 stacks, see kLaneStride), touched
    // only where a stack is used.
    //
    // The depth was a 256-pointer budget per class split between the lanes
    // (16 up to 16 arenas, 8 at 32, 4 at 64 and at 128), so that a thread
    // could hold no more however many arenas there were. A host above 16
    // CPUs paid for that twice. In speed, see below. And in compression,
    // once it has threads: the routing hash takes a per-thread id, so an
    // arena holds the call sites of several threads, hot and cold, and what
    // keeps them on separate pages is that a refill takes consecutive slots.
    // Sixteen are a page or two of 256- and 512-byte objects, four are half
    // a page: with 48 call sites, half of them hot, on 16 threads at 64
    // arenas, 221 MiB stayed resident of 273 at depth 4 and 180 at depth 16
    // (150 on one thread at either). What it costs is what a thread may
    // hold: with 64 arenas and every lane in use, 0.7 to 1.1 MiB more RSS a
    // thread, a fifth (agents/performance.md, "What the depth and the lanes
    // do to compression at 64 arenas").
    //
    // A lane must never be shared by two arenas. refill() fills a lane from
    // the asking arena's slab and allocate() hands out whatever the lane
    // holds, so with shared lanes every refill put objects into the other
    // arenas' call sites, not only recycled ones. Measured with 16 fixed
    // lanes (upstream #93) at 32 arenas: 61% of 32 interleaved call sites'
    // objects in their own arena, 81% of pages holding several arenas'
    // objects; at 64 arenas, with half the arenas hot, 40% of the cold
    // objects' pages left RAM instead of 100%.
    //
    // Depth is what buys speed: on random replace (x86-64, 8 CPUs) a
    // malloc+free costs 20 ns at depth 4, 14 ns at 8, 11 ns at 16 and
    // 10 ns at 32 (glibc 17).
    //
    // It is no deeper than 16 all the same. A lane keeps
    // handing out the slots it holds, and those sit on pages that are going
    // cold: cooling-page closing only keeps the slab from refilling them.
    // test_cooling_close counts the churn allocations that land on such
    // pages: 128 of 38272 at depth 16, 256 at 32, 392 at 64 (its limit is
    // 1%, 382). Without the cap a host with 4 arenas (4 CPUs or fewer) got
    // depth 64 and failed it; 16 is what such a host had with the fixed
    // 16 x 16 layout. The price is the speed of the deeper cache there: at
    // 4 arenas a batch of 64 costs 17.5 ns per malloc+free against 9.0, and
    // random replace 11.7 against 9.3 (agents/performance.md).
    //
    // Layout of one allocation (layout(), the same for every cache of the
    // process): this 64-byte header, then the 2-byte counts (compact, touched
    // on every malloc and free, so they stay in L1; interleaving them with
    // the pointers cost a miss on the count and on the slot), then
    // lanes * kLaneStride stacks of pointers.
    //
    // Nothing about a stack depends on the arena count: the count area is as
    // long as kMaxCacheLanes lanes need, so the pointers start at a fixed
    // offset (kPtrsOffset), every stack is kLaneDepth pointers long
    // (kStackSlotsShift), and the arena count decides only how many lanes
    // exist. The lean entries used to load four values from this header on
    // every call (the pointer base, the depth's shift, the lane mask, the
    // depth), and the ones a stack's address was made of cost the most:
    // malloc(64)+free 7.3 -> 5.9 ns and linux-scalability at 4 threads 830 ->
    // 1240 M ops/s with them gone, on a host with 16 arenas, where the stacks
    // are where they were (agents/performance.md, "The thread cache's fixed
    // geometry"). The price is address space (what is never touched is never
    // resident: the cache comes from fresh bootstrap memory and only the
    // counts of the lanes in use are cleared).
    //
    // A lane has kLaneStride stacks, the class count rounded up to a power
    // of two, so a stack's index is a shift and an add. With the 52 classes
    // of upstream #106 as the stride it was a multiply by 52, three cycles
    // on the way from a freed pointer to its lane's count, where 36 had
    // been two one-cycle `lea`s: malloc(64)+free 7.2 -> 7.8 ns. The stacks
    // of the classes that do not exist are never touched.
    //
    // SMASH_CACHE_LANES=N (build option, power of two) caps the lanes, which
    // makes arenas share them again, and SMASH_CACHE_DEPTH_SHIFT=N (0..4)
    // makes a stack take 2^N pointers of its 16: both only for measuring.
#ifdef SMASH_CACHE_LANES
    static constexpr uint32_t kMaxCacheLanes = SMASH_CACHE_LANES;
#else
    static constexpr uint32_t kMaxCacheLanes = kTotalArenas;
#endif
    static constexpr uint32_t kLaneStrideShift = 6;
    static constexpr uint32_t kLaneStride = 1u << kLaneStrideShift;
    static_assert(kNumClasses <= static_cast<int>(kLaneStride), "a lane has a stack per size class");
    static constexpr uint32_t kStackSlotsShift = 4;   // a stack's room: 16 pointers
#ifdef SMASH_CACHE_DEPTH_SHIFT
    static constexpr uint32_t kLaneDepthShift = SMASH_CACHE_DEPTH_SHIFT;
#else
    static constexpr uint32_t kLaneDepthShift = kStackSlotsShift;
#endif
    static constexpr uint32_t kLaneDepth = 1u << kLaneDepthShift;   // what a stack may hold
    static_assert(kLaneDepthShift <= kStackSlotsShift, "a stack has room for 16 pointers");
    static constexpr size_t kHeaderBytes = 64;
    static constexpr size_t kCountsBytes =
        (static_cast<size_t>(kMaxCacheLanes) * kLaneStride * sizeof(uint16_t) + 63) & ~size_t{63};
    static constexpr size_t kPtrsOffset = kHeaderBytes + kCountsBytes;
    static_assert((kMaxCacheLanes & (kMaxCacheLanes - 1)) == 0, "SMASH_CACHE_LANES must be a power of 2");
    static_assert(kThreadCacheMaxPerClass >= static_cast<int>(kLaneDepth),
                  "drain buffers are sized kThreadCacheMaxPerClass and must hold a stack");

public:
    struct Layout {
        uint32_t lanes;         // power of 2
        uint32_t depth_shift;   // depth = 1 << depth_shift; the same at every arena count
        size_t ptrs_offset;     // from the start of the ThreadCache
        size_t bytes;           // the whole allocation
    };

    static Layout layout() {
        uint32_t lanes = static_cast<uint32_t>(getTotalArenas());
        if (lanes < 1) lanes = 1;
        if (lanes > kMaxCacheLanes) lanes = kMaxCacheLanes;
        const size_t stacks = static_cast<size_t>(lanes) * kLaneStride;
        return Layout{lanes, kLaneDepthShift, kPtrsOffset, kPtrsOffset + (stacks << kStackSlotsShift) * sizeof(void*)};
    }

    ThreadCache* pool_next;
    // Every cache ever made, linked once and never unlinked (one that is
    // back in the pool holds nothing): what the compressor's scan of cached
    // slots walks (markCachedLanes).
    ThreadCache* reg_next = nullptr;

    // The scan's mark on a stack's count: "the pages under these slots are
    // no longer held, look at them before one is handed out". Set by the
    // coordinator with an atomic OR. With the bit the count is above the
    // depth, so the lean malloc and the lean free both fail the compare they
    // make anyway and take the full path, whose refill or drain settles the
    // stack's slots and clears the bit (settleStaleLane). Nothing is added
    // to the lean paths.
    static constexpr uint16_t kStaleBit = 0x8000;
    static constexpr uint16_t kCountMask = 0x7fff;

private:
    uint32_t lane_mask_;    // lanes - 1
    uint32_t num_stacks_;   // lanes * kLaneStride

    // The counts follow the header, the stacks follow the count area (see
    // Layout); both at offsets the compiler knows.
    uint16_t* counts() { return reinterpret_cast<uint16_t*>(this + 1); }
    const uint16_t* counts() const { return reinterpret_cast<const uint16_t*>(this + 1); }
    void** ptrs() { return reinterpret_cast<void**>(reinterpret_cast<char*>(this) + kPtrsOffset); }

    struct Lane {
        void** ptrs;
        uint16_t& count;
    };
    Lane lane(uint32_t i) { return Lane{ptrs() + (static_cast<size_t>(i) << kStackSlotsShift), counts()[i]}; }
    uint16_t laneCount(uint32_t i) const { return __atomic_load_n(&counts()[i], __ATOMIC_RELAXED) & kCountMask; }

    // A stack's slots and count are read by the compressor's scan from
    // another thread, so every access is an atomic one, relaxed: the same
    // instruction as the plain load or store it replaces. A count is loaded
    // once per operation: loaded again after the scan's OR it would index
    // past the stack.
    static uint16_t getCount(const uint16_t& c) { return __atomic_load_n(&c, __ATOMIC_RELAXED); }
    static void putCount(uint16_t& c, uint16_t n) { __atomic_store_n(&c, n, __ATOMIC_RELAXED); }
    static void putSlot(void** slot, void* p) { __atomic_store_n(slot, p, __ATOMIC_RELAXED); }
    static_assert(kLaneDepth < kStaleBit, "the stale bit is above any count");

    // The owner, on the full path: settle the slots of a stale stack and
    // clear the bit. Returns the count. (smash_heap.cpp)
    uint16_t settleStaleLane(Lane c, uint8_t sc);

    // The stack of (arena, class). There is a lane for every arena, and an
    // arena that reaches a thread cache is one whose slabs exist (its number
    // is below getTotalArenas(): a slab's own, a span's, the routing memo's),
    // so the arena is the lane and nothing is masked. Only a build that caps
    // the lanes (SMASH_CACHE_LANES) folds arenas onto them.
    uint32_t idx(uint8_t arena, uint8_t sc) const {
#ifdef SMASH_CACHE_LANES
        return ((arena & lane_mask_) << kLaneStrideShift) + sc;
#else
        return (static_cast<uint32_t>(arena) << kLaneStrideShift) + sc;
#endif
    }

public:
    explicit ThreadCache(const Layout& l) {
        pool_next = nullptr;
        lane_mask_ = l.lanes - 1;
        num_stacks_ = l.lanes * kLaneStride;
        __builtin_memset(counts(), 0, num_stacks_ * sizeof(uint16_t));
    }

    // Allocate from the arena-specific bucket for this size class.
    // count - 1 < depth: false for an empty stack and for a stale one.
    void* allocate(uint8_t sc, uint8_t arena) {
        auto c = lane(idx(arena, sc));
        const uint16_t n = getCount(c.count);
        if (static_cast<uint16_t>(n - 1) < kLaneDepth) [[likely]] {
            putCount(c.count, static_cast<uint16_t>(n - 1));
            return c.ptrs[n - 1];
        }
        return nullptr;
    }

    // Legacy: allocate without arena (scans all lanes, returns first hit).
    // Used only by paths that don't have arena context.
    void* allocate(uint8_t sc) {
        for (uint32_t ln = 0; ln <= lane_mask_; ++ln) {
            auto c = lane(ln * kLaneStride + sc);
            const uint16_t n = getCount(c.count);
            if (static_cast<uint16_t>(n - 1) < kLaneDepth) {
                putCount(c.count, static_cast<uint16_t>(n - 1));
                return c.ptrs[n - 1];
            }
        }
        return nullptr;
    }

    // Free to the correct arena bucket. Returns false if full, or stale:
    // the caller then drains, which settles a stale stack.
    bool deallocate(uint8_t sc, uint8_t arena, void* ptr) {
        auto c = lane(idx(arena, sc));
        const uint16_t n = getCount(c.count);
        // Opt-in double-free detection (SMASH_DOUBLE_FREE, default off). This
        // is the only place the common `free(p); free(p);` can be caught: both
        // pointers land here and never reach the slab bitmap, so the lane must
        // be scanned. Bounded by the lane depth, but it is the free fast path —
        // hence the cached flag test first, which is all a default build pays.
        if (smash::doubleFreeChecksEnabled()) [[unlikely]] {
            const uint32_t held = n & kCountMask;
            for (uint32_t i = 0; i < held && i < kLaneDepth; ++i) {
                if (c.ptrs[i] == ptr) {
                    // Swallow it: pushing again would put the same pointer in
                    // the lane twice and hand it out to two callers.
                    if (smash::handleDoubleFree("cache", ptr, i)) return true;
                    break;
                }
            }
        }
        if (n < kLaneDepth) [[likely]] {
            putSlot(&c.ptrs[n], ptr);
            putCount(c.count, static_cast<uint16_t>(n + 1));
            return true;
        }
        return false;
    }

    // The lean free's push (SmashFastRedirect::free): no double-free scan
    // and no test of its switch. The caller's gate guarantees the scan is
    // off: g_fast_tc is published only when leanEntriesAllowed(), which
    // SMASH_DOUBLE_FREE=warn|abort makes false, so those frees take
    // deallocate() above. The switch is a function-local static, and its
    // guard and value were loaded and tested on every small free: malloc(64)
    // + free 12.5 -> 9.95 ns without them.
    [[gnu::always_inline]] bool deallocateLean(uint8_t sc, uint8_t arena, void* ptr) {
        auto c = lane(idx(arena, sc));
        const uint16_t n = getCount(c.count);
        if (n < kLaneDepth) [[likely]] {
            putSlot(&c.ptrs[n], ptr);
            putCount(c.count, static_cast<uint16_t>(n + 1));
            return true;
        }
        return false;
    }

    // Legacy deallocate without arena (uses arena 0).
    bool deallocate(uint8_t sc, void* ptr) {
        return deallocate(sc, 0, ptr);
    }

    bool isFull(uint8_t sc, uint8_t arena) const {
        return laneCount(idx(arena, sc)) >= kLaneDepth;
    }

    bool isFull(uint8_t sc) const {
        return isFull(sc, 0);
    }

    bool isEmpty(uint8_t sc, uint8_t arena) const {
        return laneCount(idx(arena, sc)) == 0;
    }

    bool isEmpty(uint8_t sc) const {
        for (uint32_t ln = 0; ln <= lane_mask_; ++ln)
            if (laneCount(ln * kLaneStride + sc) > 0) return false;
        return true;
    }

    // Refill this cache for (arena, sc) by batch-allocating from the slab.
    // On a cache line, like the lean entries and for their reason: a relink
    // that changed nothing here moved it from the start of a line to the
    // middle of one, and larson read 140 -> 133-136 M ops/s
    // (agents/performance.md, "The lean entries' alignment").
    __attribute__((aligned(64)))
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

    // Reset for reuse from pool. A store per count, not a memset: the scan
    // may be setting a stale bit meanwhile (the count then reads as an empty
    // stale stack, which the next refill or drain clears).
    void reset() {
        for (uint32_t i = 0; i < num_stacks_; ++i) putCount(counts()[i], 0);
        pool_next = nullptr;
    }

    static std::atomic<ThreadCache*>& registry() {
        static constinit std::atomic<ThreadCache*> head{nullptr};
        return head;
    }
    static void registerCache(ThreadCache* tc) {
        ThreadCache* h = registry().load(std::memory_order_relaxed);
        do {
            tc->reg_next = h;
        } while (!registry().compare_exchange_weak(h, tc, std::memory_order_release, std::memory_order_relaxed));
    }

    // The coordinator, once a tick: every stack of every thread's cache that
    // holds slots and is not stale is marked stale, and f(pointer, object
    // size) is called for each slot it holds. A slot in a cache is allocated
    // as far as its span knows, while its page can go cold and be compressed,
    // and the lean malloc hands it out without a look. f holds the slots'
    // pages for this tick (CompressorThread::holdCachedRange); with the bit
    // set the owner's next use of the stack settles them itself. A stack
    // still stale a tick later is passed over: its owner has not used it,
    // and its pages may go.
    //
    // The owners' arrays are read with no lock. A count or a pointer that is
    // out of date names a page that need not have been held; a slot pushed
    // after the read is seen a tick later; an owner that loaded the count
    // before the OR and stores it after drops the bit, and the stack is
    // marked again a tick later, its pages held meanwhile.
    template <class F>
    static void markCachedLanes(F&& f) {
        for (ThreadCache* tc = registry().load(std::memory_order_acquire); tc; tc = tc->reg_next) {
            const uint32_t stacks = tc->num_stacks_;
            uint16_t* const cnt = tc->counts();
            for (uint32_t i = 0; i < stacks; ++i) {
                uint16_t n = __atomic_load_n(&cnt[i], __ATOMIC_RELAXED);
                if (!n || (n & kStaleBit)) continue;
                __atomic_fetch_or(&cnt[i], kStaleBit, __ATOMIC_SEQ_CST);
                if (n > kLaneDepth) n = kLaneDepth;
                const size_t sz = classSize(static_cast<uint8_t>(i & (kLaneStride - 1)));
                void** const slots = tc->ptrs() + (static_cast<size_t>(i) << kStackSlotsShift);
                for (uint16_t k = 0; k < n; ++k)
                    if (void* p = __atomic_load_n(&slots[k], __ATOMIC_RELAXED)) f(reinterpret_cast<uintptr_t>(p), sz);
            }
        }
    }

    uint32_t lanes() const { return lane_mask_ + 1; }
    uint32_t laneDepth() const { return kLaneDepth; }
};
static_assert(sizeof(ThreadCache) == 64, "the counts start one cache line in (kHeaderBytes)");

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
    void forkLocks(ForkLockSet& s) { s.add(lock_); }
};

// Allocate a new ThreadCache from bootstrap memory
inline ThreadCache* newThreadCache() {
    // Try pool first
    ThreadCache* tc = ThreadCachePool::instance().acquire();
    if (tc) return tc;

    // Allocate from bootstrap. Returns nullptr when the arena is exhausted;
    // callers must handle that rather than placement-new onto null (which
    // segfaulted at ~12k threads once caches started leaking).
    // Every cache of the process has the same layout (the arena count is
    // fixed at startup), so a pooled one always fits.
    const ThreadCache::Layout l = ThreadCache::layout();
    void* mem = BootstrapAlloc::instance().allocate(l.bytes, alignof(ThreadCache), "thread_cache");
    if (!mem) return nullptr;
    ThreadCache* fresh = new (mem) ThreadCache(l);
    ThreadCache::registerCache(fresh);
    return fresh;
}

// Return ThreadCache to pool for reuse
inline void returnThreadCache(ThreadCache* tc) {
    tc->reset();
    ThreadCachePool::instance().release(tc);
}

} // namespace smash
