// smash/src/sysguard/sysguard.cpp — the syscall guard's engine. See sysguard.h.
#include "sysguard/sysguard.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <dlfcn.h>
#include <cerrno>
#include <sys/stat.h>
#if defined(__linux__)
#include <fcntl.h>
#include <link.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <ucontext.h>
#endif
#if defined(__APPLE__)
#include <mach-o/loader.h>
#include "sysguard/darwin_headers.h"
#include <mach/mach.h>
#include <sys/ucontext.h>
#endif

#include "smash/config.h"
#include "sysguard/table.h"
#include "vm/platform_mem.h"

namespace smash {
namespace sysguard {

namespace gen {
#if defined(__linux__) && defined(__x86_64__)
#include "sysguard/gen/linux_x86_64.inc"
#define SMASH_SYSGUARD_HAVE_TABLE 1
#elif defined(__linux__) && defined(__aarch64__)
#include "sysguard/gen/linux_aarch64.inc"
#define SMASH_SYSGUARD_HAVE_TABLE 1
#elif defined(__APPLE__)
// Indexed by function (the generated wrappers pass their id), with sizes
// and offsets compiled against the SDK headers included above.
#include "sysguard/gen/darwin_table.inc"
#define SMASH_SYSGUARD_HAVE_TABLE 1
#endif
}  // namespace gen

// ── Fault-safe loads ─────────────────────────────────────────────────────
//
// smash_sg_probeN loads N bytes at p into *out and returns 1. If the load
// faults on memory smash does not own, smash's SIGSEGV/SIGBUS handler calls
// probeFixup (after its own handling declined), which moves the PC from the
// load instruction (smash_sg_probeN_insn) to smash_sg_probeN_fail, which
// returns 0. No TLS, no state: async-signal-safe on both sides.
//
// smash_sg_touchw atomically ORs 0 into the byte at p (a write access that
// changes nothing, and loses no concurrent store) and returns 1, or 0 if the
// page is not writable for the app itself (a read-only mapping). On aarch64
// without LSE it is an exclusive load / store pair: either can fault.
extern "C" {
int smash_sg_probe1(const void* p, uint64_t* out);
int smash_sg_probe2(const void* p, uint64_t* out);
int smash_sg_probe4(const void* p, uint64_t* out);
int smash_sg_probe8(const void* p, uint64_t* out);
int smash_sg_touchw(void* p);
extern const char smash_sg_probe1_insn[], smash_sg_probe1_fail[];
extern const char smash_sg_probe2_insn[], smash_sg_probe2_fail[];
extern const char smash_sg_probe4_insn[], smash_sg_probe4_fail[];
extern const char smash_sg_probe8_insn[], smash_sg_probe8_fail[];
extern const char smash_sg_touchw_insn[], smash_sg_touchw_insn2[], smash_sg_touchw_fail[];
}

#if defined(__APPLE__)
#define SG_SYM(x) "_" #x
#define SG_FN(x) ".globl " SG_SYM(x) "\n.private_extern " SG_SYM(x) "\n.p2align 4\n" SG_SYM(x) ":\n"
#define SG_LBL(x) ".globl " SG_SYM(x) "\n.private_extern " SG_SYM(x) "\n" SG_SYM(x) ":\n"
#define SG_TEXT ".text\n"
#else
#define SG_SYM(x) #x
#define SG_FN(x) ".globl " #x "\n.hidden " #x "\n.type " #x ",@function\n.p2align 4\n" #x ":\n"
#define SG_LBL(x) ".globl " #x "\n.hidden " #x "\n" #x ":\n"
#define SG_TEXT ".text\n"
#endif

#if defined(__x86_64__)
#define SG_PROBE(n, load)                       \
    SG_FN(smash_sg_probe##n)                    \
    SG_LBL(smash_sg_probe##n##_insn)            \
    load "\n"                                   \
    "movq %rax, (%rsi)\n"                       \
    "movl $1, %eax\n"                           \
    "ret\n"                                     \
    SG_LBL(smash_sg_probe##n##_fail)            \
    "xorl %eax, %eax\n"                         \
    "ret\n"
__asm__(SG_TEXT
        SG_PROBE(1, "movzbl (%rdi), %eax")
        SG_PROBE(2, "movzwl (%rdi), %eax")
        SG_PROBE(4, "movl (%rdi), %eax")
        SG_PROBE(8, "movq (%rdi), %rax")
        SG_FN(smash_sg_touchw)
        SG_LBL(smash_sg_touchw_insn)
        SG_LBL(smash_sg_touchw_insn2)
        "lock orb $0, (%rdi)\n"
        "movl $1, %eax\n"
        "ret\n"
        SG_LBL(smash_sg_touchw_fail)
        "xorl %eax, %eax\n"
        "ret\n");
#elif defined(__aarch64__)
#define SG_PROBE(n, load)                       \
    SG_FN(smash_sg_probe##n)                    \
    SG_LBL(smash_sg_probe##n##_insn)            \
    load "\n"                                   \
    "str x2, [x1]\n"                            \
    "mov w0, #1\n"                              \
    "ret\n"                                     \
    SG_LBL(smash_sg_probe##n##_fail)            \
    "mov w0, #0\n"                              \
    "ret\n"
__asm__(SG_TEXT
        SG_PROBE(1, "ldrb w2, [x0]")
        SG_PROBE(2, "ldrh w2, [x0]")
        SG_PROBE(4, "ldr w2, [x0]")
        SG_PROBE(8, "ldr x2, [x0]")
        SG_FN(smash_sg_touchw)
        "1:\n"
        SG_LBL(smash_sg_touchw_insn)
        "ldxrb w2, [x0]\n"
        SG_LBL(smash_sg_touchw_insn2)
        "stxrb w3, w2, [x0]\n"
        "cbnz w3, 1b\n"
        "mov w0, #1\n"
        "ret\n"
        SG_LBL(smash_sg_touchw_fail)
        "clrex\n"
        "mov w0, #0\n"
        "ret\n");
#else
#error "sysguard: probe loads not implemented for this architecture"
#endif

bool probeFixup(void* ucontext) {
    if (!ucontext) return false;
    struct P {
        const char* insn;
        const char* fail;
    };
    const P probes[6] = {{smash_sg_probe1_insn, smash_sg_probe1_fail},
                         {smash_sg_probe2_insn, smash_sg_probe2_fail},
                         {smash_sg_probe4_insn, smash_sg_probe4_fail},
                         {smash_sg_probe8_insn, smash_sg_probe8_fail},
                         {smash_sg_touchw_insn, smash_sg_touchw_fail},
                         {smash_sg_touchw_insn2, smash_sg_touchw_fail}};
#if defined(__linux__) && defined(__x86_64__)
    auto* uc = static_cast<ucontext_t*>(ucontext);
    const auto pc = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
    for (const P& p : probes)
        if (pc == reinterpret_cast<uintptr_t>(p.insn)) {
            uc->uc_mcontext.gregs[REG_RIP] = static_cast<greg_t>(reinterpret_cast<uintptr_t>(p.fail));
            return true;
        }
#elif defined(__linux__) && defined(__aarch64__)
    auto* uc = static_cast<ucontext_t*>(ucontext);
    const auto pc = static_cast<uintptr_t>(uc->uc_mcontext.pc);
    for (const P& p : probes)
        if (pc == reinterpret_cast<uintptr_t>(p.insn)) {
            uc->uc_mcontext.pc = reinterpret_cast<uintptr_t>(p.fail);
            return true;
        }
#elif defined(__APPLE__) && defined(__aarch64__)
    auto* uc = static_cast<ucontext_t*>(ucontext);
    if (!uc->uc_mcontext) return false;
    const auto pc = static_cast<uintptr_t>(__darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss));
    for (const P& p : probes)
        if (pc == reinterpret_cast<uintptr_t>(p.insn)) {
            __darwin_arm_thread_state64_set_pc_fptr(uc->uc_mcontext->__ss, reinterpret_cast<void*>(
                reinterpret_cast<uintptr_t>(p.fail)));
            return true;
        }
#elif defined(__APPLE__) && defined(__x86_64__)
    auto* uc = static_cast<ucontext_t*>(ucontext);
    if (!uc->uc_mcontext) return false;
    const auto pc = static_cast<uintptr_t>(uc->uc_mcontext->__ss.__rip);
    for (const P& p : probes)
        if (pc == reinterpret_cast<uintptr_t>(p.insn)) {
            uc->uc_mcontext->__ss.__rip = reinterpret_cast<uintptr_t>(p.fail);
            return true;
        }
#endif
    return false;
}

namespace {

// Hooks into smash (installed by the heap when it publishes its VmRegion):
// sysguard.cpp has no link dependency on the heap, so test binaries that
// compile smash's headers (the fault handler calls probeFixup) can link it
// alone.
std::atomic<IsSmashFn> g_contains{nullptr};
std::atomic<PinFn> g_pin{nullptr};
std::atomic<UnpinFn> g_unpin{nullptr};
std::atomic<ObjectBoundsFn> g_bounds{nullptr};
std::atomic<SettledFn> g_settled{nullptr};
std::atomic<OwnFaultsFn> g_own_faults{nullptr};
std::atomic<StackTopFn> g_stack_top{nullptr};
std::atomic<SmashThreadFn> g_smash_thread{nullptr};
std::atomic<ResettleFn> g_resettle{nullptr};
std::atomic<PinRunFn> g_pin_run{nullptr};
std::atomic<UnpinRunFn> g_unpin_run{nullptr};

// One stripe per group of threads: every guarded read() and write() of every
// thread counts, and one shared line would bounce between their cores.
struct alignas(64) Counters {
    std::atomic<uint64_t> calls{0}, fallback{0}, pinned_pages{0}, overflow{0}, bad_ptr{0}, unbounded{0};
    std::atomic<uint64_t> fd_checks{0}, fd_skipped{0};
};
constexpr size_t kStatStripes = 16;
Counters g_stat_stripes[kStatStripes];
// Thread stacks are far apart: the frame's address picks the stripe (no TLS).
inline Counters& myStats() {
    const auto f = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
    return g_stat_stripes[((f >> 16) * 0x9E3779B97F4A7C15ull) >> 60];
}

inline void bump(std::atomic<uint64_t>& c, uint64_t n = 1) { c.fetch_add(n, std::memory_order_relaxed); }

constexpr uintptr_t kPageMask = ~(uintptr_t{kPageSize} - 1);
constexpr size_t kMax = ~size_t{0};
constexpr int kMaxDepth = 12;
constexpr size_t kMaxElems = size_t{1} << 20;
constexpr size_t kMaxRange = size_t{1} << 32;

inline bool active() { return g_contains.load(std::memory_order_acquire) != nullptr; }

// Could v be a user pointer at all? Descriptions of one syscall's variants
// are all applied (the guard cannot tell which device an fd is), so data
// bytes are sometimes read where another variant has a pointer; ASCII or
// small-integer data is rejected here without a probe (a faulting probe
// costs a signal). Bounds: above the lowest page users can map, below the
// largest user address any paging mode gives (x86-64 LA57: 2^56; arm64 52-bit
// VA: 2^52).
inline bool plausible(uint64_t v) {
#if defined(__x86_64__)
    return v >= 0x10000 && v < (uint64_t{1} << 56);
#else
    return v >= 0x10000 && v < (uint64_t{1} << 52);
#endif
}
// The calling thread's stack, [lo, hi): loads from it never fault.
struct StackRange {
    uintptr_t hi = 0;  // the stack's top; 0: unknown (nothing counts as stack)
    bool init = false;
};
// initial-exec: a plain %fs-relative load, not a __tls_get_addr call per check
// (libsmash is loaded at startup, so it has static TLS).
#if defined(__linux__)
__attribute__((tls_model("initial-exec"))) thread_local StackRange t_stack;
#endif

#if defined(__linux__)
// The main thread's [stack] mapping from /proc/self/maps, read with raw
// syscalls (no stdio, no malloc). The stack can grow below lo later; such
// addresses then just take the probe path.
void mainStack(uintptr_t* lo, uintptr_t* hi) {
    const int fd = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/maps", O_RDONLY | O_CLOEXEC));
    if (fd < 0) return;
    char buf[4096];
    char line[512];
    size_t ll = 0;
    for (;;) {
        const long n = syscall(SYS_read, fd, buf, sizeof buf);
        if (n <= 0) break;
        for (long i = 0; i < n; ++i) {
            const char c = buf[i];
            if (c != '\n') {
                if (ll < sizeof line - 1) line[ll++] = c;
                continue;
            }
            line[ll] = 0;
            ll = 0;
            if (!std::strstr(line, "[stack]")) continue;
            uintptr_t l = 0, h = 0;
            const char* p = line;
            auto hex = [&](uintptr_t& v) {
                for (; *p; ++p) {
                    const char d = *p;
                    if (d >= '0' && d <= '9') v = v * 16 + static_cast<uintptr_t>(d - '0');
                    else if (d >= 'a' && d <= 'f') v = v * 16 + static_cast<uintptr_t>(d - 'a' + 10);
                    else break;
                }
            };
            hex(l);
            if (*p == '-') ++p;
            hex(h);
            *lo = l;
            *hi = h;
            syscall(SYS_close, fd);
            return;
        }
    }
    syscall(SYS_close, fd);
}
#endif

// The live part of the calling thread's stack: from just below the current
// frame (any syscall argument on the stack is in a caller's frame, above
// this one) to the thread's stack top. The top comes from smash
// (Hooks::stack_top, threadStackBase(): cached per thread, computed under
// smash's own reentrancy guard). Never pthread_getattr_np here: it holds the
// thread's lock while it reallocs, and smash's realloc slow path calls it
// again -- a self-deadlock (test_futex_internal hung). The main thread's top
// is read from /proc/self/maps with raw syscalls instead (glibc would fopen
// it, taking the stdio list lock from inside a wrapper stdio itself calls).
bool onThreadStack(uintptr_t a, unsigned w) {
    const auto lo = reinterpret_cast<uintptr_t>(__builtin_frame_address(0)) - 256;
#if defined(__APPLE__)
    // No thread_local here: on Mach-O a thread's first access to one runs
    // dyld's TLV instantiation, which mallocs -- from inside whatever called
    // the guard (smash's compressor thread: fopen -> sysconf -> getrlimit,
    // interposed; it crashed in _tlv_get_addr). pthread_get_stackaddr_np
    // reads the thread structure: allocation-free and cheap.
    const auto hi = reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(pthread_self()));
    return a >= lo && a + w <= hi;
#else
    StackRange& s = t_stack;
    if (!s.init) {
        s.init = true;
        if (static_cast<long>(syscall(SYS_gettid)) == static_cast<long>(syscall(SYS_getpid))) {
            uintptr_t mlo = 0;
            mainStack(&mlo, &s.hi);
        } else if (StackTopFn f = g_stack_top.load(std::memory_order_acquire)) {
            s.hi = f();
        }
    }
    return a >= lo && a + w <= s.hi;
#endif
}

// Is a a smash page? The calling thread's stack never is: checked first,
// it saves the VmRegion lookup for the many stack-resident arguments.
inline bool isSmash(uintptr_t a) {
    IsSmashFn f = g_contains.load(std::memory_order_acquire);
    return f && a && !onThreadStack(a, 1) && f(a);
}

// Write-touch one byte of a page (atomic RMW: a concurrent store to the same
// byte is never lost). A PROT_NONE / PROT_READ smash page faults here, in
// user mode, and the handler makes it writable. Fault-safe: on a page the
// app itself mapped read-only (SMASH_TRACK_EXTERNAL tracks app mappings; a
// pwrite source can be one) the write is refused and a read-touch restores
// the page instead, which is all a kernel read of it needs.
inline void touchForWrite(uintptr_t a) {
    if (smash_sg_touchw(reinterpret_cast<void*>(a))) return;
    uint64_t v = 0;
    (void)smash_sg_probe1(reinterpret_cast<const void*>(a), &v);
}

}  // namespace

bool enabled() {
    static const bool on = [] {
        const char* v = std::getenv("SMASH_SYSGUARD");
        return !(v && v[0] == '0');
    }();
    return on;
}

namespace {
std::atomic<uintptr_t> g_self_lo{0}, g_self_hi{0};

// The extent of libsmash's own loaded image (all segments).
void computeSelfRange() {
    Dl_info info{};
    if (!dladdr(reinterpret_cast<const void*>(&computeSelfRange), &info) || !info.dli_fbase) return;
    const auto base = reinterpret_cast<uintptr_t>(info.dli_fbase);
#if defined(__linux__)
    struct Ctx {
        uintptr_t base, lo, hi;
    } ctx{base, ~uintptr_t{0}, 0};
    dl_iterate_phdr(
        [](struct dl_phdr_info* pi, size_t, void* data) -> int {
            auto* c = static_cast<Ctx*>(data);
            // The object dladdr found: its load bias, or a PT_LOAD segment,
            // is at dli_fbase.
            bool mine = pi->dlpi_addr == c->base;
            for (int i = 0; i < pi->dlpi_phnum && !mine; ++i) {
                const auto& ph = pi->dlpi_phdr[i];
                mine = ph.p_type == PT_LOAD && pi->dlpi_addr + (ph.p_vaddr & ~uintptr_t{0xfff}) == c->base;
            }
            if (!mine) return 0;
            for (int i = 0; i < pi->dlpi_phnum; ++i) {
                const auto& ph = pi->dlpi_phdr[i];
                if (ph.p_type != PT_LOAD) continue;
                const uintptr_t s = pi->dlpi_addr + ph.p_vaddr;
                if (s < c->lo) c->lo = s;
                if (s + ph.p_memsz > c->hi) c->hi = s + ph.p_memsz;
            }
            return 1;
        },
        &ctx);
    if (ctx.hi > ctx.lo) {
        g_self_lo.store(ctx.lo, std::memory_order_relaxed);
        g_self_hi.store(ctx.hi, std::memory_order_release);
    }
#elif defined(__APPLE__)
    // Mach-O: walk the load commands of the image at base.
    const auto* mh = reinterpret_cast<const mach_header_64*>(base);
    if (mh->magic != MH_MAGIC_64) return;
    const auto* lc = reinterpret_cast<const load_command*>(mh + 1);
    uintptr_t lo = ~uintptr_t{0}, hi = 0;
    intptr_t slide = 0;
    bool have_slide = false;
    for (uint32_t i = 0; i < mh->ncmds; ++i) {
        if (lc->cmd == LC_SEGMENT_64) {
            const auto* sc = reinterpret_cast<const segment_command_64*>(lc);
            if (!have_slide && sc->fileoff == 0 && sc->filesize) {
                slide = static_cast<intptr_t>(base - sc->vmaddr);
                have_slide = true;
            }
        }
        lc = reinterpret_cast<const load_command*>(reinterpret_cast<const char*>(lc) + lc->cmdsize);
    }
    lc = reinterpret_cast<const load_command*>(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; ++i) {
        if (lc->cmd == LC_SEGMENT_64) {
            const auto* sc = reinterpret_cast<const segment_command_64*>(lc);
            if (sc->vmsize && std::strcmp(sc->segname, "__PAGEZERO") != 0 &&
                std::strcmp(sc->segname, "__LINKEDIT") != 0) {
                const uintptr_t s = static_cast<uintptr_t>(sc->vmaddr + slide);
                if (s < lo) lo = s;
                if (s + sc->vmsize > hi) hi = s + sc->vmsize;
            }
        }
        lc = reinterpret_cast<const load_command*>(reinterpret_cast<const char*>(lc) + lc->cmdsize);
    }
    if (have_slide && hi > lo) {
        g_self_lo.store(lo, std::memory_order_relaxed);
        g_self_hi.store(hi, std::memory_order_release);
    }
#endif
}
}  // namespace

void install(const Hooks& h) {
    if (!g_self_hi.load(std::memory_order_acquire)) computeSelfRange();
    g_bounds.store(h.bounds, std::memory_order_release);
    g_settled.store(h.settled, std::memory_order_release);
    g_own_faults.store(h.own_faults, std::memory_order_release);
    g_stack_top.store(h.stack_top, std::memory_order_release);
    g_smash_thread.store(h.smash_thread, std::memory_order_release);
    g_resettle.store(h.resettle, std::memory_order_release);
    g_pin_run.store(h.pin_run, std::memory_order_release);
    g_unpin_run.store(h.unpin_run, std::memory_order_release);
    g_pin.store(h.pin, std::memory_order_release);
    g_unpin.store(h.unpin, std::memory_order_release);
    g_contains.store(h.contains, std::memory_order_release);  // last: arms the guard
}

bool fromSmash(const void* ra) {
    const auto a = reinterpret_cast<uintptr_t>(ra);
    const uintptr_t hi = g_self_hi.load(std::memory_order_acquire);
    return hi && a >= g_self_lo.load(std::memory_order_relaxed) && a < hi;
}

Stats stats() {
    Stats t{};
    for (const Counters& c : g_stat_stripes) {
        t.calls += c.calls.load(std::memory_order_relaxed);
        t.fallback += c.fallback.load(std::memory_order_relaxed);
        t.pinned_pages += c.pinned_pages.load(std::memory_order_relaxed);
        t.overflow += c.overflow.load(std::memory_order_relaxed);
        t.bad_ptr += c.bad_ptr.load(std::memory_order_relaxed);
        t.unbounded += c.unbounded.load(std::memory_order_relaxed);
        t.fd_checks += c.fd_checks.load(std::memory_order_relaxed);
        t.fd_skipped += c.fd_skipped.load(std::memory_order_relaxed);
    }
    return t;
}


// Loads of user structures. Smash memory (pinned first, so plain resident)
// and the calling thread's stack are read directly. Anything else (globals,
// foreign heaps, mappings, or a garbage "pointer" from a variant that does
// not apply) is read with a probe whose fault smash's handler turns into a
// failed load -- which needs smash's SIGSEGV handler to be the one the
// kernel runs. An app may have installed its own since smash last
// re-claimed it (perf does at startup), so the first such load of a call
// asks smash to re-claim it now (Hooks::own_faults) and, if smash cannot,
// treats foreign memory as unreadable for the rest of the call.
bool Guard::load(uintptr_t addr, unsigned w, uint64_t* out) {
    *out = 0;
    if (!plausible(addr) || addr + w < addr) return false;
    const bool direct = onThreadStack(addr, w) || (isSmash(addr) && isSmash(addr + w - 1));
    if (!direct) {
        if (faults_ == 0) {
            OwnFaultsFn f = g_own_faults.load(std::memory_order_acquire);
            faults_ = (f && f()) ? 1 : 2;
        }
        if (faults_ != 1) {
            bump(myStats().bad_ptr);
            return false;
        }
    }
    int ok = 0;
    const void* p = reinterpret_cast<const void*>(addr);
    switch (w) {
        case 1: ok = smash_sg_probe1(p, out); break;
        case 2: ok = smash_sg_probe2(p, out); break;
        case 4: ok = smash_sg_probe4(p, out); break;
        case 8: ok = smash_sg_probe8(p, out); break;
        default: return false;
    }
    if (!ok) bump(myStats().bad_ptr);
    return ok != 0;
}

// ── Guard: the set of pages pinned for one call ─────────────────────────

// The page under a_byte is pinned: make sure the kernel can access it.
void Guard::settlePage(uintptr_t a_byte) {
    // Settling the pinned page can fail (VMA cap) and leave it protected;
    // the pin then only keeps it from being protected again. The touch
    // faults it writable in user mode now (model/SmashKernelPin.tla,
    // settlefail_notouch_buggy). A settled page (ACTIVE: plain resident and
    // writable, and pinned so it stays that way) needs no touch; skipping it
    // also never writes to a page the app itself mapped read-only.
    //
    // A read first (model/SmashGuardTouch.tla). The page was checked
    // unsettled (its settle failed), but it can be freed and decommitted
    // before the touch, and a WRITE to a decommitted page gives it a private
    // frame the allocator believes released (SmashGuardEmpty_settlefail).
    // A read restores an inaccessible page just as well (PROT_NONE or uffd
    // MISSING: smash's fault handler makes a COMPRESSED page plain RW and
    // ACTIVE, and declines an EMPTY one), and reads only the zero page of a
    // decommitted one. Only a page still unsettled after it (PROT_READ: an
    // ACTIVE_MONITORING or COMPRESSED_SHADOW page whose settle failed) gets
    // the write.
    //
    // Not a user-mode write, though (model/SmashGuardTouch.tla, resettle):
    // the page can still be freed and decommitted between the second check
    // and the write, and the write then gives the zero page a private frame
    // (_readfirst_monitor_residual_buggy). Hooks::resettle decides and
    // settles under the page lock instead, the lock the free path takes for a
    // non-ACTIVE page, and writes nothing: a page freed meanwhile is left
    // alone. A settle that keeps failing is retried, as the fault handler
    // retried the write (VMA cap: it re-faulted and yielded until mprotect
    // succeeded).
    SettledFn settled = g_settled.load(std::memory_order_acquire);
    if (!settled || !settled(a_byte)) {
        uint64_t v = 0;
        (void)smash_sg_probe1(reinterpret_cast<const void*>(a_byte), &v);
        if (!settled || !settled(a_byte)) {
            static const bool resettle_on = [] {  // SMASH_SYSGUARD_RESETTLE=0: the old write (negative control)
                const char* e = std::getenv("SMASH_SYSGUARD_RESETTLE");
                return !(e && e[0] == '0');
            }();
            ResettleFn rs = resettle_on ? g_resettle.load(std::memory_order_acquire) : nullptr;
            if (rs) {
                while (rs(a_byte) == kResettleRetry) {
#if defined(__linux__)
                    syscall(SYS_sched_yield);
#else
                    sched_yield();
#endif
                }
            } else {
                touchForWrite(a_byte);
            }
        }
    }
}

void Guard::pinPage(uintptr_t page, uintptr_t a_byte) {
    if (!enabled()) return;  // SMASH_SYSGUARD=0: every entry point pins nothing
    if (SmashThreadFn st = g_smash_thread.load(std::memory_order_acquire); st && st()) return;  // smash's own threads
    PinFn pin = g_pin.load(std::memory_order_acquire);
    size_t idx = 0;
    if (!pin || !pin(a_byte, &idx)) {
        // Not pinnable right now (fork pending, pin count saturated): fault
        // it writable, best effort.
        if (pin) {
            bump(myStats().overflow);
            touchForWrite(a_byte);
        }
        return;
    }
    ++pinned_;
    bump(myStats().pinned_pages);
    settlePage(a_byte);
    if (nruns_ && runs_[nruns_ - 1].first + runs_[nruns_ - 1].n == idx &&
        runs_[nruns_ - 1].page + runs_[nruns_ - 1].n * kPageSize == page) {
        ++runs_[nruns_ - 1].n;
        return;
    }
    if (nruns_ == cap_) {
        // Grow out of line (raw mmap: never re-enter malloc from a wrapper).
        const size_t ncap = cap_ * 4;
        void* m = vm::rawMmap(nullptr, ncap * sizeof(Run), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS);
        if (m == MAP_FAILED) {
            // Keep the pin, but we cannot record it: drop it again and fall
            // back to a write-touch.
            UnpinFn unpin = g_unpin.load(std::memory_order_acquire);
            if (unpin) unpin(idx);
            --pinned_;
            bump(myStats().overflow);
            touchForWrite(a_byte);
            return;
        }
        auto* nr = static_cast<Run*>(m);
        std::memcpy(nr, runs_, nruns_ * sizeof(Run));
        if (runs_ != inline_) vm::rawMunmap(runs_, cap_ * sizeof(Run));
        runs_ = nr;
        cap_ = ncap;
    }
    runs_[nruns_++] = Run{idx, 1, page};
}

bool Guard::pinnedHere(uintptr_t page) const {
    for (size_t r = 0; r < nruns_; ++r)
        if (page >= runs_[r].page && page - runs_[r].page < runs_[r].n * kPageSize) return true;
    return false;
}

void Guard::release() {
    if (nruns_) {
        UnpinFn unpin = g_unpin.load(std::memory_order_acquire);
        if (UnpinRunFn ur = g_unpin_run.load(std::memory_order_acquire))
            for (size_t r = 0; r < nruns_; ++r) ur(runs_[r].first, runs_[r].n);
        else if (unpin)
            for (size_t r = 0; r < nruns_; ++r)
                for (size_t k = 0; k < runs_[r].n; ++k) unpin(runs_[r].first + k);
    }
    if (runs_ != inline_) vm::rawMunmap(runs_, cap_ * sizeof(Run));
    runs_ = inline_;
    cap_ = kInlineRuns;
    nruns_ = 0;
    pinned_ = 0;
}

// Pin n consecutive pages in one step; false: nothing done, go page by page
// (some page is not smash's arena, or could not be pinned). p: the first byte
// the kernel touches, in the first page.
bool Guard::pinRun(uintptr_t p, size_t n) {
    constexpr size_t kMaxRunPages = 64;  // the run is pinned inside one fork-gate section
    PinRunFn pr = g_pin_run.load(std::memory_order_acquire);
    if (!pr || n > kMaxRunPages || nruns_ == cap_ || !enabled()) return false;
    if (SmashThreadFn st = g_smash_thread.load(std::memory_order_acquire); st && st()) return false;
    const uintptr_t page = p & kPageMask;
    size_t first = 0;
    bool settled = false;
    if (!pr(page, n, &first, &settled)) return false;
    pinned_ += n;
    bump(myStats().pinned_pages, n);
    runs_[nruns_++] = Run{first, n, page};
    if (!settled)
        for (size_t k = 0; k < n; ++k) settlePage(k ? page + k * kPageSize : p);
    return true;
}

void Guard::pinRange(uintptr_t p, size_t len) {
    if (!p || !len || !active()) return;
    if (p + len < p) len = ~p;  // clamp a wrapping length
    // A garbage length (an argument the kernel would reject) must not turn
    // into a long loop: a real kernel buffer this large is a heap object,
    // whose bounds pinObject applies first.
    if (len > kMaxRange) len = kMaxRange;
    const uintptr_t last = (p + len - 1) & kPageMask;
    if (pinRun(p, (last - (p & kPageMask)) / kPageSize + 1)) return;
    for (uintptr_t pg = p & kPageMask;; pg += kPageSize) {
        if (isSmash(pg)) pinPage(pg, pg < p ? p : pg);
        if (pg == last) break;
    }
}

void Guard::extent(uintptr_t p, size_t len, uintptr_t* lo_out, size_t* n_out) {
    uintptr_t lo = 0, hi = 0;
    ObjectBoundsFn b = g_bounds.load(std::memory_order_acquire);
    *lo_out = p;
    if (b && b(p, &lo, &hi) && p < hi) {
        const size_t room = hi - p;
        *n_out = len < room ? len : room;
        return;
    }
    *n_out = len == kMax ? kPageSize - (p & (kPageSize - 1)) : len;
}

// The pages pinObject(p, len) (exact: pinRange(p, len)) would pin, against
// the runs this guard already holds. A conditional variant's walk (see
// Walker::admit) asks this first: re-pinning what an unconditional variant
// pinned needs no fd check.
bool Guard::wouldPinNew(uintptr_t p, size_t len) {
    if (!p || !len || !isSmash(p)) return false;
    // A known length bounds what pinObject pins ([p, p + len) or less): if
    // this call holds every page of it, nothing is new, and the object
    // bounds lookup is not needed.
    if (len != kMax && len <= 64 * kPageSize && p + len > p) {
        bool all = true;
        const uintptr_t last = (p + len - 1) & kPageMask;
        for (uintptr_t pg = p & kPageMask; all;) {
            all = pinnedHere(pg);
            if (pg == last) break;
            pg += kPageSize;
        }
        if (all) return false;
    }
    uintptr_t lo = p;
    size_t n = 0;
    extent(p, len, &lo, &n);
    if (!n) return false;
    if (lo + n < lo) n = ~lo;
    if (n > kMaxRange) n = kMaxRange;
    const uintptr_t last = (lo + n - 1) & kPageMask;
    for (uintptr_t pg = lo & kPageMask; pg <= last;) {
        bool held = false;
        for (size_t r = 0; r < nruns_; ++r) {
            const uintptr_t a = runs_[r].page, e = a + runs_[r].n * kPageSize;
            if (pg >= a && pg < e) {
                pg = e;  // skip the rest of the run
                held = true;
                break;
            }
        }
        if (held) continue;
        if (isSmash(pg)) return true;
        pg += kPageSize;
    }
    return false;
}

void Guard::pinObject(uintptr_t p, size_t len) {
    if (!p || !len || !isSmash(p)) return;
    // Within one page the object's end cannot change which page is pinned.
    if (len <= kPageSize && (p & (kPageSize - 1)) + len <= kPageSize) return pinRange(p, len);
    uintptr_t lo = 0, hi = 0;
    ObjectBoundsFn b = g_bounds.load(std::memory_order_acquire);
    if (b && b(p, &lo, &hi) && p < hi) {
        const size_t room = hi - p;
        pinRange(p, len < room ? len : room);
        return;
    }
    // Smash memory outside any heap object (external tracking): the given
    // length if there is one, else the page.
    if (len == kMax) {
        bump(myStats().unbounded);
        len = kPageSize - (p & (kPageSize - 1));
    }
    pinRange(p, len);
}

void Guard::pinString(uintptr_t p) {
    if (!p || !isSmash(p)) return;
    // Pin page by page until the NUL: the kernel's string copy stops there.
    // Each page is probed before it is scanned: past the end of a real string
    // (a wrong description) may be a page the app made inaccessible, where
    // the kernel would have stopped with EFAULT and the scan must not crash.
    for (uintptr_t a = p;;) {
        const uintptr_t pg = a & kPageMask;
        if (!isSmash(pg)) return;  // the string ran out of smash memory
        pinPage(pg, a);
        uint64_t probe = 0;
        if (!smash_sg_probe1(reinterpret_cast<const void*>(a), &probe)) return;
        const uintptr_t end = pg + kPageSize;
        const void* nul = std::memchr(reinterpret_cast<const void*>(a), 0, end - a);
        if (nul) return;
        a = end;
    }
}

void Guard::scan(uintptr_t p, size_t len, int depth) {
    if (!p || !len || depth < 0 || !active() || !enabled()) return;
    {   // never past the end of the heap object (len may be "unknown": ~0)
        uintptr_t lo = 0, hi = 0;
        ObjectBoundsFn b = g_bounds.load(std::memory_order_acquire);
        if (b && isSmash(p) && b(p, &lo, &hi) && p < hi && hi - p < len) len = hi - p;
        if (len > kMaxRange) return;  // not a heap object and no real length: nothing to scan
    }
    pinObject(p, len);
    if (depth == 0) return;  // pinned; nothing to follow
    constexpr size_t kW = sizeof(void*);
    for (uintptr_t a = (p + kW - 1) & ~(uintptr_t{kW} - 1); a + kW <= p + len; a += kW) {
        uint64_t v = 0;
        if (!load(a, kW, &v)) return;
        const auto q = static_cast<uintptr_t>(v);
        if (!isSmash(q)) continue;
        uintptr_t lo = 0, hi = 0;
        ObjectBoundsFn b = g_bounds.load(std::memory_order_acquire);
        if (b && b(q, &lo, &hi) && q < hi) scan(q, hi - q, depth - 1);
    }
}

// ── The walk ─────────────────────────────────────────────────────────────

namespace {
// SMASH_SYSGUARD_FDCOND=0: every fd condition holds (each variant applies to
// every fd, as before conditions existed). A kill switch and the regression
// tests' negative control.
bool fdCondEnabled() {
    static const bool on = [] {
        const char* v = std::getenv("SMASH_SYSGUARD_FDCOND");
        return !(v && v[0] == '0');
    }();
    return on;
}
}  // namespace

// Does [p, p + n) hold, at p + a multiple of 4, an 8-byte word plausible()
// accepts? Reads directly: the caller has probed every page. A word is
// implausible if its high half has a bit at or above the address limit, or
// if it is below 0x10000. Text never has such a word (every high half is at
// least 0x01000000).
bool holdsPlausibleWord(uintptr_t p, size_t n) {
#if defined(__x86_64__)
    constexpr unsigned kHiBits = 24;
#else
    constexpr unsigned kHiBits = 20;
#endif
    typedef uint32_t V __attribute__((vector_size(16)));
    size_t i = 0;
    // First, 64 bytes a step: any 4-byte word that could be a high half at
    // all? Text has none, and most buffers end here.
    {
        bool maybe = false;
        for (; !maybe && i + 64 <= n; i += 64) {
            V w[4];
            std::memcpy(w, reinterpret_cast<const void*>(p + i), sizeof w);
            const V z = reinterpret_cast<V>((w[0] >> kHiBits) == 0) | reinterpret_cast<V>((w[1] >> kHiBits) == 0) |
                        reinterpret_cast<V>((w[2] >> kHiBits) == 0) | reinterpret_cast<V>((w[3] >> kHiBits) == 0);
            uint64_t h[2];
            std::memcpy(h, &z, sizeof h);
            maybe = (h[0] | h[1]) != 0;
        }
        // Go on exactly from the first step with such a word (the low half
        // can be the last word of the step before), or do the tail.
        i = maybe ? i - 64 : i;
        if (i) i -= 4;
    }
    for (; i + 20 <= n; i += 16) {
        V lo, hi;
        std::memcpy(&lo, reinterpret_cast<const void*>(p + i), sizeof lo);
        std::memcpy(&hi, reinterpret_cast<const void*>(p + i + 4), sizeof hi);
        const V hit = reinterpret_cast<V>((hi >> kHiBits) == 0) & reinterpret_cast<V>((hi | (lo >> 16)) != 0);
        uint64_t h[2];
        std::memcpy(h, &hit, sizeof h);
        if (h[0] | h[1]) return true;
    }
    for (; i + 8 <= n; i += 4) {
        uint64_t v;
        std::memcpy(&v, reinterpret_cast<const void*>(p + i), sizeof v);
        if (plausible(v)) return true;
    }
    return false;
}

#if defined(SMASH_SYSGUARD_HAVE_TABLE)
namespace {
// Do all pointers held inline in an object of type t (at offset off from the
// start of the buffer) sit at multiples of 4? mayHoldPointer's scan depends
// on it. Pointees are not inline: they are reached through such a pointer.
bool inlinePointersAligned(uint32_t t, int64_t off, int depth) {
    if (depth > kMaxDepth) return false;
    const gen::Type& T = gen::kTypes[t];
    switch (T.kind) {
        case gen::kPtr: return (off & 3) == 0;
        case gen::kStruct:
            for (uint32_t k = 0; k < T.n; ++k) {
                const gen::Field& f = gen::kFields[T.a + k];
                if (!inlinePointersAligned(f.t, off + f.off, depth + 1)) return false;
            }
            return true;
        case gen::kArray:
            // Unknown element size: the walk does not enter such an array
            // unless its elements are pointers, one after the other.
            if (T.b > 0 && (T.b & 3)) return false;
            return inlinePointersAligned(T.a, off, depth + 1);
        case gen::kUnion:
            for (uint32_t k = 0; k < T.n; ++k)
                if (!inlinePointersAligned(gen::kVariants[T.a + k], off, depth + 1)) return false;
            return true;
        default: return true;
    }
}

}  // namespace
#endif

// What one call's fd arguments are, found lazily (at most one fstat and one
// getsockopt per argument per call).
struct FdInfo {
    uint8_t have = 0;      // 0: not looked at; 1: cats valid
    uint8_t cats = 0;      // one gen::FdCat, or 0xff: unknown (every condition holds)
    uint8_t have_dom = 0;  // 1: dom valid
    int32_t dom = -1;      // SO_DOMAIN, -1: unknown
};

#if defined(SMASH_SYSGUARD_HAVE_TABLE)
struct Walker {
    Guard& g;
    const uint64_t* a;
    FdInfo* fds;  // [8]

    // A variant with fd conditions (gen::Call::nconds) starts kPending: its
    // walk runs as usual, and the first time it would pin a smash page this
    // guard has not pinned yet, the fd is classified (fstat) and the walk
    // either goes on (kApply) or stops (kSkip). An ordinary write() never
    // gets that far for its device variants unless its data holds a word
    // that points into smash memory -- then the fd's fstat says it is a file
    // or a pipe and the walk stops, where before the guard pinned (and
    // restored) the range that word named.
    enum Gate : uint8_t { kApply, kPending, kSkip };
    Gate gate = kApply;
    const gen::Call* call = nullptr;

    void begin(const gen::Call& c) {
        call = &c;
        gate = (c.nconds && fdCondEnabled()) ? kPending : kApply;
    }

    FdInfo& info(unsigned i) {
        FdInfo& f = fds[i & 7];
        if (f.have) return f;
        f.have = 1;
        f.cats = 0xff;
        const int fd = static_cast<int>(a[i & 7] & 0xffffffffu);
        if (fd < 0) return f;  // AT_FDCWD, -1: not an fd (the kernel decides; apply)
        bump(myStats().fd_checks);
#if defined(__linux__)
        const int saved = errno;
        struct stat st;
        const long r = syscall(SYS_fstat, fd, &st);
        errno = saved;
        if (r != 0) return f;  // unknown: every condition holds
        switch (st.st_mode & S_IFMT) {
            case S_IFREG: f.cats = gen::kCatReg; break;
            case S_IFDIR: f.cats = gen::kCatDir; break;
            case S_IFCHR: f.cats = gen::kCatChr; break;
            case S_IFBLK: f.cats = gen::kCatBlk; break;
            case S_IFIFO: f.cats = gen::kCatFifo; break;
            case S_IFSOCK: f.cats = gen::kCatSock; break;
            case S_IFLNK: f.cats = gen::kCatLnk; break;
            case 0: f.cats = gen::kCatOther; break;  // anon inode (eventfd, pidfd, ...)
            default: break;                         // unknown
        }
#endif
        return f;
    }

    int32_t domain(unsigned i) {
        FdInfo& f = fds[i & 7];
        if (f.have_dom) return f.dom;
        f.have_dom = 1;
        f.dom = -1;
#if defined(__linux__) && defined(SO_DOMAIN)
        const int fd = static_cast<int>(a[i & 7] & 0xffffffffu);
        const int saved = errno;
        int v = -1;
        socklen_t l = sizeof v;
        if (syscall(SYS_getsockopt, fd, SOL_SOCKET, SO_DOMAIN, &v, &l) == 0 && l == sizeof v) f.dom = v;
        errno = saved;
#endif
        return f.dom;
    }

    // Does every fd condition of the current variant hold? Uncertain (fstat
    // or SO_DOMAIN failed, an unknown file type): yes.
    bool holds() {
        for (uint32_t k = 0; k < call->nconds; ++k) {
            const gen::Cond& c = gen::kConds[call->cond0 + k];
            const FdInfo& f = info(c.arg);
            if (!(f.cats & c.cats)) return false;
            if (c.domain >= 0 && f.cats == gen::kCatSock) {
                const int32_t d = domain(c.arg);
                if (d >= 0 && d != c.domain) return false;
            }
        }
        return true;
    }

    // May the walk pin what pinObject(p, len) pins? Decides a pending
    // variant when it would pin something new.
    bool admit(uintptr_t p, size_t len) {
        if (gate != kPending) return gate == kApply;
        if (!g.wouldPinNew(p, len)) return true;
        gate = holds() ? kApply : kSkip;
        if (gate == kSkip) bump(myStats().fd_skipped);
        return gate == kApply;
    }
    // A walk over a long buffer (an array of event structs across a 4 KiB
    // write: about 2 ns a byte) costs more than the fd check (one fstat,
    // about 0.5 us on the x86-64 test host), so a variant whose buffer is long is
    // decided before its walk. The same decision as admit's, made earlier.
    static constexpr size_t kEagerBytes = 512;
    void decideIfLong() {
        for (uint32_t k = 0; k < call->nargs; ++k) {
            const gen::Arg& arg = gen::kArgs[call->arg0 + k];
            if (gen::kTypes[arg.t].kind != gen::kPtr) continue;
            const uint32_t et = gen::kTypes[arg.t].a;
            if (gen::kTypes[et].kind == gen::kBlob || gen::kTypes[et].kind == gen::kStr) continue;  // no walk
            if (!plausible(a[arg.i])) continue;
            const size_t len = lenOf(arg.len, 0);
            if (len != kMax && len >= kEagerBytes) {
                gate = holds() ? kApply : kSkip;
                if (gate == kSkip) bump(myStats().fd_skipped);
                return;
            }
        }
    }

    // Can the current (conditional, keyless) variant pin nothing whatever its
    // fd is? True when every buffer it describes is already pinned (by an
    // unconditional variant) and no word of it could be a pointer, at any
    // place the description could have one. This is every write() of text:
    // the only conditional write variant is a /dev/snd/seq event, and ruling
    // it out used to take an fstat (512 bytes or more) or a field-by-field
    // walk. Exact, not a guess about the fd: nothing here can go stale.
    static constexpr size_t kScanBytes = 4096;  // about the cost of the fstat
    bool cannotPin(uint32_t c) {
        // 0: not computed, 1: scannable, 2: not. Same answer on every thread.
        static std::atomic<uint8_t> scannable[sizeof(gen::kCalls) / sizeof(gen::kCalls[0])];
        uint8_t ok = scannable[c].load(std::memory_order_relaxed);
        if (!ok) {
            ok = 1;
            for (uint32_t k = 0; k < call->nargs; ++k) {
                const gen::Arg& arg = gen::kArgs[call->arg0 + k];
                const gen::Type& P = gen::kTypes[arg.t];
                if (P.kind != gen::kPtr) continue;
                if (arg.len.src != gen::kLenArg || !inlinePointersAligned(P.a, 0, 0)) ok = 2;
            }
            scannable[c].store(ok, std::memory_order_relaxed);
        }
        if (ok != 1) return false;
        for (uint32_t k = 0; k < call->nargs; ++k) {
            const gen::Arg& arg = gen::kArgs[call->arg0 + k];
            if (gen::kTypes[arg.t].kind != gen::kPtr) continue;
            const auto p = static_cast<uintptr_t>(a[arg.i]);
            const size_t len = lenOf(arg.len, 0);
            if (!plausible(p) || !len) continue;  // the walk ignores it too
            if (len > kScanBytes || p + len < p || g.wouldPinNew(p, len)) return false;
            // Every page readable? (An unreadable one: the walk decides.)
            for (uintptr_t q = p; q < p + len; q = (q & kPageMask) + kPageSize) {
                uint64_t v = 0;
                if (!g.load(q, 1, &v)) return false;
            }
            if (holdsPlausibleWord(p, len)) return false;
        }
        return true;
    }

    // pinString(p): its extent is not known before the scan; any smash
    // string decides a pending variant.
    bool admitString(uintptr_t p) {
        if (gate != kPending) return gate == kApply;
        if (!isSmash(p)) return true;
        gate = holds() ? kApply : kSkip;
        if (gate == kSkip) bump(myStats().fd_skipped);
        return gate == kApply;
    }

    static uint64_t mask(uint64_t v, unsigned w) { return w >= 8 ? v : (v & ((uint64_t{1} << (8 * w)) - 1)); }

    // Bytes, or kMax if no length.
    size_t lenOf(const gen::Len& l, uintptr_t enclosing) const {
        uint64_t v = 0;
        switch (l.src) {
            case gen::kLenArg: v = mask(a[l.i], l.w ? l.w : 8); break;
            case gen::kLenArgDeref:
                if (!g.load(static_cast<uintptr_t>(a[l.i]), l.w, &v)) return kMax;
                break;
            case gen::kLenField:
                if (!enclosing || !g.load(enclosing + static_cast<uintptr_t>(l.off), l.w, &v)) return kMax;
                break;
            default: return kMax;
        }
        const uint64_t unit = l.unit ? l.unit : 1;
        if (v > kMax / unit) return kMax;
        return static_cast<size_t>(v * unit);
    }

    // A pointer value v of pointer type pt, its pointee's length (or kMax).
    void pointer(uint32_t pt, uintptr_t v, size_t len, int depth) {
        if (!plausible(v) || depth > kMaxDepth) return;
        const gen::Type& T = gen::kTypes[gen::kTypes[pt].a];
        const uint32_t et = gen::kTypes[pt].a;
        if (T.kind == gen::kStr) {
            // A length, when there is one, is what the kernel copies.
            if (len != kMax) {
                if (gate == kPending && !g.wouldPinNew(v, len)) return;  // already pinned
                if (admit(v, len)) g.pinObject(v, len);
            } else if (admitString(v)) {
                g.pinString(v);
            }
            return;
        }
        size_t size = len != kMax ? len : (T.size >= 0 ? static_cast<size_t>(T.size) : kMax);
        if (gate == kPending && !g.wouldPinNew(v, size)) {
            // Already pinned for this call (by an unconditional variant):
            // pinning again would only cost; the pointers inside still count.
            if (T.kind != gen::kBlob) walk(et, v, size, depth + 1);
            return;
        }
        if (!admit(v, size)) return;
        g.pinObject(v, size);
        if (T.kind != gen::kBlob) walk(et, v, size, depth + 1);
    }

    // Object of type t at addr (size bytes, or kMax): follow the pointers in it.
    void walk(uint32_t t, uintptr_t addr, size_t size, int depth) {
        if (depth > kMaxDepth || gate == kSkip) return;
        const gen::Type& T = gen::kTypes[t];
        switch (T.kind) {
            case gen::kPtr: {
                uint64_t v = 0;
                if (g.load(addr, gen::kPtrSize, &v)) pointer(t, static_cast<uintptr_t>(v), kMax, depth);
                return;
            }
            case gen::kStruct:
                for (uint32_t k = 0; k < T.n && gate != kSkip; ++k) {
                    const gen::Field& f = gen::kFields[T.a + k];
                    const uintptr_t loc = addr + static_cast<uintptr_t>(f.off);
                    const gen::Type& FT = gen::kTypes[f.t];
                    if (FT.kind == gen::kPtr) {
                        uint64_t v = 0;
                        if (g.load(loc, gen::kPtrSize, &v))
                            pointer(f.t, static_cast<uintptr_t>(v), lenOf(f.len, addr), depth);
                    } else {
                        walk(f.t, loc, FT.size >= 0 ? static_cast<size_t>(FT.size) : kMax, depth + 1);
                    }
                }
                return;
            case gen::kArray: {
                const size_t esize = T.b > 0 ? static_cast<size_t>(T.b) : 0;
                const gen::Type& E = gen::kTypes[T.a];
                size_t count = kMax;
                if (T.count >= 0) count = static_cast<size_t>(T.count);
                else if (size != kMax && esize) count = size / esize;
                if (count == kMax) {
                    if (E.kind == gen::kPtr) {
                        // NULL-terminated (argv, envp): the kernel stops there.
                        for (size_t i = 0; i < kMaxElems && gate != kSkip; ++i) {
                            uint64_t v = 0;
                            const uintptr_t loc = addr + i * gen::kPtrSize;
                            if (isSmash(loc) && !(gate == kPending && !g.wouldPinNew(loc, gen::kPtrSize))) {
                                if (!admit(loc, gen::kPtrSize)) return;
                                g.pinRange(loc, gen::kPtrSize);
                            }
                            if (!g.load(loc, gen::kPtrSize, &v) || !v) return;
                            pointer(T.a, static_cast<uintptr_t>(v), kMax, depth);
                        }
                        return;
                    }
                    uintptr_t lo = 0, hi = 0;
                    ObjectBoundsFn b = g_bounds.load(std::memory_order_acquire);
                    if (esize && isSmash(addr) && b && b(addr, &lo, &hi) && addr < hi) {
                        count = (hi - addr) / esize;
                    } else {
                        bump(myStats().unbounded);
                        return;
                    }
                }
                if (!esize) return;
                if (count > kMaxElems) count = kMaxElems;
                for (size_t i = 0; i < count && gate != kSkip; ++i) walk(T.a, addr + i * esize, esize, depth + 1);
                return;
            }
            case gen::kUnion:
                for (uint32_t k = 0; k < T.n && gate != kSkip; ++k) walk(gen::kVariants[T.a + k], addr, size, depth + 1);
                return;
            default:
                return;
        }
    }
};

namespace {
bool keysMatch(const gen::Call& c, const uint64_t* a) {
    for (uint32_t k = 0; k < c.nkeys; ++k) {
        const gen::Key& key = gen::kKeys[c.key0 + k];
        if (Walker::mask(a[key.arg], key.w ? key.w : 8) != Walker::mask(key.val, key.w ? key.w : 8)) return false;
    }
    return true;
}
}  // namespace
#endif

namespace {
// Every argument that points into smash memory, pinned to the end of its
// object; for an ioctl, also its command's encoded argument size, and the
// pointers found in that argument (one level).
void fallback(Guard& g, long nr, const uint64_t* a) {
    bump(myStats().fallback);
#if defined(__linux__) || defined(__APPLE__)
#if defined(__linux__)
    if (nr == SYS_ioctl) {
        const uint64_t cmd = a[1] & 0xffffffffu;
        const unsigned dir = static_cast<unsigned>((cmd >> 30) & 3);  // _IOC_WRITE | _IOC_READ
        const size_t sz = static_cast<size_t>((cmd >> 16) & 0x3fff);  // _IOC_SIZE
#else
    if (nr == gen::kIoctlNr) {
        const uint64_t cmd = a[1] & 0xffffffffu;
        const unsigned dir = static_cast<unsigned>((cmd >> 30) & 3);  // IOC_IN | IOC_OUT
        const size_t sz = static_cast<size_t>((cmd >> 16) & 0x1fff);  // IOCPARM_LEN
#endif
        const uintptr_t p = static_cast<uintptr_t>(a[2]);
        if (dir && sz && p) {
            g.pinObject(p, sz);
            for (size_t off = 0; off + 8 <= sz; off += 8) {
                uint64_t v = 0;
                if (g.load(p + off, 8, &v) && isSmash(static_cast<uintptr_t>(v)))
                    g.pinObject(static_cast<uintptr_t>(v), kMax);
            }
        }
    }
#else
    (void)nr;
#endif
    for (int i = 0; i < 8; ++i)
        if (isSmash(static_cast<uintptr_t>(a[i]))) g.pinObject(static_cast<uintptr_t>(a[i]), kMax);
}
}  // namespace

void Guard::enter(long nr, const uint64_t a[8]) {
    if (!active() || !enabled()) return;
    if (SmashThreadFn st = g_smash_thread.load(std::memory_order_acquire); st && st()) return;  // smash's own threads
#if defined(SMASH_SYSGUARD_HAVE_TABLE)
    constexpr long kNrs = static_cast<long>(sizeof(gen::kByNr) / sizeof(gen::kByNr[0]));
    if (nr < 0 || nr >= kNrs || gen::kByNr[nr].first == gen::kUnknownNr) {
        fallback(*this, nr, a);
        return;
    }
    if (gen::kByNr[nr].n == 0) return;  // known: takes no user memory
    bump(myStats().calls);
    const gen::NrRange r = gen::kByNr[nr];
    FdInfo fds[8];
    Walker w{*this, a, fds};
    bool keyed = false, matched = false;
    // Unconditional variants come first (gen_table.py sorts them so): what
    // they pin, a conditional variant re-pins without an fd check.
    for (uint32_t c = r.first; c < r.first + r.n; ++c) {
        const gen::Call& call = gen::kCalls[c];
        if (call.nkeys) {
            keyed = true;
            if (!keysMatch(call, a)) continue;
        }
        w.begin(call);
        if (w.gate == Walker::kPending) {
            if (!call.nkeys && w.cannotPin(c)) continue;
            w.decideIfLong();
        }
        for (uint32_t k = 0; k < call.nargs && w.gate != Walker::kSkip; ++k) {
            const gen::Arg& arg = gen::kArgs[call.arg0 + k];
            if (gen::kTypes[arg.t].kind != gen::kPtr) continue;
            w.pointer(arg.t, static_cast<uintptr_t>(a[arg.i]), w.lenOf(arg.len, 0), 0);
        }
        // A variant still pending at the end pinned nothing new: whether it
        // applies changes nothing, so it counts as a match (as before). One
        // whose fd is not its kind does not: when no keyed variant is left,
        // the command is not one the descriptions know for this fd, and the
        // fallback applies.
        if (call.nkeys && w.gate != Walker::kSkip) matched = true;
    }
    if (keyed && !matched) fallback(*this, nr, a);
#else
    fallback(*this, nr, a);
#endif
}

}  // namespace sysguard
}  // namespace smash
