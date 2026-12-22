// smash/src/external_track.h — SMASH_TRACK_EXTERNAL registration policy and
// the lifecycle hooks shared by the macOS (smash_heap.cpp) and Linux
// (linux_syscall_wrappers.cpp) mmap / munmap / madvise / mprotect / mremap
// interposers. See agents/external-tracking.md.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>
#if defined(__linux__)
#include <elf.h>
#include <fcntl.h>
#include <sys/auxv.h>
#include <sys/syscall.h>
#endif
#include "smash_heap.h"

namespace smash {

namespace ext {

enum Mode : int { kUnmap = 0, kPurge = 1, kRestore = 2, kRestoreAll = 3 };

inline bool enabled() {
    static const bool on = [] {
        const char* v = std::getenv("SMASH_TRACK_EXTERNAL");
        return v && v[0] == '1';
    }();
    return on;
}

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

// ── Go programs (from upstream #200) ─────────────────────────────────────
// The Go runtime maps its heap through libc's mmap in a cgo build
// (x_cgo_mmap) and discards it with madvise calls made by an instruction of
// its own, which no wrapper sees. On a page smash holds compressed there is
// nothing to drop: the next access restores the old contents, and Go 1.26
// takes such a span for zeroed. So a mapping made by the code of a Go
// executable (its runtime, or C code linked into it) is not tracked. Upstream
// tracks it while its userfaultfd reclaim runs, whose events report the
// discards; this branch has no such reclaim.
//
// A Go executable has a section .go.buildinfo (since 1.13, stripped or not).
// Not recognised: a Go c-shared library in a program that is not Go.
#if defined(__linux__)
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
                found = std::memcmp(nm, kName, sizeof(kName)) == 0;   // the NUL included
            }
        }
    }
    syscall(SYS_close, fd);
    return found;
}
struct GoText { uintptr_t lo = 0, hi = 0; };   // empty: not a Go executable
inline const GoText& goText() {
    static const GoText text = [] {
        GoText t;
        if (!exeHasGoBuildInfo()) return t;
        const auto* ph = reinterpret_cast<const Elf64_Phdr*>(getauxval(AT_PHDR));
        const size_t n = getauxval(AT_PHNUM);
        bool have_bias = false;
        uintptr_t bias = 0, lo = UINTPTR_MAX, hi = 0;
        for (size_t k = 0; ph && k < n; ++k)
            if (ph[k].p_type == PT_PHDR) {
                bias = reinterpret_cast<uintptr_t>(ph) - ph[k].p_vaddr;
                have_bias = true;
            }
        for (size_t k = 0; have_bias && k < n; ++k)
            if (ph[k].p_type == PT_LOAD) {
                const uintptr_t a = bias + ph[k].p_vaddr;
                if (a < lo) lo = a;
                if (a + ph[k].p_memsz > hi) hi = a + ph[k].p_memsz;
            }
        if (lo < hi) { t.lo = lo; t.hi = hi; }
        else t.hi = UINTPTR_MAX;   // a Go program whose place is not known: every caller
        return t;
    }();
    return text;
}
// May a new mapping made by the code at `caller` be tracked?
inline bool trackCaller(const void* caller) {
    const GoText& t = goText();
    const auto c = reinterpret_cast<uintptr_t>(caller);
    return c < t.lo || c >= t.hi;
}
#endif

// madvise advice after which a compressed page breaks the rule the caller
// asked the kernel for (from upstream #141; the hold bits are this
// branch's, for pages of the arena: CompressorThread::holdRange).
//   MADV_WIPEONFORK     a fork child must read zeros, and of a compressed
//                       page it read the parent's data, from the blob
//   MADV_DONTFORK       the child has no mapping there
//   MADV_GUARD_INSTALL  (Linux 6.13) an access must fault for the caller
// An external mapping is untracked at such a call. 0: no such advice.
inline int holdAdvice(int advice) {
#ifdef __linux__
    switch (advice) {
    case 10:  return hold::kDontFork;     // MADV_DONTFORK
    case 18:  return hold::kWipeOnFork;   // MADV_WIPEONFORK
    case 102: return hold::kGuard;        // MADV_GUARD_INSTALL
    default:  return 0;
    }
#else
    (void)advice;
    return 0;
#endif
}
// ...and the advice that takes each back.
inline int unholdAdvice(int advice) {
#ifdef __linux__
    switch (advice) {
    case 11:  return hold::kDontFork;     // MADV_DOFORK
    case 19:  return hold::kWipeOnFork;   // MADV_KEEPONFORK
    case 103: return hold::kGuard;        // MADV_GUARD_REMOVE
    default:  return 0;
    }
#else
    (void)advice;
    return 0;
#endif
}
// MADV_POPULATE_READ / _WRITE (Linux 5.14): the range is to be in memory,
// and the kernel's prefault fails on a compressed page.
inline bool populateAdvice(int advice) {
#ifdef __linux__
    return advice == 22 || advice == 23;
#else
    (void)advice;
    return false;
#endif
}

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
    return fn(pageDown(base), pageUp(base, len), mode);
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
