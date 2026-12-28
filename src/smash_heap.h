#pragma once
#include <cerrno>
#include <cmath>
#include <chrono>
#include "smash/config.h"
#include "core/bootstrap_alloc.h"
#include "core/size_classes.h"
#include "core/span.h"
#include "core/page_map.h"
#include "core/slab.h"
#include "core/large_alloc.h"
#include "core/thread_cache.h"
#include "vm/vm_region.h"
#include "vm/page_state.h"
#include "vm/fault_handler.h"
#include "sysguard/sysguard.h"
#include "compress/compress_store.h"
#include "compress/compress_engine.h"
#include "compress/compressor_thread.h"
#include "util/bitops.h"
#include "util/safe_printf.h"  // allocation-free snprintf for malloc-path diagnostics
#include <alloc8/alloc8.h>     // alloc8_caller_ra: app allocation site captured at wrapper entry
#include <cstddef>
#include <cstdint>
#include <ctime>     // clock_gettime: fork-child compressor restart delay
#include <atomic>
#include <dlfcn.h>
#if defined(__linux__)
#include <sched.h>   // sched_getcpu (vDSO) for CPU-indexed arena routing
#include <link.h>    // dl_iterate_phdr: image table for the call-site hash
#include <pthread.h> // pthread_self: the stdio allocation-site probe
#endif
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <pthread.h>  // pthread_cpu_number_np for CPU-indexed arena routing
#endif

namespace smash {
// Current CPU id, or -1 if unavailable. Used to index arena routing by core
// rather than by thread (see callsiteArena / cpuArenaHash). Both fast paths
// avoid a syscall:
//   Linux : sched_getcpu()        — vDSO, ~3ns.
//   macOS : pthread_cpu_number_np — reads the thread-local commpage, ~2ns
//           (macOS 11.0+; same primitive Hoard uses in threadpoolheap.h).
[[gnu::always_inline]]
inline int currentCpu() {
#if defined(__linux__)
    return sched_getcpu();
#elif defined(__APPLE__)
    size_t cpu = 0;
    if (pthread_cpu_number_np(&cpu) == 0) return static_cast<int>(cpu);
    return -1;
#else
    return -1;
#endif
}
}  // namespace smash

namespace smash {

// Counts threadInit() calls. The first call is the main thread during early
// init (before _objc_init completes). We defer compression start until the
// second threadInit() call, which only happens after full init is complete.
extern std::atomic<int> g_thread_init_count;

// Global pointer to the VmRegion, used by syscall wrappers to warm pages.
// Set after SmashHeap construction when compression is enabled.
extern VmRegion* g_smash_vm_region;

// True while the SmashHeap constructor runs. The syscall wrappers' lazy
// dlsym() must not run then: on glibc < 2.34 dlsym callocs its dlerror state,
// which re-enters the heap being constructed and spins in getHeap() (every
// preloaded process hung on Ubuntu 20.04 / Debian 11 once init called the
// interposed open()). They use their raw-syscall fallback instead.
inline std::atomic<bool> g_heap_constructing{false};

// Global pointer to the PageStateTable, used by the mmap / Mach VM
// interposers to mark newly-tracked external pages as ACTIVE (or EMPTY
// on unmap). Set when compression is initialized; nullptr otherwise.
// Same lifetime contract as g_smash_vm_region.
extern PageStateTable* g_smash_page_states_for_external;

// Global pointer to the PageLockTable, used by the munmap / Mach VM
// DEALLOCATE interposers to serialize external-page untracking against a
// compressor worker mid-snapshot. Without this lock the worker's
// memcpy(page_buf, page_addr, kPageSize) in compressPage can race a concurrent
// munmap that tears down the mapping → SIGSEGV (full-mode external-page race;
// see model/SmashExternalRace.{lean,tla}). Same lifetime as the above.
extern PageLockTable* g_smash_page_locks_for_external;

// Detach hook into the compressor (CompressorThread::detachExternalRange) for
// the external-mapping interposers (src/external_track.h); mode is a
// CompressorThread::ExtDetach. Published with the globals above.
using ExternalDetachFn = size_t (*)(uintptr_t start, uintptr_t end, int mode);
extern std::atomic<ExternalDetachFn> g_smash_external_detach;

// Futex-wait pin hooks into the compressor (CompressorThread::pinWaitPage /
// unpinWaitPage) for the pthread / semaphore wait interposers
// (src/wait_pin.h): while a thread waits on a sync object, the pages holding
// it stay resident and kernel-readable. Published with the globals above.
using WaitPinFn = bool (*)(uintptr_t addr, size_t* idx);
using WaitUnpinFn = void (*)(size_t idx);
extern std::atomic<WaitPinFn> g_smash_wait_pin;
extern std::atomic<WaitUnpinFn> g_smash_wait_unpin;

// ── Alternate signal stack pins ─────────────────────────────────────────────
// The kernel writes each signal frame for an SA_ONSTACK handler (smash's
// fault handler included) onto the thread's alternate stack. That write is a
// kernel-mode access: on a page smash compressed (uffd MISSING, or PROT_NONE
// in the classic path) it fails, and the kernel kills the process (SIGSEGV,
// si_code SI_KERNEL, si_addr 0) instead of running the handler, i.e. on the
// thread's next touch of ANY compressed page. An alternate stack the app
// mallocs lives in smash's heap, and is cold until a signal arrives: Ruby
// mallocs one per thread (16 KiB), so every Puma / Rails process died about
// one cold timeout after boot. The sigaltstack interposers pin the stack's
// pages (the futex / kernel-write pin: settled resident and writable, never
// compressed or protected while pinned) for as long as it is registered:
// pin the new stack, register it, then unpin the previous one, so a signal
// never finds the registered stack unpinned. At most kMax pages are pinned,
// from the top down (frames are pushed from the top). Thread exit unpins
// (threadCleanup). External pages are untracked instead (ext::detachRange).
struct AltStackPins {
    static constexpr int kMax = 16;  // 64 KiB with 4 KiB pages: smash's own alternate stack size
    size_t idx[kMax];
    int n;
};
#if defined(__linux__)
inline __thread __attribute__((tls_model("initial-exec"))) AltStackPins t_altstack_pins;
#else
inline thread_local AltStackPins t_altstack_pins{};
#endif
// Set once any thread holds an alternate-stack pin, so thread exit touches
// t_altstack_pins only in processes that use them (a Mach-O thread_local's
// first access on a thread allocates).
inline std::atomic<bool> g_altstack_pins_used{false};
// SMASH_ALTSTACK_PIN=0 turns the pins off (the regression test's negative
// control).
inline bool altStackPinEnabled() {
    static const bool on = [] {
        const char* v = std::getenv("SMASH_ALTSTACK_PIN");
        return !(v && v[0] == '0');
    }();
    return on;
}
// Pin the smash pages of [sp, sp + size) into *out (out->n = 0 on entry).
inline void pinAltStack(const void* sp, size_t size, AltStackPins* out) {
    out->n = 0;
    if (!altStackPinEnabled()) return;
    VmRegion* vm = g_smash_vm_region;
    WaitPinFn pin = g_smash_wait_pin.load(std::memory_order_acquire);
    if (!vm || !pin || !sp || !size) return;
    const auto lo = reinterpret_cast<uintptr_t>(sp);
    if (lo + size < lo) return;
    constexpr uintptr_t kMask = ~(uintptr_t{kPageSize} - 1);
    const uintptr_t first = lo & kMask;
    for (uintptr_t pg = (lo + size - 1) & kMask; out->n < AltStackPins::kMax; pg -= kPageSize) {
        const uintptr_t at = pg < lo ? lo : pg;  // a byte of the stack on this page
        if (vm->contains(at)) {
            size_t idx = 0;
            if (pin(at, &idx)) out->idx[out->n++] = idx;
            // A settle can fail (VMA cap) and leave the page protected: fault
            // it in now, in user mode (as KernelGuard does).
            __atomic_fetch_or(reinterpret_cast<unsigned char*>(at), static_cast<unsigned char>(0),
                              __ATOMIC_RELAXED);
        }
        if (pg == first) break;
    }
}
inline void unpinAltStack(AltStackPins* p) {
    WaitUnpinFn unpin = g_smash_wait_unpin.load(std::memory_order_acquire);
    if (unpin)
        for (int k = 0; k < p->n; ++k) unpin(p->idx[k]);
    p->n = 0;
}
// The interposers' body: the caller's (already detached) stack is pinned
// before the real sigaltstack, the previous one unpinned only once it is no
// longer registered.
template <typename Real>
inline int sigaltstackPinned(const stack_t* ss, stack_t* old, Real real) {
    const bool reg = ss && !(ss->ss_flags & SS_DISABLE) && ss->ss_sp && ss->ss_size;
    AltStackPins fresh;
    fresh.n = 0;
    if (reg) pinAltStack(ss->ss_sp, ss->ss_size, &fresh);
    const int rc = real(ss, old);
    if (!ss) return rc;  // a query changes nothing
    if (rc != 0) {
        unpinAltStack(&fresh);
        return rc;
    }
    if (fresh.n) g_altstack_pins_used.store(true, std::memory_order_relaxed);
    if (fresh.n || g_altstack_pins_used.load(std::memory_order_relaxed)) {
        unpinAltStack(&t_altstack_pins);
        t_altstack_pins = fresh;
    }
    return rc;
}
// Thread exit: the thread's alternate stack goes away with it.
inline void releaseAltStackPins() {
    if (g_altstack_pins_used.load(std::memory_order_relaxed)) unpinAltStack(&t_altstack_pins);
}

// Profile-driven skip flag for external page tracking. Set by the
// compressor when loading a profile that marks external pages as hot.
// When true, mmap interposers skip the per-page tracking loop entirely,
// avoiding the O(pages) overhead for each TBB arena allocation.
// (Defined as an inline variable in compress/compressor_thread.h, included
// above — no separate declaration needed here.)

// TLS variables on the malloc fast path are declared extern at namespace
// scope with tls_model("initial-exec"), and defined in smash_heap.cpp.
// libsmash is always loaded via LD_PRELOAD (so its TLS block is part of
// the startup-time TLS reservation), which makes initial-exec safe.
// Without this, the compiler emits __tls_get_addr indirections for
// every static-local thread_local in an inline function, costing one
// dependent indirect call per TLS access on the hot path.
// Per-thread memo of callsiteArena()'s result, keyed on (ra, size class); see
// callsiteArena(). Shared by the inlined hit path and the out-of-line miss
// path: a thread_local below, or a ThreadState field on macOS arm64.
struct ArenaMemo { uintptr_t key; uint8_t base; bool valid; };
inline constexpr size_t kArenaMemoSlots = 256;  // power of 2

#include "util/tsd_slot.h"
#if defined(SMASH_USE_TSD)
#if !defined(ALLOC8_HAS_CALLER_RA_HOOK)
#error "SMASH_TSD_SLOT needs an alloc8 with ALLOC8_CALLER_RA_HOOK (alloc8 main >= feat/caller-ra-hook); \
otherwise the caller hint is never written and call-site arenas collapse. Update alloc8 or configure -DSMASH_TSD_SLOT=OFF."
#endif
// macOS: the hot per-thread fields live in one ThreadState reached through a
// reserved TSD slot (see util/tsd_slot.h) instead of thread_locals, each of
// which costs a _tlv_get_addr call per access on Mach-O. The names below
// expand to fields of the current thread's ThreadState, so the code that
// uses them is unchanged.
inline constexpr uint64_t kThreadStateMagic = 0x4453545f48534d53ULL;  // "SMSH_TSD"
struct ThreadState {
    void* caller_ra = nullptr;          // MUST stay first: ALLOC8_CALLER_RA_HOOK writes slot[0]
    ThreadCache* thread_cache = nullptr;
    ThreadCache* fast_tc = nullptr;     // see g_fast_tc
    uintptr_t arena_stack_base = 0;
    uintptr_t arena_entry_frame = 0;    // see g_arena_entry_frame
    int full_mode_cached = -1;
    bool computing_stack_base = false;  // computeThreadStackBase() reentrancy guard
    uint32_t arena_tid = 0;             // threadArenaTid() + 1; 0 = not yet assigned
    bool compressor_thread = false;     // see isCompressorThread()
    uint64_t magic = kThreadStateMagic; // identifies our object in the slot
    ThreadState* next_free = nullptr;   // free-list link after thread exit
    // callsiteArena() memo, read on every small malloc. Last, so the hot
    // scalars above share cache lines; zeroed (all invalid) on (re)use.
    ArenaMemo arena_memo[kArenaMemoSlots] = {};
};
static_assert(offsetof(ThreadState, caller_ra) == 0, "caller_ra must be first");

// Cold path (smash_heap.cpp): set up (or reuse) this thread's state; returns a
// thread_local fallback only if BootstrapAlloc is exhausted.
ThreadState* threadStateSlow();
void threadStateAtforkPrepare();
void threadStateAtforkParent();
void threadStateAtforkChild();

[[gnu::always_inline]] inline ThreadState* threadState() {
    auto* ts = static_cast<ThreadState*>(tsdGet());
    if (__builtin_expect(ts == nullptr, 0)) ts = threadStateSlow();
    return ts;
}
#define g_thread_cache     (::smash::threadState()->thread_cache)
#define g_fast_tc          (::smash::threadState()->fast_tc)
#define g_full_mode_cached (::smash::threadState()->full_mode_cached)
#define g_arena_stack_base (::smash::threadState()->arena_stack_base)
#define g_arena_entry_frame (::smash::threadState()->arena_entry_frame)
#define g_arena_memo       (::smash::threadState()->arena_memo)
#else
extern __attribute__((tls_model("initial-exec")))
    thread_local ThreadCache* g_thread_cache;

extern __attribute__((tls_model("initial-exec")))
    thread_local int g_full_mode_cached;  // -1 = unknown, 0 = bypass, 1 = full

// This thread's cache, published ONLY when the lean entry points
// (SmashFastRedirect in smash_heap.cpp) may use it: full mode, no free()
// diagnostics, heap constructed. One TLS load then gates the whole fast
// path -- no heap-state, mode or diagnostics checks per call. Null means
// "take the full path", which handles every mode and every first call.
extern __attribute__((tls_model("initial-exec")))
    thread_local ThreadCache* g_fast_tc;

// Compressor thread bypass flag — defined as inline thread_local in
// compressor_thread.h (included above). Used here on the malloc fast path.

// Stack-base anchor for callsiteArena()'s LLAMA-style depth bucket. Caches the
// thread's TRUE stack base (highest address), computed once. depth_bucket is the
// OFFSET of the current frame below this base, so it is ASLR-invariant and
// history-free. Runs on every malloc; file-scope initial-exec TLS keeps it a
// direct tpidr_el0 + offset load, not the __tls_get_addr call a function-local
// thread_local in an inline function would emit. 0 = not yet computed.
//
// This replaced a drifting reference (the shallowest frame seen so far, reset
// whenever a shallower allocation occurred): that made depth depend on
// allocation history and vary run-to-run — measured as bimodal arena
// assignments / RSS on rocksdb. Anchoring to the real stack base removes the
// drift while preserving the depth signal.
extern __attribute__((tls_model("initial-exec")))
    thread_local uintptr_t g_arena_stack_base;
extern __attribute__((tls_model("initial-exec")))
    thread_local uintptr_t g_arena_entry_frame;
#endif  // SMASH_USE_TSD

#if !defined(SMASH_USE_TSD)
extern __attribute__((tls_model("initial-exec")))
    thread_local ArenaMemo g_arena_memo[kArenaMemoSlots];
#endif

// Resolve the thread's true stack base once and cache it in g_arena_stack_base.
// Cold: only the first allocation per thread (plus any reentrant allocations the
// query itself makes) reaches here.
[[gnu::cold, gnu::noinline]]
inline uintptr_t computeThreadStackBase(uintptr_t frame) {
    // Reentrancy guard: on glibc, pthread_getattr_np() reads /proc/self/maps for
    // the main thread and calls malloc — which re-enters this via callsiteArena.
    // A reentrant call returns its own frame (depth 0 for that allocation) and
    // does NOT cache; the outer call resolves and caches the real base.
    //
    // With the TSD slot (macOS arm64) the guard is a ThreadState field, NOT a
    // thread_local: on Mach-O the first access to a dylib thread_local on a
    // thread runs dyld's TLV instantiation, which mallocs -- through the
    // default zone, i.e. back into smash's slow path, which lands here again
    // before the guard exists. A thread whose first smash TLV touch happened
    // here recursed until its stack overflowed (SIGBUS/SIGILL in
    // _tlv_get_addr; measured in Firefox Nightly on a CoreFoundation worker).
#if defined(SMASH_USE_TSD)
    bool& computing = ::smash::threadState()->computing_stack_base;
#else
    static __attribute__((tls_model("initial-exec")))
        thread_local bool computing = false;
#endif
    if (computing) return frame;
    computing = true;
    uintptr_t base = frame;
#if defined(__APPLE__)
    // Returns the base (highest address); allocation-free.
    if (void* b = pthread_get_stackaddr_np(pthread_self()))
        base = reinterpret_cast<uintptr_t>(b);
#elif defined(__linux__)
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        void* addr = nullptr; size_t size = 0;
        if (pthread_attr_getstack(&attr, &addr, &size) == 0 && addr && size)
            base = reinterpret_cast<uintptr_t>(addr) + size;  // low addr + size = top
        pthread_attr_destroy(&attr);
    }
#endif
    if (base < frame) base = frame;   // sanity: base is the highest (shallowest) addr
    g_arena_stack_base = base;
    computing = false;
    return base;
}

