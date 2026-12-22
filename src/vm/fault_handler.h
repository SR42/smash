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
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include <execinfo.h>
#include <cstring>
#if defined(__linux__)
#include <dlfcn.h>
#include <pthread.h>
#endif
#ifdef __linux__
#include <sys/syscall.h>
#include <sys/mman.h>
#endif
#include "smash/config.h"
#include "../util/safe_printf.h"  // signal-handler-safe snprintf
#include "../util/raw_syscall.h"

#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/exception_types.h>
#include <mach/task.h>
#include <pthread.h>
#endif

namespace smash::vm {

// Callback type: receives faulting address, returns true if handled.
using FaultCallback = bool(*)(uintptr_t fault_addr, void* context);

// Read-vs-write classification of the in-flight fault, for the decompress
// callback (soft-dirty ROI). signalHandler sets it on the faulting thread just
// before calling the callback, so a thread_local is race-free across concurrent
// faults. 1 = write, 0 = read, -1 = unknown (Mach path, or an abort we cannot
// classify). NOTE: we rely on REG_ERR/ucontext_t already being visible via
// <csignal> — do NOT add <ucontext.h> or <asm/sigcontext.h>, which conflict
// with the signal includes on glibc and corrupt the handler's ucontext view
// (caused a teardown SIGSEGV/SIGBUS).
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
//     classification below is guarded on __linux__, so on Apple silicon
//     faultWasWrite is only ever -1 and the default-model lazy init is not
//     exercised the way Linux's recursive case is.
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

// Decode the read/write classification of an aarch64 data abort from the
// signal frame's __reserved area. Returns 1 = write, 0 = read, -1 = unknown.
//
// The kernel appends an esr_context record ({u32 magic, u32 size, u64 esr},
// magic == ESR_MAGIC) to the chain of _aarch64_ctx records that lives in
// sigcontext::__reserved, right after the fpsimd record. ESR_EL1 bit 6 (WnR)
// is the write-not-read bit. We walk the chain by hand rather than including
// <asm/sigcontext.h>: the note on faultWasWrite() above applies — the kernel
// and glibc signal headers conflict here, and pulling either in corrupts the
// handler's ucontext view.
//
// Split out as a pure function over bytes (no arch-specific types) so it is
// testable on any host — see tests/test_esr_write_bit.cpp, which feeds it
// synthetic frames. Async-signal-safe: bounded loop, fixed-size memcpys,
// no allocation.
inline int aarch64EsrWriteBit(const void* reserved, size_t reserved_len) {
    constexpr uint32_t kEsrMagic   = 0x45535201u;  // ESR_MAGIC
    constexpr uint32_t kExtraMagic = 0x45585401u;  // EXTRA_MAGIC
    constexpr size_t kCtxHeaderLen = 8;            // {u32 magic, u32 size}

    if (!reserved) return -1;
    const unsigned char* p = static_cast<const unsigned char*>(reserved);
    const unsigned char* const end = p + reserved_len;

    // The chain is bounded by __reserved (4 KiB), so records are few; the
    // iteration cap is belt-and-braces against a malformed size field that
    // still passes the bounds check.
    for (int guard = 0; guard < 64 && p + kCtxHeaderLen <= end; ++guard) {
        uint32_t magic = 0, size = 0;
        __builtin_memcpy(&magic, p, sizeof(magic));
        __builtin_memcpy(&size, p + 4, sizeof(size));
        // magic == 0 is the end-of-chain terminator. A size that is too small
        // or runs past the buffer means the frame is not what we expect.
        if (magic == 0 || size < kCtxHeaderLen ||
            static_cast<size_t>(size) > static_cast<size_t>(end - p)) {
            return -1;
        }
        if (magic == kEsrMagic) {
            if (size < kCtxHeaderLen + sizeof(uint64_t)) return -1;
            uint64_t esr = 0;
            __builtin_memcpy(&esr, p + kCtxHeaderLen, sizeof(esr));
            // EC is ESR bits 31:26.
            const uint32_t ec = static_cast<uint32_t>((esr >> 26) & 0x3fu);
            if (ec == 0x20 || ec == 0x21) {
                // Instruction abort (lower EL / same EL): an instruction
                // fetch, never a store.
                return 0;
            }
            if (ec == 0x24 || ec == 0x25) {
                // Data abort. WnR (bit 6) is only meaningful when CM (bit 8,
                // "fault from a cache-maintenance or address-translation
                // instruction") is clear — the architecture reports WnR == 1
                // for those regardless of direction, so report unknown rather
                // than a write we did not observe.
                if (esr & (1ull << 8)) return -1;
                return (esr & (1ull << 6)) ? 1 : 0;
            }
            return -1;  // Not an abort we can classify.
        }
        // EXTRA_MAGIC continues the chain in an out-of-line buffer. The
        // kernel emits esr_context before it, so reaching this means there is
        // no ESR record to find.
        if (magic == kExtraMagic) return -1;
        p += size;
    }
    return -1;
}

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

// This thread's alternate signal stack, owned by smash (ensureAltStackForThread),
// and the one the application registered through the interposed sigaltstack(),
// which smash records and reports back but does not install: smash's handler
// runs on smash's stack, the application's chained handler then runs there too.
inline __thread __attribute__((tls_model("initial-exec"))) void* g_altstack_base = nullptr;
inline __thread __attribute__((tls_model("initial-exec"))) void* g_app_altstack_sp = nullptr;
inline __thread __attribute__((tls_model("initial-exec"))) size_t g_app_altstack_size = 0;
inline __thread __attribute__((tls_model("initial-exec"))) int g_app_altstack_flags = SS_DISABLE;
#endif

#if defined(__APPLE__) || defined(__linux__)

// Signal-based fault handler for macOS and Linux.
// Uses SIGSEGV/SIGBUS to detect accesses to protected pages.
class FaultHandler {
    FaultCallback callback_ = nullptr;
    void* callback_ctx_ = nullptr;
    std::atomic<bool> running_{false};

