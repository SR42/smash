// smash/src/external_track.h — SMASH_TRACK_EXTERNAL registration policy and
// the lifecycle hooks shared by the macOS (smash_heap.cpp) and Linux
// (linux_syscall_wrappers.cpp) mmap / munmap / madvise / mprotect / mremap
// interposers. See agents/external-tracking.md.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <sys/mman.h>
#include <unistd.h>
#include <cstring>
#if defined(__linux__)
#include <elf.h>
#include <fcntl.h>
#include <sys/auxv.h>
#include <sys/syscall.h>
#endif
#include "smash_heap.h"

namespace smash {

namespace ext {

// kRefill: after a discard madvise, map the purged pages that smash's uffd
// covers to the zero page (see CompressorThread::refillExternalRange).
enum Mode : int { kUnmap = 0, kPurge = 1, kRestore = 2, kRestoreAll = 3, kRefill = 4 };

// SMASH_TRACK_EXTERNAL=1 / =0, or (unset) auto: see vm::teEnabled.
inline bool enabled() { return vm::teEnabled(); }

inline uintptr_t pageDown(const void* p) {
    return reinterpret_cast<uintptr_t>(p) & ~(uintptr_t{kPageSize} - 1);
}
inline uintptr_t pageUp(const void* p, size_t len) {
    return (reinterpret_cast<uintptr_t>(p) + len + kPageSize - 1) & ~(uintptr_t{kPageSize} - 1);
}

// Which new mappings are registered. Deliberately strict:
//  - private anonymous only. File-backed pages would break msync and the OS
//    already evicts them. MAP_SHARED anon is shared with forked children:
//    a compressed blob in this process goes stale the moment the child
//    writes, and decompressing it would overwrite the child's data.
//  - exactly PROT_READ|PROT_WRITE. Read-only pages are never dirtied; smash
//    restores PROT_RW on decompress, which would strip PROT_EXEC from a JIT
//    region.
//  - not MAP_LOCKED (see mlock in the interposers).
//  - no stacks (MAP_STACK / MAP_GROWSDOWN): a thread whose stack page is
//    compressed has nowhere to push the SIGSEGV frame. No MAP_HUGETLB:
//    hugetlbfs pages can't be split into 4 KiB protections.
// Set by mlockall(MCL_FUTURE): every later mapping is locked, so none may
// be tracked.
inline std::atomic<bool> g_no_new_tracking{false};

inline bool eligibleMapping(int prot, int flags) {
    if (!(flags & MAP_ANON)) return false;
    if (g_no_new_tracking.load(std::memory_order_relaxed)) return false;
#ifdef MAP_LOCKED
    // Locked memory is meant to stay resident (and is often secret: keys
    // kept out of swap); never copy it into the compressed store.
    if (flags & MAP_LOCKED) return false;
#endif
#ifdef __linux__
    if ((flags & MAP_TYPE) != MAP_PRIVATE) return false;
    if (flags & (MAP_STACK | MAP_GROWSDOWN | MAP_HUGETLB)) return false;
#else
    if (flags & MAP_SHARED) return false;
#endif
    return prot == (PROT_READ | PROT_WRITE);
}

// ── Go runtime mappings ──────────────────────────────────────────────────
// The Go runtime (cgo builds map their heap through libc mmap, via
// x_cgo_mmap) discards memory with RAW madvise(MADV_DONTNEED) syscalls,
// which smash's madvise interposer never sees, and Go 1.26 then treats the
// span as zeroed. On a page smash holds compressed the zap is a no-op and the
// next access restored the OLD contents. With uffd reclaim, smash learns of
// such discards from UFFD_EVENT_REMOVE (CompressorThread::ext_uffd_); classic
// reclaim (PROT_NONE + its own drop) has no way to learn of them. So in a
// process whose main executable is a Go program, a mapping made from the
// executable's own code (the Go runtime, or cgo C code linked into it) is
// tracked only while uffd reclaim with REMOVE events is expected; and if that
// later turns out unavailable, the compressor untracks every external page
// (CompressorThread::start). Detection: the executable has a .go.buildinfo
// section (every Go binary since 1.13, stripped or not), and the mmap
// interposer's return address lies in the executable's PT_LOAD range.
// Not detected: a Go c-shared library loaded by a non-Go program.
// SMASH_GO_GUARD=0 turns this off (negative tests only).
// (vm::g_go_tracked / vm::g_go_unsafe: platform_mem.h, read by the compressor.)

#if defined(__linux__)
// .go.buildinfo in /proc/self/exe (raw syscalls: callable from the mmap
// interposer, before anything is initialized).
inline bool exeHasGoBuildInfo() {
    const int fd = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/exe", O_RDONLY | O_CLOEXEC));
    if (fd < 0) return false;
    auto rd = [fd](void* b, size_t n, uint64_t off) {
        return syscall(SYS_pread64, fd, b, n, off) == static_cast<long>(n);
    };
    bool found = false;
    Elf64_Ehdr eh;
    if (rd(&eh, sizeof(eh), 0) && std::memcmp(eh.e_ident, ELFMAG, SELFMAG) == 0 &&
        eh.e_ident[EI_CLASS] == ELFCLASS64 && eh.e_shentsize == sizeof(Elf64_Shdr) &&
        eh.e_shstrndx < eh.e_shnum) {
        Elf64_Shdr strs;
        if (rd(&strs, sizeof(strs), eh.e_shoff + uint64_t{eh.e_shstrndx} * sizeof(Elf64_Shdr))) {
            static const char kName[] = ".go.buildinfo";
            for (unsigned k = 0; k < eh.e_shnum && !found; ++k) {
                Elf64_Shdr sh;
                if (!rd(&sh, sizeof(sh), eh.e_shoff + uint64_t{k} * sizeof(Elf64_Shdr))) break;
                if (sh.sh_name >= strs.sh_size) continue;
                char nm[sizeof(kName)] = {};
                if (!rd(nm, sizeof(nm), strs.sh_offset + sh.sh_name)) continue;
                found = std::memcmp(nm, kName, sizeof(kName)) == 0;  // includes the NUL
            }
        }
    }
    syscall(SYS_close, fd);
    return found;
}
struct ExeInfo { bool go = false; uintptr_t lo = 0, hi = 0; };
inline const ExeInfo& exeInfo() {
    static const ExeInfo info = [] {
        ExeInfo e;
        const char* g = std::getenv("SMASH_GO_GUARD");
        if (g && g[0] == '0') return e;
        e.go = exeHasGoBuildInfo();
        if (!e.go) return e;
        const auto* ph = reinterpret_cast<const Elf64_Phdr*>(getauxval(AT_PHDR));
        const size_t n = getauxval(AT_PHNUM);
        uintptr_t bias = 0;
        bool have_bias = false;
        for (size_t k = 0; ph && k < n; ++k)
            if (ph[k].p_type == PT_PHDR) {
                bias = reinterpret_cast<uintptr_t>(ph) - ph[k].p_vaddr;
                have_bias = true;
            }
        if (!have_bias) { e.lo = 0; e.hi = UINTPTR_MAX; return e; }  // unknown: everything
        e.lo = UINTPTR_MAX;
        for (size_t k = 0; k < n; ++k)
            if (ph[k].p_type == PT_LOAD) {
                const uintptr_t a = bias + ph[k].p_vaddr;
                if (a < e.lo) e.lo = a;
                if (a + ph[k].p_memsz > e.hi) e.hi = a + ph[k].p_memsz;
            }
        if (e.lo >= e.hi) { e.lo = 0; e.hi = UINTPTR_MAX; }
        return e;
    }();
    return info;
}
// Raw discards of this caller's mappings will be seen (uffd reclaim with
// REMOVE events is expected): SMASH_UFFD, SMASH_EXT_UFFD, SMASH_EXT_REMOVE
// not 0, and uffd not known to be off.
inline bool rawDiscardsSeen() {
    if (vm::g_go_unsafe.load(std::memory_order_acquire)) return false;
    if (vm::g_uffd_off.load(std::memory_order_acquire)) return false;
    for (const char* k : {"SMASH_UFFD", "SMASH_EXT_UFFD", "SMASH_EXT_REMOVE"}) {
        const char* v = std::getenv(k);
        if (v && v[0] == '0') return false;
    }
    return true;
}
// May a new mapping made by the code at `caller` be tracked?
inline bool trackCaller(const void* caller) {
    const ExeInfo& e = exeInfo();
    if (!e.go) return true;
    const uintptr_t c = reinterpret_cast<uintptr_t>(caller);
    if (c < e.lo || c >= e.hi) return true;
    if (!rawDiscardsSeen()) return false;
    vm::g_go_tracked.store(true, std::memory_order_release);
    return true;
}
inline bool goExe() { return exeInfo().go; }
#else
inline bool trackCaller(const void*) { return true; }
inline bool goExe() { return false; }
#endif

// madvise advice values that discard page contents.
inline bool discardAdvice(int advice) {
    switch (advice) {
    case MADV_DONTNEED:
#ifdef MADV_FREE
    case MADV_FREE:
#endif
#ifdef MADV_REMOVE
    case MADV_REMOVE:
#endif
#ifdef MADV_FREE_REUSABLE
    case MADV_FREE_REUSABLE:
#endif
#ifdef __linux__
    case 24:  // MADV_DONTNEED_LOCKED (Linux 5.18; not in older headers)
#endif
        return true;
    default:
        return false;
    }
}

// Register every page of [base, base+len) as an external ACTIVE page.
inline void registerRange(VmRegion* vm, void* base, size_t len) {
    if (!vm || !base || !len || !enabled()) return;
    // Profile-driven skip: a prior run found external pages hot.
    if (g_smash_skip_external_tracking.load(std::memory_order_acquire)) return;
    if (!g_smash_page_states_for_external) return;
    const size_t npages = (len + kPageSize - 1) / kPageSize;
    vm::extChangeWait();  // no stale tracking at these addresses (see there)
    // Oversized single mapping guard: a mapping larger than the whole slot
    // budget can never be fully tracked, and such mappings are app-managed
    // arenas (a DB buffer pool, a GC heap) kept warm by the app — skip it
    // rather than track a useless prefix (registration of a 6 GiB InnoDB pool
    // wedged mariadbd startup). Logged once so the gap is never silent.
    if (npages > vm->externalSlotCapacity()) {
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true, std::memory_order_relaxed)) {
            char buf[192];
            int n = safe_snprintf(buf, sizeof(buf),
                "[smash] SMASH_TRACK_EXTERNAL: skipping mmap of %zu pages "
                "(> %zu slot budget) at %p — likely an app-managed arena kept "
                "warm; not compressible. Further such skips are silent.\n",
                npages, vm->externalSlotCapacity(), base);
            if (n > 0) (void)!::write(2, buf, (size_t)n);
        }
        return;
    }
    const uintptr_t end = pageUp(base, len);
    for (uintptr_t p = pageDown(base); p < end; p += kPageSize) {
        size_t idx = vm->trackExternalPage(p);
        if (idx == 0) {
            if (vm->externalSlotsRemaining() == 0) {
                static std::atomic<bool> warned{false};
                if (!warned.exchange(true, std::memory_order_relaxed)) {
                    const char msg[] = "[smash] SMASH_TRACK_EXTERNAL: external slot budget "
                                       "full; further mappings are not tracked until "
                                       "tracked ones are unmapped.\n";
                    (void)!::write(2, msg, sizeof(msg) - 1);
                }
                return;
            }
            continue;  // page inside smash's own arena
        }
        g_smash_page_states_for_external->set(idx, PageState::ACTIVE);
    }
}