// True on smash's compressor threads (their allocations bypass the slab).
// TSD slot: a ThreadState field, set via g_mark_compressor_thread_hook (see
// compressor_thread.h) -- no thread_local read on the malloc path.
inline bool isCompressorThread() {
#if defined(SMASH_USE_TSD)
    return ::smash::threadState()->compressor_thread;
#else
    return g_compressor_thread;
#endif
}

// Per-thread monotonic id for thread-hashed arena routing (kThreadArenaHash).
// With the TSD slot it lives in ThreadState, not a thread_local, for the same
// reason as computeThreadStackBase()'s guard: a Mach-O TLV's first access on a
// thread mallocs back into this slow path (measured: unbounded recursion in
// _tlv_get_addr via callsiteArenaSlow's `tid` in Firefox Nightly).
inline uint32_t threadArenaTid() {
    static std::atomic<uint32_t> next_tid{0};
#if defined(SMASH_USE_TSD)
    auto* ts = ::smash::threadState();
    if (ts->arena_tid == 0)
        ts->arena_tid = next_tid.fetch_add(1, std::memory_order_relaxed) + 1;
    return ts->arena_tid - 1;
#else
    thread_local uint32_t tid = next_tid.fetch_add(1, std::memory_order_relaxed);
    return tid;
#endif
}

[[gnu::always_inline]]
inline uintptr_t threadStackBase() {
    uintptr_t base = g_arena_stack_base;
    if (base == 0) [[unlikely]]
        base = computeThreadStackBase(
            reinterpret_cast<uintptr_t>(__builtin_frame_address(0)));
    return base;
}

// ── Arena routing key: (call site, stack-depth bucket, size class) ──────────
// The depth bucket is the allocation's frame offset below the thread's stack
// base in 2^kArenaDepthShift-byte units (default 16 KB; build with
// -DSMASH_ARENA_DEPTH_SHIFT=N to change). It is part of BOTH the routing hash
// and the per-thread memo key: keying the memo on (ra, sc) alone froze each
// site's arena at the depth of its first allocation on the thread.
//
// The stack pointer must be read at the same point on every path, or the lean
// entry (inlined into xxmalloc) and the full path (a couple of frames deeper)
// would compute different buckets for one call site and the lean path would
// never hit the memo. So the lean entry passes its SP to the full path in
// g_arena_entry_frame (set only when it falls through); the full path uses
// that if present, else its own.
//
// Cost: the memo is per-thread and a thread's stack never moves, so the KEY
// uses the absolute bucket (sp >> shift) — one register read, no TLS load.
// Only the miss path's hash needs the thread-relative depth; it measures it
// from the stack base rounded up to a bucket boundary, so relative and
// absolute buckets coincide and one key always maps to one arena.
#ifndef SMASH_ARENA_DEPTH_SHIFT
#define SMASH_ARENA_DEPTH_SHIFT 14
#endif
inline constexpr unsigned kArenaDepthShift = SMASH_ARENA_DEPTH_SHIFT;

[[gnu::always_inline]]
inline uintptr_t currentStackPointer() {
    uintptr_t sp;
#if defined(__x86_64__)
    __asm__("mov %%rsp, %0" : "=r"(sp));
#elif defined(__aarch64__)
    __asm__("mov %0, sp" : "=r"(sp));
#else
    sp = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
#endif
    return sp;
}

// Memo-key component: absolute bucket of the stack pointer.
[[gnu::always_inline]]
inline uint8_t arenaKeyDepth(uintptr_t sp) {
#if defined(SMASH_ABLATION_NO_DEPTH)
    (void)sp;
    return 0;
#else
    return static_cast<uint8_t>((sp >> kArenaDepthShift) & 0xFF);
#endif
}

// Routing-hash component (miss path): thread-relative depth bucket, measured
// from the bucket-aligned stack base so it is a function of arenaKeyDepth().
inline uint8_t arenaDepthBucket(uintptr_t sp) {
#if defined(SMASH_ABLATION_NO_DEPTH)
    (void)sp;
    return 0;
#else
    const uintptr_t top = (threadStackBase() >> kArenaDepthShift) + 1;  // bucket above base
    const uintptr_t b = sp >> kArenaDepthShift;
    return top > b ? static_cast<uint8_t>((top - b - 1) & 0xFF) : 0;
#endif
}

// User-space addresses fit in 48 bits, so depth (bits 48-55) and size class
// (56-63) never alias the return address.
[[gnu::always_inline]]
inline uintptr_t arenaMemoKey(uintptr_t ra, uint8_t sc, uint8_t depth) {
    return ra ^ (static_cast<uintptr_t>(sc) << 56) ^ (static_cast<uintptr_t>(depth) << 48);
}

// Frame to measure depth from in the full malloc path (see above).
[[gnu::always_inline]]
inline uintptr_t takeArenaEntryFrame(uintptr_t own_frame) {
    uintptr_t f = g_arena_entry_frame;
    if (f) { g_arena_entry_frame = 0; return f; }
    return own_frame;
}

[[gnu::always_inline]]
inline ThreadCache*& currentThreadCache() { return g_thread_cache; }

// Immutable after SmashHeap construction: the contiguous arena's range and
// its flat page -> Span* table, so the lean free() entry can resolve a span
// with one subtraction, one compare and one load, without touching the heap
// object. size == 0 (no arena / no table) sends every free down the full path.
struct FastSpanTable {
    uintptr_t base = 0;
    uintptr_t size = 0;
    std::atomic<Span*>* table = nullptr;
    std::atomic<uint16_t>* tags = nullptr;   // VmRegion page tags (see page_tag_)
};
inline FastSpanTable g_fast_span_table;


// CPU-indexed arena routing (SMASH_CPU_ARENA, default OFF). When set,
// callsiteArena() mixes the running CPU id (sched_getcpu on Linux,
// pthread_cpu_number_np on macOS — same primitive Hoard uses) into the arena
// hash instead of a per-thread monotonic id.
//
// DEFAULT OFF — measured a NET REGRESSION on Hoard Larson: ~22% slower at 32
// threads (125M vs 161M ops/s) and no win at 64t. Root cause: smash mixes the
// lane id into a hash that is then masked to getNumArenas() (64 here) shared
// arenas — so CPU-indexing does NOT give a thread a dedicated arena, it only
// reshuffles which hash collisions occur, and the high-entropy tid hash
// distributes into 64 buckets slightly better. Hoard's win comes from indexing
// a TRUE per-CPU cache array directly (caches[cpu], no shared lock); replicating
// that in smash needs per-CPU/per-core slab lanes, not a hash tweak. Kept as an
// opt-in knob for hosts where CPU-locality routing helps (e.g. arena count ≈
// CPU count). See the deferred-free work for the actual contention fix.
[[gnu::cold, gnu::noinline]]
inline int cpuArenaHashInit(std::atomic<int>& cached) {
    const char* e = std::getenv("SMASH_CPU_ARENA");
    int v = (e && e[0] == '1') ? 1 : 0;  // default OFF; opt in with SMASH_CPU_ARENA=1
    cached.store(v, std::memory_order_relaxed);
    return v;
}

[[gnu::always_inline]]
inline bool cpuArenaHash() {
    // Hand-rolled lazy init (not a magic static) — this runs on every malloc,
    // so the guard-variable acquire-load would sit on the hot path. The
    // getenv/parse init body is outlined into a cold, noinline helper: written
    // inline in the [[unlikely]] branch, GCC keeps it in the hot function
    // body (bigger frame, extra spills at every call site) — measured
    // +1.7 ns/op on an x86-64 malloc/free loop.
    static std::atomic<int> cached{-1};   // constant-init: no guard
    int v = cached.load(std::memory_order_relaxed);
    if (v < 0) [[unlikely]] v = cpuArenaHashInit(cached);
    return v == 1;
}

// True iff a free()-path diagnostic env var is set (SMASH_COUNT_FREE counts
// every free; SMASH_TRACE_FOREIGN_FREE logs foreign frees). When either is
// active the inlined free() fast path is disabled so every free is routed
// through freeSlow() — keeping the counters/traces complete. One-shot, so the
// steady-state cost is a single predictable branch.
[[gnu::cold, gnu::noinline]]
inline int freeDiagnosticsActiveInit(std::atomic<int>& cached) {
    const char* c = std::getenv("SMASH_COUNT_FREE");
    const char* t = std::getenv("SMASH_TRACE_FOREIGN_FREE");
    int v = ((c && c[0] == '1') || (t && t[0] == '1')) ? 1 : 0;
    cached.store(v, std::memory_order_relaxed);
    return v;
}

[[gnu::always_inline]]
inline bool freeDiagnosticsActive() {
    // Hand-rolled lazy init (not a magic static) — this runs on every free,
    // so the guard-variable acquire-load would sit on the hot path. Init is
    // outlined cold (see cpuArenaHash()).
    static std::atomic<int> cached{-1};   // constant-init: no guard
    int v = cached.load(std::memory_order_relaxed);
    if (v < 0) [[unlikely]] v = freeDiagnosticsActiveInit(cached);
    return v == 1;
}

// SMASH_PASSTHROUGH=1: smash passes all malloc/free to system allocator.
// Used to isolate whether issues are caused by smash's allocation logic
// or just by having the library loaded at all.
[[gnu::always_inline]]
inline bool isPassthroughMode() {
    static const bool passthrough = [] {
        const char* v = std::getenv("SMASH_PASSTHROUGH");
        return v && v[0] == '1';
    }();
    return passthrough;
}

// One-shot cache of "full mode" (= not compress-only, not large-only, no
// eager-zero, not passthrough).  If any of those env-var modes is on, the
// malloc fast path has to bypass to the slow path; if none, the fast path
// is safe.
[[gnu::always_inline]]
inline bool fullMallocPath() {
    int s = g_full_mode_cached;
    if (s < 0) [[unlikely]] {
        s = (!isCompressOnlyMode()
          && !isLargeOnlyMode()
          && !isEagerZeroMode()
          && !isPassthroughMode()) ? 1 : 0;
        g_full_mode_cached = s;
    }
    return s == 1;
}

// Whether the lean entry points may run at all in this build/process.
// Compile-time features that change the small-object path disable them.
inline bool leanEntriesAllowed() {
#if defined(SMASH_ABLATION_NO_CALLSITE_ARENA) || defined(SMASH_NO_ARENA_MEMO)
    return false;
#else
    if constexpr (kColdArenaFeedback || kMeasureCohorts) return false;
    // Age ordering routes frees by span age in SmashHeap::free. (TAP keeps
    // the lean paths: the lean free reads page temperature from the tag.)
    if (Slab::ageOrderEnabled()) return false;
    return fullMallocPath() && !freeDiagnosticsActive();
#endif
}

// ── System malloc/free pointers for compress-only mode ──────────────────────
// Resolved early before any malloc interposition is active.
using MallocFn = void*(*)(size_t);
using FreeFn = void(*)(void*);
using CallocFn = void*(*)(size_t, size_t);
using ReallocFn = void*(*)(void*, size_t);
using MemalignFn = int(*)(void**, size_t, size_t);
using MallocSizeFn = size_t(*)(const void*);

struct SystemAllocFns {
    MallocFn malloc = nullptr;
    FreeFn free = nullptr;
    CallocFn calloc = nullptr;
    ReallocFn realloc = nullptr;
    MemalignFn posix_memalign = nullptr;
    MallocSizeFn malloc_size = nullptr;
    // Set when a host allocator handed smash its own functions to use as the
    // "system" allocator (Firefox's mozjemalloc via replace_init, see
    // integrations/moz_replace_malloc.inc). resolve() must then never
    // overwrite them: every pointer smash does not own belongs to that host.
    bool pinned = false;

    // Find the pre-interposition original of a function by scanning the
    // __DATA,__interpose section.  Each entry is {replacement, original}.
    // Returns nullptr if not found.
#if defined(__APPLE__)
    static void* findOriginal(void* replacement) {
        // The interpose section may be in __DATA or __AUTH_CONST (ARM64e).
        static const char* segments[] = {"__AUTH_CONST", "__DATA"};
        uint32_t n = _dyld_image_count();
        for (uint32_t i = 0; i < n; i++) {
            auto* hdr = reinterpret_cast<const struct mach_header_64*>(
                _dyld_get_image_header(i));
            if (!hdr) continue;
            for (auto* seg : segments) {
                unsigned long sz = 0;
                auto* data = getsectiondata(hdr, seg, "__interpose", &sz);
                if (!data || sz == 0) continue;
                size_t count = sz / (2 * sizeof(void*));
                auto* entries = reinterpret_cast<void* const*>(data);
                for (size_t j = 0; j < count; j++) {
                    if (entries[j * 2] == replacement)
                        return entries[j * 2 + 1];
                }
            }
        }
        return nullptr;
    }
#endif

    void resolve() {
        if (pinned) return;
#if defined(__APPLE__)
        // On macOS, dlsym returns the interposed wrapper, not the real system
        // function.  Read the original from the __DATA,__interpose section.
        void* h = dlopen("/usr/lib/system/libsystem_malloc.dylib", RTLD_NOLOAD);
        if (h) {
            // Get the current (interposed) function addresses, then find
            // their pre-interposition originals.
            void* cur_malloc = dlsym(h, "malloc");
            void* cur_free = dlsym(h, "free");
            void* cur_calloc = dlsym(h, "calloc");
            void* cur_realloc = dlsym(h, "realloc");
            void* cur_memalign = dlsym(h, "posix_memalign");
            void* cur_msize = dlsym(h, "malloc_size");

            malloc = reinterpret_cast<MallocFn>(findOriginal(cur_malloc));
            free = reinterpret_cast<FreeFn>(findOriginal(cur_free));
            calloc = reinterpret_cast<CallocFn>(findOriginal(cur_calloc));
            realloc = reinterpret_cast<ReallocFn>(findOriginal(cur_realloc));
            posix_memalign = reinterpret_cast<MemalignFn>(findOriginal(cur_memalign));
            malloc_size = reinterpret_cast<MallocSizeFn>(findOriginal(cur_msize));
        }
#elif defined(__linux__)
        // Re-entrancy guard. glibc < 2.34's dlsym allocates its dlerror state
        // with calloc, which lands back here (large-only calloc → resolve()
        // → dlsym → calloc → ...) and recursed until the stack overflowed:
        // SMASH_LARGE_ONLY=1 SIGSEGV'd at startup on Ubuntu 20.04 / Debian 11
        // (glibc 2.31). A nested call returns with the pointers still null;
        // every caller already handles that (large-only falls through to the
        // smash slab; the other paths return nullptr, which glibc's
        // _dlerror_run tolerates by using its static fallback state).
        // Only same-thread nesting (dlsym's calloc) bails out. Another thread
        // that arrives mid-resolution waits for it instead: bailing there
        // would hand it null pointers, and the passthrough / compressor-thread
        // paths turn a null system malloc into a spurious nullptr return.
        static thread_local __attribute__((tls_model("initial-exec"))) bool in_resolve = false;
        if (in_resolve) return;
        static std::atomic<bool> resolving{false};
        while (resolving.exchange(true, std::memory_order_acq_rel)) {
            sched_yield();
        }
        in_resolve = true;
        struct Clear {
            ~Clear() { in_resolve = false; resolving.store(false, std::memory_order_release); }
        } clear;
        malloc = reinterpret_cast<MallocFn>(dlsym(RTLD_NEXT, "malloc"));
        free = reinterpret_cast<FreeFn>(dlsym(RTLD_NEXT, "free"));
        calloc = reinterpret_cast<CallocFn>(dlsym(RTLD_NEXT, "calloc"));
        realloc = reinterpret_cast<ReallocFn>(dlsym(RTLD_NEXT, "realloc"));
        posix_memalign = reinterpret_cast<MemalignFn>(dlsym(RTLD_NEXT, "posix_memalign"));
        malloc_size = reinterpret_cast<MallocSizeFn>(dlsym(RTLD_NEXT, "malloc_usable_size"));

        // SMASH_DEBUG_RESOLVE=1: verify dlsym returned glibc's malloc, not our
        // own. This catches the case where the dynamic linker still resolves
        // RTLD_NEXT to libsmash itself (which would cause infinite recursion or
        // silent passthrough no-ops).
        if (std::getenv("SMASH_DEBUG_RESOLVE")) {
            char buf[256];
            Dl_info info{};
            if (malloc && dladdr(reinterpret_cast<void*>(malloc), &info)) {
                int n = smash::safe_snprintf(buf, sizeof(buf),
                    "[smash debug] system malloc resolved to %s\n",
                    info.dli_fname ? info.dli_fname : "?");
                if (n > 0) (void)!::write(2, buf, (size_t)n);
            } else {
                (void)!::write(2, "[smash debug] system malloc NOT resolved\n", 41);
            }
        }
#endif
    }
};