    // ── A handler that chains back to smash's (from upstream #203) ─────────
    // The application is told of smash's handler only if it asks the kernel
    // itself (a raw rt_sigaction; sigaction() and signal() are interposed).
    // It then has smash's as the old handler, and ensureInstalled() takes the
    // signal back with the application's as the one to chain to: a fault
    // neither owns went smash -> application -> smash ... for ever.
    //
    // Each call of an application's handler is recorded: the siginfo it was
    // given and the frame of smash's handler. smash's handler entered with a
    // recorded siginfo from deeper on the stack is inside that call, for the
    // same fault: nobody owns it, and it gets the default action. A siginfo
    // is part of a live signal frame, so its address names the thread and no
    // TLS is needed. A record left by a handler that ended in siglongjmp
    // does no harm: a later signal frame at the same address has smash's
    // frame at the same place too, which is not deeper, and that call takes
    // the record over. With every slot taken a call goes unrecorded, and its
    // cycle unseen, as before.
    static constexpr int kChainSlots = 64;
    struct ChainRecord {
        std::atomic<const void*> info;   // null: free; kClaiming: being filled
        std::atomic<uintptr_t> frame;
    };
    static inline ChainRecord chain_records_[kChainSlots];
    static inline const void* const kClaiming = reinterpret_cast<const void*>(1);
    static bool inChainCycle(const void* info, uintptr_t frame) {
        for (auto& r : chain_records_)
            if (r.info.load(std::memory_order_acquire) == info &&
                frame < r.frame.load(std::memory_order_relaxed))
                return true;
        return false;
    }
    class ChainScope {
        ChainRecord* rec_ = nullptr;
        bool claim(ChainRecord& r, const void* from) {
            if (!r.info.compare_exchange_strong(from, kClaiming, std::memory_order_acq_rel)) return false;
            rec_ = &r;
            return true;
        }
    public:
        ChainScope(const void* info, uintptr_t frame) {
            for (auto& r : chain_records_)   // one left behind at this address first
                if (r.info.load(std::memory_order_acquire) == info && claim(r, info)) break;
            for (int i = 0; !rec_ && i < kChainSlots; ++i)
                if (!chain_records_[i].info.load(std::memory_order_relaxed)) claim(chain_records_[i], nullptr);
            if (!rec_) return;
            rec_->frame.store(frame, std::memory_order_relaxed);
            rec_->info.store(info, std::memory_order_release);
        }
        ~ChainScope() {
            if (rec_) rec_->info.store(nullptr, std::memory_order_release);
        }
        ChainScope(const ChainScope&) = delete;
        ChainScope& operator=(const ChainScope&) = delete;
    };

