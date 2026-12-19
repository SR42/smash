// smash/src/vm/fault_handler.h - Platform-specific page fault interception
//
// macOS:
//   - Default: SIGSEGV/SIGBUS signal handlers (compatible with ObjC
//     restartable ranges).
//   - SMASH_USE_MACH_EXCEPTIONS=1: task-level Mach exception ports for
//     EXC_BAD_ACCESS, with a dedicated handler thread. Lets smash
//     intercept protection faults before they're converted to signals,
//     which avoids the SpiderMonkey/V8 signal-handler-chain races.
// Linux: SIGSEGV/SIGBUS signal handler (userfaultfd in Phase 5)
// Windows: VEH (stub for now)
#pragma once

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <csignal>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include <execinfo.h>
#include "platform_mem.h"  // g_uffd_fd (SIGBUS ownership in uffd mode)
#ifdef __linux__
#include <sys/syscall.h>
#endif
#include "smash/config.h"
#include "../util/safe_printf.h"  // signal-handler-safe snprintf
#include "../sysguard/sysguard.h"  // probeFixup: the syscall guard's fault-safe loads

#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/exception_types.h>
#include <mach/task.h>
#include <pthread.h>
#endif

namespace smash::vm {

// The compressor's read of an external page a raw mremap may move away at
// any moment (the kernel does not wait for smash; compressor_thread.h, the
// remap note at ext_uffd_): a SIGSEGV in [lo, hi) while `active` lands back
// in the reader (siglongjmp), which skips the page. Thread-local, set and
// cleared around one memcpy; checked first thing in the handler (Linux).
struct SnapGuard {
    volatile sig_atomic_t active;
    uintptr_t lo, hi;
    sigjmp_buf* jb;
};
#if defined(__linux__)
inline SnapGuard& snapGuard() {
    static thread_local SnapGuard g{};  // trivial: no lazy-init guard
    return g;
}
#endif

// Callback type: receives faulting address, returns true if handled.
using FaultCallback = bool(*)(uintptr_t fault_addr, void* context);

// Read-vs-write classification of the in-flight fault, for the decompress
// callback (soft-dirty ROI). signalHandler sets it on the faulting thread just
// before calling the callback, so a thread_local is race-free across concurrent
// faults. 1 = write, 0 = read, -1 = unknown (Mach path / non-x86). NOTE: we
// rely on REG_ERR/ucontext_t already being visible via <csignal> — do NOT add
// <ucontext.h>, which conflicts with the signal includes on glibc and corrupts
// the handler's ucontext view (caused a teardown SIGSEGV/SIGBUS).
// Accessor over a FUNCTION-LOCAL thread_local. A namespace-scope inline
// thread_local in this widely-included, LD_PRELOAD'd header broke the static
// TLS block (teardown SIGSEGV); a single .cpp definition fails to link in the
// targets that don't pull in smash_heap.cpp (compress-only, tests). A
// function-local static thread_local is header-safe (one lazily-initialized
// instance per thread, no static-TLS-block slot) and links everywhere.
//
// TLS model is PLATFORM-SPLIT and the split is load-bearing:
//   Linux: initial-exec — resolved as a fixed tpidr offset (no __tls_get_addr).
//     This is read/written from inside the SIGSEGV/SIGBUS handler, where the
//     default local-dynamic model is fatal: __tls_get_addr lazily allocates the
//     dynamic TLS block via the allocator (back into smash) and is not
//     async-signal-safe, so it faults, re-enters the handler, and recurses
//     until the stack overflows. initial-exec sidesteps it entirely.
//   macOS: DEFAULT model (no attribute). Apple's linker does NOT support the
//     initial-exec (static-offset) TLS model for a dylib loaded via
//     DYLD_INSERT_LIBRARIES — the attribute on a function-local static there
//     miscompiles into a TLS-descriptor sequence that traps with SIGILL inside
//     the fault handler under a live compressor (caught by macOS CI; Linux is
//     fine). macOS uses the signal-handler path too, but the write-bit
//     classification below is __x86_64__-only, so on Apple silicon faultWasWrite
//     is only ever -1 and the default-model lazy init is not exercised the way
//     Linux's recursive case is.
#if defined(__linux__)
inline int& faultWasWrite() {
    static thread_local __attribute__((tls_model("initial-exec"))) int v = -1;
    return v;
}
#else
inline int& faultWasWrite() {
    static thread_local int v = -1;
    return v;
}
#endif

// Signal of the fault being handled (Linux): in userfaultfd mode SIGBUS is a
// MISSING page (smash dropped it, or never populated), SIGSEGV a protection
// fault (a PROT_NONE/PROT_READ page from the classic path). handleFault
// dispatches on it. 0 = unknown (macOS / not in a fault).
#if defined(__linux__)
inline __thread __attribute__((tls_model("initial-exec"))) int g_fault_sig = 0;
inline int faultSignal() { return g_fault_sig; }
#else
inline int faultSignal() { return 0; }
#endif

// Per-thread recursion depth for the SIGSEGV/SIGBUS handler (bounded re-entry
// guard — see signalHandler). LINUX ONLY.
//
// The unbounded recursion this guards against is a Linux mechanism: a fault
// inside libc's __dtoa/__Balloc malloc path re-enters the SA_NODEFER handler
// on a fresh address each time, and the default-model TLS access itself
// recurses via __tls_get_addr → stack overflow. On macOS we must NOT touch
// any TLS from inside the signal handler at all: the first per-thread access
// routes through the dyld thread-local resolver, whose lazy init traps SIGILL
// in a signal context (the same reason faultWasWrite is kept untouched on
// macOS; adding this guard there made bench_sqlite die -4 in CI). macOS
// therefore keeps master's guard-free handler, which is stable in CI.
//
// initial-exec so the static-offset access needs no __tls_get_addr; __thread
// (C-style) has no lazy-init guard.
#if defined(__linux__)
inline __thread __attribute__((tls_model("initial-exec"))) int g_fault_depth = 0;
inline int& faultDepth() { return g_fault_depth; }
#endif

#if defined(__APPLE__) || defined(__linux__)

#if defined(__linux__) && defined(__aarch64__)
// Walk the arm64 signal frame's context records (struct _aarch64_ctx
// {u32 magic; u32 size;}, terminated by magic 0) for the ESR record
// (ESR_MAGIC, followed by the u64 ESR_EL1 value). Constants are spelled out
// rather than taken from <asm/sigcontext.h>, which clashes with glibc's
// <signal.h>. Returns 1 write, 0 read, -1 unknown. Async-signal-safe.
inline int aarch64FaultIsWrite(const unsigned char* p, size_t len) {
    constexpr uint32_t kEsrMagic = 0x45535201;
    size_t off = 0;
    while (off + 8 <= len) {
        uint32_t magic, size;
        __builtin_memcpy(&magic, p + off, 4);
        __builtin_memcpy(&size, p + off + 4, 4);
        if (magic == 0 || size < 8 || off + size > len) return -1;
        if (magic == kEsrMagic && size >= 16) {
            uint64_t esr;
            __builtin_memcpy(&esr, p + off + 8, 8);
            const uint64_t ec = esr >> 26;
            if (ec != 0x24 && ec != 0x25) return -1;
            return ((esr >> 6) & 1) ? 1 : 0;
        }
        off += size;
    }
    return -1;
}
#endif

// ── Per-thread alternate signal stacks ──────────────────────────────────────
// Always on (SMASH_ALTSTACK=0 turns them off, for the negative test only).
//
// Without one, the kernel pushes the signal frame on the faulting thread's
// current stack and smash's handler runs below it. A coroutine, fiber or Go
// goroutine stack is small and has no guard page under it, so a fault on ANY
// compressed page (smash's own heap included) silently overwrote the memory
// below that stack. go-ycsb (Go + SQLite) under SMASH_TRACK_EXTERNAL=0 died of
// Go heap corruption ("traceback did not unwind completely", "found pointer
// to free object") in 9 of 10 runs, and in 0 of 4 with SMASH_ALTSTACK=1: a
// goroutine touching a compressed page (e.g. Go code copying a SQLite row out
// of C memory) ran smash's handler on its stack
// (tests/small_stack_fault_test.cpp). The alternate stack used to be
// installed only when external tracking might be on (below).
//
// With external tracking, a plain RW mmap can be a coroutine / fiber stack
// (makecontext, boost.context, folly fibers: no MAP_STACK). While the
// coroutine is suspended its stack is cold and gets compressed; on resume the
// first touch faults with the stack pointer INSIDE the inaccessible range, so
// the kernel cannot push a signal frame there and kills the process
// (external_patterns_test "ucstack"). Running the handler on an alternate
// stack fixes that: smash gives every thread it sees (threadInit) a 64 KiB
// sigaltstack mapped with rawMmap (never tracked) and installs its handler
// with SA_ONSTACK. Threads without an alternate stack are unaffected by
// SA_ONSTACK; a thread whose app installs its own keeps the app's (see the
// sigaltstack interposers, which also untrack it).
// An unused 64 KiB alternate stack costs address space, not RSS.
inline bool altStackWanted() {
    static const bool on = [] {
        const char* as = std::getenv("SMASH_ALTSTACK");
        return !(as && as[0] == '0');
    }();
    return on;
}
inline constexpr size_t kAltStackSize = 64 * 1024;
#if defined(__linux__)
inline __thread __attribute__((tls_model("initial-exec"))) char* g_altstack_mem = nullptr;
inline int rawSigaltstack(const stack_t* ss, stack_t* old) {
    return static_cast<int>(syscall(SYS_sigaltstack, ss, old));
}
#else
inline thread_local char* g_altstack_mem = nullptr;
inline int rawSigaltstack(const stack_t* ss, stack_t* old) { return sigaltstack(ss, old); }
#endif
// Give the calling thread an alternate signal stack unless it has one.
inline void installThreadAltStack() {
    if (!altStackWanted() || g_altstack_mem) return;
    stack_t cur{};
    if (rawSigaltstack(nullptr, &cur) == 0 && !(cur.ss_flags & SS_DISABLE)) return;
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const size_t total = kAltStackSize + page;  // + low guard page
    void* m = rawMmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON);
    if (m == MAP_FAILED) return;
    (void)rawMprotect(m, page, PROT_NONE);
    stack_t ss{};
    ss.ss_sp = static_cast<char*>(m) + page;
    ss.ss_size = kAltStackSize;
    ss.ss_flags = 0;
    if (rawSigaltstack(&ss, nullptr) != 0) { rawMunmap(m, total); return; }
    g_altstack_mem = static_cast<char*>(m);
}
// Thread exit: disable the alternate stack if it is still ours, unmap it.
//
// The SS_DISABLE request carries the stack's real sp/size: XNU (macOS 26)
// rejects SS_DISABLE with ss_size < MINSIGSTKSZ (ENOMEM) and leaves the stack
// registered. Unmapping it anyway left the exiting thread with a dangling
// alternate stack; its next fault (TSD destructors freeing into a tracked,
// compressed libmalloc region) made the kernel push the signal frame into
// unmapped memory, and a failed signal delivery kills the process with
// SIGILL (test_soak_large_only, TE=1, macOS CI). So: unmap only once the stack
// is verifiably not registered any more; otherwise leak it.
inline void releaseThreadAltStack() {
    char* m = g_altstack_mem;
    if (!m) return;
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    stack_t cur{};
    if (rawSigaltstack(nullptr, &cur) != 0) return;  // state unknown: leak
    if (!(cur.ss_flags & SS_DISABLE) && cur.ss_sp == m + page) {
        if (cur.ss_flags & SS_ONSTACK) return;  // running on it (can't happen at exit)
        stack_t off{};
        off.ss_sp = m + page;
        off.ss_size = kAltStackSize;
        off.ss_flags = SS_DISABLE;
        if (rawSigaltstack(&off, nullptr) != 0) return;   // still registered: leak
        if (rawSigaltstack(nullptr, &cur) != 0 || !(cur.ss_flags & SS_DISABLE)) return;
    }
    g_altstack_mem = nullptr;
    rawMunmap(m, kAltStackSize + page);
}

