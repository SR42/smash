// smash/src/vm/platform_mem.h - Raw OS memory primitives (never calls malloc)
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cerrno>
#include "../util/safe_printf.h"  // allocation-free snprintf
#include "../util/raw_syscall.h"  // mapSyscall: past libsmash's own syscall()

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#include <atomic>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif
#if defined(__linux__)
#include <fcntl.h>
#include <sys/syscall.h>
#include <linux/mempolicy.h>
// MADV_COLD / MADV_PAGEOUT are stable kernel ABI constants (Linux 5.4+) but
// only appear in <sys/mman.h> from glibc 2.31. We build release artifacts on
// an older glibc (manylinux, glibc 2.28) for drop-in portability, so define
// the fallbacks here. The values are fixed by the kernel ABI; the call is a
// best-effort hint and no-ops on kernels that don't support it.
#ifndef MADV_COLD
#define MADV_COLD 20
#endif
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#endif
#endif

namespace smash::vm {

// Global bounds for smash's VmRegion. Set during init; protectPages/remapPages/
// decommitPages assert all calls target addresses within this range.
inline void* g_vm_bounds_base = nullptr;
inline size_t g_vm_bounds_size = 0;
inline void setVmBounds(void* base, size_t size) {
    g_vm_bounds_base = base;
    g_vm_bounds_size = size;
}

// Optional predicate for externally-tracked pages (SMASH_TRACK_EXTERNAL=1).
// Such pages are app-direct mmap regions registered with the VmRegion; their
// addresses are legitimately OUTSIDE the contiguous [g_vm_bounds_base, +size)
// arena, so the bounds guards below would false-trap on them. When external
// tracking is active VmRegion sets this to its contains() check; the guards
// treat an address as in-bounds if it is either inside the contiguous arena OR
// a registered external page. Null (default) → contiguous-only, no behavior
// change for the common case. Must be async-signal-safe (lock-free hash read).
inline bool (*g_external_page_check)(uintptr_t addr) = nullptr;
inline void setExternalPageCheck(bool (*fn)(uintptr_t)) {
    g_external_page_check = fn;
}

// True if [addr, addr+size) is a legitimate smash decommit/mprotect target:
// inside the contiguous arena, or (when tracking) a registered external page.
inline bool vmAddrAllowed(uintptr_t a, size_t size) {
    auto base = reinterpret_cast<uintptr_t>(g_vm_bounds_base);
    if (a >= base && a + size <= base + g_vm_bounds_size) return true;
    // External page: per-page granular ops (size<=kPageSize); check the page.
    if (g_external_page_check && g_external_page_check(a)) return true;
    return false;
}

// Raw mmap/munmap that BYPASS libsmash's own exported mmap/munmap wrappers.
//
// libsmash exports mmap/munmap (SMASH_TRACK_EXTERNAL interposition), and a
// preloaded library's internal PLT calls to those symbols resolve to its OWN
// wrappers. So every internal mapPages() was re-entering the interposer and —
// under SMASH_TRACK_EXTERNAL=1 — registering smash's own PROT_RW mappings
// (e.g. LargeAlloc's direct-mmap fallback) as "external app pages". That
// poisoned VmRegion::contains(), which LargeAlloc::deallocate used to route
// frees: tracked fallback pages went to releasePages() with an EXTERNAL page
// index, the arena free list recycled that index as an ARENA OFFSET, and
// allocatePages minted pointers past the arena end → app-memory corruption
// (issue #84, FFmpeg av_expr_free SIGSEGV / decommitPages OOB trap).
// Direct syscalls also make these safe from PLT lazy-resolution in fault paths
// (same rationale as SYS_mprotect in protectPages below).
#if defined(__linux__)
inline void* rawMmap(void* addr, size_t size, int prot, int flags) {
    long r = mapSyscall(SYS_mmap, addr, size, prot, flags, -1, 0);
    return (r == -1) ? MAP_FAILED : reinterpret_cast<void*>(r);
}
inline int rawMunmap(void* addr, size_t size) {
    return static_cast<int>(mapSyscall(SYS_munmap, addr, size));
}
// libsmash also exports madvise/mprotect (SMASH_TRACK_EXTERNAL lifecycle
// hooks); smash's own calls must not re-enter them.
//
// g_madvise_hook (smash_set_madvise_hook; a test hook, not public API): when
// set, smash's own madvise calls go to it and it makes the call. Two tests
// watch those calls (slab_purge_test.cpp holds the purge inside one,
// smash_thread_alloc_test.cpp finds smash's threads by them). They used to
// define madvise() themselves and be found through libsmash's PLT, which
// ended when libsmash got a madvise of its own.
using MadviseHook = int (*)(void*, size_t, int);
inline std::atomic<MadviseHook> g_madvise_hook{nullptr};
inline int rawMadvise(void* addr, size_t size, int advice) {
    if (MadviseHook h = g_madvise_hook.load(std::memory_order_relaxed)) [[unlikely]]
        return h(addr, size, advice);
    return static_cast<int>(mapSyscall(SYS_madvise, addr, size, advice));
}
inline int rawMprotect(void* addr, size_t size, int prot) {
    return static_cast<int>(mapSyscall(SYS_mprotect, addr, size, prot));
}
#elif !defined(_WIN32)
// macOS: DYLD __interpose rewrites callers OUTSIDE the interposing image only;
// libsmash's own calls to mmap/munmap are not self-interposed, so the libc
// symbols are already "raw" here.
inline void* rawMmap(void* addr, size_t size, int prot, int flags) {
    return mmap(addr, size, prot, flags, -1, 0);
}
inline int rawMunmap(void* addr, size_t size) { return munmap(addr, size); }
inline int rawMadvise(void* addr, size_t size, int advice) { return madvise(addr, size, advice); }
inline int rawMprotect(void* addr, size_t size, int prot) { return mprotect(addr, size, prot); }
#endif

// Map anonymous private pages. Returns nullptr on failure.
#if defined(SMASH_SIM)
// Simulator build only (tools/smash_sim.cpp defines SMASH_SIM; the library
// never does). The page-level calls below become no-ops so the allocator's
// own logic — node arenas, the free map, the decommit queue, the run cache,
// the span pools — can be driven at full rate without touching memory. An
// optional busy-wait stands in for each call's kernel cost. Counted per
// thread: a shared counter would add the very contention being measured.
inline constinit thread_local uint64_t tl_sim_os_calls = 0;
inline uint64_t g_sim_os_call_ns = 0;
inline void simOsCall() {
    ++tl_sim_os_calls;
    if (g_sim_os_call_ns == 0) return;
    timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    do {
        clock_gettime(CLOCK_MONOTONIC, &t);
    } while (static_cast<uint64_t>(t.tv_sec - t0.tv_sec) * 1000000000ull +
                 static_cast<uint64_t>(t.tv_nsec) - static_cast<uint64_t>(t0.tv_nsec) <
             g_sim_os_call_ns);
}
#define SMASH_SIM_OS_CALL(ret) do { ::smash::vm::simOsCall(); return ret; } while (0)
#define SMASH_SIM_OS_CALL_VOID() do { ::smash::vm::simOsCall(); return; } while (0)
#else
#define SMASH_SIM_OS_CALL(ret) do {} while (0)
#define SMASH_SIM_OS_CALL_VOID() do {} while (0)
#endif

// SMASH_TEST_JITTER_US=N (tests only; read by CompressorThread::init, at
// most 100000): one protectPages or decommitPages call in four first sleeps
// a random 0..N us. A race between checking a page's state and changing its
// protection -- the Phase B race in defect-history.md had that shape -- has a
// window of a microsecond or so; widening it is part of what lets
// integrity_stress_test find one in seconds rather than hours. Off (0) costs
// one relaxed load.
inline std::atomic<uint32_t> g_test_jitter_us{0};
inline std::atomic<uint64_t> g_test_jitter_seq{0};
inline void testJitter() {
    const uint32_t max_us = g_test_jitter_us.load(std::memory_order_relaxed);
    if (!max_us) [[likely]] return;
    uint64_t x = g_test_jitter_seq.fetch_add(1, std::memory_order_relaxed) * 0x9E3779B97F4A7C15ull;
    x ^= x >> 31;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 29;
    if (x & 3) return;
#if !defined(_WIN32)
    timespec ts{0, static_cast<long>((x >> 8) % (max_us + 1)) * 1000};
    nanosleep(&ts, nullptr);
#endif
}

inline void* mapPages(size_t size) {
#if defined(_WIN32)
    return VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    void* p = rawMmap(nullptr, size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANON);
    return (p == MAP_FAILED) ? nullptr : p;
#endif
}

// Reserve virtual address space without committing physical pages.
inline void* reservePages(size_t size) {
#if defined(_WIN32)
    return VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_NOACCESS);
#elif defined(__linux__)
    void* p = rawMmap(nullptr, size, PROT_NONE,
                      MAP_PRIVATE | MAP_ANON | MAP_NORESERVE);
    return (p == MAP_FAILED) ? nullptr : p;
#else
    // macOS: pages are lazily backed, plain mmap suffices
    void* p = rawMmap(nullptr, size, PROT_NONE,
                      MAP_PRIVATE | MAP_ANON);
    return (p == MAP_FAILED) ? nullptr : p;
#endif
}

