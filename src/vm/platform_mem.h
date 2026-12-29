// smash/src/vm/platform_mem.h - Raw OS memory primitives (never calls malloc)
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cerrno>
#include "../util/safe_printf.h"  // allocation-free snprintf

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif
#if defined(__linux__)
#include <fcntl.h>
#include <sys/syscall.h>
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

// ── SMASH_TRACK_EXTERNAL policy ───────────────────────────────────────────
// "1" on, any other non-empty value off, unset/empty: auto, decided once in
// SmashHeap init (teDecide) before the VmRegion is published, i.e. before
// any mapping can be registered: on iff smash will reclaim through
// userfaultfd (Linux 6.8+ with UFFDIO_MOVE, SMASH_UFFD not 0). On the classic
// path (macOS, older kernels, uffd unavailable) external pages would be
// compressed with PROT_NONE, which splits VMAs and cannot see pinned pages.
enum TeWhy : int {
    kTeUndecided = 0,
    kTeEnvOn,             // SMASH_TRACK_EXTERNAL=1
    kTeEnvOff,            // SMASH_TRACK_EXTERNAL=0
    kTeAutoUffd,          // unset; uffd reclaim available
    kTeAutoClassic,       // unset; classic reclaim only: off
    kTeAutoUffdFailed,    // unset; uffd probed ok but its init failed later: stays on (classic)
};
inline std::atomic<int> g_te_why{kTeUndecided};
inline int teEnv() {
    static const int v = [] {
        const char* e = std::getenv("SMASH_TRACK_EXTERNAL");
        if (!e || !*e) return -1;
        return e[0] == '1' ? 1 : 0;
    }();
    return v;
}
inline bool teEnabled() {
    const int w = g_te_why.load(std::memory_order_acquire);
    if (w == kTeUndecided) return teEnv() == 1;
    return w == kTeEnvOn || w == kTeAutoUffd || w == kTeAutoUffdFailed;
}
inline void teDecide(bool uffd_reclaim) {
    const int e = teEnv();
    g_te_why.store(e == 1 ? kTeEnvOn : e == 0 ? kTeEnvOff : uffd_reclaim ? kTeAutoUffd : kTeAutoClassic,
                   std::memory_order_release);
}
inline const char* teReason() {
    switch (g_te_why.load(std::memory_order_acquire)) {
    case kTeEnvOn: return "on (SMASH_TRACK_EXTERNAL=1)";
    case kTeEnvOff: return "off (SMASH_TRACK_EXTERNAL=0)";
    case kTeAutoUffd: return "on (auto: userfaultfd reclaim)";
    case kTeAutoClassic: return "off (auto: no userfaultfd reclaim)";
    case kTeAutoUffdFailed: return "on (auto: userfaultfd init failed; classic reclaim)";
    default: return teEnv() == 1 ? "on (SMASH_TRACK_EXTERNAL=1)" : "off (undecided)";
    }
}
// Can this process use userfaultfd with UFFDIO_MOVE (Linux 6.8+)? A throwaway
// uffd: userfaultfd(UFFD_USER_MODE_ONLY, falling back to plain) + UFFDIO_API
// with SIGBUS | MOVE. Raw syscalls only (runs during heap construction).
inline bool uffdMoveSupported() {
#if defined(__linux__)
    long fd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | 1 /* UFFD_USER_MODE_ONLY */);
    if (fd < 0) fd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return false;
    struct { uint64_t api, features, ioctls; } a{0xAA /* UFFD_API */, (1ULL << 7) | (1ULL << 16), 0};
    // _IOWR(0xAA, 0x3F, struct uffdio_api) = UFFDIO_API
    const unsigned long kApi = (3UL << 30) | (sizeof(a) << 16) | (0xAAUL << 8) | 0x3FUL;
    const bool ok = syscall(SYS_ioctl, fd, kApi, &a) == 0;
    syscall(SYS_close, fd);
    return ok;
#else
    return false;
#endif
}