// Signal-based fault handler for macOS and Linux.
// Uses SIGSEGV/SIGBUS to detect accesses to protected pages.
class FaultHandler {
    FaultCallback callback_ = nullptr;
    void* callback_ctx_ = nullptr;
    struct sigaction old_sigsegv_{};
    struct sigaction old_sigbus_{};
    std::atomic<bool> running_{false};

#ifdef __APPLE__
    // Mach exception ports mode (SMASH_USE_MACH_EXCEPTIONS=1).
    bool mach_mode_ = false;
    mach_port_t mach_exc_port_ = MACH_PORT_NULL;
    pthread_t mach_handler_thread_ = 0;
#endif

    static FaultHandler* instance_;

    // Set when we've decided this signal terminates the process.
    // ensureInstalled() checks it before re-arming our handler so the
    // compressor's periodic re-install doesn't race with the
    // sigaction(SIG_DFL) → raise() chain we use to propagate
    // user-space-synthesized SIGSEGV/SIGBUS to the original
    // disposition.
    static inline std::atomic<bool> shutting_down_{false};

    // Signal-handler env flags, cached at install time. getenv() is NOT
    // async-signal-safe: calling it from signalHandler() can fault inside
    // libc's environ walk, and with SA_NODEFER that re-enters signalHandler,
    // which calls getenv() again → unbounded recursion → stack-overflow
    // SIGSEGV. (Observed as redis-server under LD_PRELOAD dumping core with a
    // getenv → signalHandler → __restore_rt → getenv … backtrace.) Read these
    // once in start()/ensureInstalled() and consult the cached bools only.
    static inline bool sigtrace_enabled_ = false;
    static inline bool dump_crash_bt_enabled_ = false;
    // SMASH_FAULT_MASK=0: run the handler with an empty sa_mask as before
    // (negative test only). Cached in start().
    static inline bool fault_mask_enabled_ = true;