// reservePages() at an address that is a multiple of `align` (a power of
// two): the arena's 2 MiB units line up with transparent huge pages only if
// its base does (SMASH_THP_UNIT counts units from page index 0). Reserves
// `align` more and gives back the ends. A kernel that already aligns large
// anonymous mappings (Linux 6.7+) leaves nothing at the front.
inline void* reservePagesAligned(size_t size, size_t align) {
#if defined(__linux__)
    void* p = reservePages(size + align);
    if (!p) return nullptr;
    const auto a = reinterpret_cast<uintptr_t>(p);
    const uintptr_t b = (a + align - 1) & ~(uintptr_t{align} - 1);
    if (b > a) rawMunmap(p, b - a);
    if (const size_t tail = (a + size + align) - (b + size)) rawMunmap(reinterpret_cast<void*>(b + size), tail);
    return reinterpret_cast<void*>(b);
#else
    (void)align;
    return reservePages(size);
#endif
}

// Map read/write address space whose pages the kernel backs lazily on first
// touch. Same RSS behaviour as reservePages() followed by commitPages() — an
// untouched page costs nothing either way — but with no commit step, so a
// caller never has to serialize an mprotect inside its allocation path. The
// >= 64 KiB allocateZeroed path already maps read/write directly.
inline void* mapPagesNoReserve(size_t size) {
#if defined(_WIN32)
    return VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#elif defined(__linux__)
    void* p = rawMmap(nullptr, size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANON | MAP_NORESERVE);
    return (p == MAP_FAILED) ? nullptr : p;
#else
    void* p = rawMmap(nullptr, size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANON);
    return (p == MAP_FAILED) ? nullptr : p;
#endif
}