    // The handler a fault smash does not resolve is passed on to, per signal
    // ([0] SIGSEGV, [1] SIGBUS): whatever was installed before smash, or what
    // the application has installed since through sigaction()/signal(),
    // which smash interposes (see interposedSigaction). The application
    // writes it from any thread while the signal handler may be reading it,
    // so it is a seqlock: writers serialise on chain_lock_ and bump `seq`
    // around the copy; the handler retries a read that raced a write. A
    // writer only ever touches smash's own memory while holding the lock, so
    // it cannot fault there and deadlock against the handler.
    struct Chain {
        std::atomic<uint32_t> seq{0};
        struct sigaction act{};
    };
    Chain chain_[2];
    static inline std::atomic_flag chain_lock_ = ATOMIC_FLAG_INIT;
    static int chainIndex(int sig) { return sig == SIGBUS ? 1 : 0; }
    void writeChain(int sig, const struct sigaction& a) {
        Chain& c = chain_[chainIndex(sig)];
        while (chain_lock_.test_and_set(std::memory_order_acquire)) {}
        const uint32_t s0 = c.seq.load(std::memory_order_relaxed);
        c.seq.store(s0 + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        std::memcpy(&c.act, &a, sizeof(a));
        c.seq.store(s0 + 2, std::memory_order_release);
        chain_lock_.clear(std::memory_order_release);
    }
    struct sigaction readChain(int sig) const {
        const Chain& c = chain_[chainIndex(sig)];
        struct sigaction out;
        for (;;) {
            const uint32_t s0 = c.seq.load(std::memory_order_acquire);
            if (s0 & 1) continue;
            std::memcpy(&out, &c.act, sizeof(out));
            std::atomic_thread_fence(std::memory_order_acquire);
            if (c.seq.load(std::memory_order_relaxed) == s0) return out;
        }
    }

    // libc's own sigaction. smash exports sigaction() (and signal() and
    // friends) on Linux, so a plain call from smash's code would land in its
    // own wrapper; installing and restoring the kernel's handler must go
    // straight to libc. Resolved in start(), before any signal can arrive,
    // so the signal handler only reads the pointer.
    using SigactionFn = int (*)(int, const struct sigaction*, struct sigaction*);
    static inline SigactionFn real_sigaction_ = nullptr;
    static int sysSigaction(int sig, const struct sigaction* act, struct sigaction* oldact) {
#if defined(__linux__)
        if (!real_sigaction_)
            real_sigaction_ = reinterpret_cast<SigactionFn>(dlsym(RTLD_NEXT, "sigaction"));
        if (real_sigaction_) return real_sigaction_(sig, act, oldact);
#endif
        return ::sigaction(sig, act, oldact);
    }
    // SMASH_NO_SIGACTION_WRAP=1: the application's sigaction()/signal() go
    // to libc untouched and smash re-claims its handler on compressor ticks
    // only (the behaviour before the interposition).
    static inline bool sigaction_wrap_disabled_ = false;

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

public:
    // Set by SmashHeap. Fills `buf` with a short description of `addr` (arena
    // page and state, smash metadata, tracked external page, foreign memory).
    // Must be async-signal-safe: it runs in a signal handler, in a process
    // that is about to die.
    static inline void (*describe_hook_)(const void* addr, char* buf, size_t len) = nullptr;
private:
    static inline bool dump_crash_bt_enabled_ = false;

    // Detect signals that were synthesized by user-space (raise(),
    // pthread_kill(), kill(), tgkill()) rather than from a real memory
    // fault. For these, info->si_code is non-positive (SI_USER=0,
    // SI_TKILL=-6, SI_QUEUE=-1, etc.) and info->si_addr is not a real
    // faulting address. POSIX guarantees positive si_code values are
    // kernel-synchronous fault sources (SEGV_MAPERR=1, SEGV_ACCERR=2,
    // BUS_ADRALN, etc.).
    //
    // For user-synthesized SIGSEGV/SIGBUS the correct chain action is
    // "act as if smash hadn't installed a handler at all": the saved
    // disposition's action, taken here (signalHandler). There is no
    // faulting instruction to run again, so returning without acting
    // would drop the signal.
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

    // arm64 Top Byte Ignore (from upstream #158): a data access through a
    // pointer whose top byte is set reaches the same page as the untagged
    // pointer, and macOS reports the fault with the TAGGED address (si_addr /
    // the Mach exception code). Objective-C and other runtimes access memory
    // through such pointers, so a compressed smash page touched that way
    // arrived here as e.g. 0x80000003001aba80, failed the arena check, and
    // the process died with SIGBUS (Firefox Nightly, libobjc
    // lookUpImpOrForward). Strip the tag before classifying. Linux clears
    // the tag in si_addr unless the handler asks for SA_EXPOSE_TAGBITS
    // (5.11), which smash's does not, so there the mask changes nothing;
    // libsmash_testhooks can ask for it (SMASH_TEST_EXPOSE_TAGBITS=1), which
    // is how test_tagged_fault meets a tagged address on Linux.
    static uintptr_t stripAddressTag(uintptr_t a) {
#if defined(__aarch64__)
        return a & 0x00FFFFFFFFFFFFFFULL;
#else
        return a;
#endif
    }
#ifdef SMASH_TEST_HOOKS
    // The disposition is the process's, so these are too. Flags added to
    // smash's own installs, and the kernel faults that arrived with a tag.
    static inline int test_extra_sa_flags_ = 0;
    static inline std::atomic<uint64_t> test_tagged_faults_{0};
public:
    static uint64_t testTaggedFaults() { return test_tagged_faults_.load(std::memory_order_relaxed); }
private:
#endif

    static void signalHandler(int sig, siginfo_t* info, void* ucontext) {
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
#ifdef SMASH_TEST_HOOKS
            if (addr != reinterpret_cast<uintptr_t>(info->si_addr))
                test_tagged_faults_.fetch_add(1, std::memory_order_relaxed);
#endif
            // Classify read vs write for the soft-dirty ROI re-dirty signal.
            // x86-64: bit 1 of the page-fault error code (gregs[REG_ERR]) is the
            // write bit. aarch64: bit 6 (WnR) of ESR_EL1, which the kernel
            // passes in an esr_context record inside the signal frame — see
            // aarch64EsrWriteBit(). Both reach it through the ucontext_t that
            // <csignal> already gives us; we deliberately do NOT include
            // <ucontext.h> or <asm/sigcontext.h>.
            //
            // LINUX ONLY: touch faultWasWrite() here. On macOS the value is
            // never set meaningfully (the classification is guarded on
            // __linux__) and the lone reader (compressor_thread.h) already
            // treats the unset/-1 case as "write". More importantly, the macOS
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
            // aarch64: the write bit lives in ESR_EL1 (bit 6, WnR), which the
            // kernel hands us in an esr_context record inside the signal
            // frame's __reserved area. Without this the value stayed -1 on
            // every aarch64 fault and the sole reader
            // (compressor_thread.h's soft-dirty ROI re-dirty signal) counted
            // every decompress fault as a write — safe, but blind: a
            // read-faulting page would have kept its blob and should not have
            // been scored as churn. sigcontext::__reserved is reachable
            // through the ucontext_t that <csignal> already gives us, so no
            // extra header is needed.
            if (ucontext) {
                auto* uc = static_cast<const ucontext_t*>(ucontext);
                faultWasWrite() =
                    aarch64EsrWriteBit(&uc->uc_mcontext.__reserved,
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
        // Not our fault — chain to previous handler.
        // KNOWN ISSUE on macOS with SpiderMonkey/V8/wasm: those engines
        // install their own SIGBUS handler in a way that, combined with
        // ensureInstalled() re-claiming, can recurse smash → engine →
        // smash (ended since 2026-12-22, see ChainScope: the fault gets the
        // default action). The clean fix is task-level Mach exception ports
        // instead of POSIX signal handlers. Tracked in FIREFOX_PLAN.md.
        struct sigaction chained = instance_->readChain(sig);
        struct sigaction* old = &chained;
        // Entered from inside the application's handler for this very fault:
        // it chained back to us, and calling it again would not end.
        const uintptr_t frame = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
        if (inChainCycle(info, frame)) chained.sa_handler = SIG_DFL;

        // SMASH_SIGTRACE=1 — async-signal-safe one-line trace per chain.
        // Flag cached at install time; getenv() here would not be
        // async-signal-safe (see sigtrace_enabled_ declaration).
        if (sigtrace_enabled_) {
            char buf[480];
            const char* kind = "?";
            if (old->sa_handler == SIG_DFL) kind = "SIG_DFL";
            else if (old->sa_handler == SIG_IGN) kind = "SIG_IGN";
            else if (old->sa_flags & SA_SIGINFO) kind = "SA_SIGINFO";
            else kind = "OTHER";
            // What smash thinks the address is, as the fatal line says: the
            // one thing needed when the application's own handler takes the
            // fault next and smash's fatal line never prints.
            char what[288];
            what[0] = '\0';
            if (describe_hook_) describe_hook_(info->si_addr, what, sizeof(what));
            int n = smash::safe_snprintf(buf, sizeof(buf),
                "[smash sig] sig=%d si_code=%d si_addr=%p chain_kind=%s flags=0x%x %s\n",
                sig, info->si_code, info->si_addr, kind,
                (unsigned)old->sa_flags, what[0] ? what : "address not classified");
            if (n > 0) (void)!write(2, buf, (size_t)n);
        }

        // A fault smash did not handle, with SIG_DFL behind us, kills the
        // process. Say so: an application whose only symptom is "it died with
        // no message" cannot tell a smash bug from its own, and the faulting
        // address plus what smash thinks that address is settles it.
        if (old->sa_handler == SIG_DFL) {
            char what[288];
            what[0] = '\0';
            if (describe_hook_) describe_hook_(info->si_addr, what, sizeof(what));
            char buf[448];
            const int n = smash::safe_snprintf(buf, sizeof(buf),
                "[smash FATAL] unhandled sig=%d si_code=%d at addr=%p — the process is "
                "about to die. %s\n",
                sig, info->si_code, info->si_addr,
                what[0] ? what : "address not classified");
            if (n > 0) (void)!write(2, buf, static_cast<size_t>(n));
        }

        // Declining never changes the process-wide disposition while the
        // process goes on (from upstream #166). Other threads keep taking
        // smash faults, and the moment SIGSEGV is SIG_DFL, or the
        // application's handler, the next of those kills the process from a
        // thread that did nothing wrong, or lands in a handler that knows
        // nothing of it. So the application's handler is called on this
        // thread; the default action is taken by this thread (dieOfFault);
        // and the disposition is reset only on the way out of a process
        // that does not survive it (terminateWithSignal).
        //
        // A signal a thread sent (raise, kill, pthread_kill): no instruction
        // faults again, so the saved disposition's action is taken here. It
        // used to be installed for the whole process, with shutting_down_
        // set, and the signal raised again: where it was a handler that
        // returned, smash's handler was gone for good, and every later
        // fault on a compressed page went to the application
        // (test_fault_decline_chain).
        if (!isKernelFault(info)) {
            if (old->sa_handler == SIG_DFL) terminateWithSignal(sig);   // what the sender asked for
            if (old->sa_handler != SIG_IGN) callAppHandler(old, sig, info, ucontext, frame);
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
                       old->sa_handler == SIG_DFL;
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

        // SIG_DFL and SIG_IGN are decided by the handler value alone, as the
        // kernel does: sa_handler and sa_sigaction share storage, and a
        // one-shot SA_SIGINFO handler reads back SIG_DFL with SA_SIGINFO
        // still set once it has fired.
        if (old->sa_handler == SIG_DFL || old->sa_handler == SIG_IGN) {
            // SIG_IGN on a synchronous fault would run the faulting
            // instruction for ever; the kernel kills in that case too.
            dieOfFault(sig, info, ucontext);
        } else {
            callAppHandler(old, sig, info, ucontext, frame);
        }
        errno = saved_errno;
    }

    // The application's handler, run as the kernel would have run it:
    // with its sa_mask (plus the signal itself unless SA_NODEFER)
    // blocked, and reset to SIG_DFL first if it asked for SA_RESETHAND
    // (only the handler, as the kernel resets it; the flags stay).
    static void callAppHandler(const struct sigaction* old, int sig, siginfo_t* info, void* ucontext,
                               uintptr_t frame) {
        ChainScope scope(info, frame);
        if (old->sa_flags & SA_RESETHAND) {
            struct sigaction reset = *old;
            reset.sa_handler = SIG_DFL;
            instance_->writeChain(sig, reset);
        }
        sigset_t block = old->sa_mask, prev;
        if (!(old->sa_flags & SA_NODEFER)) sigaddset(&block, sig);
        pthread_sigmask(SIG_BLOCK, &block, &prev);
        if (old->sa_flags & SA_SIGINFO) old->sa_sigaction(sig, info, ucontext);
        else old->sa_handler(sig);
        pthread_sigmask(SIG_SETMASK, &prev, nullptr);
    }

    // The default action of a declined synchronous fault, taken by the
    // faulting thread alone (from upstream #166).
    //
    // Linux: return with `sig` added to the interrupted context's mask. The
    // instruction runs again, faults again with the signal blocked, and the
    // kernel takes the default action right there: the signal, and the core,
    // are the fault's own, at its pc and address, on its thread, and no
    // instruction of the process ran under a changed disposition. It was
    // sigaction(SIG_DFL) for the whole process and raise(): a fault another
    // thread took on a compressed page in between killed the process from
    // that thread, and otherwise what killed it was a signal sent by raise,
    // not the fault (test_fault_decline_fatal: one child in six, and all
    // six). Only for the codes whose fault happens again; the others
    // (asynchronous MTE and memory-error reports, SI_KERNEL) keep
    // terminateWithSignal.
    //
    // macOS: a blocked synchronous fault signal stays pending and the thread
    // spins, so terminateWithSignal there (upstream suspends every other
    // thread first; that part is not on this branch).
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

    // Ends the process by `sig`'s default action. The one place the
    // process-wide disposition is reset, and the process does not survive
    // it. shutting_down_ keeps ensureInstalled() from putting smash's
    // handler back between the reset and the delivery.
    [[noreturn]] static void terminateWithSignal(int sig) {
        shutting_down_.store(true, std::memory_order_release);
        struct sigaction dfl{};
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        sysSigaction(sig, &dfl, nullptr);
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, sig);
        pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
        raise(sig);
        _exit(128 + sig);   // not reached
    }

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

        const char* nw = std::getenv("SMASH_NO_SIGACTION_WRAP");
        sigaction_wrap_disabled_ = nw && nw[0] == '1';

        // SA_ONSTACK, on an alternate stack smash gives every thread
        // (ensureAltStackForThread: 256 KiB, mapped lazily, so a few pages
        // resident). Without one, a stack overflow was fatal for every
        // application whose own SIGSEGV handler runs on an alternate stack
        // (JVM, Go, Rust, crash reporters): the kernel had no stack to push
        // smash's frame on, so the handler smash would have chained to never
        // ran. The application's stack is not used, because it is often too
        // small for a handler that decompresses (Rust's is ~8 KiB): its
        // sigaltstack() is interposed, recorded and reported back, and its
        // chained handler runs on smash's stack.
        ensureAltStackForThread();
        struct sigaction sa{};
        sa.sa_sigaction = signalHandler;
        sa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK;
#if defined(SMASH_TEST_HOOKS) && defined(__linux__) && defined(__aarch64__)
        // 0x800: SA_EXPOSE_TAGBITS. A kernel that does not know the flag
        // ignores it, and the test then sees no tagged fault and says so.
        if (const char* tb = std::getenv("SMASH_TEST_EXPOSE_TAGBITS"); tb && tb[0] == '1')
            test_extra_sa_flags_ = 0x800;
        sa.sa_flags |= test_extra_sa_flags_;
#endif
        sigemptyset(&sa.sa_mask);

        // The handler installed before ours becomes the chain target -- unless
        // it is ours already: start() runs again in a fork child (the child
        // restarts the compressor on its first allocation), and recording
        // smash's own handler as the one to pass foreign faults to made every
        // such fault recurse into itself.
        struct sigaction prev{};
        sysSigaction(SIGSEGV, &sa, &prev);
        if (!isOurHandler(prev)) writeChain(SIGSEGV, prev);
        sysSigaction(SIGBUS, &sa, &prev);
        if (!isOurHandler(prev)) writeChain(SIGBUS, prev);
        running_.store(true, std::memory_order_release);
        return true;
    }

    static bool isOurHandler(const struct sigaction& sa) {
        return (sa.sa_flags & SA_SIGINFO) && sa.sa_sigaction == &signalHandler;
    }

#if defined(__linux__)
    static constexpr size_t kAltStackBytes = 256u << 10;

    bool running() const { return running_.load(std::memory_order_acquire); }

    // Give this thread smash's alternate signal stack, once. A stack the
    // application had already registered is recorded (interposedSigaltstack
    // reports it back) and replaced. Raw syscalls throughout: the mapping must
    // not go through smash's mmap wrapper (SMASH_TRACK_EXTERNAL would make a
    // signal stack compressible) and sigaltstack is interposed below.
    static void ensureAltStackForThread() {
        if (g_altstack_base) return;
        stack_t cur{};
        if (syscall(SYS_sigaltstack, nullptr, &cur) == 0 && !(cur.ss_flags & SS_DISABLE)) {
            g_app_altstack_sp = cur.ss_sp;
            g_app_altstack_size = cur.ss_size;
            g_app_altstack_flags = 0;
        }
        void* m = reinterpret_cast<void*>(mapSyscall(SYS_mmap, nullptr, kAltStackBytes,
                                                  PROT_READ | PROT_WRITE,
                                                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
        if (m == MAP_FAILED) return;
        stack_t ss{};
        ss.ss_sp = m;
        ss.ss_size = kAltStackBytes;
        ss.ss_flags = 0;
        if (syscall(SYS_sigaltstack, &ss, nullptr) != 0) {
            mapSyscall(SYS_munmap, m, kAltStackBytes);
            return;
        }
        g_altstack_base = m;
    }

    // Thread exit: put the application's stack back (or none) and unmap ours.
    //
    // Unmapped only once the kernel no longer has it registered (from
    // upstream #141, where macOS 26 refused a disable that carried no size
    // and the stack was unmapped all the same): a thread left with a
    // registered stack that is not mapped is killed at its next signal,
    // SIGSEGV or not, with nothing to say why. Where the stack cannot be
    // taken out of use it is left mapped: 256 KiB of address space. Linux
    // takes a disable of any size, and a thread that leaves from a handler
    // has been unwound onto its own stack before this runs, so no case of it
    // is known here.
    static void releaseAltStackForThread() {
        void* const m = g_altstack_base;
        if (!m) return;
        stack_t cur{};
        if (syscall(SYS_sigaltstack, nullptr, &cur) != 0) return;
        if (!(cur.ss_flags & SS_DISABLE) && cur.ss_sp == m) {
            if (cur.ss_flags & SS_ONSTACK) return;   // running on it
            stack_t ss{};
            if (g_app_altstack_flags != SS_DISABLE) {
                ss.ss_sp = g_app_altstack_sp;
                ss.ss_size = g_app_altstack_size;
            } else {
                ss.ss_sp = m;
                ss.ss_size = kAltStackBytes;
                ss.ss_flags = SS_DISABLE;
            }
            if (syscall(SYS_sigaltstack, &ss, nullptr) != 0) {
                // The application's stack was refused (it may be gone):
                // none, then.
                stack_t off{};
                off.ss_sp = m;
                off.ss_size = kAltStackBytes;
                off.ss_flags = SS_DISABLE;
                if (syscall(SYS_sigaltstack, &off, nullptr) != 0) return;
            }
            if (syscall(SYS_sigaltstack, nullptr, &cur) != 0) return;
            if (!(cur.ss_flags & SS_DISABLE) && cur.ss_sp == m) return;
        }
        g_altstack_base = nullptr;
        mapSyscall(SYS_munmap, m, kAltStackBytes);
    }

    // sigaltstack() for the application. On a thread with smash's stack the
    // call is recorded and answered without touching the kernel's: `old`
    // reports what the application registered last (SS_DISABLE if nothing),
    // and smash's stack stays installed, so a stack overflow still reaches
    // smash's handler and, through it, the application's. The kernel's
    // checks are kept: a stack too small is ENOMEM.
    static int interposedSigaltstack(const stack_t* ss, stack_t* old) {
        if (!g_altstack_base) return static_cast<int>(syscall(SYS_sigaltstack, ss, old));
        if (ss && !(ss->ss_flags & SS_DISABLE) && ss->ss_size < static_cast<size_t>(MINSIGSTKSZ)) {
            errno = ENOMEM;
            return -1;
        }
        if (old) {
            stack_t prev{};
            prev.ss_sp = g_app_altstack_sp;
            prev.ss_size = g_app_altstack_size;
            prev.ss_flags = g_app_altstack_flags;
            std::memcpy(old, &prev, sizeof(prev));
        }
        if (ss) {
            if (ss->ss_flags & SS_DISABLE) {
                g_app_altstack_sp = nullptr;
                g_app_altstack_size = 0;
                g_app_altstack_flags = SS_DISABLE;
            } else {
                g_app_altstack_sp = ss->ss_sp;
                g_app_altstack_size = ss->ss_size;
                g_app_altstack_flags = 0;
            }
        }
        return 0;
    }
#else
    bool running() const { return running_.load(std::memory_order_acquire); }
    static void ensureAltStackForThread() {}
    static void releaseAltStackForThread() {}
#endif

    // sigaction() for the application (smash exports it on Linux, and
    // __sigaction, signal, bsd_signal, ssignal, sysv_signal, sigset on top).
    // For SIGSEGV and SIGBUS while smash's handler is installed, the
    // application's handler becomes the one smash passes foreign faults to,
    // `oldact` reports the one it replaces, and the kernel keeps smash's
    // handler: before, the application's handler replaced smash's until the
    // next compressor tick (0.3-3 s), and every fault smash had to resolve
    // in that window — a compressed or monitored page — reached the
    // application as a crash. Everything else goes to libc.
    static int interposedSigaction(int sig, const struct sigaction* act,
                                   struct sigaction* oldact) {
        FaultHandler* h = instance_;
        if ((sig != SIGSEGV && sig != SIGBUS) || !h || sigaction_wrap_disabled_ ||
            !h->running_.load(std::memory_order_acquire) ||
            shutting_down_.load(std::memory_order_acquire))
            return sysSigaction(sig, act, oldact);
#ifdef __APPLE__
        if (h->mach_mode_) return sysSigaction(sig, act, oldact);
#endif
        // Copy the caller's structs outside the lock: they are the
        // application's memory, and touching one can fault into smash.
        struct sigaction in;
        if (act) std::memcpy(&in, act, sizeof(in));
        const struct sigaction prev = h->readChain(sig);
        if (act) h->writeChain(sig, in);
        if (oldact) std::memcpy(oldact, &prev, sizeof(prev));
        return 0;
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
        const struct sigaction segv = readChain(SIGSEGV), bus = readChain(SIGBUS);
        sysSigaction(SIGSEGV, &segv, nullptr);
        sysSigaction(SIGBUS, &bus, nullptr);
        running_.store(false);
        instance_ = nullptr;
    }

    // Idempotent, thread-safe entry point for "make sure the signal
    // handlers are still ours." Safe to call from any thread at any
    // time; no-op if start() hasn't been called yet.
    static void ensureInstalledIfRunning() {
        if (instance_) instance_->ensureInstalled();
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

        // With sigaction() interposed this only fires for a handler
        // installed around libc (the raw rt_sigaction syscall, or the
        // interposition switched off).
        struct sigaction current{};
        sysSigaction(SIGSEGV, nullptr, &current);
        bool need_reinstall = (current.sa_sigaction != signalHandler);

#ifdef __APPLE__
        if (!need_reinstall && isDeferredReclaimMode()) {
            sysSigaction(SIGBUS, nullptr, &current);
            need_reinstall = (current.sa_sigaction != signalHandler);
        }
#endif

        if (!need_reinstall) return;

        struct sigaction sa{};
        sa.sa_sigaction = signalHandler;
        sa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK;
#ifdef SMASH_TEST_HOOKS
        sa.sa_flags |= test_extra_sa_flags_;
#endif
        sigemptyset(&sa.sa_mask);
        struct sigaction displaced{};
        sysSigaction(SIGSEGV, &sa, &displaced);
        writeChain(SIGSEGV, displaced);
#ifdef __APPLE__
        if (isDeferredReclaimMode()) {
            sysSigaction(SIGBUS, &sa, &displaced);
            writeChain(SIGBUS, displaced);
        }
#endif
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