    // Signals that may interrupt smash's handler: the synchronous ones
    // (smash's own handler relies on SA_NODEFER re-entry for SIGSEGV/SIGBUS
    // raised by a decompression; the rest must keep their default fatal
    // behaviour) and glibc's internal SIGCANCEL / SIGSETXID, which glibc
    // never lets anyone block.
    static void addUnblockable(sigset_t* s) {
        sigdelset(s, SIGSEGV);
        sigdelset(s, SIGBUS);
        sigdelset(s, SIGILL);
        sigdelset(s, SIGFPE);
        sigdelset(s, SIGTRAP);
        sigdelset(s, SIGABRT);
#ifdef SIGSYS
        sigdelset(s, SIGSYS);
#endif
#ifdef __linux__
        sigdelset(s, 32);
        sigdelset(s, 33);
#endif
    }
    // sa_mask for smash's SIGSEGV/SIGBUS handler: every asynchronous signal
    // is held off while smash services a fault. With an empty mask an app
    // handler ran nested inside smash's: Go's SIGURG (preemption) handler,
    // which runs with every signal blocked, interrupted restorePageContents
    // and touched another compressed page, and the kernel killed the process
    // (go-ycsb, classic reclaim, core in runtime.adjustSignalStack above
    // smash::Spinlock::lockSlow). A nested handler could also re-enter smash
    // while it holds a lock that the nested fault needs. Held-off signals
    // are delivered when smash's handler returns.
    static void handlerMask(sigset_t* s) {
        if (!fault_mask_enabled_) {
            sigemptyset(s);
            return;
        }
        sigfillset(s);
        addUnblockable(s);
    }
    // Before calling a chained app handler: give it the mask the kernel
    // would have (the interrupted context's mask plus the handler's
    // sa_mask), not smash's, so that an app handler that leaves by longjmp
    // does not leave every asynchronous signal blocked. The fault signals
    // stay unblocked (see the sigprocmask wrappers).
    static void enterChainedMask(const struct sigaction* old, void* ucontext) {
        if (!fault_mask_enabled_) return;
        sigset_t m = old->sa_mask;
        if (ucontext) {
            const sigset_t& uc = static_cast<ucontext_t*>(ucontext)->uc_sigmask;
#if defined(__linux__)
            sigorset(&m, &m, &uc);
#else
            m |= uc;
#endif
        }
        sigdelset(&m, SIGSEGV);
        sigdelset(&m, SIGBUS);
#ifdef __linux__
        sigdelset(&m, 32);
        sigdelset(&m, 33);
        syscall(SYS_rt_sigprocmask, SIG_SETMASK, &m, nullptr, _NSIG / 8);
#else
        pthread_sigmask(SIG_SETMASK, &m, nullptr);
#endif
    }