// Commit pages within a reserved region (make them accessible).
inline bool commitPages(void* addr, size_t size) {
    SMASH_SIM_OS_CALL(true);
#if defined(_WIN32)
    return VirtualAlloc(addr, size, MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
    return rawMprotect(addr, size, PROT_READ | PROT_WRITE) == 0;
#endif
}

#if defined(__APPLE__)
// Write `size` bytes into [addr, addr + size) WITHOUT making that range
// accessible: map a second, writable alias of the same memory (mach_vm_remap
// with copy=FALSE shares the pages, it does not copy them), copy through the
// alias, unmap it. The original mapping keeps its protection (PROT_NONE for a
// compressed page) throughout, so no other thread can observe the range, or
// store to it, until the caller flips it to PROT_RW with the data in place.
// This is the macOS counterpart of the Linux /proc/self/mem write in
// CompressorThread::restorePageContents. Mach traps only: no allocation,
// safe on the exception-handler thread. Returns false if the alias cannot
// be made (nothing was written).
inline bool writeViaAlias(void* addr, const void* src, size_t size) {
    const mach_port_t task = mach_task_self();
    mach_vm_address_t alias = 0;
    vm_prot_t cur = VM_PROT_NONE, max = VM_PROT_NONE;
    if (mach_vm_remap(task, &alias, size, 0, VM_FLAGS_ANYWHERE, task,
                      reinterpret_cast<mach_vm_address_t>(addr), FALSE, &cur, &max,
                      VM_INHERIT_NONE) != KERN_SUCCESS)
        return false;
    bool ok = (max & (VM_PROT_READ | VM_PROT_WRITE)) == (VM_PROT_READ | VM_PROT_WRITE) &&
              mach_vm_protect(task, alias, size, FALSE, VM_PROT_READ | VM_PROT_WRITE) == KERN_SUCCESS;
    if (ok) __builtin_memcpy(reinterpret_cast<void*>(alias), src, size);
    mach_vm_deallocate(task, alias, size);
    return ok;
}
#endif

// Decommit pages (release physical backing but keep virtual reservation).
// Cached at first call (safe — decommitPages is first called during init
// before the fault handler is active). NOT safe if first call is from the
// compressor thread inside a signal context; warmupEnvStatics() must
// trigger this before the compressor starts.
inline int madvMode() {
    static const int m = []{
        const char* v = std::getenv("SMASH_MADV_FREE");
        return (v && v[0] == '1') ? MADV_FREE : MADV_DONTNEED;
    }();
    return m;
}

inline bool noDecommitEnabled() {
    static const bool v = []{
        const char* e = std::getenv("SMASH_NO_DECOMMIT");
        return e && e[0] == '1';
    }();
    return v;
}

inline void decommitPages(void* addr, size_t size) {
    SMASH_SIM_OS_CALL_VOID();
    testJitter();
    if (noDecommitEnabled()) return;
    // Bounds check: madvise(DONTNEED) on wrong address drops backing for
    // libc/ld.so pages, causing mysterious SIGSEGV later.
    if (g_vm_bounds_base && size <= 4096 * 64) {
        auto a = reinterpret_cast<uintptr_t>(addr);
        if (!vmAddrAllowed(a, size)) {
            char buf[160];
            int n = smash::safe_snprintf(buf, sizeof(buf),
                "[smash FATAL] decommitPages OOB: addr=%p size=%zu "
                "vm=[%p, +%zu]\n",
                addr, size, g_vm_bounds_base, g_vm_bounds_size);
            if (n > 0) (void)!::write(2, buf, (size_t)n);
            __builtin_trap();
        }
    }
#if defined(_WIN32)
    VirtualFree(addr, size, MEM_DECOMMIT);
#elif defined(__linux__)
    // MADV_DONTNEED immediately frees the physical page AND shoots down the
    // TLB on every core mapping it — the dominant smash-induced IPI cost
    // (microbench: MADV_DONTNEED added ~45K of 102K TLB IPIs over 100K ops).
    // MADV_FREE is lazy: it marks the page reclaimable but doesn't drop it or
    // shoot down TLBs until the kernel hits memory pressure, cutting both the
    // IPI count (~11%) and wall time (~17%) in the microbench. The tradeoff is
    // that MADV_FREE pages remain in RSS until reclaimed, so on a
    // low-memory-pressure host the RSS win shrinks. Correctness is unaffected:
    // smash only decommits pages that are already PROT_NONE, so any access
    // faults into the handler and is overwritten with decompressed data before
    // the (possibly stale, possibly zero) underlying page is observed.
    // SMASH_MADV_FREE=1 selects the lazy path; default DONTNEED preserves the
    // current eager-reclaim RSS behavior.
    static const int madv = madvMode();
    rawMadvise(addr, size, madv);
#elif defined(__APPLE__)
    // MADV_FREE_REUSABLE tells the kernel to reclaim physical backing immediately.
    // Must be called while pages are still accessible (PROT_READ or PROT_RW);
    // fails with EPERM on PROT_NONE pages.
    //
    // GOTCHA (macOS RSS reporting): MADV_FREE_REUSABLE is the ONLY way to
    // actually drop physical pages here. mprotect(PROT_NONE) does NOT reclaim —
    // but task_info's resident_size (what `ps`/Activity Monitor/getCurrentRSSBytes
    // report) DROPS anyway when a page goes PROT_NONE, then JUMPS back when it
    // returns to PROT_RW. That phantom drop-and-rebound is pure reporting noise,
    // not real memory movement. Do not read a PROT_NONE-induced RSS dip as a
    // reclaim win, and do not "fix" RSS by mprotecting instead of madvising.
    // This artifact caused a visible RSS "bounce" in bench_rss (a PROT_NONE
    // deep-monitoring arm one tick before compression); see the __APPLE__ block
    // in CompressorThread::escalateToDeepMonitoring. On Linux MADV_DONTNEED both
    // reclaims and updates VmRSS truthfully, so none of this applies there.
    madvise(addr, size, MADV_FREE_REUSABLE);
#endif
}

// Whether a page decommitPages() released reads as zero when next touched.
// MADV_DONTNEED on a private anonymous mapping guarantees it; MADV_FREE
// (SMASH_MADV_FREE=1) keeps the old bytes until the kernel reclaims the page,
// SMASH_NO_DECOMMIT keeps them outright, and macOS's MADV_FREE_REUSABLE makes
// no promise. calloc skips its memset only for runs this vouches for.
inline bool decommitZeroes() {
#if defined(__linux__) && !defined(SMASH_SIM)
    return madvMode() == MADV_DONTNEED && !noDecommitEnabled();
#else
    return false;
#endif
}

// decommitPages() for smash's OWN direct mappings outside the VmRegion — a
// small-object span mapped after the arena was exhausted (Slab::
// allocateNewSpan). Same release, minus the bounds check: that check exists to
// trap a wild pointer, and the caller has established the range is a mapping
// it created. Not used on Windows, where the region path recommits explicitly.
inline void decommitOwnMapping(void* addr, size_t size) {
    SMASH_SIM_OS_CALL_VOID();
    if (noDecommitEnabled()) return;
#if defined(__linux__)
    static const int madv = madvMode();
    rawMadvise(addr, size, madv);
#elif defined(__APPLE__)
    rawMadvise(addr, size, MADV_FREE_REUSABLE);
#else
    (void)addr; (void)size;
#endif
}

// Unmap pages entirely (release virtual + physical).
inline void unmapPages(void* addr, size_t size) {
#if defined(_WIN32)
    VirtualFree(addr, 0, MEM_RELEASE);
#else
    // Note: small unmaps outside VmRegion are legitimate — LargeAlloc
    // falls back to direct mmap for oversized allocations, and deallocate
    // unmaps them here. Do NOT trap on these.
    // rawMunmap: never re-enter libsmash's own munmap interposer (its
    // deregistration loop takes per-page locks — unsafe from fault paths,
    // and pointless for smash-internal pages).
    rawMunmap(addr, size);
#endif
}

// Protect pages. Returns true on success, false on failure.
//
// Linux mprotect can fail with ENOMEM when the kernel's VMA split would
// take the process over `/proc/sys/vm/max_map_count` (default 65530).
// Smash creates one VMA boundary per compressed page since each page is
// PROT_NONE'd individually within a larger PROT_RW reservation. On long
// compiles with many cold pages, this hits the cap and subsequent
// mprotect() calls silently fail. Callers should check the return.
inline bool protectPages(void* addr, size_t size, bool read, bool write) {
    SMASH_SIM_OS_CALL(true);
    testJitter();
#if defined(_WIN32)
    DWORD prot = PAGE_NOACCESS;
    if (read && write) prot = PAGE_READWRITE;
    else if (read) prot = PAGE_READONLY;
    DWORD old;
    return VirtualProtect(addr, size, prot, &old) != 0;
#else
    int prot = PROT_NONE;
    if (read) prot |= PROT_READ;
    if (write) prot |= PROT_WRITE;

    // Bounds check: if VmRegion bounds are set, verify we're not accidentally
    // mprotecting a page outside our arena (which would corrupt libc/ld.so).
    if (g_vm_bounds_base && size <= 4096) {
        auto a = reinterpret_cast<uintptr_t>(addr);
        if (!vmAddrAllowed(a, size)) {
            // Out of bounds! This is the bug. Trap with diagnostic.
            char buf[160];
            int n = smash::safe_snprintf(buf, sizeof(buf),
                "[smash FATAL] protectPages OOB: addr=%p size=%zu prot=%d "
                "vm=[%p, +%zu]\n",
                addr, size, prot, g_vm_bounds_base, g_vm_bounds_size);
            if (n > 0) (void)!::write(2, buf, (size_t)n);
            __builtin_trap();
        }
    }

#if defined(__linux__)
    // Direct syscall: the libc mprotect wrapper may access TLS (for errno)
    // which can live on a smash-compressed page — causing infinite SIGSEGV
    // recursion when called from the fault handler.
    if (mapSyscall(SYS_mprotect, addr, size, prot) == 0) return true;
#else
    if (mprotect(addr, size, prot) == 0) return true;
#endif
    int err = errno;
    static const bool trace = []{
        const char* v = getenv("SMASH_TRACE_MPROTECT_FAIL");
        return v && v[0] == '1';
    }();
    if (trace) {
        char buf[160];
        int n = smash::safe_snprintf(buf, sizeof(buf),
            "[smash mprotect-fail] addr=%p size=%zu prot=%d errno=%d\n",
            addr, size, prot, err);
        if (n > 0) (void)!::write(2, buf, (size_t)n);
    }
    errno = err;
    return false;
#endif
}

// Called by remapPages() after it replaces a range. A mempolicy lives on the
// VMA, and MAP_FIXED installs a fresh default-policy VMA, so any NUMA binding
// on the range is gone. VmRegion sets this when its NUMA node arenas are
// created, to bind the node pieces again. Must be async-signal-safe, because
// remapPages runs in fault-handler paths. Set once, before any node page
// exists, like g_external_page_check.
inline void (*g_after_remap_hook)(void* addr, size_t size) = nullptr;

// Also called by remapPages() after it replaces a range, for write tracking:
// a MAP_FIXED mapping is a new VMA that is no longer registered with smash's
// userfaultfd, so writes to it would go unseen (verified: after a MAP_FIXED
// remap a write is not reported until the range is registered again). Set by
// CompressorThread when the userfaultfd write tracker is active. Must be
// async-signal-safe, like g_after_remap_hook.
inline void (*g_after_remap_track_hook)(void* addr, size_t size) = nullptr;

// Replace pages with a fresh anonymous mapping at the same address.
// Returns true on success. Used to collapse the per-page VMA fragmentation
// that mprotect-PROT_NONE creates so we don't hit vm.max_map_count.
//
// MAP_FIXED replaces the existing mapping atomically; the kernel will
// re-merge with adjacent identically-protected VMAs after the call.
//
// `like_reserve`: with the flags the region was reserved with
// (MAP_NORESERVE), which is what lets an inaccessible piece merge with the
// untouched parts of the reservation around it. Without it the piece is a
// mapping of its own for good (CompressorThread::dropInaccessible).
inline bool remapPages(void* addr, size_t size, bool read, bool write,
                       [[maybe_unused]] bool like_reserve = false) {
    SMASH_SIM_OS_CALL(true);
#if defined(_WIN32)
    // No analogous primitive on Windows that's strictly safer than
    // VirtualProtect — fall back to a plain protect call.
    return protectPages(addr, size, read, write);
#else
    // Bounds check: MAP_FIXED destroys any existing mapping at the target.
    // If addr is outside VmRegion, this would corrupt libc/ld.so mappings.
    if (g_vm_bounds_base) {
        auto a = reinterpret_cast<uintptr_t>(addr);
        if (!vmAddrAllowed(a, size)) {
            char buf[160];
            int n = smash::safe_snprintf(buf, sizeof(buf),
                "[smash FATAL] remapPages OOB: addr=%p size=%zu "
                "vm=[%p, +%zu]\n",
                addr, size, g_vm_bounds_base, g_vm_bounds_size);
            if (n > 0) (void)!::write(2, buf, (size_t)n);
            __builtin_trap();
        }
    }

    int prot = PROT_NONE;
    if (read) prot |= PROT_READ;
    if (write) prot |= PROT_WRITE;
    // rawMmap: remapPages runs in fault-handler paths; the PLT-bound mmap
    // would both risk lazy-resolution and re-enter smash's own interposer.
    int flags = MAP_PRIVATE | MAP_ANON | MAP_FIXED;
#ifdef MAP_NORESERVE
    if (like_reserve) flags |= MAP_NORESERVE;
#endif
    void* p = rawMmap(addr, size, prot, flags);
    if (p != addr) return false;
    if (g_after_remap_hook) g_after_remap_hook(addr, size);
    if (g_after_remap_track_hook) g_after_remap_track_hook(addr, size);
    return true;
#endif
}

#if defined(__linux__)
// Replace the page(s) at [addr, addr + size) with new private anonymous
// memory that already holds `src` (from upstream #167): fill a scratch
// mapping, then mremap(MREMAP_FIXED) it over the target. The kernel swaps
// the mappings under mmap_lock, so a thread that faults on the old
// PROT_NONE page waits and then sees the finished one; at no point is the
// page accessible with other contents. The way a restore takes when
// /proc/self/mem cannot be written. Raw system calls, no allocation (it
// runs in the fault handler). False with the target untouched when the
// kernel refuses (ENOMEM at vm.max_map_count: the scratch mapping is a VMA
// and the move splits the target's).
//
// Like remapPages this leaves a default-policy VMA that no userfaultfd
// covers, so the same two hooks run; the node hook moves the page (it was
// filled on the calling thread's node).
inline bool swapInPage(void* addr, const void* src, size_t size) {
    SMASH_SIM_OS_CALL(true);
    if (g_vm_bounds_base && !vmAddrAllowed(reinterpret_cast<uintptr_t>(addr), size)) return false;
    void* s = rawMmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON);
    if (s == MAP_FAILED) return false;
    __builtin_memcpy(s, src, size);
    const long r = mapSyscall(SYS_mremap, s, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, addr);
    if (r == -1) {
        const int e = errno;
        rawMunmap(s, size);
        errno = e;
        return false;
    }
    if (g_after_remap_hook) g_after_remap_hook(addr, size);
    if (g_after_remap_track_hook) g_after_remap_track_hook(addr, size);
    return true;
}
#endif

