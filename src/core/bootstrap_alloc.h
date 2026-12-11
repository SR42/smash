// smash/src/core/bootstrap_alloc.h - Bump allocator for internal metadata
//
// All smash metadata (span descriptors, bitmaps, page map tables, thread caches)
// is allocated from here. This avoids any dependency on the managed heap.
// Memory is never freed — just bump-allocated from mmap'd regions.
#pragma once

#include "smash/config.h"
#include "../vm/platform_mem.h"
#include "../util/spinlock.h"
#include "../util/fork_locks.h"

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

namespace smash {

class BootstrapAlloc {
    struct Region {
        char* base;
        size_t capacity;
        std::atomic<size_t> offset;
    };

    Region regions_[kBootstrapMaxRegions];
    std::atomic<size_t> num_regions_{0};

    // The direct maps of allocateZeroed() (64 KiB and up: the per-page
    // arrays), recorded so that resident() can count them (from upstream
    // #134). Never unmapped. Past kMaxDirect they are not recorded, and the
    // RSS breakdown reports them under "other".
    static constexpr size_t kMaxDirect = 256;
    struct Direct { std::atomic<char*> base{nullptr}; size_t len = 0; };
    Direct direct_[kMaxDirect];
    std::atomic<size_t> num_direct_{0};

    void noteDirect(void* p, size_t len) {
        const size_t i = num_direct_.fetch_add(1, std::memory_order_relaxed);
        if (i >= kMaxDirect) return;
        direct_[i].len = len;
        direct_[i].base.store(static_cast<char*>(p), std::memory_order_release);
    }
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

    // Said once, when the arena cannot grow. Callers return nullptr from here
    // on, which surfaces as a failed allocation rather than a null dereference.
    [[gnu::cold, gnu::noinline]] void reportExhausted(size_t want) {
        static std::atomic<bool> warned{false};
        if (warned.exchange(true, std::memory_order_relaxed)) return;
        size_t total = 0;
        const size_t n = num_regions_.load(std::memory_order_acquire);
        for (size_t i = 0; i < n; ++i) total += regions_[i].capacity;
        char buf[288];
        const int k = smash::safe_snprintf(buf, sizeof(buf),
            "[smash FATAL] internal metadata arena exhausted: %zu regions, %zu MiB, "
            "asking for %zu bytes. Every slab span costs a descriptor and a bitmap "
            "here. Allocations will now fail; raise kBootstrapMaxRegions or "
            "kBootstrapMaxExpandSize.\n", n, total >> 20, want);
        if (k > 0) (void)!::write(2, buf, static_cast<size_t>(k));
    }

    void* tryAllocFrom(Region& r, size_t size, size_t align) {
        size_t off = r.offset.load(std::memory_order_relaxed);
        for (;;) {
            size_t aligned = (off + align - 1) & ~(align - 1);
            size_t end = aligned + size;
            if (end > r.capacity) return nullptr;
            if (r.offset.compare_exchange_weak(off, end, std::memory_order_relaxed)) {
                // No commit step: the region is mapped read/write already and
                // the kernel backs each page on first touch. This path must
                // stay lock-free — see addRegion() for what happened when it
                // was not.
                return r.base + aligned;
            }
        }
    }

    // Regions are mapped read/write up front (MAP_NORESERVE, so an untouched
    // page still costs nothing).
    //
    // They used to be reserved PROT_NONE and mprotect'd forward by an
    // ensureCommitted() called from tryAllocFrom() on every allocation that
    // crossed a page — under the global expand_lock_. That was a self-deadlock:
    // expandAndAllocate() takes expand_lock_ and then calls tryAllocFrom(), so
    // the first allocation that had to grow the arena re-entered the same
    // non-recursive spinlock, spun forever while holding it, and every other
    // thread piled up behind it. Reproduced with mimalloc's test-stress: a
    // ThreadCache is 92 KiB and goes through allocate(), so ~728 of them
    // exhaust the 64 MiB initial region and the next one wedges the process.
    // Four threads were enough; it is a function of total allocation, not
    // concurrency. Mapping read/write removes the commit path, the syscall
    // under a spinlock, and the recursion in one go.
    bool addRegion(size_t size) {
        void* mem = vm::mapPagesNoReserve(size);
        if (!mem) return false;
        size_t idx = num_regions_.load(std::memory_order_relaxed);
        if (idx >= kBootstrapMaxRegions) {
            vm::unmapPages(mem, size);
            return false;
        }
        regions_[idx].base = static_cast<char*>(mem);
        regions_[idx].capacity = size;
        regions_[idx].offset.store(0, std::memory_order_relaxed);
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
            void* p = tryAllocFrom(regions_[n - 1], size, align);
            if (p) return p;
        }
        // Grow geometrically. Fixed 16 MiB expansions capped the arena at
        // 64 MiB + 63 x 16 MiB = 1.07 GiB, and every slab span costs a
        // descriptor plus a bitmap here, so a big heap ran the arena dry and
        // the next span descriptor came back null — a write to address 0 with
        // no message (reported at ~169 GB RSS). Doubling to a 256 MiB cap
        // takes the same 64 regions to ~15 GiB, which covers a multi-TB heap.
        size_t region_size = kBootstrapExpandSize << (n < 5 ? n : 4);
        if (region_size > kBootstrapMaxExpandSize) region_size = kBootstrapMaxExpandSize;
        if (size + align > region_size) region_size = size + align;
        if (!addRegion(region_size)) {
            reportExhausted(size);
            return nullptr;
        }
        n = num_regions_.load(std::memory_order_acquire);
        return tryAllocFrom(regions_[n - 1], size, align);
    }