// userfaultfd mode (SMASH_UFFD): the arena range registered for MISSING
// faults. Only pages smash drops on purpose (compressed) may be MISSING
// there: a kernel-mode access (read()/write() on a heap buffer) to a MISSING
// page fails with EFAULT, so every page the allocator commits or releases is
// immediately mapped to the shared zero page (no RSS; first write is an
// ordinary CoW fault the kernel handles itself).
//
// Publication. CompressorThread::uffdInit can run while app threads already
// allocate and free (a thread started by a shared library's constructor runs
// before libsmash's constructor starts the compressor). It sets g_uffd_lo,
// g_uffd_hi and g_uffd_wp, then publishes g_uffd_fd with a seq_cst store;
// readers load g_uffd_fd (uffdFd(): acquire) before the other three. The
// zero-fill pass after the publication covers every page made MISSING before
// it, as long as each path that makes pages MISSING checks the fd AFTER doing
// so (decommitPages ends with a seq_cst fence for that). The one path that
// checks first, VmRegion::ensureCommitted (fresh pages are MISSING from the
// start), checks under commit_lock_, which uffdInit holds while it publishes
// and reads the watermark the pass covers (model/SmashUffdPublish.tla).
inline std::atomic<int> g_uffd_fd{-1};
// The second userfaultfd, for external pages reclaimed through uffd (opened
// with UFFD_FEATURE_EVENT_REMOVE; CompressorThread::ext_uffd_). -1 if none.
inline std::atomic<int> g_uffd_ext_fd{-1};
// A page registered on it and always present (the zero page): the probe of
// extChangeWait(). 0 if none.
inline std::atomic<uintptr_t> g_uffd_ext_probe{0};
// Go runtime mappings (external_track.h trackCaller): one was tracked; and
// raw discards turned out not to be seen (no REMOVE events), so none may be.
inline std::atomic<bool> g_go_tracked{false};
inline std::atomic<bool> g_go_unsafe{false};
inline bool g_uffd_wp = false;  // arena also registered for (async) uffd-wp
inline uintptr_t g_uffd_lo = 0, g_uffd_hi = 0;
inline int uffdFd() { return g_uffd_fd.load(std::memory_order_acquire); }
// Set once smash will never register memory with a uffd in this process
// (uffd not planned, its init failed, or a fork child: children run classic).
// Until then a page an app MADV_FREEs may later sit in a registered range,
// where the kernel's lazy reclaim of it leaves a MISSING PTE nothing ever
// zero-fills: the madvise wrapper turns MADV_FREE of tracked pages into
// MADV_DONTNEED unless this is set.
inline std::atomic<bool> g_uffd_off{false};
// /proc/self/pagemap, opened by the compressor in uffd mode before any
// sandbox can exist and reopened in a fork child (CompressorThread::
// openSelfMemFds): PAGEMAP_SCAN finds the holes of a range in one ioctl. -1:
// not available (pre-6.7 kernels answer ENOTTY; then the slow path below).
inline int g_uffd_pagemap_fd = -1;