// Pin pages in physical memory (prevent swap/reclaim under cgroup pressure).
// Returns true on success.  mlock counts against RLIMIT_MEMLOCK; most Linux
// distros default to 64 KiB per-user which is too low — CAP_IPC_LOCK or
// raising the limit is required for large regions.  Failures are silent.
inline bool lockPages(void* addr, size_t size) {
#if defined(_WIN32)
    return VirtualLock(addr, size) != 0;
#elif defined(__linux__)
    // Raw: mlock is also a wrapper libsmash exports (external tracking).
    return syscall(SYS_mlock, addr, size) == 0;
#else
    return mlock(addr, size) == 0;
#endif
}

inline void unlockPages(void* addr, size_t size) {
#if defined(_WIN32)
    VirtualUnlock(addr, size);
#else
    munlock(addr, size);
#endif
}

// Hint to the kernel that pages will be needed soon (raises LRU priority,
// faults in pages that were swapped out).  Lighter than mlock — no hard pin,
// just a strong keep-in-RAM signal.
inline void willNeedPages(void* addr, size_t size) {
#if !defined(_WIN32)
    rawMadvise(addr, size, MADV_WILLNEED);
#endif
}

#if defined(__linux__)
// Largest node id + 1 that bindPagesToNode accepts: the kernel's MAX_NUMNODES
// ceiling (CONFIG_NODES_SHIFT tops out at 10 on x86-64 and arm64).
inline constexpr uint32_t kMaxNumaNodes = 1024;