    BootstrapAlloc() {
        addRegion(kBootstrapInitialSize);
    }

public:
    void forkLocks(ForkLockSet& s) { s.add(expand_lock_); }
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

    void* allocate(size_t size, size_t align = 16) {
        if (size == 0) size = 1;
        // Try most recent region first (most likely to have space)
        size_t n = num_regions_.load(std::memory_order_acquire);
        for (size_t i = n; i > 0; --i) {
            void* p = tryAllocFrom(regions_[i - 1], size, align);
            if (p) return p;
        }
        return expandAndAllocate(size, align);
    }

    // Zero-initialized allocation. For small sizes, bump-allocate and memset.
    // For large sizes (>= 64 KB), use direct mmap which provides zero pages
    // on-demand without touching memory upfront.
    // Threshold: direct mmap for large allocations to avoid memset cost
    static constexpr size_t kDirectMmapThreshold = 64 * 1024;  // 64 KB

    void* allocateZeroed(size_t size, size_t align = 16) {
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
            noteDirect(p, rounded);
            return p;
        }
        // Small allocation: bump-allocate and memset
        void* p = allocate(size, align);
        if (p) __builtin_memset(p, 0, size);
        return p;
    }

    // Diagnostics: bytes handed out, bytes mapped, and region count. Every
    // slab span costs a descriptor plus a bitmap here, so this is what runs
    // out on a very large heap (reported on the SIGUSR2 stats line as boot=).
    void usage(size_t* used, size_t* capacity, size_t* regions) const {
        const size_t n = num_regions_.load(std::memory_order_acquire);
        size_t u = 0, c = 0;
        for (size_t i = 0; i < n; ++i) {
            u += regions_[i].offset.load(std::memory_order_relaxed);
            c += regions_[i].capacity;
        }
        *used = u; *capacity = c; *regions = n;
    }

    // Resident bytes of the bootstrap memory: the handed-out part of every
    // bump region and the recorded direct maps. Diagnostics (the RSS
    // breakdown); no allocation, no lock.
    size_t resident() const {
        vm::ResidentScan rs;
        size_t total = 0;
        const size_t n = num_regions_.load(std::memory_order_acquire);
        for (size_t i = 0; i < n; ++i)
            total += rs.residentBytes(regions_[i].base, regions_[i].offset.load(std::memory_order_relaxed));
        size_t d = num_direct_.load(std::memory_order_relaxed);
        if (d > kMaxDirect) d = kMaxDirect;
        for (size_t i = 0; i < d; ++i)
            if (char* b = direct_[i].base.load(std::memory_order_acquire)) total += rs.residentBytes(b, direct_[i].len);
        return total;
    }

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

// getenv(name) copied into bootstrap memory; nullptr if unset or empty
// (from upstream #135). For every environment string smash keeps past its
// start: getenv returns a pointer into the process's original environment
// block, and a program that sets its process title (redis, nginx, postgres)
// moves `environ` away and then writes the title over that block. A kept
// pointer then reads as "" or as a piece of the title: under redis-server the
// metrics file was written to ".tmp.<pid>" in the working directory and
// never renamed.
inline const char* bootstrapEnv(const char* name) {
    const char* v = std::getenv(name);
    if (!v || !*v) return nullptr;
    const size_t n = std::strlen(v) + 1;
    char* c = static_cast<char*>(BootstrapAlloc::instance().allocate(n, 1));
    if (!c) return nullptr;
    std::memcpy(c, v, n);
    return c;
}

// How far into its mapping the next large bootstrapArray starts: a whole
// number of cache lines, a different one for each of 64 arrays in a row.
inline constexpr size_t kArrayStaggerLines = 64;
inline constexpr size_t kArrayStaggerLine = 64;
inline constexpr size_t kArrayStaggerSpan = kArrayStaggerLines * kArrayStaggerLine;   // 4 KiB

inline size_t nextArrayStagger() {
    static std::atomic<unsigned> next{0};   // constant-init: no guard
    return (next.fetch_add(1, std::memory_order_relaxed) % kArrayStaggerLines) * kArrayStaggerLine;
}

// Convenience: allocate a zeroed array of T from bootstrap.
//
// A large array is its own page-aligned mapping (allocateZeroed), and the
// per-page arrays (PageStateTable's, the compressor's) are indexed by the same
// page number. Left page-aligned, entry i of every one-byte-per-page array is
// in the same L1 set as entry i of all the others, and so are the wider ones
// at their own strides: a walk that touches some twenty of them per page
// (releaseCompressedPages) keeps evicting its own lines from an 8-way cache.
// So each large array starts a different number of cache lines into a mapping
// one stagger span longer. Measured: malloc+free of 2 MiB 40 -> 12 us.
// An array aligned beyond a cache line is left where the mapping starts.
template<typename T>
T* bootstrapArray(size_t count) {
    size_t bytes = count * sizeof(T);
    auto& ba = BootstrapAlloc::instance();
    if (bytes >= BootstrapAlloc::kDirectMmapThreshold && alignof(T) <= kArrayStaggerLine) {
        char* base = static_cast<char*>(ba.allocateZeroed(bytes + kArrayStaggerSpan, alignof(T)));
        return base ? reinterpret_cast<T*>(base + nextArrayStagger()) : nullptr;
    }
    return static_cast<T*>(ba.allocateZeroed(bytes, alignof(T)));
}

} // namespace smash