namespace uffd_detail {
#if defined(__linux__)
inline void resolveWp(int fd, uintptr_t lo, uintptr_t hi) {
    if (!g_uffd_wp) return;
    // A zap (MADV_DONTNEED) of a uffd-wp'd PTE leaves a wp marker, which
    // ZEROPAGE refuses (EEXIST) while the access still faults MISSING:
    // resolving wp over the range clears the markers first.
    struct { uint64_t start, len, mode; } w{lo, hi - lo, 0};
    // _IOWR(0xAA, 0x06, struct uffdio_writeprotect) = UFFDIO_WRITEPROTECT
    const unsigned long kWp = (3UL << 30) | (sizeof(w) << 16) | (0xAAUL << 8) | 0x06UL;
    (void)syscall(SYS_ioctl, fd, kWp, &w);
}
// UFFDIO_ZEROPAGE over [lo, hi), page by page past present pages. Returns
// false if it stopped at a page not registered with smash's uffd.
inline bool zeroPages(int fd, uintptr_t lo, uintptr_t hi, uintptr_t ps, bool stop_unregistered) {
    while (lo < hi) {
        struct { uint64_t start, len, mode; int64_t zeropage; } z{lo, hi - lo, 0, 0};
        // _IOWR(0xAA, 0x04, struct uffdio_zeropage) = UFFDIO_ZEROPAGE
        const unsigned long kZero = (3UL << 30) | (sizeof(z) << 16) | (0xAAUL << 8) | 0x04UL;
        if (syscall(SYS_ioctl, fd, kZero, &z) == 0) return true;
        if (z.zeropage > 0) { lo += static_cast<uintptr_t>(z.zeropage); continue; }
        if (errno == EAGAIN) continue;
        if (stop_unregistered && (errno == ENOENT || errno == EINVAL || errno == ESRCH)) return false;
        lo += ps;  // EEXIST (page present): skip this page
    }
    return true;
}
// The holes (neither present nor swapped) of [lo, hi), each zero-filled.
// False if PAGEMAP_SCAN is unavailable (the caller falls back).
inline bool zeroHoles(int fd, uintptr_t lo, uintptr_t hi, uintptr_t ps, bool stop_unregistered) {
    if (g_uffd_pagemap_fd < 0) return false;
    struct Region { uint64_t start, end, categories; };
    struct ScanArg {  // struct pm_scan_arg (Linux 6.7 uAPI)
        uint64_t size, flags, start, end, walk_end, vec, vec_len, max_pages;
        uint64_t category_inverted, category_mask, category_anyof_mask, return_mask;
    };
    constexpr uint64_t kPresent = 1ULL << 3, kSwapped = 1ULL << 4;  // PAGE_IS_PRESENT / PAGE_IS_SWAPPED
    // _IOWR('f', 16, struct pm_scan_arg) = PAGEMAP_SCAN
    const unsigned long kScan = (3UL << 30) | (sizeof(ScanArg) << 16) | (static_cast<unsigned long>('f') << 8) | 16UL;
    constexpr size_t kVec = 32;
    Region vec[kVec];
    uint64_t start = lo;
    while (start < hi) {
        ScanArg a{};
        a.size = sizeof(a);
        a.start = start;
        a.end = hi;
        a.vec = reinterpret_cast<uintptr_t>(vec);
        a.vec_len = kVec;
        a.category_inverted = kPresent | kSwapped;
        a.category_mask = kPresent | kSwapped;
        a.return_mask = kPresent | kSwapped;
        const long n = syscall(SYS_ioctl, g_uffd_pagemap_fd, kScan, &a);
        if (n < 0) return start != lo ? (zeroPages(fd, start, hi, ps, stop_unregistered), true) : false;
        for (long r = 0; r < n; ++r)
            if (!zeroPages(fd, vec[r].start, vec[r].end, ps, stop_unregistered)) return true;
        if (a.walk_end <= start) break;
        start = a.walk_end;
    }
    return true;
}
inline void zeroFill(int fd, uintptr_t lo, uintptr_t hi, bool stop_unregistered) {
    const uintptr_t ps = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
    lo &= ~(ps - 1);
    if (hi <= lo) return;
    resolveWp(fd, lo, hi);
    // One ZEROPAGE over the whole range first: a fresh range is all holes.
    struct { uint64_t start, len, mode; int64_t zeropage; } z{lo, hi - lo, 0, 0};
    const unsigned long kZero = (3UL << 30) | (sizeof(z) << 16) | (0xAAUL << 8) | 0x04UL;
    if (syscall(SYS_ioctl, fd, kZero, &z) == 0) return;
    if (z.zeropage > 0) lo += static_cast<uintptr_t>(z.zeropage);
    else if (errno == EAGAIN) {}
    else if (errno != EEXIST) {
        if (stop_unregistered) return;
        lo += ps;
    }
    if (lo >= hi) return;
    // A present page: the range is (partly) resident, e.g. a large block the
    // app just wrote, cached on free. Page by page that is one failing ioctl
    // per present page (#177: 1024 per freed 4 MiB block, 26-56x slower than
    // glibc). Scan for the holes instead.
    if (!zeroHoles(fd, lo, hi, ps, stop_unregistered)) zeroPages(fd, lo, hi, ps, stop_unregistered);
}
#endif
}  // namespace uffd_detail