// Settle smash's state for [base, base+len) before the app changes it.
// Returns how many pages were tracked (0 when nothing is tracked — the cheap
// common case: one relaxed load).
inline size_t detachRange(VmRegion* vm, void* base, size_t len, Mode mode) {
    if (!vm || !base || !len || !enabled()) return 0;
    if (vm->externalLivePages() == 0) return 0;
    ExternalDetachFn fn = g_smash_external_detach.load(std::memory_order_acquire);
    if (!fn) return 0;
    vm::extChangeWait();  // no stale tracking at these addresses (see there)
    return fn(pageDown(base), pageUp(base, len), mode);
}

// After the app's discard madvise of [base, base+len) returned: zero-fill
// the uffd-registered pages it purged.
inline void refillRange(VmRegion* vm, void* base, size_t len) {
    if (!vm || !base || !len || !enabled()) return;
    // The madvise syscall is done; order it before the fd / registration
    // loads (store -> load), so a registration this misses zero-fills the
    // purged pages itself (registerExternalRun: flags, REGISTER, then the
    // hole scan).
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (vm::uffdFd() < 0) return;
    if (vm->externalLivePages() == 0) return;
    ExternalDetachFn fn = g_smash_external_detach.load(std::memory_order_acquire);
    if (fn) fn(pageDown(base), pageUp(base, len), kRefill);
}