    // Detect signals that were synthesized by user-space (raise(),
    // pthread_kill(), kill(), tgkill()) rather than from a real memory
    // fault. For these, info->si_code is non-positive (SI_USER=0,
    // SI_TKILL=-6, SI_QUEUE=-1, etc.) and info->si_addr is not a real
    // faulting address. POSIX guarantees positive si_code values are
    // kernel-synchronous fault sources (SEGV_MAPERR=1, SEGV_ACCERR=2,
    // BUS_ADRALN, etc.).
    //
    // For user-synthesized SIGSEGV/SIGBUS the correct chain action is
    // "act as if smash hadn't installed a handler at all": uninstall
    // ourselves and re-raise so the original disposition (often
    // SIG_DFL → terminate, sometimes a Python C-level handler) takes
    // over. Without this carve-out, a user-space raise(SIGSEGV)
    // fed through smash's handler chains to whatever old_sigsegv_
    // was — which on Linux+Python is SIG_DFL — and the chain logic
    // works *most* of the time, but races with ensureInstalled() can
    // re-arm our handler in the µs-window between signal(SIG_DFL)
    // and raise(), producing an infinite loop.
    //
    // WalrusDriver.py:518 calls signal.raise_signal(-rc) on backend
    // SIGSEGV exits, which is the production trigger for this path.
    static bool isKernelFault(const siginfo_t* info) {
        return info->si_code > 0;
    }

    // Bounded re-entrancy guard. The SIGSEGV/SIGBUS handlers are installed
    // with SA_NODEFER (deliberate: a legitimate decompress can itself fault
    // once, e.g. prefetching an adjacent compressed page, and that nested
    // fault must be handled). But if callback_ (handleFault) faults on a
    // DIFFERENT address every time — e.g. when the originating fault came
    // from inside libc's __dtoa/__Balloc malloc path while formatting a
    // float — the per-page reentrancy guard never matches and the handler
    // recurses without bound until it overflows the signal stack
    // ("Could not determine thread index for stack guard region").
    // Cap the depth: past kMaxFaultDepth nested kernel faults on one thread
    // we stop trying to handle and let the fault chain to the previous
    // disposition, producing a clean crash with a real backtrace instead of
    // a stack-overflow. 2 allows one legitimate nested decompress fault.
    static constexpr int kMaxFaultDepth = 2;

    // arm64 Top Byte Ignore: a data access through a pointer whose top byte
    // is set reaches the same page as the untagged pointer, and macOS reports
    // the fault with the TAGGED address (si_addr / the Mach exception code).
    // Objective-C and other runtimes access memory through such pointers, so
    // a compressed smash page touched that way arrived here as e.g.
    // 0x80000003001aba80, failed the arena check, and the process died with
    // SIGBUS (Firefox Nightly, libobjc lookUpImpOrForward). Strip the tag
    // before classifying. (Linux clears the tag in si_addr unless the handler
    // asks for SA_EXPOSE_TAGBITS; stripping there is a no-op.)
    static uintptr_t stripAddressTag(uintptr_t a) {
#if defined(__aarch64__)
        return a & 0x00FFFFFFFFFFFFFFULL;
#else
        return a;
#endif
    }