// Map every MISSING page of [lo, hi) to the zero page. Present pages (and
// swap entries) are skipped. Stops at the first page that is not registered
// with smash's uffd (ENOENT / EINVAL): the caller passes ranges it knows are
// registered, so that only happens when the app unmapped them meanwhile.
inline void uffdZeroFillRange(uintptr_t lo, uintptr_t hi, int fd_override = -1) {
#if defined(__linux__)
    const int fd = fd_override >= 0 ? fd_override : uffdFd();
    if (fd < 0 || hi <= lo) return;
    uffd_detail::zeroFill(fd, lo, hi, true);
#else
    (void)lo; (void)hi; (void)fd_override;
#endif
}

// Is smash's userfaultfd in use by this process?
inline bool uffdActive() {
#if defined(__linux__)
    return uffdFd() >= 0;
#else
    return false;
#endif
}

inline void uffdZeroFill(void* addr, size_t size) {
#if defined(__linux__)
    const int fd = uffdFd();  // before g_uffd_lo / g_uffd_hi
    if (fd < 0 || size == 0) return;
    uintptr_t lo = reinterpret_cast<uintptr_t>(addr), hi = lo + size;
    if (lo < g_uffd_lo) lo = g_uffd_lo;
    if (hi > g_uffd_hi) hi = g_uffd_hi;
    if (hi <= lo) return;
    uffd_detail::zeroFill(fd, lo, hi, false);
#else
    (void)addr; (void)size;
#endif
}