// madvise advice values after which the range must not be compressed again
// (it keeps its contents): WIPEONFORK (a child must see zeros, not the
// parent's blob), DONTFORK (the child has no mapping for the compressor to
// touch), GUARD_INSTALL (accesses must fault for the app, not be served by
// smash). Detached with kRestore, i.e. untracked and unregistered.
inline bool untrackAdvice(int advice) {
    switch (advice) {
#ifdef __linux__
    case 10:   // MADV_DONTFORK
    case 18:   // MADV_WIPEONFORK
    case 102:  // MADV_GUARD_INSTALL (Linux 6.13)
        return true;
#endif
    default:
        (void)advice;
        return false;
    }
}
inline bool populateAdvice(int advice) {
#ifdef __linux__
    return advice == 22 || advice == 23;  // MADV_POPULATE_READ / _WRITE (5.14)
#else
    (void)advice;
    return false;
#endif
}

// Untrack every external page (mlockall). Walks the external slots via the
// compressor (address order is irrelevant for kRestore).
inline void detachAll(VmRegion* vm) {
    if (!vm || !enabled() || vm->externalLivePages() == 0) return;
    ExternalDetachFn fn = g_smash_external_detach.load(std::memory_order_acquire);
    if (fn) fn(0, 0, kRestoreAll);
}

}  // namespace ext
}  // namespace smash