    static void signalHandler(int sig, siginfo_t* info, void* ucontext) {
#if defined(__linux__)
        if (sig == SIGSEGV) {
            SnapGuard& sg = snapGuard();
            const uintptr_t fa = stripAddressTag(reinterpret_cast<uintptr_t>(info->si_addr));
            if (sg.active && fa >= sg.lo && fa < sg.hi) {
                sg.active = 0;
                siglongjmp(*sg.jb, 1);  // the reader restores its signal mask
            }
        }
#endif
        int saved_errno = errno;
        // Bounded re-entry guard is LINUX ONLY — see faultDepth() decl for why
        // macOS must not touch TLS in the handler. On macOS depthOk is always
        // true (master's guard-free behavior); the Linux path caps recursion.
#if defined(__linux__)
        int& depth = faultDepth();
        const bool depthOk = depth < kMaxFaultDepth;
#else
        const bool depthOk = true;
#endif
        if (isKernelFault(info) && instance_ && instance_->callback_ && depthOk) {
#if defined(__linux__)
            ++depth;
            struct DepthGuard {
                int& d;
                ~DepthGuard() { --d; }
            } depth_guard{depth};
#endif
            uintptr_t addr = stripAddressTag(reinterpret_cast<uintptr_t>(info->si_addr));
#if defined(__linux__)
            const int prev_sig = g_fault_sig;
            g_fault_sig = sig;
            struct SigRestore { int v; ~SigRestore() { g_fault_sig = v; } } sig_restore{prev_sig};
#endif
            // Classify read vs write for the soft-dirty ROI re-dirty signal.
            // x86-64: bit 1 of the page-fault error code (gregs[REG_ERR]) is the
            // write bit. ucontext_t/REG_ERR come from <csignal> (already
            // included); we deliberately do NOT include <ucontext.h>.
            //
            // LINUX ONLY: touch faultWasWrite() here. On macOS the value is
            // never set meaningfully (the write-bit read below is Linux-x86
            // only) and the lone reader (compressor_thread.h) already treats
            // the unset/-1 case as "write". More importantly, the macOS
            // function-local thread_local carries a lazy-init guard that, when
            // first run INSIDE this signal handler under a live compressor,
            // traps with SIGILL (observed deterministically in macOS CI:
            // bench_sqlite dies in the fault/decompress phase). Not touching
            // the TLS in the handler on macOS avoids that guard entirely; the
            // compressor thread inits it lazily (safely, not in a handler) on
            // its first read.
#if defined(__linux__)
            faultWasWrite() = -1;
#if defined(__x86_64__) && defined(REG_ERR)
            if (ucontext) {
                auto* uc = static_cast<const ucontext_t*>(ucontext);
                faultWasWrite() =
                    (uc->uc_mcontext.gregs[REG_ERR] & 0x2) ? 1 : 0;
            }
#elif defined(__aarch64__)
            // arm64: the kernel appends an esr_context record to the signal
            // frame's __reserved area for data aborts. For a data abort
            // (ESR.EC 0x24 lower EL / 0x25 same EL), ESR.WnR (bit 6) is the
            // write bit. Without this every arm64 fault read as "write".
            if (ucontext) {
                auto* uc = static_cast<const ucontext_t*>(ucontext);
                faultWasWrite() = aarch64FaultIsWrite(uc->uc_mcontext.__reserved,
                                                      sizeof(uc->uc_mcontext.__reserved));
            }
#endif
#else
            (void)ucontext;
#endif
            if (instance_->callback_(addr, instance_->callback_ctx_)) {
                errno = saved_errno;
                return;  // Fault handled, resume execution
            }
        }
        // A syscall-guard probe (sysguard::probeLoad / probeTouch) faulted on
        // memory smash does not own (a bad user pointer, or a page the app
        // itself made read-only): return the probe's failure instead of
        // chaining. Checked only after smash's own handling, so a probe on a
        // compressed smash page is restored like any access. Compares the PC
        // only (async-signal-safe).
        if (smash::sysguard::probeFixup(ucontext)) {
            errno = saved_errno;
            return;
        }
        // Not our fault — chain to previous handler.
        // KNOWN ISSUE on macOS with SpiderMonkey/V8/wasm: those engines
        // install their own SIGBUS handler in a way that, combined with
        // ensureInstalled() re-claiming, can recurse smash → engine →
        // smash. The clean fix is task-level Mach exception ports
        // instead of POSIX signal handlers. Tracked in FIREFOX_PLAN.md.
        const struct sigaction* old = (sig == SIGSEGV)
            ? &instance_->old_sigsegv_ : &instance_->old_sigbus_;
        const ChainKind kind = chainKind(*old);

        // SMASH_SIGTRACE=1 — async-signal-safe one-line trace per chain.
        // Flag cached at install time; getenv() here would not be
        // async-signal-safe (see sigtrace_enabled_ declaration).
        if (sigtrace_enabled_) {
            static const char* const kNames[] = {"SIG_DFL", "SIG_IGN", "SA_SIGINFO", "OTHER"};
            char buf[160];
            int n = smash::safe_snprintf(buf, sizeof(buf),
                "[smash sig] sig=%d si_code=%d si_addr=%p chain_kind=%s flags=0x%x\n",
                sig, info->si_code, info->si_addr, kNames[kind],
                (unsigned)old->sa_flags);
            if (n > 0) (void)!write(2, buf, (size_t)n);
        }

        // Declining never changes the process-wide disposition while the
        // process keeps running. Other threads keep taking smash faults
        // concurrently (Phase 3 arms thousands of pages at once); the
        // moment SIGSEGV/SIGBUS is SIG_DFL, the next one of those kills the
        // process from an innocent thread. Firefox (macOS) died that way
        // twice: a libobjc thread's tagged-pointer fault was declined, it
        // was inside sigaction(SIG_DFL)/raise(), and the crash report blamed
        // a WebRender/Timer thread writing a Phase-3 PROT_READ page, with no
        // smash frame. So: an app handler is called on the faulting thread
        // only; the default action is taken by the faulting thread only
        // (dieOfFault); the disposition is reset solely on the way out of a
        // terminating process, and on macOS only after every other thread
        // is suspended (terminateWithSignal).
        //
        // User-synthesized SIGSEGV/SIGBUS (raise/kill/pthread_kill; no
        // faulting instruction to re-execute): deliver the original
        // disposition's action directly. The old code restored the old
        // sigaction process-wide and latched shutting_down_ even when the
        // old disposition was an app handler that returned, which
        // uninstalled smash for good: every later smash fault then went to
        // the app's handler or SIG_DFL.
        if (!isKernelFault(info)) {
            switch (kind) {
            case kChainInfo: enterChainedMask(old, ucontext); old->sa_sigaction(sig, info, ucontext); break;
            case kChainPlain: enterChainedMask(old, ucontext); old->sa_handler(sig); break;
            case kChainIgn: break;  // ignored, as it would have been without smash
            case kChainDfl: terminateWithSignal(sig);  // the sender asked for termination
            }
            errno = saved_errno;
            return;
        }

        // SMASH_DUMP_CRASH_BT=1 — dump a backtrace before terminating.
        // Useful for diagnosing real segfaults that smash didn't handle
        // (e.g. compiler crashes in app code under full smash mode).
        // Only fires for kernel-fault SIGSEGV/SIGBUS that chain to
        // SIG_DFL — i.e. the process is about to die anyway.
        // Flag cached at install time (getenv() is not async-signal-safe).
        bool want_bt = dump_crash_bt_enabled_ &&
                       isKernelFault(info) &&
                       kind == kChainDfl;
        if (want_bt) {
            // Portable thread id: SYS_gettid is Linux-only; macOS uses
            // pthread_threadid_np. Diagnostic-only.
#if defined(__linux__)
            long tid = syscall(SYS_gettid);
#elif defined(__APPLE__)
            uint64_t tid64 = 0; pthread_threadid_np(nullptr, &tid64);
            long tid = static_cast<long>(tid64);
#else
            long tid = 0;
#endif
            char hdr[160];
            int n = smash::safe_snprintf(hdr, sizeof(hdr),
                "[smash crash] pid=%d tid=%ld sig=%d si_code=%d si_addr=%p\n",
                (int)getpid(), tid,
                sig, info->si_code, info->si_addr);
            if (n > 0) (void)!write(2, hdr, (size_t)n);
            void* frames[64];
            int nframes = backtrace(frames, 64);
            backtrace_symbols_fd(frames, nframes, 2);
        }

        switch (kind) {
        case kChainInfo: enterChainedMask(old, ucontext); old->sa_sigaction(sig, info, ucontext); break;
        case kChainPlain: enterChainedMask(old, ucontext); old->sa_handler(sig); break;
        // SIG_IGN on a synchronous fault would re-execute the faulting
        // instruction forever; the kernel kills in that case too.
        case kChainIgn:
        case kChainDfl: dieOfFault(sig, info, ucontext); break;
        }
        errno = saved_errno;
    }