// Bind [addr, addr+size) to NUMA node `node` (backs malloc_numa).
//
// MPOL_BIND, not MPOL_PREFERRED: the caller named a node, and PREFERRED
// silently spills onto other nodes under memory pressure, so the locality the
// caller asked for disappears with no error. MPOL_F_STATIC_NODES keeps `node`
// a physical id; without it a later cpuset change rebinds the policy
// *relatively* and places new pages on a different node even while `node` is
// still allowed. `flags` is 0 for a range with no pages yet, or MPOL_MF_MOVE
// to also migrate pages that were already placed elsewhere.
//
// Raw syscall: glibc has no mbind wrapper (libnuma does), and smash does not
// link libnuma. Fails with EINVAL if the node is out of range, offline,
// memoryless, or outside the process's cpuset.
inline bool bindPagesToNode(void* addr, size_t size, uint32_t node,
                            unsigned flags = 0) {
    if (node >= kMaxNumaNodes) { errno = EINVAL; return false; }
    SMASH_SIM_OS_CALL(true);
    constexpr size_t kBitsPerWord = 8 * sizeof(unsigned long);
    unsigned long mask[kMaxNumaNodes / kBitsPerWord] = {};
    mask[node / kBitsPerWord] = 1UL << (node % kBitsPerWord);
    // maxnode is one past the mask width: the kernel's get_nodes() decrements
    // it before reading (the same +1 libnuma passes).
    return syscall(SYS_mbind, addr, size, MPOL_BIND | MPOL_F_STATIC_NODES,
                   mask, kMaxNumaNodes + 1, flags) == 0;
}