extern SystemAllocFns g_system_alloc;

// ── Allocations the dynamic linker makes (Linux) ─────────────────────────
// glibc frees an exiting thread's stack, and the stacks it keeps cached for
// earlier threads, with EVERY signal blocked (start_thread ->
// __nptl_deallocate_stack -> __nptl_free_stacks -> _dl_deallocate_tls), and
// _dl_deallocate_tls reads each stack's DTV, which ld.so calloc'd when the
// thread was created and rarely touches again. A cached stack's DTV sits idle
// until the cache overflows, so smash reclaimed its page; the read then
// faulted with the fault signal blocked, the kernel forced the default
// action, and the whole process died with SIGBUS (uffd) / SIGSEGV (PROT_NONE):
// clangd closing files (its ASTWorker threads exit), rust-analyzer and cargo
// at shutdown. A fault there can never be handled, so memory ld.so allocates
// (DTVs, dynamic TLS blocks, link maps) is served by the system allocator and
// never compressed or protected; it is a few hundred bytes per thread. The
// caller is ld.so when the allocation's return address (appCallerRA) lies in
// its executable segment, found from AT_BASE at startup. free / realloc find
// such pointers by address (not smash's), as for every foreign pointer.
// tests/thread_exit_tls_test.cpp; model/SmashBlockedFault.tla.
// SMASH_RTLD_SYSTEM_ALLOC=0 turns it off (negative control).
struct RtldRange {
    uintptr_t lo = 0, hi = 0;  // [lo, hi): ld.so's executable segment; empty until init
};
extern RtldRange g_rtld_text;
void initRtldRange();  // smash_heap.cpp, at the system-allocator constructor
[[gnu::always_inline]] inline bool fromDynamicLinker(uintptr_t ra) {
    return ra - g_rtld_text.lo < g_rtld_text.hi - g_rtld_text.lo;
}

// ── Stream structures and buffers libc allocates ─────────────────────────
// glibc's stdio moves data between a FILE's buffer and the kernel with its
// own internal read() / write(), which smash's wrappers never see, from any
// entry point (fscanf, fprintf, fputs, getline, exit()'s flush, ...). A call
// that blocks in the kernel (a pipe with no data, or a full one) outlives the
// cold timeout, the compressor reclaims the buffer page under it, and the
// kernel's copy fails with EFAULT (clangd: "Transport error: Bad address").
// The buffer is malloc'd by _IO_file_doallocate, the FILE itself (whose
// 1-byte _shortbuf is the buffer of an unbuffered stream) by fopen's
// __fopen_internal, fdopen and popen. Those allocations are served by the
// system allocator, like ld.so's above, so no stdio path can hand the kernel
// a compressed stream buffer.
//
// The call sites are found by probing at startup (probeStdioAllocSites, in
// smash_heap.cpp): fopen + fgetc + fdopen on /dev/null, recording the return
// address of each malloc whose result became the FILE or its buffer. That
// needs no symbol table (__fopen_internal is a hidden symbol) and does not
// depend on the glibc version (2.28 through 2.40 allocate the same way).
// popen's FILE is matched by popen's code range (it cannot be probed without
// spawning a shell). Linux only: on macOS 26 libc's __smakebuf reaches
// malloc through libmalloc's shared _malloc_type_malloc_outlined shim, so the
// immediate caller names no stdio call site (matching it would move every
// typed allocation to the system allocator). macOS needs none of this:
// libsystem_c moves stream data with read$NOCANCEL / write$NOCANCEL, which
// the syscall guard interposes and pins for the whole call (SG_DARWIN_NC,
// src/sysguard/darwin_wrappers.cpp; #186). A buffer the APPLICATION gives setvbuf / setbuf /
// setbuffer is pinned by those wrappers instead (linux_syscall_wrappers.cpp).
// tests/stdio_blocked_read_test.cpp; SMASH_STDIO_SYSTEM_ALLOC=0 turns it off.
struct StdioAllocSites {
    static constexpr int kMax = 4;
    uintptr_t ra[kMax] = {};   // exact return addresses of libc's malloc calls
    int n = 0;
    uintptr_t lo = 0, hi = 0;  // [lo, hi): popen
    // Probe: allocations by the probing thread are recorded (and served by the
    // system allocator, so no arena memo entry is created for their call sites).
    std::atomic<bool> probing{false};
    pthread_t prober{};
    static constexpr int kRec = 32;
    uintptr_t rec_ra[kRec] = {};
    void* rec_ptr[kRec] = {};
    size_t rec_size[kRec] = {};
    int rec_n = 0;
    // What the probe matched: fopen's FILE, its buffer, fdopen's FILE.
    bool found_file = false, found_buf = false, found_fdopen = false;
    // Fail closed: while this is set, the stdio wrappers pin the stream's
    // buffer for each call that can block in the kernel (StreamPin in
    // linux_syscall_wrappers.cpp). It starts set and is cleared only when
    // the probe matched all three sites and no stream that already exists
    // has its buffer (or itself) in smash's heap (decideStdioFallback). It
    // is decided at the constructors (102, then 201, before the compressor
    // starts) and never changes afterwards. SMASH_STDIO_FALLBACK=0 keeps it
    // off (negative control).
    std::atomic<bool> fallback{true};
};
extern StdioAllocSites g_stdio_sites;
void probeStdioAllocSites();  // smash_heap.cpp
// final: the last decision (warns once under SMASH_DEBUG if the fallback is on).
void decideStdioFallback(bool final);  // smash_heap.cpp
[[gnu::always_inline]] inline bool stdioFallback() {
    return g_stdio_sites.fallback.load(std::memory_order_relaxed);
}
[[gnu::always_inline]] inline bool fromStdioAllocSite(uintptr_t ra) {
    const int n = g_stdio_sites.n;
    for (int i = 0; i < n; ++i)
        if (ra == g_stdio_sites.ra[i]) return true;
    return ra - g_stdio_sites.lo < g_stdio_sites.hi - g_stdio_sites.lo;
}
// An allocation smash must not manage: ld.so's, glibc stdio's, or one made
// while probing for the latter.
[[gnu::always_inline]] inline bool systemAllocCaller(uintptr_t ra) {
    return fromDynamicLinker(ra) || fromStdioAllocSite(ra) ||
           g_stdio_sites.probing.load(std::memory_order_relaxed);
}
// Serve one such allocation; record it if this thread is probing.
inline void* systemCallerMalloc(size_t size, uintptr_t ra) {
    void* p = g_system_alloc.malloc(size);
    if (g_stdio_sites.probing.load(std::memory_order_acquire) &&
        pthread_equal(g_stdio_sites.prober, pthread_self()) && g_stdio_sites.rec_n < StdioAllocSites::kRec) {
        g_stdio_sites.rec_ra[g_stdio_sites.rec_n] = ra;
        g_stdio_sites.rec_size[g_stdio_sites.rec_n] = size;
        g_stdio_sites.rec_ptr[g_stdio_sites.rec_n++] = p;
    }
    return p;
}

// The application's allocation call site, for arena routing. alloc8's
// app-facing wrapper entries (malloc/calloc/realloc/memalign/operator new/...)
// store __builtin_return_address(0) into alloc8_caller_ra before dispatching
// to xxmalloc — the only frame where the RA is unambiguous. Reading
// __builtin_return_address here instead is unreliable: how many frames sit
// between the app and this code depends on inlining/LTO/tail-call decisions
// (measured on macOS Release: every RA seen by callsiteArena pointed into
// libsmash's own wrapper code, collapsing all call sites into one arena).
// The RA(0) fallback covers entries that bypass the wrappers — direct
// SmashHeap calls from tests and internal code — where no app site exists.
[[gnu::always_inline]]
inline uintptr_t appCallerRA() {
#if defined(SMASH_USE_TSD)
    if (void* ra = threadState()->caller_ra) [[likely]]
#else
    if (void* ra = alloc8_caller_ra) [[likely]]
#endif
        return reinterpret_cast<uintptr_t>(ra);
    return reinterpret_cast<uintptr_t>(__builtin_return_address(0));
}

class SmashHeap {
    // Slab array sized to kTotalArenas (= kNumArenas when A3 off, 2*kNumArenas
    // when SMASH_COLD_ARENA_FEEDBACK is on).  Layout:
    //   arenas [0, kNumArenas)          — hot sub-arenas (default routing)
    //   arenas [kNumArenas, 2*kNumArenas) — cold sub-arenas (underfilled)
    Slab slabs_[kTotalArenas * kNumClasses];

    // A3 feedback state (unused/untouched when kColdArenaFeedback is false).
    // One entry per (base_arena, size_class).  Compressor bumps the counter
    // after every successful page compression that originated from the
    // corresponding slab; once it crosses kColdArenaThreshold, the sticky
    // bias flag flips to 1 and callsiteArena() routes subsequent
    // allocations to the cold sub-arena for that (arena, sc).
    std::atomic<uint32_t> compress_count_[kNumArenas * kNumClasses]{};
    std::atomic<uint8_t> cold_bias_[kNumArenas * kNumClasses]{};

    // C1b (adaptive cap) feedback.  Per (base_arena, size_class) counter
    // of re-warm events — a page that was COMPRESSED but got faulted back
    // to ACTIVE.  q̂ = decomp / (comp + decomp) is the online Pareto
    // estimator; cached cap values live in adaptive_cap_ so the slab
    // allocateNewSpan path can read them without recomputing every call.
    std::atomic<uint32_t> decompress_count_[kNumArenas * kNumClasses]{};
    std::atomic<uint32_t> adaptive_cap_[kNumArenas * kNumClasses]{};

#ifdef SMASH_POWER_OF_TWO_CHOICES
    // Power-of-two-choices load counters. Per (arena, size_class) allocation
    // count used to pick the less contended arena. Approximate - wrapping and
    // relaxed atomics are fine since we only need relative comparison.
    std::atomic<uint32_t> arena_alloc_count_[kNumArenas * kNumClasses]{};
#endif

    // Cohort measurement arrays (kMeasureCohorts only).  Per-page tracking
    // of first allocating thread ID and RA hash; a "mixed" flag per axis
    // flips when a second distinct value is seen.  Bootstrap-allocated once
    // compression is initialized.
    struct CohortPage {
        uint32_t first_tid;
        uint32_t first_ra;
        uint8_t  mixed_tid;
        uint8_t  mixed_ra;
    };
    CohortPage* cohort_pages_ = nullptr;
    size_t cohort_pages_len_ = 0;

    LargeAlloc large_alloc_;
    PageMap page_map_;

    // ── ASLR-resilient call-site hash cache ─────────────────────────────────
    // Maps (return_address >> 12) -> stable offset within shared object.
    // Resolving the image base is not free (see imageBaseFor), so we cache. The cache is
    // direct-mapped for minimal overhead on the hot path (~2ns vs 0.5ns for
    // the original hash).
    //
    // Design: 4096 entries, direct-mapped by (ra >> 12) hash. Each entry
    // stores the full ra_page key + precomputed stable hash. On collision,
    // we just recompute (rare - most programs have <1000 unique call sites).
    //
    // The cache is shared by all threads, so each entry is a small seqlock:
    // `seq` is odd while one writer fills the entry, and a reader accepts
    // (ra, stable_hash) only if seq was even and unchanged around its loads.
    // Without it two threads missing on the same slot could interleave their
    // two stores and leave {ra_A, hash_B}: every later allocation from call
    // site A would route to B's arena (a homogeneity loss, not a memory-safety
    // bug; ThreadSanitizer reported the plain stores racing the plain loads).
    // All fields are accessed with relaxed atomics plus fences, which compile
    // to plain loads/stores on x86-64; this runs only on arena-memo misses
    // and large allocations, never on the memo-hit malloc path.
    static constexpr size_t kStableBucketCacheSize = 4096;
    static constexpr size_t kStableBucketCacheMask = kStableBucketCacheSize - 1;
    struct alignas(16) StableBucketEntry {
        uintptr_t ra;           // full return address as cache key
        uint32_t stable_hash;   // precomputed ASLR-stable hash
        uint32_t seq;           // even: stable; odd: a writer is filling
    };
    StableBucketEntry stable_bucket_cache_[kStableBucketCacheSize]{};