    // What the saved disposition does. The handler value decides, not
    // SA_SIGINFO: on macOS a disposition reset to SIG_DFL by exec() keeps
    // reporting SA_SIGINFO|SA_NODEFER in sa_flags (measured: parent installs
    // an SA_SIGINFO SIGSEGV handler, child execs, sigaction() reads
    // {SIG_DFL, 0x50}; Linux clears the flags). A smash process spawned by
    // another one (Firefox content processes, any smash test harness) saved
    // that, called sa_sigaction == nullptr on every declined fault, faulted
    // at pc 0, recursed until the stack overflowed and died of SIGILL.
    enum ChainKind { kChainDfl, kChainIgn, kChainInfo, kChainPlain };
    static ChainKind chainKind(const struct sigaction& a) {
        if (a.sa_handler == SIG_DFL) return kChainDfl;
        if (a.sa_handler == SIG_IGN) return kChainIgn;
        return (a.sa_flags & SA_SIGINFO) ? kChainInfo : kChainPlain;
    }

    // Take the default action of a declined synchronous fault on the
    // faulting thread only.
    //
    // Linux: return with `sig` added to the interrupted context's signal
    // mask. The faulting instruction re-executes, faults again with the
    // signal blocked, and the kernel (force_sig_fault) delivers it with the
    // default action right there: SIGSEGV/SIGBUS + core at the ORIGINAL pc
    // and address, on this thread, with no user-space instruction executed
    // under a changed disposition. Only for si_codes whose fault re-executes;
    // the rest (asynchronous MTE / memory-error reports, SI_KERNEL, which
    // also covers a failed sigreturn) keep terminateWithSignal.
    //
    // macOS: XNU leaves a blocked synchronous fault signal pending and the
    // thread spins, so masking does not work there; terminateWithSignal
    // suspends every other thread first instead.
    static void dieOfFault(int sig, siginfo_t* info, void* ucontext) {
#if defined(__linux__)
        const int c = info->si_code;
        const bool refaults = ucontext &&
            ((sig == SIGSEGV && (c == SEGV_MAPERR || c == SEGV_ACCERR)) ||
             (sig == SIGBUS && (c == BUS_ADRALN || c == BUS_ADRERR || c == BUS_OBJERR)));
        if (refaults) {
            sigaddset(&static_cast<ucontext_t*>(ucontext)->uc_sigmask, sig);
            return;
        }
#else
        (void)info;
        (void)ucontext;
#endif
        terminateWithSignal(sig);
    }

    // Terminate the process with `sig`'s default action. This is the one
    // place the process-wide disposition is reset, and the process does not
    // survive it. shutting_down_ stops ensureInstalled() re-arming our
    // handler between the reset and the delivery.
    //
    // macOS: suspend every other thread first (task_threads/thread_suspend,
    // repeated until no new thread shows up), so no other thread can fault
    // under SIG_DFL and be reported as the crashing one. raise() reaches
    // pthread_kill's self fast path (no pthread list lock, which a suspended
    // thread might hold).
    [[noreturn]] static void terminateWithSignal(int sig) {
        shutting_down_.store(true, std::memory_order_release);
#ifdef __APPLE__
        suspendOtherThreads();
#endif
        struct sigaction dfl{};
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        sigaction(sig, &dfl, nullptr);
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, sig);
        pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
        raise(sig);
        _exit(128 + sig);  // not reached
    }

#ifdef __APPLE__
    static void suspendOtherThreads() {
        const mach_port_t self = mach_thread_self();
        thread_act_array_t threads = nullptr;
        mach_msg_type_number_t n = 0;
        for (int pass = 0; pass < 8; ++pass) {
            if (task_threads(mach_task_self(), &threads, &n) != KERN_SUCCESS) return;
            int newly = 0;
            for (mach_msg_type_number_t i = 0; i < n; ++i) {
                if (threads[i] == self) continue;
                // A thread already suspended by an earlier pass reports a
                // nonzero suspend count; suspend only the others.
                struct thread_basic_info tbi;
                mach_msg_type_number_t cnt = THREAD_BASIC_INFO_COUNT;
                if (thread_info(threads[i], THREAD_BASIC_INFO,
                                reinterpret_cast<thread_info_t>(&tbi), &cnt) == KERN_SUCCESS &&
                    tbi.suspend_count > 0)
                    continue;
                if (thread_suspend(threads[i]) == KERN_SUCCESS) ++newly;
            }
            // Ports and arrays are reclaimed with the process.
            if (newly == 0) break;
        }
        // thread_suspend does not wait. A thread still running in the
        // kernel may be converting its own fault (a smash fault) into a
        // signal; if it gets to deliver that after the reset to SIG_DFL, it
        // dies first and is reported as the crashing thread (measured: about
        // 1 child in 150 in fault_decline_test under load). Wait (bounded,
        // ~50 ms) until no other thread is still running: then any such
        // signal was delivered to smash's handler, which never runs again.
        for (int spin = 0; spin < 500; ++spin) {
            bool running = false;
            for (mach_msg_type_number_t i = 0; i < n && !running; ++i) {
                if (threads[i] == self) continue;
                struct thread_basic_info tbi;
                mach_msg_type_number_t cnt = THREAD_BASIC_INFO_COUNT;
                if (thread_info(threads[i], THREAD_BASIC_INFO,
                                reinterpret_cast<thread_info_t>(&tbi), &cnt) == KERN_SUCCESS &&
                    tbi.run_state == TH_STATE_RUNNING)
                    running = true;
            }
            if (!running) return;
            struct timespec ts{0, 100 * 1000};
            nanosleep(&ts, nullptr);
        }
    }