// Reset the range to MPOL_DEFAULT. Best effort.
inline void unbindPages(void* addr, size_t size) {
    SMASH_SIM_OS_CALL_VOID();
    (void)syscall(SYS_mbind, addr, size, MPOL_DEFAULT, nullptr, 0, 0);
}
#endif

// Which pages of a range hold a frame of this process's own (from upstream
// #134): fn(k) for every such page k of [addr, addr + npages pages). For
// diagnostics (the RSS breakdown), never a hot path. Linux reads
// /proc/self/pagemap, present AND exclusively mapped: mincore also reports
// the shared zero page that a read of never-written memory maps, which RSS
// does not count (upstream measured smash's metadata, mostly such pages, as
// larger than the whole RSS). mincore where pagemap cannot be read and on
// other systems. No allocation; raw system calls on Linux.
class ResidentScan {
#if defined(__linux__)
    int fd_ = -1;
#endif
    size_t ps_ = 0;
    mutable size_t calls_ = 0;   // system calls made (the scan's own cost; upstream #144)
public:
    ResidentScan() {
        ps_ = static_cast<size_t>(sysconf(_SC_PAGESIZE));
#if defined(__linux__)
        fd_ = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/pagemap", O_RDONLY | O_CLOEXEC));
#endif
    }
    ~ResidentScan() {
#if defined(__linux__)
        if (fd_ >= 0) syscall(SYS_close, fd_);
#endif
    }
    ResidentScan(const ResidentScan&) = delete;
    ResidentScan& operator=(const ResidentScan&) = delete;
    size_t pageSize() const { return ps_; }
    size_t calls() const { return calls_; }