// Wait until no raw mremap / munmap of a range on the external uffd is in
// flight (its event not yet read, or read but not yet applied: the reader
// holds the tracking lock for that). Called before an interposer looks up or
// registers tracking at an address: the kernel unmaps the old range, and may
// hand its addresses to another mmap, before the event is read, while the
// tracking there still names the moved pages (model/SmashRawRemap.tla,
// noregwait_buggy). Every ioctl on the uffd fails EAGAIN while an mremap or
// munmap of one of its ranges is in flight; on the always-present probe page
// UFFDIO_ZEROPAGE otherwise fails EEXIST.
inline void extChangeWait() {
#if defined(__linux__)
    const int fd = g_uffd_ext_fd.load(std::memory_order_acquire);
    const uintptr_t pg = g_uffd_ext_probe.load(std::memory_order_acquire);
    if (fd < 0 || !pg) return;
    const uint64_t ps = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
    for (unsigned spin = 0;; ++spin) {
        struct { uint64_t start, len, mode; int64_t zeropage; } z{pg, ps, 0, 0};
        // _IOWR(0xAA, 0x04, struct uffdio_zeropage) = UFFDIO_ZEROPAGE
        const unsigned long kZero = (3UL << 30) | (sizeof(z) << 16) | (0xAAUL << 8) | 0x04UL;
        if (syscall(SYS_ioctl, fd, kZero, &z) == 0 || errno != EAGAIN) return;
        if (spin > 16) syscall(SYS_sched_yield);
    }
#endif
}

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
    long r = syscall(SYS_mmap, addr, size, prot, flags, -1, 0);
    return (r == -1) ? MAP_FAILED : reinterpret_cast<void*>(r);
}
inline int rawMunmap(void* addr, size_t size) {
    return static_cast<int>(syscall(SYS_munmap, addr, size));
}
// libsmash also exports madvise/mprotect (SMASH_TRACK_EXTERNAL lifecycle
// hooks); smash's own calls must not re-enter them.
inline int rawMadvise(void* addr, size_t size, int advice) {
    return static_cast<int>(syscall(SYS_madvise, addr, size, advice));
}
inline int rawMprotect(void* addr, size_t size, int prot) {
    return static_cast<int>(syscall(SYS_mprotect, addr, size, prot));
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

// Commit pages within a reserved region (make them accessible).
inline bool commitPages(void* addr, size_t size) {
#if defined(_WIN32)
    return VirtualAlloc(addr, size, MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
    return rawMprotect(addr, size, PROT_READ | PROT_WRITE) == 0;
#endif
}

#if defined(__linux__)
// Replace [addr, addr + size) with a new private anonymous page holding
// `src`, in one step: fill a scratch mapping, then mremap(MREMAP_FIXED) it
// over the target. The kernel swaps the mappings under mmap_lock, so a
// thread faulting on the old (PROT_NONE) page waits and then sees the
// finished page; no thread can observe it accessible-but-unfilled. The
// fallback for restores when /proc/self/mem is unavailable. Raw syscalls,
// no allocation (signal-handler safe). Returns false (target untouched) on
// failure, e.g. ENOMEM at vm.max_map_count.
inline bool swapInPage(void* addr, const void* src, size_t size) {
    void* s = rawMmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON);
    if (s == MAP_FAILED) return false;
    __builtin_memcpy(s, src, size);
    long r = syscall(SYS_mremap, s, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, addr);
    if (r == -1) {
        rawMunmap(s, size);
        return false;
    }
    return true;
}
#endif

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
    // The caller's uffdZeroFill reads g_uffd_fd next. The drop must be
    // ordered before that load (store -> load), so that uffdInit's zero-fill
    // pass sees this page MISSING whenever the load misses the fd (see
    // g_uffd_fd). One fence after a madvise syscall.
    std::atomic_thread_fence(std::memory_order_seq_cst);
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
    if (syscall(SYS_mprotect, addr, size, prot) == 0) return true;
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

// Replace pages with a fresh anonymous mapping at the same address.
// Returns true on success. Used to collapse the per-page VMA fragmentation
// that mprotect-PROT_NONE creates so we don't hit vm.max_map_count.
//
// MAP_FIXED replaces the existing mapping atomically; the kernel will
// re-merge with adjacent identically-protected VMAs after the call.
inline bool remapPages(void* addr, size_t size, bool read, bool write) {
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
    void* p = rawMmap(addr, size, prot,
                      MAP_PRIVATE | MAP_ANON | MAP_FIXED);
    return p == addr;
#endif
}

// Pin pages in physical memory (prevent swap/reclaim under cgroup pressure).
// Returns true on success.  mlock counts against RLIMIT_MEMLOCK; most Linux
// distros default to 64 KiB per-user which is too low — CAP_IPC_LOCK or
// raising the limit is required for large regions.  Failures are silent.
inline bool lockPages(void* addr, size_t size) {
#if defined(_WIN32)
    return VirtualLock(addr, size) != 0;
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

// Resident-page scan for diagnostics (rssBreakdown and friends): calls
// fn(k) for every page k of [addr, addr + npages * OS page) that holds a
// private frame. Linux reads /proc/self/pagemap (present AND exclusively
// mapped): mincore also reports the shared zero page that a read of a
// never-written anonymous page maps, which RSS does not count (measured:
// smash's metadata read as larger than the whole RSS). Falls back to mincore
// when pagemap is unreadable and on other platforms. No allocation; raw
// syscalls on Linux. Not for hot paths.
class ResidentScan {
#if defined(__linux__)
    int fd_ = -1;
#endif
    size_t ps_ = 0;
    mutable size_t calls_ = 0;  // pread / mincore calls issued (diagnostics)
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
#if defined(_WIN32)
        (void)addr; (void)npages; (void)fn;
#else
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
#endif
    }
    size_t residentBytes(const void* addr, size_t len) const {
        size_t n = 0;
        scan(addr, (len + ps_ - 1) / ps_, [&](size_t) { ++n; });
        return n * ps_;
    }
};

} // namespace smash::vm