#endif

#ifdef __APPLE__
    // Layout copied from /usr/include/mach/mach_exc.defs (the
    // exception_raise routine the kernel uses to deliver
    // EXC_BAD_ACCESS to a task-level exception port). Same shape
    // SpiderMonkey uses in WasmSignalHandlers.cpp:605.
#pragma pack(push, 4)
    struct ExceptionRaiseRequest {
        mach_msg_header_t Head;
        mach_msg_body_t msgh_body;
        mach_msg_port_descriptor_t thread;
        mach_msg_port_descriptor_t task;
        NDR_record_t NDR;
        exception_type_t exception;
        mach_msg_type_number_t codeCnt;
        int64_t code[2];
    };
    struct ExceptionRaiseRequestWithTrailer {
        ExceptionRaiseRequest body;
        mach_msg_trailer_t trailer;
    };
    struct ExceptionRaiseReply {
        mach_msg_header_t Head;
        NDR_record_t NDR;
        kern_return_t RetCode;
    };
#pragma pack(pop)

    static void* machHandlerThreadEntry(void* arg) {
        auto* self = static_cast<FaultHandler*>(arg);
        // Standard reply id is request.msgh_id + 100 per mach_exc.defs.
        for (;;) {
            ExceptionRaiseRequestWithTrailer req;
            kern_return_t kr = mach_msg(&req.body.Head, MACH_RCV_MSG, 0,
                                        sizeof(req), self->mach_exc_port_,
                                        MACH_MSG_TIMEOUT_NONE,
                                        MACH_PORT_NULL);
            if (kr != KERN_SUCCESS) continue;

            // For EXC_BAD_ACCESS with MACH_EXCEPTION_CODES:
            //   code[0] = subcode (KERN_INVALID_ADDRESS, KERN_PROTECTION_FAILURE)
            //   code[1] = faulting address
            bool handled = false;
            if (req.body.exception == EXC_BAD_ACCESS &&
                req.body.codeCnt >= 2 && self->callback_) {
                uintptr_t addr =
                    stripAddressTag(static_cast<uintptr_t>(req.body.code[1]));
                handled = self->callback_(addr, self->callback_ctx_);
            }
            // Optional one-line stderr trace per exception, for tuning.
            // SMASH_MACH_TRACE=1 to enable. Async-signal-safe ish (not
            // strictly, but this thread isn't inside a signal handler).
            static const bool trace = []{
                const char* v = std::getenv("SMASH_MACH_TRACE");
                return v && v[0] == '1';
            }();
            if (trace) {
                char buf[128];
                int n = smash::safe_snprintf(buf, sizeof(buf),
                    "[smash mach] exc=%d code=[%llx,%llx] handled=%d\n",
                    req.body.exception,
                    (unsigned long long)req.body.code[0],
                    (unsigned long long)(req.body.codeCnt >= 2 ? req.body.code[1] : 0),
                    handled);
                if (n > 0) write(2, buf, (size_t)n);
            }

            ExceptionRaiseReply reply;
            reply.Head.msgh_bits = MACH_MSGH_BITS(
                MACH_MSGH_BITS_REMOTE(req.body.Head.msgh_bits), 0);
            reply.Head.msgh_size = sizeof(reply);
            reply.Head.msgh_remote_port = req.body.Head.msgh_remote_port;
            reply.Head.msgh_local_port = MACH_PORT_NULL;
            reply.Head.msgh_id = req.body.Head.msgh_id + 100;
            reply.NDR = NDR_record;
            // KERN_SUCCESS  → resume faulting thread (we fixed the page)
            // KERN_FAILURE  → kernel falls back to host (= POSIX signal),
            //                 so any installed signal handler still gets
            //                 a chance.
            reply.RetCode = handled ? KERN_SUCCESS : KERN_FAILURE;
            mach_msg(&reply.Head, MACH_SEND_MSG, sizeof(reply), 0,
                     MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
                     MACH_PORT_NULL);
        }
        return nullptr;
    }

    bool startMach() {
        kern_return_t kr;
        kr = mach_port_allocate(mach_task_self(),
                                MACH_PORT_RIGHT_RECEIVE,
                                &mach_exc_port_);
        if (kr != KERN_SUCCESS) return false;

        kr = mach_port_insert_right(mach_task_self(), mach_exc_port_,
                                    mach_exc_port_,
                                    MACH_MSG_TYPE_MAKE_SEND);
        if (kr != KERN_SUCCESS) {
            mach_port_destroy(mach_task_self(), mach_exc_port_);
            mach_exc_port_ = MACH_PORT_NULL;
            return false;
        }

        // Spawn the listener BEFORE registering the port; the kernel
        // could deliver an exception immediately afterwards.
        if (pthread_create(&mach_handler_thread_, nullptr,
                           machHandlerThreadEntry, this) != 0) {
            mach_port_destroy(mach_task_self(), mach_exc_port_);
            mach_exc_port_ = MACH_PORT_NULL;
            return false;
        }

        kr = task_set_exception_ports(
            mach_task_self(),
            EXC_MASK_BAD_ACCESS,
            mach_exc_port_,
            EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES,
            THREAD_STATE_NONE);
        if (kr != KERN_SUCCESS) {
            // Listener thread is still spinning on mach_msg from a port
            // we haven't registered — it'll just block forever. Leave
            // it; we're doomed anyway since fault interception is what
            // the whole library exists to do.
            return false;
        }
        mach_mode_ = true;
        return true;
    }
#endif // __APPLE__