    template <class Fn>
    void scan(const void* addr, size_t npages, Fn fn) const {
        const uintptr_t base = reinterpret_cast<uintptr_t>(addr);
        constexpr size_t kChunk = 512;
#if defined(__linux__)
        if (fd_ >= 0) {
            uint64_t ent[kChunk];
            for (size_t i = 0; i < npages; i += kChunk) {
                const size_t n = npages - i < kChunk ? npages - i : kChunk;
                ++calls_;
                const long got = syscall(SYS_pread64, fd_, ent, n * 8,
                                         static_cast<long>((base / ps_ + i) * 8));
                if (got <= 0) return;
                const size_t k_end = static_cast<size_t>(got) / 8;
                for (size_t k = 0; k < k_end; ++k)
                    if ((ent[k] >> 63 & 1) && (ent[k] >> 56 & 1)) fn(i + k);
            }
            return;
        }
#endif
        unsigned char vec[kChunk];
        for (size_t i = 0; i < npages; i += kChunk) {
            const size_t n = npages - i < kChunk ? npages - i : kChunk;
            ++calls_;
#if defined(__APPLE__)
            if (mincore(reinterpret_cast<void*>(base + i * ps_), n * ps_, reinterpret_cast<char*>(vec)) != 0) continue;
#else
            if (mincore(reinterpret_cast<void*>(base + i * ps_), n * ps_, vec) != 0) continue;
#endif
            for (size_t k = 0; k < n; ++k) if (vec[k] & 1) fn(i + k);
        }
    }
    size_t residentBytes(const void* addr, size_t len) const {
        size_t n = 0;
        scan(addr, (len + ps_ - 1) / ps_, [&](size_t) { ++n; });
        return n * ps_;
    }
};

} // namespace smash::vm