    // Compute ASLR-resilient hash for a return address.
    // Uses dladdr() to get offset within shared object, caches result.
    [[gnu::always_inline]]
    uint32_t stableCallsiteHash(uintptr_t ra) {
        size_t slot = (ra * 0x9E3779B97F4A7C15ULL) & kStableBucketCacheMask;

        // Fast path: direct cache hit, validated by the entry's seqlock.
        StableBucketEntry& e = stable_bucket_cache_[slot];
        const uint32_t s0 = __atomic_load_n(&e.seq, __ATOMIC_ACQUIRE);
        const uintptr_t key = __atomic_load_n(&e.ra, __ATOMIC_RELAXED);
        const uint32_t hash = __atomic_load_n(&e.stable_hash, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (key == ra && !(s0 & 1) &&
            __atomic_load_n(&e.seq, __ATOMIC_RELAXED) == s0) [[likely]] {
            return hash;
        }

        // Slow path: cache miss, call dladdr and populate
        return stableCallsiteHashSlow(ra, slot);
    }

    // ── Image table: return address -> image base, without dladdr ─────────
    // dladdr() searches the image's symbol table for the closest symbol. We
    // only need the image base (dli_fbase), and for a large image (rustc's
    // librustc_driver) that search costs microseconds; with tens of thousands
    // of allocation sites it dominated rustc's run time (5-6x slowdown).
    // Instead keep a sorted table of loaded images' executable ranges and
    // binary-search it. Rebuilt (from BootstrapAlloc, never malloc) only when
    // an address falls outside every known image, e.g. after dlopen; old
    // tables are leaked so concurrent readers never see freed memory.
    struct ImageRange { uintptr_t lo, hi, base; };
    struct ImageTable { size_t n; ImageRange r[1]; };
    std::atomic<ImageTable*> image_table_{nullptr};
    Spinlock image_table_lock_;

    static void sortRanges(ImageRange* r, size_t n) {
        for (size_t i = 1; i < n; ++i) {           // insertion sort; n ~ 1e3, rare
            ImageRange x = r[i];
            size_t j = i;
            while (j > 0 && r[j - 1].lo > x.lo) { r[j] = r[j - 1]; --j; }
            r[j] = x;
        }
    }

#if defined(__linux__)
    struct PhdrCollect { ImageRange* out; size_t cap; size_t n; };
    static int collectPhdr(struct dl_phdr_info* info, size_t, void* arg) {
        auto* c = static_cast<PhdrCollect*>(arg);
        uintptr_t first = UINTPTR_MAX;
        for (int i = 0; i < info->dlpi_phnum; ++i)
            if (info->dlpi_phdr[i].p_type == PT_LOAD && info->dlpi_phdr[i].p_vaddr < first)
                first = info->dlpi_phdr[i].p_vaddr;
        if (first == UINTPTR_MAX) return 0;
        // dladdr's dli_fbase is the map start: load bias + lowest PT_LOAD vaddr.
        uintptr_t base = info->dlpi_addr + (first & ~uintptr_t(4095));
        for (int i = 0; i < info->dlpi_phnum; ++i) {
            const auto& ph = info->dlpi_phdr[i];
            if (ph.p_type != PT_LOAD || !(ph.p_flags & PF_X)) continue;
            if (c->n < c->cap)
                c->out[c->n++] = {info->dlpi_addr + ph.p_vaddr,
                                  info->dlpi_addr + ph.p_vaddr + ph.p_memsz, base};
        }
        return 0;
    }
#endif

    [[gnu::noinline]]
    ImageTable* rebuildImageTable() {
        LockGuard guard(image_table_lock_);
#if defined(__APPLE__)
        size_t cap = _dyld_image_count() + 64;
#else
        size_t cap = 0;
        dl_iterate_phdr([](struct dl_phdr_info* info, size_t, void* arg) {
            for (int i = 0; i < info->dlpi_phnum; ++i)
                if (info->dlpi_phdr[i].p_type == PT_LOAD) ++*static_cast<size_t*>(arg);
            return 0;
        }, &cap);
        cap += 64;
#endif
        auto* t = static_cast<ImageTable*>(BootstrapAlloc::instance().allocate(
            sizeof(ImageTable) + cap * sizeof(ImageRange), alignof(ImageTable), "image_table"));
        if (!t) return image_table_.load(std::memory_order_acquire);
        size_t n = 0;
#if defined(__APPLE__)
        uint32_t count = _dyld_image_count();
        for (uint32_t i = 0; i < count && n < cap; ++i) {
            auto* hdr = reinterpret_cast<const struct mach_header_64*>(_dyld_get_image_header(i));
            if (!hdr) continue;
            unsigned long size = 0;
            uint8_t* text = getsegmentdata(hdr, "__TEXT", &size);
            if (!text || !size) continue;
            uintptr_t lo = reinterpret_cast<uintptr_t>(text);
            t->r[n++] = {lo, lo + size, reinterpret_cast<uintptr_t>(hdr)};
        }
#else
        PhdrCollect c{t->r, cap, 0};
        dl_iterate_phdr(collectPhdr, &c);
        n = c.n;
#endif
        sortRanges(t->r, n);
        t->n = n;
        image_table_.store(t, std::memory_order_release);
        return t;
    }

    static uintptr_t findImageBase(const ImageTable* t, uintptr_t ra) {
        if (!t) return 0;
        size_t lo = 0, hi = t->n;
        while (lo < hi) {                          // last range with r.lo <= ra
            size_t mid = (lo + hi) / 2;
            if (t->r[mid].lo <= ra) lo = mid + 1; else hi = mid;
        }
        if (lo == 0) return 0;
        const ImageRange& r = t->r[lo - 1];
        return ra < r.hi ? r.base : 0;
    }

    uintptr_t imageBaseFor(uintptr_t ra) {
        ImageTable* t = image_table_.load(std::memory_order_acquire);
        if (uintptr_t b = findImageBase(t, ra)) return b;
        return findImageBase(rebuildImageTable(), ra);   // new image (dlopen)?
    }

    [[gnu::noinline]]
    uint32_t stableCallsiteHashSlow(uintptr_t ra, size_t slot) {
        uint32_t hash = 0;
        uintptr_t base = imageBaseFor(ra);
        if (!base) {
            // Not in any image's code we enumerated: fall back to dladdr.
            Dl_info info{};
            if (dladdr(reinterpret_cast<void*>(ra), &info) && info.dli_fbase)
                base = reinterpret_cast<uintptr_t>(info.dli_fbase);
        }
        if (base) {
            uintptr_t offset = ra - base;
            // Full-avalanche integer hash: even offsets differing by 0x20
            // produce completely different outputs. The old offset^(offset>>16)
            // was a no-op for offsets < 64K (most functions in the same DSO).
            uint32_t x = static_cast<uint32_t>(offset);
            x ^= x >> 16; x *= 0x45d9f3bU;
            x ^= x >> 16; x *= 0x45d9f3bU;
            x ^= x >> 16;
            hash = x;
        } else {
            // dladdr failed - use low 20 bits as fallback
            hash = static_cast<uint32_t>(ra & 0xFFFFF);
        }

        // Store in cache (direct-mapped, overwrites any existing entry). One
        // writer at a time: claim the entry by making seq odd; if another
        // thread holds it, skip caching (the next miss retries).
        StableBucketEntry& e = stable_bucket_cache_[slot];
        uint32_t s = __atomic_load_n(&e.seq, __ATOMIC_RELAXED);
        if (!(s & 1) && __atomic_compare_exchange_n(&e.seq, &s, s + 1, false,
                                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            __atomic_thread_fence(__ATOMIC_RELEASE);
            __atomic_store_n(&e.stable_hash, hash, __ATOMIC_RELAXED);
            __atomic_store_n(&e.ra, ra, __ATOMIC_RELAXED);
            __atomic_store_n(&e.seq, s + 2, __ATOMIC_RELEASE);
        }
        return hash;
    }

    Slab& slab(uint8_t arena, uint8_t sc) { return slabs_[arena * kNumClasses + sc]; }

    // Hot path: the memo hit, inlined into malloc. Everything else (hashing,
    // stable call-site resolution, tracing) is in callsiteArenaSlow(), so the
    // malloc fast path no longer pays that function's frame setup, callee-saved
    // register spills and stack-protector canary on every call (x86-64 perf:
    // callsiteArena was 13% of malloc+free cycles, almost all prologue/epilogue).
    [[gnu::always_inline]]
    uint8_t callsiteArena(uint8_t sc, uintptr_t ra, uintptr_t sp) {
#if !defined(SMASH_ABLATION_NO_CALLSITE_ARENA) && !defined(SMASH_NO_ARENA_MEMO)
        const uintptr_t memo_key = arenaMemoKey(ra, sc, arenaKeyDepth(sp));
        const size_t memo_slot =
            (memo_key * 0x9E3779B97F4A7C15ULL >> 56) & (kArenaMemoSlots - 1);
        const ArenaMemo& memo = g_arena_memo[memo_slot];
        if (memo.valid && memo.key == memo_key) [[likely]] {
            uint8_t base = memo.base;
            if constexpr (kColdArenaFeedback) {
                if (cold_bias_[base * kNumClasses + sc].load(std::memory_order_relaxed))
                    return static_cast<uint8_t>(base + getNumArenas());
            }
            return base;
        }
#endif
        return callsiteArenaSlow(sc, ra, sp);
    }

    [[gnu::noinline, gnu::cold]]
    uint8_t callsiteArenaSlow(uint8_t sc, uintptr_t ra, uintptr_t sp) {
        const uint8_t depth_bucket = arenaDepthBucket(sp);
#ifdef SMASH_ABLATION_NO_CALLSITE_ARENA
        (void)ra;
        uint8_t base = 0;
#else
#if !defined(SMASH_NO_ARENA_MEMO)
        // Per-op fast path: the arena `base` for a given (ra, sc) is a pure
        // deterministic function of (stable_ra, depth_bucket, sc) — but the
        // murmur3 finalizer that computes it is a chain of dependent 64-bit
        // multiplies that stalls the pipeline on EVERY malloc (measured: 1-thread
        // IPC 1.26 vs glibc 1.66, the whole contention-free deficit — see PLAN).
        // Memoize `base` in a tiny direct-mapped TLS cache keyed on (ra, sc, SP
        // bucket) so the hash runs once per call-site/class/depth per thread.
        // Routing is unchanged: within a thread the SP bucket determines
        // depth_bucket (see arenaDepthBucket), so the key determines the arena.
        // The cold-bias check below is intentionally NOT memoized (must stay live).
        // (Memo hit is handled inline in callsiteArena(); this re-check is
        // the miss path's own lookup so it can fill the same slot below.)
        const uintptr_t memo_key = arenaMemoKey(ra, sc, arenaKeyDepth(sp));
        const size_t memo_slot =
            (memo_key * 0x9E3779B97F4A7C15ULL >> 56) & (kArenaMemoSlots - 1);
        ArenaMemo& memo = g_arena_memo[memo_slot];
        if (memo.valid && memo.key == memo_key) [[likely]] {
            uint8_t base = memo.base;
            if constexpr (kColdArenaFeedback) {
                if (cold_bias_[base * kNumClasses + sc].load(std::memory_order_relaxed))
                    return static_cast<uint8_t>(base + getNumArenas());
            }
            return base;
        }
#endif
        // LLAMA-style stack hash [Maas et al., ASPLOS 2020]:
        // hash(return_address, stack_depth, object_size).
        //
        // The return address is captured at the alloc8 wrapper entry
        // (alloc8_caller_ra, read via appCallerRA()) — the only frame where
        // __builtin_return_address(0) unambiguously names the application's
        // call site regardless of inlining/LTO/tail-call decisions.
        //
        // ASLR-resilient: stableCallsiteHash() resolves the return address
        // to an offset within its shared object via dladdr(), with caching.
        uint32_t stable_ra = stableCallsiteHash(ra);

        // Compute the stack-depth bucket: the current frame's offset below the
        // thread's TRUE stack base (threadStackBase(), cached in the initial-exec
        // TLS g_arena_stack_base). Anchoring to a fixed base makes depth an
        // ASLR-invariant, history-free function of the call path — see the
        // g_arena_stack_base declaration for why the old drifting reference was
        // replaced.
        //
        // SMASH_ABLATION_NO_DEPTH (off by default): drop the LLAMA stack-depth
        // component so the arena becomes hash(RA, size_class) only. This is a
        // measurement gate for quantifying how much depth segregation buys on
        // sub-page objects; production always builds with depth ON. Do NOT make
        // this the default — see feedback_llama_segregation.
        // depth_bucket: computed by the caller (arenaDepthBucket) from the
        // allocation's entry frame, in 2^kArenaDepthShift-byte units, anchored
        // to the thread's true stack base (ASLR-invariant, no history drift).

        // Mix with murmur3 finalizer to spread closely-spaced addresses
        // across arenas. Without this, adjacent noinline functions (differing
        // by ~32 bytes in .text) hash to the same arena because the low bits
        // of a simple XOR don't change enough.
        uintptr_t h = static_cast<uintptr_t>(stable_ra) ^
                      (static_cast<uintptr_t>(depth_bucket) << 8) ^
                      static_cast<uintptr_t>(sc);
        h ^= h >> 33;
        h *= 0xff51afd7ed558ccdULL;
        h ^= h >> 33;
        h *= 0xc4ceb9fe1a85ec53ULL;
        h ^= h >> 33;
        if (cpuArenaHash()) {
            // CPU-indexed routing. Mix the running CPU (not a per-thread id)
            // into the arena hash so the number of distinct lanes tracks the
            // core count, not the thread count. With per-thread ids, N threads
            // hashing onto M arenas collide by the birthday paradox (measured:
            // Larson@64t variance 17-50M ops/s as threads randomly share an
            // arena's slab lock). Indexing by CPU makes threads that share a
            // core share an arena *structurally* — and they can't run
            // concurrently on that core, so per-arena slab-lock contention is
            // bounded by oversubscription, not luck. sched_getcpu() is vDSO
            // (~3ns) and this runs only on the refill slow path (~1/batch),
            // so the cost is amortized. A migration between read and use only
            // changes routing (a hint); the slab lock still guards correctness.
            const int cpu = currentCpu();
            const uint32_t lane = (cpu >= 0) ? static_cast<uint32_t>(cpu) : 0;
            h ^= static_cast<uintptr_t>(lane) * 0x9E3779B97F4A7C15ULL;
        } else if constexpr (kThreadArenaHash) {
            // Thread-local monotonic id (A2-lite).  Multiplied by a
            // large odd constant so the low bits mix well into h.
            h ^= static_cast<uintptr_t>(threadArenaTid()) * 0x9E3779B97F4A7C15ULL;
        }
        h ^= h >> 16;

        // Deterministic arena assignment: same call site always maps to same
        // arena. This maximizes compression homogeneity by keeping allocations
        // from the same origin together. We have enough arenas (scaled by CPU
        // count) to avoid contention without load balancing.
        const int mask = getArenaMask();
        uint8_t base = static_cast<uint8_t>(h & mask);

#ifdef SMASH_POWER_OF_TWO_CHOICES
        // Power of two choices (disabled by default): hash to two candidate
        // arenas and pick the less contended one. This reduces max load from
        // O(log n / log log n) to O(log log n) with n threads, but spreads
        // allocations from the same call site across arenas, hurting
        // compression homogeneity. Enable with -DSMASH_POWER_OF_TWO_CHOICES
        // if contention is a bigger concern than compression ratio.
        uint8_t arena1 = base;
        uint8_t arena2 = static_cast<uint8_t>((h >> 8) & mask);
        if (arena1 == arena2) {
            arena2 = static_cast<uint8_t>((arena1 + 1) & mask);
        }
        uint32_t load1 = arena_alloc_count_[arena1 * kNumClasses + sc]
                             .load(std::memory_order_relaxed);
        uint32_t load2 = arena_alloc_count_[arena2 * kNumClasses + sc]
                             .load(std::memory_order_relaxed);
        base = (load1 <= load2) ? arena1 : arena2;
        arena_alloc_count_[base * kNumClasses + sc]
            .fetch_add(1, std::memory_order_relaxed);
#endif
#if !defined(SMASH_NO_ARENA_MEMO) && !defined(SMASH_POWER_OF_TWO_CHOICES)
        // Cache the computed base for this (ra, sc). Not done under
        // power-of-two-choices, where base depends on live per-arena load.
        memo.base = base;
        memo.key = memo_key;
        memo.valid = true;
#endif
#endif
#ifndef SMASH_ABLATION_NO_CALLSITE_ARENA
        // SMASH_ARENA_TRACE=1: print the first 32 distinct return addresses
        // seen by arena routing, with their resolved image + offset and the
        // arena chosen. Diagnostic for verifying that app call sites (not
        // wrapper-internal addresses) reach the router on a given
        // platform/compiler/LTO combination. Zero cost when unset beyond one
        // predicted branch.
        static int trace_arena = []{
            const char* v = std::getenv("SMASH_ARENA_TRACE");
            return (v && v[0] == '1') ? 1 : 0;
        }();
        if (trace_arena) [[unlikely]] {
            static uintptr_t seen[32];
            static std::atomic<int> nseen{0};
            int n = nseen.load(std::memory_order_relaxed);
            bool found = false;
            for (int i = 0; i < n && i < 32; ++i)
                if (seen[i] == ra) { found = true; break; }
            if (!found && n < 32) {
                seen[n] = ra;
                nseen.store(n + 1, std::memory_order_relaxed);
                Dl_info info{};
                const char* fn = "?";
                uintptr_t off = 0;
                if (dladdr(reinterpret_cast<void*>(ra), &info) && info.dli_fbase) {
                    fn = info.dli_fname ? info.dli_fname : "?";
                    off = ra - reinterpret_cast<uintptr_t>(info.dli_fbase);
                }
                char buf[256];
                int len = smash::safe_snprintf(buf, sizeof(buf),
                    "[arena-trace] pid=%d ra=%p off=0x%lx stable=%x sc=%d depth=%d arena=%d in=%s\n",
                    (int)getpid(), (void*)ra, (unsigned long)off, stable_ra, (int)sc,
                    (int)depth_bucket, (int)base, fn);
                if (len > 0) (void)!::write(2, buf, (size_t)len);
            }
        }
#endif  // !SMASH_ABLATION_NO_CALLSITE_ARENA
        if constexpr (kColdArenaFeedback) {
            // If compressor has flagged this (arena, sc) as cold-biased,
            // route to the cold sub-arena.
            if (cold_bias_[base * kNumClasses + sc].load(std::memory_order_relaxed))
                return static_cast<uint8_t>(base + getNumArenas());
        }
        return base;
    }

    // Arena routing for large allocations. Uses the ASLR-stable return address
    // hash from the original call site. The return address is resolved via
    // dladdr to get the offset within the shared object, which is stable
    // across process restarts (enabling profile reuse).
    //
    // Takes caller_ra as parameter since this is called from mallocSlow, not
    // directly from the application - we need the address captured at the
    // malloc() entry point.
    uint8_t callsiteArenaForLarge(uintptr_t caller_ra) {
#ifdef SMASH_ABLATION_NO_CALLSITE_ARENA
        (void)caller_ra;
        return 0;
#else
        uint32_t stable_ra = stableCallsiteHash(caller_ra);

        // Simple hash of the stable return address
        uintptr_t h = static_cast<uintptr_t>(stable_ra);
        if constexpr (kThreadArenaHash) {
            h ^= static_cast<uintptr_t>(threadArenaTid()) * 0x9E3779B97F4A7C15ULL;
        }
        h ^= h >> 16;

        const int mask = getArenaMask();
        return static_cast<uint8_t>(h & mask);
#endif
    }

public:
    // Called by the compressor after a page transitions to COMPRESSED.
    // Updates the (base_arena, size_class) compression counter; once the
    // threshold is crossed, flips the sticky cold-bias flag so subsequent
    // allocations route to the cold sub-arena.
    void onPageCompressed(uint8_t arena_id, uint8_t sc) {
        if constexpr (!kColdArenaFeedback && !kAdaptiveCap) return;
        if (sc >= kNumClasses) return;
        uint8_t base = arena_id & getArenaMask();   // strip cold half
        size_t idx = base * kNumClasses + sc;
        if constexpr (kColdArenaFeedback) {
            uint32_t prev = compress_count_[idx].fetch_add(1, std::memory_order_relaxed);
            if (prev + 1 == kColdArenaThreshold) {
                cold_bias_[idx].store(1, std::memory_order_relaxed);
            }
        } else {
            compress_count_[idx].fetch_add(1, std::memory_order_relaxed);
        }
        if constexpr (kAdaptiveCap) {
            recomputeAdaptiveCap(idx);
        }
    }

    static void compressedEventHook(size_t /*page_idx*/, uint8_t arena_id,
                                    uint8_t sc, void* ctx) {
        static_cast<SmashHeap*>(ctx)->onPageCompressed(arena_id, sc);
    }

    // Called by the compressor when a COMPRESSED page faults back to
    // ACTIVE.  Updates the decompression counter and recomputes the
    // cached adaptive cap for this (base_arena, sc).  The cap is the
    // smallest N with (1 - q̂)^N >= P_target, floored at kAdaptiveCapMin.
    // Hot buckets (q̂ >= q_max) disable the cap outright — under-packing
    // a hot bucket costs RSS without winning compressibility.
    void onPageDecompressed(uint8_t arena_id, uint8_t sc) {
        if constexpr (!kAdaptiveCap) return;
        if (sc >= kNumClasses) return;
        uint8_t base = arena_id & getArenaMask();
        size_t idx = base * kNumClasses + sc;
        decompress_count_[idx].fetch_add(1, std::memory_order_relaxed);
        recomputeAdaptiveCap(idx);
    }

    static void decompressedEventHook(size_t /*page_idx*/, uint8_t arena_id,
                                      uint8_t sc, void* ctx) {
        static_cast<SmashHeap*>(ctx)->onPageDecompressed(arena_id, sc);
    }

    // Recompute and cache the adaptive cap for bucket idx.  Called whenever
    // compress or decompress counters change.  Cheap (one log() call) and
    // races are benign — worst case we publish a slightly stale cap.
    void recomputeAdaptiveCap(size_t idx) {
        uint32_t comp = compress_count_[idx].load(std::memory_order_relaxed);
        uint32_t dec  = decompress_count_[idx].load(std::memory_order_relaxed);
        uint32_t total = comp + dec;
        uint32_t cap = 0;

        // Gate 1 — total-evidence floor.  Early in a bucket's life we know
        // nothing; cap=0 keeps the allocator in its default high-density path.
        if (total < kAdaptiveCapMinSamples) {
            adaptive_cap_[idx].store(0, std::memory_order_relaxed);
            return;
        }

        // Gate 2 — bilateral-evidence gate.  A stream of compressions with
        // zero re-warms looks like a "truly cold" bucket under the Pareto
        // model, but observationally is indistinguishable from "bucket that
        // hasn't had time to re-warm yet".  Workloads like duckdb and redis
        // fill-then-idle fall in the second camp; capping them before any
        // decomp event arrives bakes tiny caps into every span and
        // catastrophically regresses RSS once queries actually touch the
        // data.  Require at least one observed re-warm before applying a
        // cap.  If a bucket is genuinely cold forever, the default path
        // already wins (pages compress, stay compressed) — no under-packing
        // is needed.
        if (dec == 0) {
            adaptive_cap_[idx].store(0, std::memory_order_relaxed);
            return;
        }

        // Gate 3 — hot-bucket rejection.  Under-packing a hot bucket just
        // balloons RSS.  Laplace smoothing α=1 keeps q̂ bounded away from 0
        // for thin samples.
        constexpr double q_max = 0.30;
        double q = double(dec + 1) / double(total + 2);
        if (q >= q_max) {
            adaptive_cap_[idx].store(0, std::memory_order_relaxed);
            return;
        }

        double p = double(kAdaptiveCapTargetPct) / 100.0;
        double n = std::log(p) / std::log(1.0 - q);
        uint32_t cap_u = static_cast<uint32_t>(n);
        cap = cap_u < kAdaptiveCapMin ? kAdaptiveCapMin : cap_u;
        adaptive_cap_[idx].store(cap, std::memory_order_relaxed);
    }

    // Slab-facing cap lookup.  Returns the current cached cap for the
    // (arena, sc) bucket; 0 = no cap.  Called from Slab::allocateNewSpan
    // and Slab::maybeWiden.
    //
    // Clamps the cap against an "underfill floor" equal to
    // natural_slots_per_page / kAdaptiveCapUnderfillFactor — a cap that
    // would leave fewer than (natural / factor) slots per page is
    // rejected.  Without this clamp, a cap of 8 applied to a 64B size
    // class (natural density = 256 slots/page on a 16K page) forces 32×
    // VM underfill.  Compression reclaims zero-filled waste, but for
    // throughput-heavy workloads (duckdb, redis fill) allocations
    // outpace the compressor and RSS balloons.  The floor keeps the
    // underfill factor bounded so the Pareto-motivated cap only fires
    // where the cost is tolerable.
    static uint32_t adaptiveCapQuery(void* ctx, uint8_t arena, uint8_t sc) {
        auto* self = static_cast<SmashHeap*>(ctx);
        if (sc >= kNumClasses) return 0;
        uint8_t base = arena & getArenaMask();
        uint32_t raw = self->adaptive_cap_[base * kNumClasses + sc]
                           .load(std::memory_order_relaxed);
        if (raw == 0) return 0;
        uint32_t osz = kSizeClasses[sc].size;
        if (osz == 0 || osz >= kPageSize) return raw;
        uint32_t natural = static_cast<uint32_t>(kPageSize / osz);
        constexpr uint32_t kUnderfillFactor = 4;
        uint32_t floor_cap = natural / kUnderfillFactor;
        if (floor_cap < kAdaptiveCapMin) floor_cap = kAdaptiveCapMin;
        return raw < floor_cap ? floor_cap : raw;
    }

private:

    // Phase 2-4: compression infrastructure
    VmRegion vm_region_;
    PageStateTable page_states_;
    PageLockTable page_locks_;
    CompressStore compress_store_;
    CompressEngine compress_engine_;
    CompressorThread compressor_;
    vm::FaultHandler fault_handler_;

    bool compression_inited_ = false;
    std::atomic<bool> compression_started_{false};
    std::atomic<int> warmup_count_{0};
    // Fork child only: set by resetForFork(), taken by an allocation at least
    // kForkRespawnDelayNs after the fork, which restarts the compressor
    // (respawnAfterFork()).
    std::atomic<bool> fork_respawn_pending_{false};
    std::atomic<uint64_t> fork_respawn_at_ns_{0};
    // Restarting costs a fork child ~0.5 ms (measured: fork + one 1 MiB malloc
    // + _exit, p50 1.13 -> 1.62 ms when the first allocation restarted it), so
    // short-lived children (fork + exec, helpers that exit) skip it. Pages go
    // cold over seconds, so a long-lived child loses nothing by the delay.
    static constexpr uint64_t kForkRespawnDelayNs = 100'000'000;
    static uint64_t coarseNs() {
        timespec ts;
#ifdef CLOCK_MONOTONIC_COARSE
        clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
#else
        clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
        return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000u + static_cast<uint64_t>(ts.tv_nsec);
    }

    static inline SmashHeap* s_external_self_ = nullptr;

    // Fault callback: decompress on access to compressed/monitored pages
    static bool faultCallback(uintptr_t fault_addr, void* ctx) {
        auto* self = static_cast<SmashHeap*>(ctx);
        return self->compressor_.handleFault(fault_addr);
    }

    // Release hook: called by slab when freeing spans that may be compressed
    static bool releaseHook(size_t page_idx, size_t page_count, void* ctx) {
        auto* self = static_cast<SmashHeap*>(ctx);
        return self->compressor_.releaseCompressedPages(page_idx, page_count);
    }

    void startCompression() {
        bool expected = false;
        if (!compression_started_.compare_exchange_strong(expected, true))
            return;
        // SMASH_NO_COMPRESSOR=1: Skip starting compression threads entirely.
        // Smash still works as a malloc replacement, but no pages get compressed.
        // Useful for isolating whether the compressor threads cause shutdown issues.
        static const bool no_compressor = [] {
            const char* v = std::getenv("SMASH_NO_COMPRESSOR");
            return v && v[0] == '1';
        }();
        if (no_compressor) {
            vm::g_uffd_off.store(true, std::memory_order_release);  // uffdInit never runs
            return;
        }
        fault_handler_.start(faultCallback, this);
        compressor_.start();
    }

    // Restart the compressor in a fork child that has not created a thread
    // (single-threaded preforked workers: postgres backends, gunicorn sync
    // workers, a Redis/Valkey BGSAVE child). Called from mallocSlow() with no
    // smash lock held, so the pthread_create() calls in startCompression()
    // (which allocate through this heap) are safe. A child that exits or
    // execs within kForkRespawnDelayNs, or never reaches mallocSlow() (Redis's
    // madvise probe child), never pays.
    //
    // Called from malloc() and mallocSlow(). The child's thread-cache hits
    // would otherwise never get here (a BGSAVE child recycles the same small
    // objects for its whole life), so resetForFork() also closes this
    // thread's lean entry gate (g_fast_tc) until the restart.
    [[gnu::noinline, gnu::cold]] void respawnAfterFork() {
        if (!compression_started_.load(std::memory_order_acquire) &&
            coarseNs() < fork_respawn_at_ns_.load(std::memory_order_relaxed))
            return;  // too early, and no thread creation restarted it
        if (!fork_respawn_pending_.exchange(false, std::memory_order_acq_rel)) return;
        startCompression();  // no-op if threadInit already restarted it
        if (ThreadCache* tc = currentThreadCache(); tc && leanEntriesAllowed()) g_fast_tc = tc;
    }

public:
    // Called from a pthread_atfork child handler. After fork, the child has
    // inherited compression_started_=true and the parent's now-defunct
    // pthread_t handles, so the next allocation's `if (!started) startCompression()`
    // check short-circuits and the child runs with no compressor — hence the
    // committed=N / compressed=0 we see in postgres backends, Redis daemonized
    // children, etc.
    //
    // Atfork handler trio. The compressor runs on background threads that
    // disappear at fork(); without this the child inherits dead pthread_t
    // handles plus `compression_started_=true`, so its first malloc's check
    // short-circuits and the child runs with no compressor at all (postgres
    // backends, daemonized redis children, etc. all hit this).
    //
    // prepare: ask the coordinator to skip its next tick(); wait briefly
    //   for any in-flight tick to drain. Without this, a fork that lands
    //   mid-tick leaves the child holding page-locks (etc.) acquired by a
    //   thread that no longer exists.
    // parent:  resume normal ticks.
    // child:   reset thread bookkeeping and mark compression not-started so it
    //   respawns LAZILY, outside this handler: on the child's first thread
    //   creation (threadInit) or on an allocation once the child is
    //   kForkRespawnDelayNs old (respawnAfterFork), whichever comes first.
    //   Inherited PageState is left alone: COMPRESSED pages stay
    //   decompressible-on-fault because the compressed bytes live in
    //   BootstrapAlloc memory mapped CoW.
    //
    // Why not respawn the compressor here: startCompression() calls
    // pthread_create(), which alloc8 interposes and routes through xxmalloc.
    // Forcing that in the child handler makes EVERY forked child pay for it,
    // including children that never allocate on their own -- e.g. Redis's
    // startup checkLinuxMadvFreeForkBug(), whose fork child only madvise()s a
    // raw page and writes a byte to a pipe; with 8c11ee79 that child
    // deadlocked here on an allocator lock inherited held (issue #61).
    // Lazily keeps non-allocating, fork+exec and short-lived children free of
    // it.
    //
    // On Linux the threadInit route needs pthread_create interposed at the
    // version binaries reference: glibc >= 2.34 binaries call
    // pthread_create@GLIBC_2.34 (exported by alloc8's
    // linux_threads_glibc234.cpp). Without it the child never restarted.
    // Stop the compressor's ticks before a fork; takes no lock.
    void quiesceForFork() {
        if (compression_inited_) compressor_.quiesceForFork();
    }
    void preparePauseForFork() {
        if (!compression_inited_) return;
        compressor_.pauseForFork();
    }
    void resumeAfterFork() {
        if (!compression_inited_) return;
        compressor_.resumeAfterFork();
    }
    void resetForFork() {
        if (!compression_inited_) return;
        // Reset decommit thread first (it doesn't exist in child after fork).
        // These reset internal bookkeeping only; they must not allocate or take
        // a slab lock (the child stack that motivated this fix reached them
        // safely and only deadlocked at the subsequent startCompression()).
        vm_region_.resetDecommitThreadForFork();
        compressor_.resetForFork();
        // Mark not-started. The compressor restarts outside this atfork
        // handler: on the child's first thread creation (threadInit) or on an
        // allocation once the child is 100 ms old (respawnAfterFork),
        // whichever is first.
        compression_started_.store(false, std::memory_order_release);
        fork_respawn_at_ns_.store(coarseNs() + kForkRespawnDelayNs, std::memory_order_relaxed);
        fork_respawn_pending_.store(true, std::memory_order_release);
        // Route this (the child's only) thread's allocations through
        // malloc() until respawnAfterFork() reopens the lean entry gate.
        g_fast_tc = nullptr;
    }

    // Stop the compressor threads at exit. Compressed pages stay compressed
    // and the fault handler stays installed, so a later access (CPython's
    // __cxa_finalize, TLS destructors) decompresses on demand. Called from a
    // high-priority destructor in smash_heap.cpp and from atexit.
    void shutdownCompressor() {
        if (compression_inited_ && compression_started_.load(std::memory_order_acquire)) {
            compressor_.stop();
        }
    }
private:

    // Track allocation in compress-only mode
    void trackAllocation(void* ptr, size_t size) {
        if (!ptr || size == 0 || !compression_inited_) return;
        uintptr_t start_page = reinterpret_cast<uintptr_t>(ptr) & ~(kPageSize - 1);
        uintptr_t end_page = (reinterpret_cast<uintptr_t>(ptr) + size - 1) & ~(kPageSize - 1);

        for (uintptr_t p = start_page; p <= end_page; p += kPageSize) {
            size_t idx = vm_region_.trackPage(p);
            if (idx > 0) {
                PageState st = page_states_.get(idx);
                if (st == PageState::EMPTY)
                    page_states_.set(idx, PageState::ACTIVE);
            }
        }

        // Start compression after warmup
        if (!compression_started_.load(std::memory_order_relaxed)) {
            if (warmup_count_.fetch_add(1, std::memory_order_relaxed) >= 5000)
                startCompression();
        }
    }

public:
    SmashHeap() {
        g_heap_constructing.store(true, std::memory_order_relaxed);
        struct ConstructingGuard {
            ~ConstructingGuard() { g_heap_constructing.store(false, std::memory_order_relaxed); }
        } constructing_guard;
        // Debug timing
        static const bool time_init = [] {
            const char* v = std::getenv("SMASH_TIME_INIT");
            return v && v[0] == '1';
        }();
        auto t0 = std::chrono::high_resolution_clock::now();
        auto log_time = [&](const char* label) {
            if (!time_init) return;
            auto now = std::chrono::high_resolution_clock::now();
            auto us = std::chrono::duration_cast<std::chrono::microseconds>(now - t0).count();
            fprintf(stderr, "[smash init] %s: %ld us\n", label, us);
            t0 = now;
        };

        bool compress_only = isCompressOnlyMode();
        log_time("mode_check");

        if (!compress_only) {
            page_map_.init();
        }
        log_time("page_map_init");

        // Try to init VmRegion for compression support
        bool vm_ok = vm_region_.init(getVmRegionSize());
        log_time("vm_region_init");

        if (vm_ok) {
            // Wire the radix tree to also publish span pointers into the
            // VmRegion's flat page→Span table. Must happen before any slab
            // initialization so the first allocation's setRange() mirrors.
            if (!compress_only) {
                page_map_.attachVmRegion(&vm_region_);
                if (vm_region_.hasSpanTable() && vm_region_.pageTagTable()) {
                    g_fast_span_table.table = vm_region_.spanTable();
                    g_fast_span_table.tags = vm_region_.pageTagTable();
                    g_fast_span_table.base = reinterpret_cast<uintptr_t>(vm_region_.base());
                    g_fast_span_table.size = vm_region_.contigPages() * kPageSize;
                }
            }
            log_time("attach_vm");
            page_states_.init(vm_region_.totalPages());
            log_time("page_states_init");
            page_locks_.init(vm_region_.totalPages());
            log_time("page_locks_init");
            compress_store_.init();
            log_time("compress_store_init");
            compress_engine_.init();
            log_time("compress_engine_init");
            compressor_.init(&vm_region_, &page_states_, &page_locks_,
                             &compress_store_, &compress_engine_,
                             compress_only ? nullptr : &page_map_, &fault_handler_);
            log_time("compressor_init");
            // A3: register the cold-arena feedback hook (no-op when
            // SMASH_COLD_ARENA_FEEDBACK is off — onPageCompressed early-returns).
            if (!compress_only && (kColdArenaFeedback || kAdaptiveCap)) {
                compressor_.setCompressedCallback(compressedEventHook, this);
            }
            if (!compress_only && kAdaptiveCap) {
                compressor_.setDecompressedCallback(decompressedEventHook, this);
            }
            // Once per tick: return idle cached large blocks and long-empty
            // resident slab spans to the OS.
            if (!compress_only) {
                // The heap rides in the callback's context, not a static: a
                // second SmashHeap (the unit tests build one beside the
                // process singleton) would otherwise redirect the
                // singleton's ticks to itself while its constructor was
                // still writing the fields those ticks read.
                compressor_.setPreTickCallback(+[](void* ctx) {
                    SmashHeap* h = static_cast<SmashHeap*>(ctx);
                    h->large_alloc_.onTick();
                    Slab::advanceTick();
                    const int total = getTotalArenas() * kNumClasses;
                    for (int i = 0; i < total; ++i) h->slabs_[i].purgeResidentEmpty();
                }, this);
            }

            if (!compress_only) {
                const int num_arenas = getNumArenas();
                const int total_arenas = getTotalArenas();
                Slab::initAgeOrder();
                if (const char* e = std::getenv("SMASH_MIGRATE_PAGE_PCT"))
                    migrate_page_pct_ = static_cast<unsigned>(std::atoi(e));
                g_refault_probation = Slab::tapEnabled();
                g_tag_density = Slab::densityEnabled();
                g_tag_temperature = Slab::coldFreeEnabled();
                for (int a = 0; a < total_arenas; ++a) {
                    // Hot sub-arenas (a < num_arenas): no per-page cap.
                    // Cold sub-arenas (a >= num_arenas, only when A3 on):
                    // apply kMaxSlotsPerPage to produce sparse pages.
                    // If A3 is off but kMaxSlotsPerPage > 0, the cap
                    // applies globally (ablation mode — measure C1 in
                    // isolation without the feedback loop).
                    uint32_t cap = 0;
                    if constexpr (kColdArenaFeedback) {
                        if (a >= num_arenas) cap = kMaxSlotsPerPage;
                    } else {
                        cap = kMaxSlotsPerPage;
                    }
                    for (int i = 0; i < kNumClasses; ++i) {
                        slabs_[a * kNumClasses + i].init(
                            static_cast<uint8_t>(i), &page_map_,
                            &vm_region_, &page_states_,
                            releaseHook, this,
                            static_cast<uint8_t>(a), cap,
                            compressor_.coldCounts());
                        if constexpr (kAdaptiveCap) {
                            slabs_[a * kNumClasses + i].setCapFn(
                                adaptiveCapQuery, this);
                        }
                    }
                }
            }
            log_time("slabs_init");
            // SMASH_TRACK_EXTERNAL unset: on iff the compressor will reclaim
            // through userfaultfd. Decided before the VmRegion is published,
            // so no mapping can have been registered yet.
            {
                const bool uffd_planned = compressor_.uffdReclaimPlanned();
                vm::teDecide(uffd_planned);
                // No uffd will ever be registered here: MADV_FREE stays FREE.
                if (!uffd_planned) vm::g_uffd_off.store(true, std::memory_order_release);
            }
            compression_inited_ = true;
            g_smash_vm_region = &vm_region_;
            g_smash_page_states_for_external = &page_states_;
            // Publish the lock table so the munmap / Mach VM deallocate
            // interposers can serialize external-page untracking against a
            // compressor worker's snapshot read (full-mode external-page race).
            g_smash_page_locks_for_external = &page_locks_;
            s_external_self_ = this;
            g_smash_external_detach.store(
                +[](uintptr_t start, uintptr_t end, int mode) -> size_t {
                    auto& c = s_external_self_->compressor_;
                    if (mode == 3) return c.detachAllExternal();  // ext::kRestoreAll
                    if (mode == 4) { c.refillExternalRange(start, end); return 0; }  // ext::kRefill
                    return c.detachExternalRange(
                        start, end, static_cast<CompressorThread::ExtDetach>(mode));
                },
                std::memory_order_release);
            g_smash_wait_unpin.store(
                +[](size_t idx) { s_external_self_->compressor_.unpinWaitPage(idx); },
                std::memory_order_release);
            // Refills settle the pages of the blocks they hand out
            // (CompressorThread::settleAllocPage); off with SMASH_ALLOC_SETTLE=0.
            if (compressor_.allocSettleOn())
                g_alloc_settle_page = +[](uintptr_t b) { s_external_self_->compressor_.settleAllocPage(b); };
            g_smash_wait_pin.store(
                +[](uintptr_t addr, size_t* idx) -> bool {
                    return s_external_self_->compressor_.pinWaitPage(addr, *idx);
                },
                std::memory_order_release);
            // Syscall guard (src/sysguard): a pointee with no length is
            // pinned to the end of its heap object.
            static_assert(CompressorThread::kResettleDone == sysguard::kResettleDone &&
                          CompressorThread::kResettleFree == sysguard::kResettleFree &&
                          CompressorThread::kResettleRetry == sysguard::kResettleRetry);
            sysguard::install(sysguard::Hooks{
                +[](uintptr_t a) -> bool { return s_external_self_->vm_region_.contains(a); },
                +[](uintptr_t addr, size_t* idx) -> bool {
                    return s_external_self_->compressor_.pinWaitPage(addr, *idx);
                },
                +[](size_t idx) { s_external_self_->compressor_.unpinWaitPage(idx); },
                +[](uintptr_t a, uintptr_t* lo, uintptr_t* hi) -> bool {
                    return s_external_self_->objectBounds(a, lo, hi);
                },
                // "Settled": the guard need not write-touch the page. ACTIVE:
                // plain resident memory, pinned. EMPTY: a freed page holds no
                // object, so no correct syscall makes the kernel access it;
                // it is in a guarded range only when the guard over-reaches
                // (a pointer-shaped word in write() data read through
                // another variant's description, a length past an object).
                // Touching it there turned the zero page into a private
                // frame nothing released: the allocator believes the page
                // decommitted and the compressor skips EMPTY pages. clangd:
                // 0.6-2.6 GB of such frames, run to run (model/
                // SmashGuardEmpty.tla, tests/guard_empty_touch_test.cpp).
                +[](uintptr_t a) -> bool {
                    auto& vm = s_external_self_->vm_region_;
                    if (!vm.contains(a)) return false;
                    const PageState st = s_external_self_->page_states_.get(vm.pageIndex(a));
                    const bool settled = st == PageState::ACTIVE || st == PageState::EMPTY;
#ifdef SMASH_TEST_HOOKS
                    {   // the window after the guard's second check (test_hooks.h)
                        auto& h = testHooks();
                        const uintptr_t w = h.guard_window_page.load(std::memory_order_acquire);
                        if (w && (a & ~(uintptr_t{kPageSize} - 1)) == w &&
                            h.guard_window_checks.fetch_add(1, std::memory_order_acq_rel) + 1 == 2) {
                            uintptr_t e = w;
                            if (h.guard_window_page.compare_exchange_strong(e, 0)) {
                                h.guard_window_fired.fetch_add(1, std::memory_order_acq_rel);
                                if (auto cb = h.guard_window_cb.load(std::memory_order_acquire)) cb(w);
                            }
                        }
                    }
#endif
                    return settled;
                },
                +[]() -> bool { return vm::FaultHandler::ensureOwnedSegv(); },
                +[]() -> uintptr_t { return threadStackBase(); },
                +[]() -> bool { return isCompressorThread(); },
                // A pinned page still unsettled after the guard's read-touch:
                // decide and settle again under the page lock (no write).
                +[](uintptr_t a) -> int { return s_external_self_->compressor_.resettlePinnedPage(a); },
                // Several pages at once: smash's own arena only, where
                // consecutive pages have consecutive indices.
                +[](uintptr_t page, size_t n, size_t* first, bool* settled) -> bool {
                    auto& vm = s_external_self_->vm_region_;
                    if (!vm.inContigArena(page) || !vm.inContigArena(page + n * kPageSize - 1)) return false;
                    *first = vm.contigPageIndex(page);
                    return s_external_self_->compressor_.pinWaitRun(*first, n, settled);
                },
                +[](size_t first, size_t n) {
                    for (size_t k = 0; k < n; ++k) s_external_self_->compressor_.unpinWaitPage(first + k);
                }});

            // When external mmap tracking is active (SMASH_TRACK_EXTERNAL=1),
            // tracked pages live at addresses OUTSIDE the contiguous arena, so
            // the decommit/mprotect bounds guards in platform_mem.h would
            // false-trap when the compressor reclaims a compressed external
            // page. Register VmRegion::contains() so the guards accept a
            // registered external page as in-bounds. Gated: only loosen the
            // guard when tracking is actually on. (lookupIdx is a lock-free
            // hash read → async-signal-safe.)
            if (vm::teEnabled()) {
                vm::setExternalPageCheck(+[](uintptr_t addr) -> bool {
                    auto* r = g_smash_vm_region;
                    return r && r->contains(addr);
                });
            }

            if constexpr (kMeasureCohorts) {
                cohort_pages_len_ = vm_region_.totalPages();
                cohort_pages_ = bootstrapArray<CohortPage>(cohort_pages_len_, "pp_cohort");
                __builtin_memset(cohort_pages_, 0,
                                 cohort_pages_len_ * sizeof(CohortPage));
                compressor_.setCohortData(cohort_pages_, cohort_pages_len_);
            }
        } else if (!compress_only) {
            // Fallback: Phase 1 mode (no compression).  No feedback loop
            // possible here, so still respect kUnderfillDenom for ablation.
            const int num_arenas = getNumArenas();
            const int total_arenas = getTotalArenas();
            for (int a = 0; a < total_arenas; ++a) {
                uint32_t cap = 0;
                if constexpr (kColdArenaFeedback) {
                    if (a >= num_arenas) cap = kMaxSlotsPerPage;
                } else {
                    cap = kMaxSlotsPerPage;
                }
                for (int i = 0; i < kNumClasses; ++i)
                    slabs_[a * kNumClasses + i].init(
                        static_cast<uint8_t>(i), &page_map_,
                        nullptr, nullptr, nullptr, nullptr,
                        static_cast<uint8_t>(a), cap);
            }
        }

        if (!compress_only) {
            if (compression_inited_) {
                large_alloc_.init(&page_map_, &vm_region_, &page_states_,
                                  releaseHook, this);
            } else {
                large_alloc_.init(&page_map_);
            }
        }
        log_time("large_alloc_init");
        log_time("TOTAL_CONSTRUCTOR");
    }

    ThreadCache* getOrCreateThreadCache() {
        ThreadCache*& tc = currentThreadCache();
        if (!tc) {
            tc = newThreadCache();
            if (tc && leanEntriesAllowed()) g_fast_tc = tc;
        }
        return tc;
    }

    void stampCohort(void* ptr, uint32_t ra_hash) {
        if constexpr (!kMeasureCohorts) return;
        if (!cohort_pages_) return;
        uintptr_t pa = reinterpret_cast<uintptr_t>(ptr);
        if (!vm_region_.contains(pa)) return;
        size_t idx = vm_region_.pageIndex(pa);
        if (idx >= cohort_pages_len_) return;
        auto& cp = cohort_pages_[idx];
        static std::atomic<uint32_t> next_ctid{1};
        thread_local uint32_t ctid =
            next_ctid.fetch_add(1, std::memory_order_relaxed);
        if (cp.first_tid == 0) cp.first_tid = ctid;
        else if (cp.first_tid != ctid) cp.mixed_tid = 1;
        if (cp.first_ra == 0) cp.first_ra = ra_hash;
        else if (cp.first_ra != ra_hash) cp.mixed_ra = 1;
    }

    // Out-of-line cold path for everything malloc() can't handle on the
    // fast path: compress-only/large-only/eager-zero modes, size > 16 KiB
    // (large alloc), or thread cache miss (refill from slab).  Marked
    // noinline+cold so the fast-path body stays small and the prologue
    // can be a single register save pair.
    [[gnu::noinline, gnu::cold]]
    void* mallocSlow(size_t size, uintptr_t caller_ra = 0, uintptr_t frame = 0) {
        // SMASH_PASSTHROUGH=1: pass ALL allocations to system malloc.
        // Lazy-resolve if needed so we never fall through to smash's heap —
        // a smash-allocated pointer leaking into passthrough mode causes
        // "invalid pointer" aborts when realloc/free reach the system.
        if (isPassthroughMode()) {
            if (!g_system_alloc.malloc) g_system_alloc.resolve();
            if (g_system_alloc.malloc) return g_system_alloc.malloc(size);
            return nullptr;
        }

        // Compressor threads route all allocations to the system allocator.
        // This prevents the compressor from allocating slab pages that it
        // will later compress — which causes SIGSEGV recursion when libc
        // functions on the compressor thread access their own heap data.
        if (isCompressorThread()) {
            if (!g_system_alloc.malloc) g_system_alloc.resolve();
            if (g_system_alloc.malloc) return g_system_alloc.malloc(size);
            return nullptr;
        }

        if (__builtin_expect(fork_respawn_pending_.load(std::memory_order_relaxed), 0))
            respawnAfterFork();

        if (isCompressOnlyMode()) {
            // During early init, g_system_alloc may not be resolved yet
            if (!g_system_alloc.malloc) return nullptr;
            void* ptr = g_system_alloc.malloc(size);
            trackAllocation(ptr, size);
            return ptr;
        }

        if (size == 0) size = 1;

        // Large-only mode: allocations <= largeOnlyThreshold() pass through
        // to system malloc. Default threshold is kMaxSmallSize (16 KB) —
        // overridable via SMASH_LARGE_ONLY_THRESHOLD env var.
        if (isLargeOnlyMode() && size <= largeOnlyThreshold()) {
            // Lazy-resolve system malloc if not done yet (can happen during
            // very early init before our constructor runs).
            if (!g_system_alloc.malloc) g_system_alloc.resolve();
            if (g_system_alloc.malloc) return g_system_alloc.malloc(size);
            // If system malloc couldn't be resolved (during very early init before
            // dlsym is available), fall through to smash's slab allocator.
        }

        uint8_t sc = sizeToClass(size);
        if (sc < kNumClasses) {
            ThreadCache* tc = getOrCreateThreadCache();
            uintptr_t ra_for_arena = caller_ra ? caller_ra : appCallerRA();
            uint8_t arena = callsiteArena(sc, ra_for_arena,
                frame ? frame : currentStackPointer());
            void* ptr = tc->allocate(sc, arena);
            if (!ptr) ptr = tc->refill(sc, arena, &slab(arena, sc));
            if constexpr (kMeasureCohorts) {
                if (ptr) {
                    uintptr_t ra = ra_for_arena;
                    uint32_t ra32 = static_cast<uint32_t>(ra ^ (ra >> 32));
                    stampCohort(ptr, ra32);
                }
            }
            if (ptr && isEagerZeroMode())
                __builtin_memset(ptr, 0, classSize(sc));
            return ptr;
        }
        // For large allocations, use the caller's return address for arena routing
        uintptr_t ra_for_arena = caller_ra ? caller_ra : appCallerRA();
        uint8_t arena = callsiteArenaForLarge(ra_for_arena);
        void* ptr = large_alloc_.allocate(size, kMinAlignment, arena);
        if (!ptr) {
            char dbg[128];
            int n = smash::safe_snprintf(dbg, sizeof(dbg),
                "[smash debug] large_alloc_.allocate(%zu) returned NULL\n", size);
            if (n > 0) (void)!::write(STDERR_FILENO, dbg, n);
        }
        if (ptr && isEagerZeroMode()) __builtin_memset(ptr, 0, size);
        return ptr;
    }

    // Hot path.  size in [1, kMaxSmallSize] AND thread cache already
    // initialised AND non-empty for this size class → return the cached
    // pointer.  Anything else falls into mallocSlow.  Everything past the
    // first `[[likely]]` returns directly without a function call.
    [[gnu::always_inline]]
    void* malloc(size_t size) {
        // App call site for arena routing, captured by the alloc8 wrapper
        // entry (see appCallerRA()).
        uintptr_t caller_ra = appCallerRA();
        if (systemAllocCaller(caller_ra) && g_system_alloc.malloc) [[unlikely]]
            return systemCallerMalloc(size, caller_ra);  // see fromDynamicLinker / fromStdioAllocSite
        const uintptr_t frame = takeArenaEntryFrame(currentStackPointer());
        if (__builtin_expect(fork_respawn_pending_.load(std::memory_order_relaxed), 0))
            respawnAfterFork();
        if (fullMallocPath() && size > 0 && size <= kMaxSmallSize) [[likely]] {
            uint8_t sc = sizeToClass(size);
            if (ThreadCache* tc = currentThreadCache()) [[likely]] {
                uint8_t arena = callsiteArena(sc, caller_ra, frame);
                if (void* ptr = tc->allocate(sc, arena)) [[likely]] return ptr;
                if (void* ptr = tc->refill(sc, arena, &slab(arena, sc)))
                    return ptr;
            }
        }
        return mallocSlow(size, caller_ra, frame);
    }

    // A non-null, full-mode, smash-owned pointer is resolved to its span via
    // the flat table (or the radix tree outside the arena) and pushed to the
    // thread cache. Everything
    // uncommon (null, bootstrap pointer, passthrough/compress-only modes,
    // foreign pointers, drains, diagnostics) falls through to freeSlow().
    [[gnu::always_inline]]
    void free(void* ptr) {
        if (!ptr) [[unlikely]] return;
        // Anything other than plain full mode (passthrough/compress-only/etc.)
        // or an active diagnostic routes through the cold path, which handles
        // every mode and keeps the diagnostic counters complete.
        if (!fullMallocPath() || freeDiagnosticsActive()) [[unlikely]]
            return freeSlow(ptr);
        if (BootstrapAlloc::instance().owns(ptr)) [[unlikely]] return;

        const auto addr = reinterpret_cast<uintptr_t>(ptr);

        // Resolve the span: flat page table inside the contiguous arena,
        // radix tree outside it. (Small objects normally never get here: the
        // lean xxfree entry handles them; this path serves large blocks,
        // first calls, full thread-cache lanes and direct callers.)
        Span* span;
        if (vm_region_.inContigArena(addr) && vm_region_.hasSpanTable()) [[likely]] {
            span = vm_region_.getSpan(vm_region_.contigPageIndex(addr));
        } else {
            span = page_map_.get(addr);
        }
        if (!span) [[unlikely]] return freeSlow(ptr);
        if (span->is_large) [[unlikely]] { large_alloc_.deallocate(span); return; }
        const auto sc = span->size_class;
        const uint8_t arena = span->arena_id;
        if ((Slab::ageOrderEnabled() && span->aged && !Slab::hotHoleReuse(span, ptr)) ||
            (Slab::coldFreeEnabled() && Slab::tapColdSlot(span, ptr)) ||
            (Slab::densityEnabled() && Slab::densityKeepHole(span, ptr))) [[unlikely]] {
            slab(arena, sc).deallocateDirect(span, ptr);
            return;
        }
        ThreadCache* tc = currentThreadCache();
        if (!tc) [[unlikely]] return freeSlow(ptr);
        if (!tc->deallocate(sc, arena, ptr)) { tc->drain(sc, arena, slabs_, &page_map_); tc->deallocate(sc, arena, ptr); }
    }

    // Cold path: full free() semantics for every mode. Never inlined.
    [[gnu::noinline, gnu::cold]]
    void freeSlow(void* ptr) {
        if (!ptr) return;
        if (BootstrapAlloc::instance().owns(ptr)) return;

        // SMASH_COUNT_FREE=1: count every free entry. If we see the
        // process abort in glibc free with this counter at zero or
        // far below the malloc count, the call is bypassing our
        // interposer entirely.
        static const bool count_free = []{
            const char* v = std::getenv("SMASH_COUNT_FREE");
            return v && v[0] == '1';
        }();
        if (count_free) [[unlikely]] {
            static std::atomic<uint64_t> n{0};
            uint64_t c = n.fetch_add(1, std::memory_order_relaxed) + 1;
            if ((c & 0xFFFFF) == 0) {  // every ~1M
                char buf[64];
                int len = smash::safe_snprintf(buf, sizeof(buf),
                    "[smash free count] %lu\n", (unsigned long)c);
                if (len > 0) (void)!::write(2, buf, (size_t)len);
            }
        }

        // SMASH_PASSTHROUGH=1: pass all frees to system malloc, except for
        // pointers that smash itself allocated during early init (before
        // g_system_alloc was resolvable). Those need smash's free path.
        if (isPassthroughMode()) {
            uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
            Span* sp = vm_region_.inContigArena(addr) && vm_region_.hasSpanTable()
                ? vm_region_.getSpan(vm_region_.contigPageIndex(addr))
                : page_map_.get(addr);
            if (sp) {
                // Smash-owned pointer slipped in before passthrough was active.
                if (sp->is_large) { large_alloc_.deallocate(sp); return; }
                ThreadCache* tc = getOrCreateThreadCache();
                if (!tc->deallocate(sp->size_class, sp->arena_id, ptr)) {
                    tc->drain(sp->size_class, sp->arena_id, slabs_, &page_map_);
                    tc->deallocate(sp->size_class, sp->arena_id, ptr);
                }
                return;
            }
            if (!g_system_alloc.free) g_system_alloc.resolve();
            if (g_system_alloc.free) g_system_alloc.free(ptr);
            return;
        }

        if (isCompressOnlyMode()) {
            if (g_system_alloc.free) g_system_alloc.free(ptr);
            return;
        }

        // Resolve the span via the flat page→Span table (single load), or the
        // two-level radix walk for addresses that escape the VmRegion. The
        // cold path does not consult or populate the TLS last-span cache —
        // that lives on the inlined fast path.
        const auto addr = reinterpret_cast<uintptr_t>(ptr);
        Span* span;
        if (vm_region_.inContigArena(addr) && vm_region_.hasSpanTable()) [[likely]] {
            span = vm_region_.getSpan(vm_region_.contigPageIndex(addr));
        } else {
            span = page_map_.get(addr);
        }
        if (!span) {
            // Not a Smash-managed pointer. Forward to the system allocator.
            // On Linux this matters in full mode too: alloc8's strong-alias
            // overrides bind malloc/free at link time, so any allocation the
            // dynamic linker / libstdc++ static initializers / glibc helpers
            // make BEFORE SmashHeap's singleton finishes constructing comes
            // back to us as a foreign pointer when freed. Silently dropping
            // it leaks the chunk and (worse) breaks realloc semantics —
            // realloc() falls back to malloc+memcpy(getSize()=0)+free(), so
            // dropping the old block leaves stale data live and corrupts
            // glibc's heap on the next free of the original.
            if (!g_system_alloc.free) g_system_alloc.resolve();
            // Diagnostic: SMASH_TRACE_FOREIGN_FREE=1 prints the first N
            // foreign-pointer frees and where they likely came from. Costs
            // nothing in steady state (one branch).
            static int trace_foreign = []{
                const char* v = std::getenv("SMASH_TRACE_FOREIGN_FREE");
                return (v && v[0] == '1') ? 1 : 0;
            }();
            if (trace_foreign) [[unlikely]] {
                static std::atomic<int> printed{0};
                int n = printed.fetch_add(1, std::memory_order_relaxed);
                if (n < 32) {
                    char buf[160];
                    Dl_info info{};
                    void* ra = __builtin_return_address(0);
                    const char* fname = "?";
                    if (ra && dladdr(ra, &info) && info.dli_fname) fname = info.dli_fname;
                    int len = smash::safe_snprintf(buf, sizeof(buf),
                        "[smash foreign-free] ptr=%p ra=%p in=%s "
                        "vm_lo=%p vm_hi=%p\n",
                        ptr, ra, fname,
                        reinterpret_cast<void*>(vm_region_.base()),
                        reinterpret_cast<void*>(vm_region_.base()
                            + vm_region_.contigPages() * kPageSize));
                    if (len > 0) (void)!::write(2, buf, (size_t)len);
                }
            }
            if (g_system_alloc.free) g_system_alloc.free(ptr);
            return;
        }
        if (span->is_large) { large_alloc_.deallocate(span); return; }
        uint8_t sc = span->size_class;
        uint8_t arena = span->arena_id;
        // A block on a cooling or compressed page must not enter the cache
        // here either (see free(); this path serves the free diagnostics).
        if (Slab::coldFreeEnabled() && Slab::tapColdSlot(span, ptr)) {
            slab(arena, sc).deallocateDirect(span, ptr);
            return;
        }
        ThreadCache* tc = getOrCreateThreadCache();
        if (!tc->deallocate(sc, arena, ptr)) { tc->drain(sc, arena, slabs_, &page_map_); tc->deallocate(sc, arena, ptr); }
    }

    void* memalign(size_t alignment, size_t size) {
        // SMASH_PASSTHROUGH=1: pass aligned allocations to system allocator.
        if (isPassthroughMode()) {
            if (!g_system_alloc.posix_memalign) g_system_alloc.resolve();
            if (g_system_alloc.posix_memalign) {
                void* ptr = nullptr;
                if (g_system_alloc.posix_memalign(&ptr, alignment, size) == 0)
                    return ptr;
            }
            return nullptr;
        }

        if (isCompressOnlyMode()) {
            if (!g_system_alloc.posix_memalign) return nullptr;
            void* ptr = nullptr;
            if (g_system_alloc.posix_memalign(&ptr, alignment, size) == 0) {
                trackAllocation(ptr, size);
                return ptr;
            }
            return nullptr;
        }

        if (systemAllocCaller(appCallerRA()) && g_system_alloc.posix_memalign) [[unlikely]] {
            void* ptr = nullptr;  // see fromDynamicLinker
            if (g_system_alloc.posix_memalign(&ptr, alignment, size ? size : 1) == 0) return ptr;
            return nullptr;
        }
        if (size == 0) size = 1;
        // Large-only: small aligned allocs go to system allocator
        if (isLargeOnlyMode() && size <= largeOnlyThreshold()) {
            // Lazy-resolve if needed
            if (!g_system_alloc.posix_memalign) g_system_alloc.resolve();
            if (g_system_alloc.posix_memalign) {
                void* ptr = nullptr;
                if (g_system_alloc.posix_memalign(&ptr, alignment, size) == 0)
                    return ptr;
            }
            // If system posix_memalign not available, fall through to smash's allocator
        }
        if (alignment <= kMinAlignment) return this->malloc(size);
        uintptr_t caller_ra = appCallerRA();
        uint8_t arena = callsiteArenaForLarge(caller_ra);
        return large_alloc_.allocate(size, alignment, arena);
    }

    void* calloc(size_t count, size_t size) {
        // SMASH_PASSTHROUGH=1: pass calloc to system allocator.
        if (isPassthroughMode()) {
            if (!g_system_alloc.calloc) g_system_alloc.resolve();
            if (g_system_alloc.calloc) return g_system_alloc.calloc(count, size);
            return nullptr;
        }
        if (isCompressOnlyMode()) {
            if (!g_system_alloc.calloc) return nullptr;
            void* ptr = g_system_alloc.calloc(count, size);
            trackAllocation(ptr, count * size);
            return ptr;
        }
        if (systemAllocCaller(appCallerRA()) && g_system_alloc.calloc) [[unlikely]]
            return g_system_alloc.calloc(count, size);  // see fromDynamicLinker
        size_t total;
        if (__builtin_mul_overflow(count, size, &total)) [[unlikely]] {
            errno = ENOMEM;
            return nullptr;
        }
        // Large-only: small callocs go to system allocator
        if (isLargeOnlyMode() && total <= largeOnlyThreshold() && g_system_alloc.calloc) {
            return g_system_alloc.calloc(count, size);
        }
        // Large blocks: a fresh anonymous mapping is already zero, so skip
        // the memset (which would also fault in every page of the block).
        if (total > kMaxSmallSize && fullMallocPath() && !isEagerZeroMode()) {
            uint8_t arena = callsiteArenaForLarge(appCallerRA());
            bool zeroed = false;
            void* ptr = large_alloc_.allocate(total, kMinAlignment, arena, &zeroed);
            if (ptr && !zeroed) __builtin_memset(ptr, 0, total);
            return ptr;
        }
        void* ptr = this->malloc(total);
        if (ptr) __builtin_memset(ptr, 0, total);
        return ptr;
    }

    void* realloc(void* old_ptr, size_t size) {
        // SMASH_PASSTHROUGH=1: pass realloc to system allocator, except for
        // pointers smash itself allocated during early init.
        if (isPassthroughMode()) {
            if (old_ptr) {
                uintptr_t addr = reinterpret_cast<uintptr_t>(old_ptr);
                Span* sp = vm_region_.inContigArena(addr) && vm_region_.hasSpanTable()
                    ? vm_region_.getSpan(vm_region_.contigPageIndex(addr))
                    : page_map_.get(addr);
                if (sp) {
                    // Smash-owned: copy to a system-malloc buffer and free old.
                    if (size == 0) { this->free(old_ptr); return nullptr; }
                    if (!g_system_alloc.malloc) g_system_alloc.resolve();
                    if (!g_system_alloc.malloc) return nullptr;
                    void* new_ptr = g_system_alloc.malloc(size);
                    if (new_ptr) {
                        size_t old_size = sp->is_large ? sp->large_size
                                                       : classSize(sp->size_class);
                        __builtin_memcpy(new_ptr, old_ptr,
                                         old_size < size ? old_size : size);
                        this->free(old_ptr);
                    }
                    return new_ptr;
                }
            }
            if (!g_system_alloc.realloc) g_system_alloc.resolve();
            if (g_system_alloc.realloc) return g_system_alloc.realloc(old_ptr, size);
            return nullptr;
        }
        if (isCompressOnlyMode()) {
            if (!g_system_alloc.realloc) return nullptr;
            void* ptr = g_system_alloc.realloc(old_ptr, size);
            trackAllocation(ptr, size);
            return ptr;
        }
        // Full mode: if old_ptr is foreign, forward the whole call to system
        // realloc. We can't do the malloc+memcpy+free dance ourselves because
        // we don't know the old block's size — getSize() returns 0 for
        // foreign pointers and any answer we make up corrupts the data.
        if (!old_ptr) return this->malloc(size);
        if (size == 0) { this->free(old_ptr); return nullptr; }
        uintptr_t addr = reinterpret_cast<uintptr_t>(old_ptr);
        Span* sp = vm_region_.inContigArena(addr) && vm_region_.hasSpanTable()
            ? vm_region_.getSpan(vm_region_.contigPageIndex(addr))
            : page_map_.get(addr);
        if (!sp) {
            if (!g_system_alloc.realloc) g_system_alloc.resolve();
            if (g_system_alloc.realloc) return g_system_alloc.realloc(old_ptr, size);
            return nullptr;
        }
        size_t old_size = sp->is_large ? sp->large_size
                                       : classSize(sp->size_class);
        // In place when the block still fits the request and the request
        // uses at least half of it (so a big shrink still gives memory back).
        // Small: the size class is the capacity. Large: the mapped pages;
        // only the recorded size changes (getSize / later realloc read it).
        if (sp->is_large) {
            const size_t cap = static_cast<size_t>(sp->page_count) * kPageSize;
            if (size <= cap && size > kMaxSmallSize && size >= cap / 2) {
                sp->large_size = size;
                return old_ptr;
            }
        } else if (size <= old_size && size >= old_size / 2) {
            return old_ptr;
        }
        void* new_ptr = this->malloc(size);
        if (new_ptr) {
            __builtin_memcpy(new_ptr, old_ptr, old_size < size ? old_size : size);
            this->free(old_ptr);
        }
        return new_ptr;
    }

    // Bounds of the smash heap object containing addr (any interior address).
    // A slab slot, or a large allocation. False for memory that is not in a
    // smash object (foreign pointers, externally tracked mappings). The span
    // descriptor is never freed, so a racing free yields stale but harmless
    // bounds (the syscall guard only over-pins).
    bool objectBounds(uintptr_t addr, uintptr_t* lo, uintptr_t* hi) {
        Span* span;
        if (vm_region_.inContigArena(addr) && vm_region_.hasSpanTable()) [[likely]] {
            span = vm_region_.getSpan(vm_region_.contigPageIndex(addr));
        } else {
            span = page_map_.get(addr);
        }
        if (!span || !span->contains(reinterpret_cast<void*>(addr))) return false;
        const auto base = reinterpret_cast<uintptr_t>(span->base);
        if (span->is_large) {
            *lo = base;
            *hi = base + span->large_size;
            return addr < *hi;
        }
        if (!span->object_size) return false;
        const uintptr_t s = base + span->slotOf(addr - base) * span->object_size;
        *lo = s;
        *hi = s + span->object_size;
        return true;
    }

    size_t getSize(void* ptr) {
        if (!ptr) return 0;
        if (BootstrapAlloc::instance().owns(ptr)) return 0;

        // SMASH_PASSTHROUGH=1: ask system allocator for the size.
        if (isPassthroughMode()) {
            if (!g_system_alloc.malloc_size) g_system_alloc.resolve();
            if (g_system_alloc.malloc_size) return g_system_alloc.malloc_size(ptr);
            return 0;
        }

        if (isCompressOnlyMode()) {
            return 0;  // Can't determine size for system allocations
        }

        // Same flat-table fast path as free(): single load when the pointer
        // is inside the contiguous VmRegion arena, falling back to the
        // radix tree for non-VmRegion pointers (e.g. large-only mode's
        // system-malloc passthroughs).
        uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
        Span* span;
        if (vm_region_.inContigArena(addr) && vm_region_.hasSpanTable()) [[likely]] {
            span = vm_region_.getSpan(vm_region_.contigPageIndex(addr));
        } else {
            span = page_map_.get(addr);
        }
        if (!span) {
            // Query the system allocator for foreign pointers (allocations
            // made before SmashHeap was ready, or via paths we don't see).
            // Returning 0 here lies to alloc8's realloc fallback —
            // memcpy(new, old, 0) leaves the new buffer uninitialized and
            // free(old) silently drops it, the classic recipe for
            // "double free / munmap_chunk: invalid pointer" later.
            if (!g_system_alloc.malloc_size) g_system_alloc.resolve();
            if (g_system_alloc.malloc_size) return g_system_alloc.malloc_size(ptr);
            return 0;
        }
        if (span->is_large) return span->large_size;
        return classSize(span->size_class);
    }

    // Large blocks placed with direct mmap (below kLargeAllocVmThreshold, or
    // in large-only mode) live outside the contiguous arena and are only
    // registered in page_map_; xxowns() must recognise them.
    bool hasPageMapSpan(uintptr_t addr) const { return page_map_.get(addr) != nullptr; }

    // Diagnostic / test hook: the arena a smash-managed pointer was routed to,
    // or -1 for a non-smash pointer (foreign, or large-only passthrough).
    // Backs the exported smash_arena_for(); the arena-routing regression test
    // uses it to assert distinct call sites don't collapse into one arena
    // (the LTO/interposition return-address bug fixed in the RA-capture change).
    // Same span resolution as free()/getSize().
    // Smash-friendly applications (see smash_migrate_hint in smash_heap.cpp).
    unsigned migrate_page_pct_ = 25;  // SMASH_MIGRATE_PAGE_PCT, read at init
    // Backs smash_migrate_map(): the migration pre-filter bitset (1 bit per
    // contig-arena page, page = (addr - base) >> 12) so a caller can skip the
    // hint call for the common hot-page case with one inline bit test.
    int migrateMap(const uint64_t** bits, uintptr_t* base, size_t* npages) {
        if (isCompressOnlyMode() || isPassthroughMode()) return 0;
        const auto* b = compressor_.migBits();
        if (!b || !vm_region_.hasSpanTable()) return 0;
        static_assert(sizeof(std::atomic<uint64_t>) == sizeof(uint64_t), "bitset layout");
        *bits = reinterpret_cast<const uint64_t*>(b);
        *base = reinterpret_cast<uintptr_t>(vm_region_.base());
        *npages = vm_region_.contigPages();
        return 1;
    }
    int migrateHint(const void* ptr) {
        if (!ptr || isCompressOnlyMode() || isPassthroughMode()) return 0;
        const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
        if (!vm_region_.inContigArena(addr)) return 0;
        const size_t page = vm_region_.contigPageIndex(addr);
        if (!compressor_.migrateCandidate(page)) return 0;  // common case: hot page
        if (!vm_region_.hasSpanTable()) return 0;
        const Span* span = vm_region_.getSpan(page);
        if (!span || span->object_size == 0 || span->object_size >= kPageSize) return 0;
        // Grant at most SMASH_MIGRATE_PAGE_PCT% of a page's slots (default
        // 25%; read once in init(), never lazily on this path).
        const unsigned pct = migrate_page_pct_;
        unsigned cap = static_cast<unsigned>(kPageSize / span->object_size) * pct / 100;
        if (cap > 255) cap = 255;
        return compressor_.migrateHint(page, cap) ? 1 : 0;
    }

    // ── Kill switch (smash_disable / smash_enable; see compress/safety.h) ──
    // Returns 0 once compression is off and every page is plain memory, 1 if
    // the drain is still running at timeout_ms (it continues in the
    // background), -1 if smash has no compressor in this process.
    int killSwitchDisable(int reason, int timeout_ms) {
        if (!compression_inited_) return -1;
        if (!compressor_.coordinatorRunning()) {
            compressor_.disableBeforeStart(reason);
            if (compressor_.killSwitchDisabled() && compressor_.killSwitchInert()) return 0;
            safety::post(safety::kDisable, reason);  // picked up if it starts
            return 1;
        }
        safety::post(safety::kDisable, reason);
        if (isCompressorThread()) return 1;  // never block the coordinator
        for (int waited = 0; waited < timeout_ms; ++waited) {
            if (compressor_.killSwitchDisabled() && compressor_.killSwitchInert() &&
                !(safety::g_request.load(std::memory_order_acquire) & 0xf))
                return 0;
            usleep(1000);
        }
        return 1;
    }
    // Returns 0 once compression is back on, 1 on timeout, -1 if no compressor.
    int killSwitchEnable(int reason, int timeout_ms) {
        if (!compression_inited_) return -1;
        if (!compressor_.coordinatorRunning()) {
            compressor_.enableBeforeStart();
            return 0;
        }
        safety::post(safety::kEnable, reason);
        if (isCompressorThread()) return 1;
        for (int waited = 0; waited < timeout_ms; ++waited) {
            if (!compressor_.killSwitchDisabled() &&
                !(safety::g_request.load(std::memory_order_acquire) & 0xf))
                return 0;
            usleep(1000);
        }
        return 1;
    }
    bool safetyStatus(CompressorThread::SafetyStatus* out) const {
        if (!compression_inited_ || !out) return false;
        *out = compressor_.safetyStatus();
        return true;
    }
    // smash_hint_cold / smash_hint_hot / smash_get_stats (include/smash/smash.h).
    void hintRange(const void* ptr, size_t size, bool cold) {
        if (!compression_inited_ || !ptr || size == 0) return;
        const uintptr_t lo = reinterpret_cast<uintptr_t>(ptr);
        if (lo + size < lo) return;
        compressor_.hintRange(lo, lo + size, cold);
    }
    bool apiStats(CompressorThread::ApiStats* out) const {
        if (!compression_inited_ || !out) return false;
        *out = compressor_.apiStats();
        return true;
    }

    int arenaFor(const void* ptr) {
        if (!ptr) return -1;
        if (BootstrapAlloc::instance().owns(ptr)) return -1;
        if (isCompressOnlyMode() || isPassthroughMode()) return -1;
        uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
        Span* span;
        if (vm_region_.inContigArena(addr) && vm_region_.hasSpanTable()) {
            span = vm_region_.getSpan(vm_region_.contigPageIndex(addr));
        } else {
            span = page_map_.get(addr);
        }
        if (!span) return -1;
        return static_cast<int>(span->arena_id);
    }

    // Whole-heap lock/unlock used by the pthread_atfork prepare/parent handlers
    // to quiesce every slab + the large-alloc lock across fork(). Clang Thread
    // Safety Analysis cannot reason about acquiring an *array* of mutexes in a
    // loop (runtime-indexed capabilities are not statically tractable — the
    // "locks in a loop" limitation in the clang docs), so these two functions
    // are exempted. They are exact mirrors (lock all ascending; unlock large
    // then all descending) and both short-circuit identically in compress-only
    // mode, so the pairing is balanced by construction.
    // fork() locking (xxmalloc_lock/xxmalloc_unlock). alloc8 calls these at
    // the allocator's point in the fork sequence: on macOS from libSystem's
    // own fork handling (interposed _malloc_fork_prepare/_parent/_child),
    // which in the child runs BEFORE any pthread_atfork child handler and
    // before other libSystem child handlers that allocate (libnotify calls
    // calloc); on Linux from alloc8's pthread_atfork handlers. Every lock an
    // allocation may need must be taken here and released in unlock() --
    // a lock released only in smash's own pthread_atfork child handler is
    // still held when the child's first allocations run, and they spin.
    //
    // Order = the nesting order the allocation paths use, outermost first,
    // so prepare cannot deadlock against a thread still allocating:
    //   slab locks -> large-alloc -> slab leaf locks (magazine, pending pool)
    //   -> VmRegion free shards, commit, decommit pool -> PageMap L2
    //   -> call-site image table -> TSD free list -> thread-cache pool
    //   -> CompressStore shards (leaf: the fault path's releaseBlob)
    //   -> BootstrapAlloc (innermost: the others allocate from it).
    // The compressor must be paused (and uffdPrepareFork done, which takes
    // per-page locks) BEFORE any of these: a faulting thread holds a page lock
    // while it takes a CompressStore shard lock (releaseBlob), so pausing after
    // the store locks inverts the order and deadlocks fork(). On macOS smash's
    // pthread_atfork prepare already ran (libSystem calls the malloc fork hooks
    // after the atfork handlers); on Linux alloc8's atfork prepare, which calls
    // this, runs FIRST. preparePauseForFork() is idempotent per fork.
    void lock() SMASH_NO_TS_ANALYSIS {
        // First: wait for application threads inside a page transition (a
        // fault restoring a page, a futex-wait pin, an external detach) and
        // keep new ones out until unlock(). A restore takes a CompressStore
        // shard lock between making its page accessible and publishing
        // ACTIVE; with the store locks below already held it parked there
        // across fork(), and the child inherited an accessible page marked
        // COMPRESSED (util/fork_gate.h, tests/fork_restore_race_test.cpp).
        // Before any lock is taken, so those sections can finish.
        if (compression_inited_) compressor_.closeForkGate();
        preparePauseForFork();
        const int total = getTotalArenas() * kNumClasses;
        if (!isCompressOnlyMode()) {
            for (int i = 0; i < total; ++i) slabs_[i].lockSlab();
            large_alloc_.lockAlloc();
            for (int i = 0; i < total; ++i) slabs_[i].lockLeafForFork();
        }
        vm_region_.lockForFork();
        page_map_.lockForFork();
        image_table_lock_.lock();
#if defined(SMASH_USE_TSD)
        threadStateAtforkPrepare();
#endif
        ThreadCachePool::instance().lockForFork();
        if (compression_inited_) compress_store_.lockForFork();
        BootstrapAlloc::instance().atforkPrepare();
#ifdef SMASH_TEST_HOOKS
        testForkHold();
#endif
    }
#ifdef SMASH_TEST_HOOKS
#ifdef SMASH_TEST_HOOKS
    bool testArmReadOnly(const void* p) {
        return compression_inited_ && compressor_.testArmReadOnly(reinterpret_cast<uintptr_t>(p));
    }
#endif
    int testPageState(const void* p) const {
        return compression_inited_ ? compressor_.testPageState(reinterpret_cast<uintptr_t>(p)) : -1;
    }
#endif
    void unlock() SMASH_NO_TS_ANALYSIS {
        BootstrapAlloc::instance().atforkParent();   // same as child: release
        if (compression_inited_) compress_store_.unlockForFork();
        if (compression_inited_) compressor_.openForkGate();
        ThreadCachePool::instance().unlockForFork();
#if defined(SMASH_USE_TSD)
        threadStateAtforkParent();
#endif
        image_table_lock_.unlock();
        page_map_.unlockForFork();
        vm_region_.unlockForFork();
        if (isCompressOnlyMode()) return;
        const int total = getTotalArenas() * kNumClasses;
        for (int i = total - 1; i >= 0; --i) slabs_[i].unlockLeafForFork();
        large_alloc_.unlockAlloc();
        for (int i = total - 1; i >= 0; --i) slabs_[i].unlockSlab();
    }
    // SMASH_NO_THREAD_HOOKS=1: disable all thread lifecycle hooks.
    // Useful for debugging crashes that occur during thread exit.
    static bool noThreadHooks() {
        static const bool no_hooks = [] {
            const char* v = std::getenv("SMASH_NO_THREAD_HOOKS");
            return v && v[0] == '1';
        }();
        return no_hooks;
    }

    void threadInit() {
        vm::installThreadAltStack();
#if defined(__linux__)
        // Resolve the thread's stack base now, before the thread runs any app
        // code. Otherwise the first malloc on the thread resolves it, with
        // pthread_getattr_np(self), and if that first malloc is the realloc
        // glibc's own pthread_getattr_np makes for the affinity mask while it
        // holds the thread's descriptor lock (a Ruby thread's first act,
        // native_thread_init_stack), smash's nested pthread_getattr_np waits
        // for that lock forever: every Puma / Rails thread hung at birth. Here
        // the nested realloc (glibc's, inside this call) finds the
        // reentrancy guard set and takes the no-query path.
        (void)threadStackBase();
#endif
        if (noThreadHooks()) return;
        if (!isCompressOnlyMode()) {
            getOrCreateThreadCache();
        }
        // Start compression after the second thread init call on macOS.
        // The first call is the main thread during early DYLD_INSERT init
        // (before _objc_init). Subsequent calls happen after init is safe.
        // On Linux, LD_PRELOAD init is complete before threadInit is called,
        // so we can start immediately on the first call.
        if (compression_inited_ &&
            !compression_started_.load(std::memory_order_acquire)) {
#ifdef __APPLE__
            if (g_thread_init_count.fetch_add(1, std::memory_order_acq_rel) >= 1)
#else
            g_thread_init_count.fetch_add(1, std::memory_order_acq_rel);
#endif
            startCompression();
        }
    }
    void threadCleanup() {
        vm::releaseThreadAltStack();
        releaseAltStackPins();
        if (noThreadHooks()) return;
        if (isCompressOnlyMode()) return;
        ThreadCache*& tc = currentThreadCache();
        g_fast_tc = nullptr;
        if (tc) { tc->drainAll(slabs_, &page_map_); returnThreadCache(tc); tc = nullptr; }
    }

    CohortPage* cohortPages() const { return cohort_pages_; }
    size_t cohortPagesLen() const { return cohort_pages_len_; }
};
} // namespace smash