public:
    bool start(FaultCallback cb, void* ctx) {
        callback_ = cb;
        callback_ctx_ = ctx;
        instance_ = this;

        // Cache signal-handler env flags ONCE here, before the handler can
        // ever run. signalHandler() must not call getenv() (not
        // async-signal-safe; recurses under SA_NODEFER — see flag decls).
        const char* st = std::getenv("SMASH_SIGTRACE");
        sigtrace_enabled_ = st && st[0] == '1';
        const char* bt = std::getenv("SMASH_DUMP_CRASH_BT");
        dump_crash_bt_enabled_ = bt && bt[0] == '1';
        const char* fm = std::getenv("SMASH_FAULT_MASK");
        fault_mask_enabled_ = !(fm && fm[0] == '0');

#ifdef __APPLE__
        const char* mach_env = std::getenv("SMASH_USE_MACH_EXCEPTIONS");
        if (mach_env && mach_env[0] == '1') {
            if (startMach()) {
                running_.store(true);
                return true;
            }
            // Fall through to signals if Mach setup failed.
        }
#endif

        struct sigaction sa{};
        sa.sa_sigaction = signalHandler;
        sa.sa_flags = SA_SIGINFO | SA_NODEFER | (altStackWanted() ? SA_ONSTACK : 0);
        handlerMask(&sa.sa_mask);

        // A fork child restarting its compressor calls start() again with
        // our handler still installed (inherited): keep the saved previous
        // handlers, or a non-smash fault would chain back into this handler.
        struct sigaction prev{};
        sigaction(SIGSEGV, &sa, &prev);
        if (prev.sa_sigaction != signalHandler) old_sigsegv_ = prev;
        sigaction(SIGBUS, &sa, &prev);
        if (prev.sa_sigaction != signalHandler) old_sigbus_ = prev;
        running_.store(true);
        return true;
    }

    void stop() {
        if (!running_.load()) return;
#ifdef __APPLE__
        if (mach_mode_) {
            // Releasing the task exception port and the listener thread
            // cleanly is fiddly; for our use case stop() only fires at
            // process teardown so the kernel reaps both. Just mark down.
            running_.store(false);
            instance_ = nullptr;
            return;
        }
#endif
        sigaction(SIGSEGV, &old_sigsegv_, nullptr);
        sigaction(SIGBUS, &old_sigbus_, nullptr);
        running_.store(false);
        instance_ = nullptr;
    }

    // Idempotent, thread-safe entry point for "make sure the signal
    // handlers are still ours." Safe to call from any thread at any
    // time; no-op if start() hasn't been called yet.
    static void ensureInstalledIfRunning() {
        if (instance_) instance_->ensureInstalled();
    }

    // For the syscall guard's probe loads (sysguard::Guard::load): re-claim
    // SIGSEGV now if the app replaced smash's handler, and say whether the
    // handler the kernel will run for a SIGSEGV is smash's. Not from a
    // signal handler.
    static bool ensureOwnedSegv() {
        if (!instance_ || !instance_->running_.load(std::memory_order_relaxed)) return false;
#ifdef __APPLE__
        if (instance_->mach_mode_) return false;  // faults go to the exception port, not a handler
#endif
        instance_->ensureInstalled();
        struct sigaction cur{};
        if (sigaction(SIGSEGV, nullptr, &cur) != 0) return false;
        return (cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == signalHandler;
    }

    // Check if our signal handlers are still installed; reinstall if
    // overwritten. Called periodically from CompressorThread::tick().
    // We deliberately reinstall **only SIGSEGV**, not SIGBUS — unless
    // deferred-reclaim mode is active. macOS delivers SIGBUS for
    // KERN_PROTECTION_FAILURE on anonymous pages. SpiderMonkey installs
    // its own SIGBUS handler with proper chaining, so re-installing SIGBUS
    // would invert that chain. But for MongoDB (deferred-reclaim target),
    // MongoDB's SIGBUS handler does NOT chain — it aborts. So we must
    // reclaim SIGBUS to handle page faults from PROT_NONE pages.
    void ensureInstalled() {
        if (!running_.load(std::memory_order_relaxed)) return;
        // Don't fight the chained termination path. signalHandler sets
        // this when it's restored SIG_DFL (or another disposition) and
        // is on its way out via raise(); reinstalling our handler here
        // would race the kernel's pending delivery and loop.
        if (shutting_down_.load(std::memory_order_acquire)) return;
#ifdef __APPLE__
        if (mach_mode_) return;
#endif

        struct sigaction current{};
        sigaction(SIGSEGV, nullptr, &current);
        bool need_reinstall = (current.sa_sigaction != signalHandler);

#ifdef __APPLE__
        const bool want_bus = isDeferredReclaimMode();
#else
        // userfaultfd mode delivers smash's faults as SIGBUS; an app that
        // installs its own SIGBUS handler after us (Redis does, at startup)
        // must not keep it.
        const bool want_bus = uffdFd() >= 0;
#endif
        bool bus_reinstall = false;
        if (want_bus) {
            sigaction(SIGBUS, nullptr, &current);
            bus_reinstall = (current.sa_sigaction != signalHandler);
        }

        if (!need_reinstall && !bus_reinstall) return;

        struct sigaction sa{};
        sa.sa_sigaction = signalHandler;
        sa.sa_flags = SA_SIGINFO | SA_NODEFER | (altStackWanted() ? SA_ONSTACK : 0);
        handlerMask(&sa.sa_mask);
        if (need_reinstall) sigaction(SIGSEGV, &sa, &old_sigsegv_);
        if (bus_reinstall) sigaction(SIGBUS, &sa, &old_sigbus_);
    }

    ~FaultHandler() { stop(); }
};

inline FaultHandler* FaultHandler::instance_ = nullptr;

#else

// Windows / other: stub
class FaultHandler {
public:
    bool start(FaultCallback, void*) { return false; }
    void stop() {}
};

#endif

} // namespace smash::vm
