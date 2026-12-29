#pragma once
#include <cerrno>
#include <cmath>
#include <chrono>
#include "smash/config.h"
#include "core/bootstrap_alloc.h"
#include "core/early_alloc.h"
#include "util/fork_locks.h"
#include "core/size_classes.h"
#include "core/span.h"
#include "core/page_map.h"
#include "core/slab.h"
#include "core/large_alloc.h"
#include "core/mid_alloc.h"
#include "core/thread_cache.h"
#include "util/exit_guard.h"
#include "util/alloc_failure.h"
#include "vm/vm_region.h"
#include "vm/page_state.h"
#include "vm/fault_handler.h"
#include "compress/compress_store.h"
#include "compress/compress_engine.h"
#include "compress/compressor_thread.h"
#include "util/bitops.h"
#include "util/safe_printf.h"  // allocation-free snprintf for malloc-path diagnostics
#include <alloc8/alloc8.h>     // alloc8_caller_ra: app allocation site captured at wrapper entry
#include <cstddef>
#include <bit>
#include <numeric>
#include <cstdint>
#include <atomic>
#include <dlfcn.h>
#if defined(__linux__)
#include <sched.h>   // sched_getcpu (vDSO) for CPU-indexed arena routing
#include <link.h>    // ElfW, for dladdr1 (StdioBufferCaller); dl_iterate_phdr (image table)
#include <elf.h>
#include <sys/auxv.h>   // getauxval(AT_BASE): where ld.so is (RtldText)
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
// What is compressed in [lo, hi) of the arena comes back, as a hot hint
// brings it back (CompressorThread::hintRange): for the wrappers of calls
// the application makes on malloc'd memory (settleArenaRange). Published
// with the detach function, so a wrapper never asks for the heap itself.
using ArenaSettleFn = void (*)(uintptr_t lo, uintptr_t hi);
extern std::atomic<ArenaSettleFn> g_smash_arena_settle;
// The arena pages overlapping [lo, hi) are held (set), or the hold of
// `bits` ends: CompressorThread::holdRange / unholdRange, bits hold::k*.
using ArenaHoldFn = void (*)(uintptr_t lo, uintptr_t hi, int bits, int set);
extern std::atomic<ArenaHoldFn> g_smash_arena_hold;
// The lock of the table of streams whose buffer is held (StreamHolds,
// linux_syscall_wrappers.cpp), here for the fork lock set.
inline Spinlock g_stream_hold_lock;
// The page under addr stays out of the compressor's reach while a thread
// is blocked on a pthread or semaphore object on it (src/wait_pin.h;
// CompressorThread::pinWaitPage / unpinWaitPage). Null with SMASH_WAIT_PIN=0.
using WaitPinFn = bool (*)(uintptr_t addr, size_t* idx);
using WaitUnpinFn = void (*)(size_t idx);
extern std::atomic<WaitPinFn> g_smash_wait_pin;
extern std::atomic<WaitUnpinFn> g_smash_wait_unpin;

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
// Per-thread memo of callsiteArena()'s result, keyed on (ra, size class,
// stack-depth bucket: arenaMemoKey()); see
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
// The ThreadState free list's lock, for the fork lock set (collectForkLocks).
Spinlock& threadStateFreeLock();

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
// Every extern thread_local below is constinit — see the note on
// g_full_mode_cached for what that prevents (a TLS init-wrapper guard on the
// malloc/free fast paths, and the GCC sanitizer false positive it feeds).
extern __attribute__((tls_model("initial-exec")))
    constinit thread_local ThreadCache* g_thread_cache;

// constinit is load-bearing, not decoration. Without it the compiler treats
// this as possibly dynamically initialized and guards every read with the
// thread_local init wrapper (`_ZTH...`): a `cmpq $0, _ZTH...` plus a
// conditional `call` on the malloc fast path. The wrapper is weak-undefined
// (nothing to initialize), so the comparison always sets ZF — and GCC's
// -fsanitize=null instrumentation then branches on those *stale* flags to
// decide whether the variable's address is null, because the address
// computation in between (`mov %fs:0`, `lea`) writes no flags. The result is a
// spurious "load of null pointer of type 'int'" on every call, over a load
// that is in fact correct. Reproduced on gcc 13.3 and 14.2 at -O2 and above;
// clang 18 is clean. See agents/sanitizers.md.
extern __attribute__((tls_model("initial-exec")))
    constinit thread_local int g_full_mode_cached;  // -1 = unknown, 0 = bypass, 1 = full

// This thread's cache, published ONLY when the lean entry points
// (SmashFastRedirect in smash_heap.cpp) may use it: leanEntriesAllowed()
// (full mode, no free() diagnostics, no cold-arena feedback) and the heap
// constructed; cleared before the cache goes back to the pool. One TLS load
// then gates the whole fast path -- no heap-state, mode or diagnostics checks
// per call. Null means "take the full path", which handles every mode and
// every first call.
extern __attribute__((tls_model("initial-exec")))
    constinit thread_local ThreadCache* g_fast_tc;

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
    constinit thread_local uintptr_t g_arena_stack_base;

// The lean malloc entry's stack pointer, handed to the full path when the
// lean entry falls through (takeArenaEntryFrame). 0 = none.
extern __attribute__((tls_model("initial-exec")))
    constinit thread_local uintptr_t g_arena_entry_frame;

extern __attribute__((tls_model("initial-exec")))
    constinit thread_local ArenaMemo g_arena_memo[kArenaMemoSlots];
#endif  // SMASH_USE_TSD

// Resolve the thread's true stack base once and cache it in g_arena_stack_base.
// Cold: only the first allocation per thread (plus any reentrant allocations the
// query itself makes) reaches here.
[[gnu::cold, gnu::noinline]]
inline uintptr_t computeThreadStackBase(uintptr_t frame) {
    // Reentrancy guard: on glibc, pthread_getattr_np() reads /proc/self/maps for
    // the main thread and calls malloc — which re-enters this via callsiteArena.
    // A reentrant call returns its own frame (depth 0 for that allocation) and
    // does NOT cache; the outer call resolves and caches the real base.
    static __attribute__((tls_model("initial-exec")))
        thread_local bool computing = false;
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

[[gnu::always_inline]]
inline uintptr_t threadStackBase() {
    uintptr_t base = g_arena_stack_base;
    if (base == 0) [[unlikely]]
        base = computeThreadStackBase(
            reinterpret_cast<uintptr_t>(__builtin_frame_address(0)));
    return base;
}

// ── Arena routing key: (call site, stack-depth bucket, size class) ──────────
// From upstream #100. The depth bucket is the allocation's frame offset below
// the thread's stack base in 2^kArenaDepthShift-byte units (16 KiB;
// -DSMASH_ARENA_DEPTH_SHIFT=N changes it). It is part of the routing hash and
// of the per-thread memo key: with the memo keyed on (ra, sc) alone, a call
// site kept, on each thread, the arena of the depth it first allocated at.
//
// The stack pointer must be read at the same point on every path, or the lean
// entry (inlined into xxmalloc) and the full path (some frames deeper) would
// compute different buckets for one call site near a bucket boundary and the
// lean entry would never hit the memo there. So the lean entry passes its SP
// to the full path in g_arena_entry_frame, set only when it falls through.
//
// A thread's stack never moves, so the memo key uses the absolute bucket
// (sp >> shift): one register read, no TLS load. The miss path's hash needs
// the depth relative to the thread; it measures from the stack base rounded
// up to a bucket boundary, so that relative and absolute buckets coincide and
// one key always names one arena.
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

// Routing-hash component (miss path): the bucket relative to the thread's
// stack base, a function of arenaKeyDepth() within a thread.
inline uint8_t arenaDepthBucket(uintptr_t sp) {
#if defined(SMASH_ABLATION_NO_DEPTH)
    (void)sp;
    return 0;
#else
    const uintptr_t top = (threadStackBase() >> kArenaDepthShift) + 1;  // bucket above the base
    const uintptr_t b = sp >> kArenaDepthShift;
    return top > b ? static_cast<uint8_t>((top - b - 1) & 0xFF) : 0;
#endif
}

// User-space addresses fit in 48 bits, so the depth (bits 48-55) and the
// size class (56-63) never alias the return address.
[[gnu::always_inline]]
inline uintptr_t arenaMemoKey(uintptr_t ra, uint8_t sc, uint8_t depth) {
    return ra ^ (static_cast<uintptr_t>(sc) << 56) ^ (static_cast<uintptr_t>(depth) << 48);
}

// The frame the full malloc path measures depth from: the lean entry's when
// it fell through, else its own.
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
    // The heap's page states, indexed like `table` inside the arena: the lean
    // malloc marks a recycled block on a held page (noteBlockOnHeldPages).
    PageStateTable* states = nullptr;
    // The compressor's hold words, indexed the same way: the lean malloc's
    // look at the page under the block it hands out. Null with
    // SMASH_ALLOC_SETTLE=0.
    const uint32_t* holds = nullptr;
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

// Large-only: does a block of `size` bytes belong to the system allocator?
// Up to largeOnlyThreshold(), and the band above the slab's sizes and below
// the compressible ones (LargeAlloc's test is the block's pages against
// largeAllocVmThreshold()). Nothing in that band is ever compressed, so a
// mapping per malloc bought nothing and cost a syscall pair, a fault per page
// and a TLB shootdown per block. SMASH_MID_BINS=1 keeps the band in the arena.
inline bool largeOnlySystemSize(size_t size) {
    if (size <= largeOnlyThreshold()) return true;
    if (size <= kMaxSmallSize || midBinsEnabled()) return false;
    return size <= largeAllocVmThreshold() - kPageSize;
}

// Large-only mode's short way to the system allocator, for the blocks that
// are the system allocator's anyway (SMASH_LARGE_ONLY_DIRECT=1). There is no
// g_fast_tc in this mode, so every small malloc and free takes the full path,
// with its look at each mode and diagnostic: 25 ns a pair where glibc takes
// 12. Null means take the full path. Published by the first such allocation
// that took it (SmashHeap::publishLargeOnlyDirect()), when all that a call
// would have to look at has been decided for good; taken back in a fork child
// until its compressor has been started again.
struct LargeOnlyDirect {
    size_t max = 0;                      // no larger block goes this way
    const PageMap* page_map = nullptr;   // the blocks that are smash's
};
inline constinit std::atomic<const LargeOnlyDirect*> g_large_only_direct{nullptr};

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
// Features that change the small-object path disable them: build options,
// cold-arena feedback (SMASH_COLD_ARENA_FEEDBACK, a runtime switch here),
// whose live per-bucket bias the lean malloc's memo hit does not check, and
// double-free detection (SMASH_DOUBLE_FREE=warn|abort), whose lane scan the
// lean free does not do (ThreadCache::deallocateLean).
inline bool leanEntriesAllowed() {
#if defined(SMASH_ABLATION_NO_CALLSITE_ARENA) || defined(SMASH_NO_ARENA_MEMO)
    return false;
#else
    if constexpr (kMeasureCohorts) return false;
    // SMASH_AGE_ORDER 1 and 2 route frees by the span (Span::aged), which the
    // lean free never loads; 3 and 4 publish what it needs in the page tag.
    if (Slab::ageOrderEnabled()) return false;
    return fullMallocPath() && !freeDiagnosticsActive() && !coldArenaFeedback() &&
           !doubleFreeChecksEnabled();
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

#if defined(__linux__)
    // Whether the four functions are one loaded object's (dladdr takes the
    // loader's lock, which the dlsym calls beside it take too, and does not
    // allocate).
    static bool sameObject(void* a, void* b, void* c, void* d) {
        Dl_info ia{}, ib{}, ic{}, id{};
        if (!a || !b || !c || !d) return false;
        if (!dladdr(a, &ia) || !dladdr(b, &ib) || !dladdr(c, &ic) || !dladdr(d, &id)) return false;
        return ia.dli_fbase && ia.dli_fbase == ib.dli_fbase && ia.dli_fbase == ic.dli_fbase &&
               ia.dli_fbase == id.dli_fbase;
    }
#endif

    void resolve() {
        if (pinned) return;
        // dlsym may allocate (glibc < 2.34 callocs a dlerror record on a
        // thread's first call); with no system calloc yet that allocation is
        // served from the early arena instead of resolving again.
        early::Window early_window;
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
        // The next definitions of the plain names, as long as one object
        // has all four: that is an allocator (glibc's, or jemalloc or
        // tcmalloc loaded behind smash). Where they come from different
        // objects, a library of the program's defines some of them itself:
        // libOpenFOAM.so defines malloc, alone, as a wrapper around
        // __libc_malloc (it can fill new memory with NaN). RTLD_NEXT "malloc"
        // was that wrapper, and its __libc_malloc is libsmash's own export:
        // every allocation handed to the "system allocator" came straight
        // back. In large-only mode a small size is handed over again, without
        // end: every OpenFOAM program died of SIGSEGV before main. In full
        // mode the block came back with the wrapper as its call site and was
        // served from the arena, so a stream's buffer and the loader's blocks
        // were smash's after all; and a wrapper that ends in a jump leaves
        // glibc's call site in place, which never ends either. Then glibc's
        // own names are the allocator, all four or none: a block must go
        // back to where it came from. Not glibc's names first: a jemalloc
        // built as distributions build it exports none of them, and would be
        // passed over for malloc while posix_memalign and malloc_usable_size
        // below are still its own. tests/malloc_wrapper_test.cpp,
        // tests/malloc_replacement_test.cpp.
        void* lm = dlsym(RTLD_NEXT, "malloc");
        void* lf = dlsym(RTLD_NEXT, "free");
        void* lc = dlsym(RTLD_NEXT, "calloc");
        void* lr = dlsym(RTLD_NEXT, "realloc");
        if (!sameObject(lm, lf, lc, lr)) {
            void* gm = dlsym(RTLD_NEXT, "__libc_malloc");
            void* gf = dlsym(RTLD_NEXT, "__libc_free");
            void* gc = dlsym(RTLD_NEXT, "__libc_calloc");
            void* gr = dlsym(RTLD_NEXT, "__libc_realloc");
            if (gm && gf && gc && gr) {
                lm = gm;
                lf = gf;
                lc = gc;
                lr = gr;
            }
        }
        malloc = reinterpret_cast<MallocFn>(lm);
        free = reinterpret_cast<FreeFn>(lf);
        calloc = reinterpret_cast<CallocFn>(lc);
        realloc = reinterpret_cast<ReallocFn>(lr);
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

// The code of glibc's _IO_file_doallocate, whose malloc is every stdio
// stream's buffer. glibc fills that buffer with its own internal read(), which
// never reaches smash's read() wrapper and its EFAULT retry, so a buffer on a
// page the compressor owned made the kernel's EFAULT the stream's error: in
// full mode getline, getdelim, fscanf and every *_unlocked reader lost a
// child's delayed output with errno 14, each time, in a fresh process
// (stdio_buffer_test); only the wrapped fgets/fread/fgetc recovered. A blocked
// read also outlasts any warming done before it. malloc sends allocations made
// from this range to the system allocator instead; free() already returns
// pointers smash does not own there. A stream buffer is a few KiB (or the
// file system's block size), not worth compressing.
struct StdioBufferCaller {
    uintptr_t lo = 0;
    uintptr_t len = 0;   // 0 until resolved: nothing matches

    [[gnu::always_inline]] bool contains(uintptr_t ra) const { return ra - lo < len; }

    // From the heap's constructor as well as libsmash's own (this branch's;
    // the same hole upstream #187 closed for its probe): a library the
    // program links is initialized before a preloaded one, and when its
    // constructor read a file through stdio the buffer's call site got an
    // arena, memoized, and the main thread's later stream buffers of that
    // size came from it (test_stdio_blocked_read_early).
    void resolve() {
#if defined(__GLIBC__)
        if (len) return;
        void* f = dlsym(RTLD_NEXT, "_IO_file_doallocate");
        Dl_info info{};
        void* extra = nullptr;   // RTLD_DL_SYMENT: a const ElfW(Sym)*
        const auto* sym = static_cast<const ElfW(Sym)*>(nullptr);
        if (f && dladdr1(f, &info, &extra, RTLD_DL_SYMENT) &&
            (sym = static_cast<const ElfW(Sym)*>(extra)) && sym->st_size) {
            lo = reinterpret_cast<uintptr_t>(f);
            len = sym->st_size;
        }
#endif
    }
};

extern StdioBufferCaller g_stdio_buffer_caller;

// The code of the dynamic linker (from upstream #182, where it is a check in
// malloc, calloc and memalign; here it rides on the route above). What ld.so
// allocates is a thread's DTV, its dynamic TLS blocks and the link maps, and
// glibc reads a DTV where no fault can be handled: a thread on its way out
// frees its stack, and the stacks cached for earlier threads once the cache
// is over its limit, with every signal blocked (start_thread ->
// __nptl_deallocate_stack -> __nptl_free_stacks -> _dl_deallocate_tls), and
// _dl_deallocate_tls reads each stack's DTV, which ld.so calloc'd at
// pthread_create and nothing has touched since. In full mode that DTV was a
// small object of smash's; its page went cold with the cached stack, and the
// read was a SIGSEGV that is blocked: the kernel kills the process (clangd
// when it closes files, rust-analyzer and cargo when they shut down;
// thread_exit_tls_test: every run). So an allocation whose caller is in
// ld.so's executable segment comes from the system allocator, like a stdio
// buffer: a few hundred bytes a thread. The segment is read from ld.so's
// own program headers, found through the auxiliary vector: no allocation, no
// lock. SMASH_RTLD_SYSTEM_ALLOC=0 leaves the range empty (the control).
struct RtldText {
    uintptr_t lo = 0;
    uintptr_t len = 0;   // 0 until resolved: nothing matches

    [[gnu::always_inline]] bool contains(uintptr_t ra) const { return ra - lo < len; }

    // Called from the heap's constructor as well as from libsmash's own
    // (this branch's): a library the program links is initialized before a
    // preloaded one, and a thread its constructor starts has its DTV
    // allocated before any constructor of libsmash's has run
    // (test_thread_exit_tls_early). `len` is stored last.
    void resolve() {
#if defined(__linux__)
        if (len) return;
        const char* off = std::getenv("SMASH_RTLD_SYSTEM_ALLOC");
        if (off && off[0] == '0') return;
        const uintptr_t base = static_cast<uintptr_t>(getauxval(AT_BASE));
        if (!base) return;   // statically linked, or ld.so run as the program
        const auto* eh = reinterpret_cast<const ElfW(Ehdr)*>(base);
        if (__builtin_memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0) return;
        const auto* ph = reinterpret_cast<const ElfW(Phdr)*>(base + eh->e_phoff);
        uintptr_t first = 0, last = 0;
        for (int i = 0; i < eh->e_phnum; ++i) {
            if (ph[i].p_type != PT_LOAD || !(ph[i].p_flags & PF_X)) continue;
            const uintptr_t a = base + ph[i].p_vaddr, b = a + ph[i].p_memsz;
            if (!first || a < first) first = a;
            if (b > last) last = b;
        }
        if (first < last) {
            lo = first;
            len = last - first;
        }
#endif
    }
};

extern RtldText g_rtld_text;

// The stretch of addresses from the lower of the two ranges above to the end
// of the higher one. A caller outside it is in neither, and that is one
// compare where the two ranges are two, on a second cache line: with both
// asked at every large allocation, 320 KiB churn went from 33.3 to 34.3 ns
// (step 76 of the merge; found at its end). Empty until computed: nothing
// is inside, as for the ranges themselves. `len` is stored last.
struct SystemAllocHull {
    uintptr_t lo = 0;
    uintptr_t len = 0;
    [[gnu::always_inline]] bool contains(uintptr_t ra) const { return ra - lo < len; }
    // After either range has been resolved (both resolve() calls are
    // followed by this one).
    void compute() {
        uintptr_t first = ~uintptr_t{0}, last = 0;
        auto take = [&](uintptr_t l, uintptr_t n) {
            if (!n) return;
            if (l < first) first = l;
            if (l + n > last) last = l + n;
        };
        take(g_stdio_buffer_caller.lo, g_stdio_buffer_caller.len);
        take(g_rtld_text.lo, g_rtld_text.len);
        if (last <= first) return;
        // The second call finds what the first stored and writes nothing:
        // other threads may be allocating by then (a library the program
        // links can start threads before libsmash's constructor).
        if (lo == first && len == last - first) return;
        __atomic_store_n(&len, uintptr_t{0}, __ATOMIC_RELAXED);
        __atomic_store_n(&lo, first, __ATOMIC_RELAXED);
        __atomic_store_n(&len, last - first, __ATOMIC_RELEASE);
    }
};
extern SystemAllocHull g_system_alloc_hull;

// A caller whose allocations are the system allocator's: see the two above.
[[gnu::always_inline]] inline bool systemAllocCaller(uintptr_t ra) {
    if (!g_system_alloc_hull.contains(ra)) [[likely]] return false;
    return g_stdio_buffer_caller.contains(ra) || g_rtld_text.contains(ra);
}

#if defined(__GLIBC__)
// A function of the dynamic loader's, for its image (SmashHeap::calledFromLibc).
extern "C" void* __tls_get_addr(void*);
#endif

// The arena callsiteArena() returns for that range: no slab, the system
// allocator. Decided where the call site's arena is computed and memoized, so
// malloc's fast path pays one compare of a value it already has; a range
// check on every malloc of 512 bytes or more cost 6-7% of 1 KiB malloc/free
// throughput (8 threads, interleaved).
inline constexpr uint8_t kStdioArena = 0xFF;
static_assert(kTotalArenas <= kStdioArena, "kStdioArena must not be a real arena");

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
    // Slab array sized to kTotalArenas (= kMaxArenas).  Layout, N =
    // getNumArenas() (at most kMaxArenas / 2 when A3 is on):
    //   arenas [0, N)   — hot sub-arenas (default routing)
    //   arenas [N, 2N)  — cold sub-arenas (underfilled), only when
    //                     SMASH_COLD_ARENA_FEEDBACK is on
    // Room for every arena the build allows (kTotalArenas), as raw storage:
    // only the slabs of the arenas this process uses (getTotalArenas(), 16 on
    // an 8-CPU host) are constructed, by the constructor below, and the rest
    // of the table stays the untouched zero pages of the heap's static
    // buffer. As a `Slab slabs_[]` member all of it was constructed, which
    // writes it: 1.2 MiB resident in every process at 36 classes, 1.7 MiB at
    // 52. Nothing may walk the table past getTotalArenas() slabs.
    alignas(Slab) unsigned char slab_storage_[sizeof(Slab) * kTotalArenas * kNumClasses];
    Slab* slabs() { return std::launder(reinterpret_cast<Slab*>(slab_storage_)); }
public:
    // For smash_slab_table_info (tests/slab_table_test.cpp).
    void slabTableInfo(uintptr_t* addr, uint64_t* bytes, uint64_t* used_bytes) {
        *addr = reinterpret_cast<uintptr_t>(slab_storage_);
        *bytes = sizeof(slab_storage_);
        *used_bytes = isCompressOnlyMode() ? 0
            : sizeof(Slab) * static_cast<uint64_t>(getTotalArenas()) * kNumClasses;
    }
private:

    // A3 (SMASH_COLD_ARENA_FEEDBACK), read once: the routing below checks it
    // on every small allocation.
    const bool cold_feedback_ = coldArenaFeedback();
    const uint32_t cold_threshold_ = coldArenaThreshold();

    // A3 feedback state (unused/untouched when cold_feedback_ is false).
    // One entry per (base_arena, size_class).  Compressor bumps the counter
    // after every successful page compression that originated from the
    // corresponding slab; once it reaches cold_threshold_, the sticky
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
    MidAlloc mid_alloc_;
    ForkLockSet fork_locks_;
    // Exhausted-hook serialisation (reclaimEmptySpansHook): the token, and
    // how many passes have started / the last one that finished.
    std::atomic<bool> reclaim_busy_{false};
    std::atomic<uint64_t> reclaim_started_{0};
    std::atomic<uint64_t> reclaim_done_{0};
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
    // Every thread shares the cache, so an entry is a small seqlock (from
    // upstream #131): `seq` is odd while one writer fills the entry, and a
    // reader takes (ra, stable_hash) only if seq was even and the same before
    // and after its loads. The two fields were plain stores, hash then key:
    // two threads missing on one slot could leave {ra of A, hash of B}, and
    // from then on call site A allocated from B's arena (no memory is at
    // risk, the placement is; ThreadSanitizer reports the stores against the
    // loads in test_contention). Relaxed loads and stores with fences, plain
    // moves on x86-64. Reached on an arena-memo miss and for large blocks,
    // never on the memo hit.
    static constexpr size_t kStableBucketCacheSize = 4096;
    static constexpr size_t kStableBucketCacheMask = kStableBucketCacheSize - 1;
    struct alignas(16) StableBucketEntry {
        uintptr_t ra;           // full return address as cache key
        uint32_t stable_hash;   // precomputed ASLR-stable hash
        uint32_t seq;           // even: stable; odd: a writer is filling it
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
            sizeof(ImageTable) + cap * sizeof(ImageRange), alignof(ImageTable)));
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
        // writer at a time: it claims the entry by making seq odd. If
        // another thread has it, nothing is cached and the next miss tries
        // again.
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

    Slab& slab(uint8_t arena, uint8_t sc) { return slabs()[arena * kNumClasses + sc]; }

    static inline SmashHeap* s_fault_heap_ = nullptr;

    // FaultHandler::describe_hook_: what does smash think this address is?
    // Async-signal-safe: pointer arithmetic, atomic loads, no allocation.
    static void describeFaultAddress(const void* addr, char* buf, size_t len) {
        // The heap that registered the hook; never constructed from here,
        // which would not be signal-safe.
        SmashHeap* heap = s_fault_heap_;
        const auto a = reinterpret_cast<uintptr_t>(addr);
        if (!heap) { smash::safe_snprintf(buf, len, "smash heap not initialised."); return; }
        if (a < 4096) {
            smash::safe_snprintf(buf, len,
                "A null or near-null dereference. If smash printed "
                "\"internal metadata arena exhausted\" above, that is the cause.");
            return;
        }
        if (BootstrapAlloc::instance().owns(addr)) {
            smash::safe_snprintf(buf, len, "Inside smash's own metadata (BootstrapAlloc).");
            return;
        }
        if (heap->vm_region_.inContigArena(a)) {
            const size_t idx = heap->vm_region_.contigPageIndex(a);
            const int st = static_cast<int>(heap->page_states_.get(idx));
            smash::safe_snprintf(buf, len,
                "Inside the compressible arena: page %zu of %zu, state %d "
                "(1=ACTIVE 2=COMPRESSED 4=MONITORING 5=SHADOW). A fault here that smash "
                "did not handle is a smash bug — please report this line.",
                idx, heap->vm_region_.contigPages(), st);
            return;
        }
        if (heap->vm_region_.contains(a)) {
            smash::safe_snprintf(buf, len, "A page smash tracks outside its arena "
                                           "(SMASH_TRACK_EXTERNAL).");
            return;
        }
        smash::safe_snprintf(buf, len,
            "Not smash memory (application, libc or stack) — smash did not manage this "
            "address, so the fault came from elsewhere.");
    }

    // VmRegion's exhausted hook: return every slab's empty spans to the
    // arena (see Slab::reclaimEmptySpans) so it reuses its own memory before
    // spilling into uncompressed direct mappings.
    //
    // Passes are serialised. A pass takes each slab with tryLock and skips a
    // busy one, and the slab most likely to be busy is the one holding all the
    // empty spans, because another thread's pass is releasing them. Treating
    // that skip as "nothing to give" is what test_arena_reclaim_concurrent's
    // phase B caught: on a 2-CPU host a noisy thread's pass was still
    // releasing ~63000 spans while the main thread's 2 MiB allocations each
    // skipped that slab, found no run, and fell back to a mapping that is
    // never compressed — 130 of 200 blocks, 9 of 10 runs. So a thread that
    // runs out while a pass is in progress waits for it, and runs a pass of
    // its own only if no pass that STARTED after it arrived has finished
    // (so a burst of misses does not queue one full pass per thread). A
    // pass never blocks on a lock, so the wait cannot deadlock, even when
    // the waiter holds a slab lock further up the stack.
    static void reclaimEmptySpansHook(void* ctx) {
        auto* heap = static_cast<SmashHeap*>(ctx);
        if (reclaimWaitDisabled()) {
            heap->reclaimPass();
            return;
        }
        const uint64_t seen = heap->reclaim_started_.load(std::memory_order_acquire);
        while (heap->reclaim_busy_.exchange(true, std::memory_order_acquire)) sched_yield();
        if (heap->reclaim_done_.load(std::memory_order_relaxed) <= seen) {
            const uint64_t pass = heap->reclaim_started_.fetch_add(1, std::memory_order_relaxed) + 1;
            heap->reclaimPass();
            heap->reclaim_done_.store(pass, std::memory_order_relaxed);
        }
        heap->reclaim_busy_.store(false, std::memory_order_release);
    }

    // SMASH_NO_RECLAIM_WAIT=1: every thread runs its own pass concurrently and
    // takes a skipped slab as empty — the pre-fix behaviour, kept so the wait's
    // value can be measured on the machine in question (like
    // SMASH_NO_DRAIN_WAIT for the decommit queue).
    static bool reclaimWaitDisabled() {
        static const bool off = [] {
            const char* v = std::getenv("SMASH_NO_RECLAIM_WAIT");
            return v && v[0] == '1';
        }();
        return off;
    }

    void reclaimPass() {
        const int total = getTotalArenas() * kNumClasses;
        for (int i = 0; i < total; ++i) slabs()[i].reclaimEmptySpans();
        // Mid-size chunks hold arena pages the same way, and a workload that
        // allocates a batch of mid-size blocks and frees them all would
        // otherwise keep the arena forever while big allocations spill into
        // uncompressible mappings.
        if (midBinsEnabled()) mid_alloc_.reclaimEmptyChunks();
    }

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
            // Same check as callsiteArenaSlow's memo hit. kStdioArena is not
            // a real arena and has no cold half.
            if (cold_feedback_ && base != kStdioArena) [[unlikely]] {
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
        [[maybe_unused]] const uint8_t depth_bucket = arenaDepthBucket(sp);
#ifdef SMASH_ABLATION_NO_CALLSITE_ARENA
        if (systemAllocCaller(ra)) [[unlikely]] return kStdioArena;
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
        // depth_bucket (arenaDepthBucket), so the key determines the arena.
        // The cold-bias check below is intentionally NOT memoized (must stay live).
        // (Memo hit is handled inline in callsiteArena(); this re-check is
        // the miss path's own lookup so it can fill the same slot below.)
        const uintptr_t memo_key = arenaMemoKey(ra, sc, arenaKeyDepth(sp));
        const size_t memo_slot =
            (memo_key * 0x9E3779B97F4A7C15ULL >> 56) & (kArenaMemoSlots - 1);
        ArenaMemo& memo = g_arena_memo[memo_slot];
        if (memo.valid && memo.key == memo_key) [[likely]] {
            uint8_t base = memo.base;
            if (cold_feedback_ && base != kStdioArena) {
                if (cold_bias_[base * kNumClasses + sc].load(std::memory_order_relaxed))
                    return static_cast<uint8_t>(base + getNumArenas());
            }
            return base;
        }
#endif
        // A stdio stream's buffer (StdioBufferCaller): memoized like any
        // arena, so the range is checked once per call site and thread.
        if (systemAllocCaller(ra)) [[unlikely]] {
#if !defined(SMASH_NO_ARENA_MEMO)
            memo.base = kStdioArena;
            memo.key = memo_key;
            memo.valid = true;
#endif
            return kStdioArena;
        }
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
        // depth_bucket: computed at entry (arenaDepthBucket) from the
        // allocation's entry frame, in 2^kArenaDepthShift-byte units below
        // the thread's stack base.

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
            static std::atomic<uint32_t> next_tid{0};
            thread_local uint32_t tid = next_tid.fetch_add(1, std::memory_order_relaxed);
            h ^= static_cast<uintptr_t>(tid) * 0x9E3779B97F4A7C15ULL;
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
        if (cold_feedback_) {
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
            static std::atomic<uint32_t> next_tid{0};
            thread_local uint32_t tid = next_tid.fetch_add(1, std::memory_order_relaxed);
            h ^= static_cast<uintptr_t>(tid) * 0x9E3779B97F4A7C15ULL;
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
        if (!cold_feedback_ && !kAdaptiveCap) return;
        if (sc >= kNumClasses) return;
        uint8_t base = arena_id & getArenaMask();   // strip cold half
        size_t idx = base * kNumClasses + sc;
        if (cold_feedback_) {
            uint32_t prev = compress_count_[idx].fetch_add(1, std::memory_order_relaxed);
            if (prev + 1 == cold_threshold_) {
                cold_bias_[idx].store(1, std::memory_order_relaxed);
                g_cold_arena_buckets.fetch_add(1, std::memory_order_relaxed);
            }
        } else {
            compress_count_[idx].fetch_add(1, std::memory_order_relaxed);
        }
        if constexpr (kAdaptiveCap) {
            recomputeAdaptiveCap(idx);
        }
    }

    // For the hooks of util/thread_stack.h. Atomic: a smash thread reads it
    // while a constructor (a second heap's, in the unit tests) writes it.
    static inline std::atomic<SmashHeap*> smash_thread_self_{nullptr};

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
    // Fork child only (from upstream #164): set by resetForFork(), taken by
    // an allocation at least kForkRespawnDelayNs after the fork, which
    // starts the compressor again (respawnAfterFork()).
    std::atomic<bool> fork_respawn_pending_{false};
    std::atomic<uint64_t> fork_respawn_at_ns_{0};
    // A child that execs or exits at once pays for no thread (upstream: fork
    // + one 1 MiB malloc + _exit, p50 1.13 -> 1.62 ms when the first
    // allocation restarted it). Pages go cold over seconds, so a child that
    // lives loses nothing by the delay.
    static constexpr uint64_t kForkRespawnDelayNs = 100'000'000;
    // SMASH_LARGE_ONLY_DIRECT (publishLargeOnlyDirect()). The interposed
    // heap's only: it is what the entries that read the pointer serve.
    const bool large_only_direct_on_ = [] {
        const char* v = std::getenv("SMASH_LARGE_ONLY_DIRECT");
        return v && v[0] == '1';
    }();
    LargeOnlyDirect large_only_direct_{};   // written by the constructor alone
    // SMASH_LARGE_STAGGER (allocateLarge()).
    const bool large_stagger_ = [] {
        const char* v = std::getenv("SMASH_LARGE_STAGGER");
        return v && v[0] == '1';
    }();
    std::atomic<uint32_t> stagger_turn_{0};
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
        if (g_fork_set_held) [[unlikely]] return self->faultInForkWindow(fault_addr);
        return self->compressor_.handleFault(fault_addr);
    }

    // Release hook: called by slab when freeing spans that may be compressed
    // Returns what access the run's pages were left with (see releaseCompressedPages).
    static RunAccess releaseHook(size_t page_idx, size_t page_count, void* ctx) {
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
        if (no_compressor) return;
        // The image table, for calledFromLibc in a fork child: built here,
        // in a process that is starting, and not from the child's allocation
        // path (large-only mode never builds it for routing).
        if (!image_table_.load(std::memory_order_acquire)) rebuildImageTable();
        fault_handler_.start(faultCallback, this);
        compressor_.start();
    }

    // The compressor of a fork child that has not created a thread (a
    // preforked worker, a postgres backend, a Redis/Valkey BGSAVE child),
    // from upstream #164. Called from malloc() and mallocSlow() with no lock
    // of smash's held. The child's thread-cache hits would never get here (a
    // BGSAVE child recycles the same small objects for its whole life), so
    // resetForFork() also closes this thread's lean entries (g_fast_tc)
    // until the restart.
    //
    // This branch's: not for an allocation glibc or the loader makes.
    // startCompression() calls pthread_create, and an allocation made from
    // inside glibc can be made with one of the locks pthread_create takes
    // held, or half-way through the tables it reads: the first of them in
    // such a child is often pthread_create's own, for the new thread's dtv,
    // and that thread's threadInit starts the compressor anyway. (The
    // allocation path calls no libc function that takes a lock its caller
    // can hold: computeThreadStackBase, CLAUDE.md.) The flag stays set and
    // the next allocation from the application's own code takes it.
    [[gnu::noinline, gnu::cold]] void respawnAfterFork(uintptr_t caller_ra) {
        if (!compression_started_.load(std::memory_order_acquire)) {
            if (coarseNs() < fork_respawn_at_ns_.load(std::memory_order_relaxed)) return;   // too early
            if (calledFromLibc(caller_ra)) return;
        }
        if (!fork_respawn_pending_.exchange(false, std::memory_order_acq_rel)) return;
        startCompression();   // nothing if a thread's threadInit already did
        if (ThreadCache* tc = currentThreadCache(); tc && leanEntriesAllowed()) g_fast_tc = tc;
    }

    // Open the short way (g_large_only_direct). Called with the mode known to
    // be large-only, not passthrough and not compress-only. Not while a fork
    // child waits for its compressor, which only the full path starts, and
    // not with a diagnostic that has to see every free.
    [[gnu::noinline, gnu::cold]] void publishLargeOnlyDirect() {
        if (!g_system_alloc.malloc || !g_system_alloc.free || freeDiagnosticsActive() ||
            fork_respawn_pending_.load(std::memory_order_relaxed))
            return;
        g_large_only_direct.store(&large_only_direct_, std::memory_order_release);
    }

    // Whether `ra` is code of libc's or of the dynamic loader's, by the
    // image table as it stands (no rebuild, no loader call: an address in no
    // image known yet counts as the application's).
    bool calledFromLibc(uintptr_t ra) const {
#if defined(__GLIBC__)
        const ImageTable* t = image_table_.load(std::memory_order_acquire);
        const uintptr_t base = findImageBase(t, ra);
        if (!base) return false;
        return base == findImageBase(t, g_stdio_buffer_caller.lo) ||
               base == findImageBase(t, reinterpret_cast<uintptr_t>(&__tls_get_addr));
#else
        (void)ra;
        return false;
#endif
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
    //   creation (threadInit), or on an allocation from the application's
    //   code once the child is kForkRespawnDelayNs old (respawnAfterFork),
    //   whichever comes first. Inherited PageState is left alone: COMPRESSED
    //   pages stay decompressible-on-fault because the compressed bytes live
    //   in BootstrapAlloc memory mapped CoW.
    //
    // Why not respawn the compressor here: startCompression() calls
    // pthread_create(), which alloc8 interposes and routes through xxmalloc ->
    // Slab::allocateBatch. If any slab/store lock was held at fork() time by a
    // thread that no longer exists in the child, that allocation spins forever
    // on the inherited-locked spinlock (the classic multithreaded-fork bug;
    // see issue #61 — the atfork prepare does not yet quiesce the allocator
    // locks). Forcing an allocation in the child handler makes EVERY forked
    // child pay that risk, including children that never allocate on their own
    // — e.g. Redis's startup checkLinuxMadvFreeForkBug(), whose fork child only
    // madvise()s a raw page and writes a byte to a pipe. That child deadlocked
    // here, hanging redis-server before it could serve (regression from
    // 8c11ee79). Deferring respawn to the first real thread creation keeps
    // non-allocating and fork+exec children deadlock-free while still restoring
    // the compressor for children that go on to do threaded work (the
    // multiprocessing/worker case 8c11ee79 targeted). A child that persists
    // single-threaded and only allocates got no compressor until the
    // prepare-side quiesce below was there; since upstream #164 it gets one
    // at an allocation once it is 100 ms old (respawnAfterFork).
    // fork(): the prepare handler pauses the compressor's tick and takes every
    // allocator lock (util/fork_locks.h); the parent handler releases them,
    // the child handler re-initialises them. Before, only the tick was paused
    // (and for 50 ms at most): a child whose first allocation needed a lock
    // another parent thread held at the fork spun for ever.
    // lock()/unlock() below are what alloc8's own atfork handlers call
    // (xxmalloc_lock in prepare, xxmalloc_unlock in parent and child), and
    // they are the quiesce; forkChild() adds the child's bookkeeping.
    void forkChild() {
        g_fork_set_held = false;
        fork_locks_.resetAll();
        resetForFork();
        // Page locks are not in the set above: the prepare handler does not
        // wait for them (a fault handler holds one for microseconds, and
        // waiting would make fork() wait on every faulting thread). Whoever
        // held one at the clone does not exist here, so every held one is
        // reset -- a worker's after a timed-out tick pause, a fault handler's
        // at any time. Only the mid-tick case used to be covered, and a child
        // that inherited a fault handler's lock spun on its first read of
        // that page for ever.
        if (compression_inited_) compressor_.resetPageLocksForFork(vm_region_.committedPages());
    }
    // `all` false leaves out the slabs and LargeAlloc: what lock() covered
    // before every lock was in the set (debugHoldLocks, so a test can hold
    // exactly the locks a fork used to leave behind).
    void collectForkLocks(ForkLockSet& set, bool all = true) {
        set.clear();
        if (isCompressOnlyMode()) return;
        ThreadCachePool::instance().forkLocks(set);
        const int total = getTotalArenas() * kNumClasses;
        if (all) for (int i = 0; i < total; ++i) slabs()[i].forkLocks(set);
        mid_alloc_.forkLocks(set);
        if (all) large_alloc_.forkLocks(set);
        for (unsigned i = 0; i < kSpanFreeShards; ++i) set.add(spanFreeList(i).lock);
        if (compression_inited_) {
            vm_region_.forkLocks(set);
            compressor_.forkLocks(set);
        }
        // Taken on the allocation path too: a new L2 table (PageMap), an
        // image-table rebuild after dlopen (the call-site hash), a new
        // thread's ThreadState (macOS TSD slot).
        page_map_.forkLocks(set);
        set.add(image_table_lock_);
        set.add(g_stream_hold_lock);
#if defined(SMASH_USE_TSD)
        set.add(threadStateFreeLock());
#endif
        BootstrapAlloc::instance().forkLocks(set);
    }
    // Diagnostic / test hook: hold the locks a fork used to leave behind for
    // `ms` on this thread, as a thread caught mid-operation by a fork would.
    // Its own set: fork_locks_ belongs to the forking thread. Static for its
    // size; the tests run one holder at a time.
    void debugHoldLocks(unsigned ms) {
        static ForkLockSet held;
        collectForkLocks(held, /*all=*/false);
        held.lockAll();
        usleep(ms * 1000u);
        held.unlockAll();
    }
    // Diagnostic / test hook: how many locks a fork would take now, and whether
    // the set is full, which would mean some were left out.
    void forkLockInfo(size_t* count, int* full) {
        static ForkLockSet probe;
        collectForkLocks(probe);
        *count = probe.size();
        *full = probe.full();
    }
    // Diagnostic / test hook: hold the page lock of the page `ptr` is on for
    // `ms`, as a thread inside the fault handler would. False if `ptr` is
    // not an arena page.
    bool debugHoldPageLock(const void* ptr, unsigned ms) {
        if (!compression_inited_ || !inArena(ptr)) return false;
        compressor_.debugHoldPageLock(vm_region_.pageIndex(reinterpret_cast<uintptr_t>(ptr)), ms);
        return true;
    }
    void resetForFork() {
        // A pass in another parent thread may hold the reclaim token between
        // slabs (never mid-slab: each slab's runs go back under its lock, and
        // the prepare handler holds every slab lock). That thread does not
        // exist here, so release the token or the child's first exhausted
        // allocation spins on it forever.
        reclaim_busy_.store(false, std::memory_order_relaxed);
        reclaim_done_.store(reclaim_started_.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
        if (!compression_inited_) return;
        // Reset decommit thread first (it doesn't exist in child after fork).
        // These reset internal bookkeeping only; they must not allocate or take
        // a slab lock (the child stack that motivated this fix reached them
        // safely and only deadlocked at the subsequent startCompression()).
        vm_region_.resetDecommitThreadForFork();
        compressor_.resetForFork();
        // Mark not-started. The compressor starts again outside this atfork
        // handler: at the child's first thread creation (threadInit), or at
        // an allocation once the child is 100 ms old (respawnAfterFork).
        compression_started_.store(false, std::memory_order_release);
        fork_respawn_at_ns_.store(coarseNs() + kForkRespawnDelayNs, std::memory_order_relaxed);
        fork_respawn_pending_.store(true, std::memory_order_release);
        // This thread, the child's only one, allocates through malloc()
        // until respawnAfterFork() opens the lean entries again.
        g_fast_tc = nullptr;
        g_large_only_direct.store(nullptr, std::memory_order_relaxed);
    }

    // Stop compressor and drain compressed pages back to PROT_RW. Called
    // from a high-priority destructor in smash_heap.cpp to run before
    // CPython's __cxa_finalize, so any post-shutdown access to a smash
    // page reads ordinary memory instead of faulting on PROT_NONE.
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
        // Anything this constructor allocates (directly, or through a libc
        // call such as dlsym on glibc < 2.34) comes from the early arena, not
        // from the heap being constructed (see core/early_alloc.h).
        early::Window early_window;
        // The first allocation of the process may be the dynamic linker's,
        // for a thread started before libsmash's constructors (RtldText),
        // or a stream's buffer (StdioBufferCaller).
        g_rtld_text.resolve();
        g_stdio_buffer_caller.resolve();
        g_system_alloc_hull.compute();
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
                    g_fast_span_table.states = &page_states_;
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
            Slab::initAgeOrder();
            g_refault_probation = Slab::tapEnabled();
            g_tag_density = Slab::densityEnabled();
            if (const char* e = std::getenv("SMASH_MIGRATE_PAGE_PCT")) {
                const int v = std::atoi(e);
                migrate_page_pct_ = static_cast<unsigned>(v < 0 ? 0 : v > 100 ? 100 : v);
            }
            // Before the first of them is opened (util/fd_guard.h).
            compressor_.guardDescriptors();
            compressor_.init(&vm_region_, &page_states_, &page_locks_,
                             &compress_store_, &compress_engine_,
                             compress_only ? nullptr : &page_map_, &fault_handler_);
            log_time("compressor_init");
            // smash's own threads (the compressor's, VmRegion's decommit
            // thread) are marked before anything runs on them and do not pass
            // through the application's thread hook (util/thread_stack.h).
            // threadInit() gives them what they still need from it, the exit
            // watch and the alternate signal stack, and no thread cache.
            smash_thread_self_.store(this, std::memory_order_release);
            g_smash_thread_init.store(+[] {
                if (SmashHeap* h = smash_thread_self_.load(std::memory_order_acquire)) h->threadInit();
            }, std::memory_order_release);
            g_smash_thread_drop_cache.store(+[] {
                if (SmashHeap* h = smash_thread_self_.load(std::memory_order_acquire)) h->threadCleanup();
            }, std::memory_order_release);
            // A3: register the cold-arena feedback hook (no-op when
            // SMASH_COLD_ARENA_FEEDBACK is off — onPageCompressed early-returns).
            if (!compress_only && (cold_feedback_ || kAdaptiveCap)) {
                compressor_.setCompressedCallback(compressedEventHook, this);
            }
            if (!compress_only && kAdaptiveCap) {
                compressor_.setDecompressedCallback(decompressedEventHook, this);
            }
            // Once per tick: return idle cached large blocks and long-empty
            // resident slab spans to the OS.
            if (!compress_only) {
                // The heap comes in the callback's context, not from a
                // static (from upstream #131): a second SmashHeap, which the
                // unit tests build, pointed the first one's ticks at itself
                // while its constructor was still running.
                compressor_.setPreTickCallback(+[](void* ctx) {
                    SmashHeap* h = static_cast<SmashHeap*>(ctx);
                    h->large_alloc_.onTick();
                    Slab::advanceTick();
                    // A fork() waiting for this tick waits for one purge
                    // batch, not for the rest of the purge.
                    const std::atomic<bool>& fork_pause = h->compressor_.forkPauseFlag();
                    const int total = getTotalArenas() * kNumClasses;
                    for (int i = 0; i < total; ++i) h->slabs()[i].purgeResidentEmpty(&fork_pause);
                }, this);
            }

            if (!compress_only) {
                const int num_arenas = getNumArenas();
                const int total_arenas = getTotalArenas();
                for (int a = 0; a < total_arenas; ++a) {
                    // Hot sub-arenas (a < num_arenas): no per-page cap.
                    // Cold sub-arenas (a >= num_arenas, only when A3 on):
                    // apply kMaxSlotsPerPage to produce sparse pages.
                    // If A3 is off but kMaxSlotsPerPage > 0, the cap
                    // applies globally (ablation mode — measure C1 in
                    // isolation without the feedback loop).
                    uint32_t cap = 0;
                    if (cold_feedback_) {
                        if (a >= num_arenas) cap = kMaxSlotsPerPage;
                    } else {
                        cap = kMaxSlotsPerPage;
                    }
                    for (int i = 0; i < kNumClasses; ++i) {
                        new (&slabs()[a * kNumClasses + i]) Slab();
                        slabs()[a * kNumClasses + i].init(
                            static_cast<uint8_t>(i), &page_map_,
                            &vm_region_, &page_states_,
                            releaseHook, this,
                            static_cast<uint8_t>(a), cap,
                            compressor_.coldCounts());
                        if constexpr (kAdaptiveCap) {
                            slabs()[a * kNumClasses + i].setCapFn(
                                adaptiveCapQuery, this);
                        }
                    }
                }
            }
            log_time("slabs_init");
            if (!compress_only) vm_region_.setExhaustedHook(&reclaimEmptySpansHook, this);
            s_fault_heap_ = this;
            vm::FaultHandler::describe_hook_ = &describeFaultAddress;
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
                    return s_external_self_->compressor_.detachExternalRange(
                        start, end, static_cast<CompressorThread::ExtDetach>(mode));
                },
                std::memory_order_release);
            g_smash_arena_settle.store(
                +[](uintptr_t lo, uintptr_t hi) {
                    s_external_self_->compressor_.hintRange(lo, hi, /*cold=*/false);
                },
                std::memory_order_release);
            g_smash_arena_hold.store(
                +[](uintptr_t lo, uintptr_t hi, int bits, int set) {
                    if (set) s_external_self_->compressor_.holdRange(lo, hi, static_cast<uint8_t>(bits));
                    else s_external_self_->compressor_.unholdRange(lo, hi, static_cast<uint8_t>(bits));
                },
                std::memory_order_release);
            // Read here and not at the first wait: by then the program may
            // have written over its environment (see bootstrapEnv).
            if (const char* wp = std::getenv("SMASH_WAIT_PIN"); !(wp && wp[0] == '0')) {
                g_smash_wait_unpin.store(
                    +[](size_t idx) { s_external_self_->compressor_.unpinWaitPage(idx); },
                    std::memory_order_release);
                g_smash_wait_pin.store(
                    +[](uintptr_t addr, size_t* idx) -> bool {
                        return s_external_self_->compressor_.pinWaitPage(addr, *idx);
                    },
                    std::memory_order_release);
            }
            // A block malloc hands out is memory the kernel can write (from
            // upstream #201; CompressorThread::settleAllocPage). Off with
            // SMASH_ALLOC_SETTLE=0.
            if (compressor_.allocSettleOn()) {
                g_alloc_settle_page = +[](uintptr_t b) { s_external_self_->compressor_.settleAllocPage(b); };
                if (g_fast_span_table.states) g_fast_span_table.holds = compressor_.holdWords();
            }

            // When external mmap tracking is active (SMASH_TRACK_EXTERNAL=1),
            // tracked pages live at addresses OUTSIDE the contiguous arena, so
            // the decommit/mprotect bounds guards in platform_mem.h would
            // false-trap when the compressor reclaims a compressed external
            // page. Register VmRegion::contains() so the guards accept a
            // registered external page as in-bounds. Gated: only loosen the
            // guard when tracking is actually on. (lookupIdx is a lock-free
            // hash read → async-signal-safe.)
            if (std::getenv("SMASH_TRACK_EXTERNAL") &&
                std::getenv("SMASH_TRACK_EXTERNAL")[0] == '1') {
                vm::setExternalPageCheck(+[](uintptr_t addr) -> bool {
                    auto* r = g_smash_vm_region;
                    return r && r->contains(addr);
                });
            }

            if constexpr (kMeasureCohorts) {
                cohort_pages_len_ = vm_region_.totalPages();
                cohort_pages_ = bootstrapArray<CohortPage>(cohort_pages_len_, "cohort_pages");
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
                if (cold_feedback_) {
                    if (a >= num_arenas) cap = kMaxSlotsPerPage;
                } else {
                    cap = kMaxSlotsPerPage;
                }
                for (int i = 0; i < kNumClasses; ++i) {
                    new (&slabs()[a * kNumClasses + i]) Slab();
                    slabs()[a * kNumClasses + i].init(
                        static_cast<uint8_t>(i), &page_map_,
                        nullptr, nullptr, nullptr, nullptr,
                        static_cast<uint8_t>(a), cap);
                }
            }
        }

        if (!compress_only) {
            if (compression_inited_) {
                large_alloc_.init(&page_map_, &vm_region_, &page_states_,
                                  releaseHook, this);
            } else {
                large_alloc_.init(&page_map_);
            }
            // Mid-size bins live in the arena, so they need the same wiring as
            // an arena-backed large block: page states for the compressor, the
            // page map for free()'s ownership lookup, and the release hook for
            // a chunk handed back to the arena.
            if (compression_inited_)
                mid_alloc_.init(&vm_region_, &page_states_, &page_map_,
                                releaseHook, this);
        }
        log_time("large_alloc_init");
        if (large_only_direct_on_) {
            // Every size up to `max` is a largeOnlySystemSize(): the threshold,
            // and the band above it where the two meet.
            size_t max = largeOnlyThreshold();
            if (max >= kMaxSmallSize && !midBinsEnabled() && max < largeAllocVmThreshold() - kPageSize)
                max = largeAllocVmThreshold() - kPageSize;
            large_only_direct_ = {max, &page_map_};
        }
        log_time("TOTAL_CONSTRUCTOR");
    }

    // ── Thread-cache reclaim ────────────────────────────────────────────────
    // A ThreadCache is ~92 KiB and is created lazily on a thread's first
    // allocation. Returning it on thread exit used to depend entirely on
    // alloc8's pthread_create interposer calling xxthread_cleanup — and on
    // glibc >= 2.34 that interposer never runs for application threads: callers
    // bind pthread_create@GLIBC_2.34 while libsmash exported only the base
    // version, so libc wins. Measured: 16 of 200 threads wrapped (all 16 were
    // smash's own), 91.2 KiB leaked per application thread, and a segfault once
    // BootstrapAlloc ran out at ~12k threads.
    //
    // The versioned aliases in linux_syscall_wrappers.cpp fix the interposition,
    // but this TLS destructor is the belt: it fires on every thread exit
    // whatever created the thread and however it terminates, so a cache is
    // reclaimed even when nothing interposes pthread_create at all.
    // Atomic, and stored only when it changes: every thread's start writes
    // it (armExitWatch, armThreadCacheReclaim), always the same value in a
    // process with one heap, and as a plain store that was a data race
    // between any two threads starting together.
    static inline std::atomic<SmashHeap*> s_self_{nullptr};
    void publishSelf() {
        if (s_self_.load(std::memory_order_relaxed) != this)
            s_self_.store(this, std::memory_order_release);
    }
    static inline pthread_key_t s_tc_key_{};
    static inline pthread_once_t s_tc_key_once_ = PTHREAD_ONCE_INIT;

    static void makeThreadCacheKey() {
        pthread_key_create(&s_tc_key_, &SmashHeap::reclaimThreadCache);
    }

    // pthread_key destructor. glibc clears the value before calling this, so it
    // runs at most once per thread.
    static void reclaimThreadCache(void* value) {
        auto* tc = static_cast<ThreadCache*>(value);
        if (!tc) return;
        ThreadCache*& slot = currentThreadCache();
        // threadCleanup() may have got here first (a wrapped thread runs it
        // before TLS destructors); it clears the slot and disarms the key.
        if (slot != tc) return;
        // Unpublish it from the lean entry points before it goes back to the
        // pool: a later free() on this thread (another TLS destructor) would
        // otherwise push into a cache another thread then owns.
        g_fast_tc = nullptr;
        if (SmashHeap* self = s_self_.load(std::memory_order_acquire))
            tc->drainAll(self->slabs(), &self->page_map_);
        returnThreadCache(tc);
        slot = nullptr;
    }

    void armThreadCacheReclaim(ThreadCache* tc) {
        publishSelf();
        pthread_once(&s_tc_key_once_, &SmashHeap::makeThreadCacheKey);
        pthread_setspecific(s_tc_key_, tc);
    }

    // ── Process-exit guard ──────────────────────────────────────────────────
    // A second key, armed for every thread whether or not it ever allocates,
    // so smash sees each thread exit. That is what detects the application's
    // last thread going away after main retired with pthread_exit(), which
    // otherwise hangs the process forever — see util/exit_guard.h for the
    // measurements and why the check is a /proc scan rather than a counter.
    static inline pthread_key_t s_exit_key_{};
    static inline pthread_once_t s_exit_key_once_ = PTHREAD_ONCE_INIT;

    static void makeExitWatchKey() {
        pthread_key_create(&s_exit_key_, &SmashHeap::onThreadExiting);
    }

    static void onThreadExiting(void*) {
        vm::FaultHandler::releaseAltStackForThread();
        exit_guard::noteThreadExiting();
    }

    // Stops every thread smash created — the compressor's coordinator,
    // helpers and node groups, plus VmRegion's lazily started decommit
    // thread. Stops threads only: the compress store stays intact so that
    // atexit handlers and static destructors running afterwards still fault
    // in compressed pages normally (decompression runs on the faulting
    // thread and needs no compressor thread).
    static void stopAllSmashThreads() {
        SmashHeap* self = s_self_.load(std::memory_order_acquire);
        if (!self) return;
        self->shutdownCompressor();
        self->vm_region_.stopBackgroundThread();
    }

    void armExitWatch() {
        publishSelf();
        exit_guard::setShutdownHook(&SmashHeap::stopAllSmashThreads);
        pthread_once(&s_exit_key_once_, &SmashHeap::makeExitWatchKey);
        pthread_setspecific(s_exit_key_, reinterpret_cast<void*>(1));
    }

    ThreadCache* getOrCreateThreadCache() {
        ThreadCache*& tc = currentThreadCache();
        if (!tc) {
            // One of smash's own threads never has one: a cache is what
            // malloc's fast path serves from, and it serves from the arena
            // (util/thread_stack.h). Every caller handles nullptr.
            if (g_smash_thread) [[unlikely]] return nullptr;
            armExitWatch();
            tc = newThreadCache();
            if (tc) {
                armThreadCacheReclaim(tc);
                if (leanEntriesAllowed()) g_fast_tc = tc;
            }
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
    // can be a single register save pair. `*zeroed` (calloc's) is set when the
    // block is a large one whose pages read as zero already; every other path
    // leaves it as the caller set it.
    [[gnu::noinline, gnu::cold]]
    void* mallocSlow(size_t size, uintptr_t caller_ra = 0, bool* zeroed = nullptr, uintptr_t frame = 0) {
        // SMASH_PASSTHROUGH=1: pass ALL allocations to system malloc.
        // Lazy-resolve if needed so we never fall through to smash's heap —
        // a smash-allocated pointer leaking into passthrough mode causes
        // "invalid pointer" aborts when realloc/free reach the system.
        if (isPassthroughMode()) {
            if (!g_system_alloc.malloc) g_system_alloc.resolve();
            if (g_system_alloc.malloc) return g_system_alloc.malloc(size);
            return nullptr;
        }

        // smash's own threads route all allocations to the system allocator.
        // This prevents the compressor from allocating slab pages that it
        // will later compress — which causes SIGSEGV recursion when libc
        // functions on the compressor thread access their own heap data.
        // They reach this path for every size, because they have no thread
        // cache (getOrCreateThreadCache) for the fast paths to serve from.
        if (g_smash_thread) {
            if (!g_system_alloc.malloc) g_system_alloc.resolve();
            if (g_system_alloc.malloc) return g_system_alloc.malloc(size);
            return nullptr;
        }

        if (fork_respawn_pending_.load(std::memory_order_relaxed)) [[unlikely]] {
            // The call site first: the restart allocates, and the hint is
            // the last allocation's.
            if (!caller_ra) caller_ra = appCallerRA();
            respawnAfterFork(caller_ra);
        }

        if (isCompressOnlyMode()) {
            // During early init, g_system_alloc may not be resolved yet
            if (!g_system_alloc.malloc) return nullptr;
            void* ptr = g_system_alloc.malloc(size);
            trackAllocation(ptr, size);
            return ptr;
        }

        if (size == 0) size = 1;

        // Large-only mode: allocations <= largeOnlyThreshold() pass through
        // to system malloc (default kMaxSmallSize, 16 KB, overridable via
        // SMASH_LARGE_ONLY_THRESHOLD), and so does the band below the
        // compressible sizes (largeOnlySystemSize).
        if (isLargeOnlyMode() && largeOnlySystemSize(size)) {
            // Lazy-resolve system malloc if not done yet (can happen during
            // very early init before our constructor runs).
            if (!g_system_alloc.malloc) g_system_alloc.resolve();
            if (large_only_direct_on_ && !g_large_only_direct.load(std::memory_order_relaxed)) [[unlikely]]
                publishLargeOnlyDirect();
            if (g_system_alloc.malloc) return g_system_alloc.malloc(size);
            // If system malloc couldn't be resolved (during very early init before
            // dlsym is available), fall through to smash's slab allocator.
        }

        uint8_t sc = sizeToClass(size);
        if (sc < kNumClasses) {
            ThreadCache* tc = getOrCreateThreadCache();
            if (!tc) [[unlikely]] {
                // BootstrapAlloc exhausted. Hand the request to the system
                // allocator rather than dereferencing null; free() already
                // routes pointers it does not own back there.
                if (!g_system_alloc.malloc) g_system_alloc.resolve();
                if (g_system_alloc.malloc) return g_system_alloc.malloc(size);
                return nullptr;
            }
            uintptr_t ra_for_arena = caller_ra ? caller_ra : appCallerRA();
            uint8_t arena = callsiteArena(sc, ra_for_arena, frame ? frame : currentStackPointer());
            if (arena == kStdioArena) [[unlikely]] {   // a stdio stream's buffer
                if (!g_system_alloc.malloc) g_system_alloc.resolve();
                if (g_system_alloc.malloc) return g_system_alloc.malloc(size);
                arena = 0;
            }
            void* ptr = tc->allocate(sc, arena);
            if (!ptr) ptr = tc->refill(sc, arena, &slab(arena, sc));
            if (!ptr) [[unlikely]]
                reportAllocFailure("small (slab span: no VmRegion pages)", size, 0,
                                   vm_region_.rawNextPage(), vm_region_.contigPages());
            else noteBlockOnHeldPages(ptr, classSize(sc));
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
        // A stdio stream's buffer above the small sizes: a file system whose
        // block size is larger. Under SMASH_LARGE_ONLY too, where it would
        // otherwise land in the arena.
        if (systemAllocCaller(ra_for_arena)) [[unlikely]] {
            if (!g_system_alloc.malloc) g_system_alloc.resolve();
            if (g_system_alloc.malloc) return g_system_alloc.malloc(size);
        }
        uint8_t arena = callsiteArenaForLarge(ra_for_arena);
        // SMASH_MID_BINS=1: serve the (16 KiB, 1 MiB) band from size-binned
        // chunks in the arena so it is compressible at all. Falls through to
        // LargeAlloc's direct mapping when the band does not apply or the
        // arena cannot take another chunk.
        if (midBinsEnabled()) [[unlikely]] {
            if (void* p = mid_alloc_.allocate(size, arena)) {
                noteMidBlock(p, size);
                if (isEagerZeroMode()) __builtin_memset(p, 0, size);
                return p;
            }
        }
        void* ptr = allocateLarge(size, kMinAlignment, arena, zeroed);
        if (!ptr) [[unlikely]]
            reportAllocFailure("large (VmRegion and direct mmap)", size, 0,
                               vm_region_.rawNextPage(), vm_region_.contigPages());
        if (ptr && isEagerZeroMode()) __builtin_memset(ptr, 0, size);
        return ptr;
    }

    // SMASH_LARGE_STAGGER=1: a compressible block starts 256 to 3840 bytes
    // into its first page, the next block somewhere else; every one starts
    // at 0 without it. The arrays a loop walks together are then not
    // all at the same offset in their pages, which cost an OpenFOAM solver 6 %
    // (measured; that a load is held up by an earlier store with the same low
    // 12 address bits is the likely reason, not an established one:
    // agents/performance.md, "Where a large block starts").
    //
    // The block holds kStaggerReserve bytes more than the caller asked for,
    // whatever its offset: blocks of one size keep one page count, so a freed
    // one fits the next. Never offset 0, by which realloc tells a staggered
    // block from the others. All of them are inside the first page, the only
    // one a large block's span is recorded for.
    static constexpr size_t kStaggerStep = 256;
    static constexpr size_t kStaggerReserve = 4096 - kStaggerStep;
    static_assert(kStaggerReserve < kPageSize);

    void* allocateLarge(size_t size, size_t alignment, uint8_t arena, bool* zeroed) {
        if (!large_stagger_ || alignment > kStaggerStep || size < largeAllocVmThreshold() ||
            size > SIZE_MAX - kStaggerReserve) [[likely]]
            return large_alloc_.allocate(size, alignment, arena, zeroed);
        void* base = large_alloc_.allocate(size + kStaggerReserve, alignment, arena, zeroed);
        if (!base) return nullptr;
        // The size getSize() answers and realloc() copies is the caller's.
        const auto addr = reinterpret_cast<uintptr_t>(base);
        Span* sp = vm_region_.inContigArena(addr) && vm_region_.hasSpanTable()
            ? vm_region_.getSpan(vm_region_.contigPageIndex(addr))
            : page_map_.get(addr);
        sp->large_size = size;
        // 7 and 15 have no common factor: 15 blocks in a row, 15 offsets.
        const uint32_t turn = stagger_turn_.fetch_add(1, std::memory_order_relaxed);
        return static_cast<char*>(base) + (1 + turn % 15 * 7 % 15) * kStaggerStep;
    }

    // A small block just handed out is memory the kernel can write (from
    // upstream #201, where the thread cache's refill and a scan of the
    // caches see to it; here the hand-out does, alone). Each page under the
    // block must be held for an allocation with two ticks or more to go
    // (hold::allocHeld): then a settle has made it writable under a hold
    // that has not lapsed since, and no path that claims, arms or watches a
    // page touches a held one. A page that is not is settled
    // (CompressorThread::settleAllocPage). One relaxed load per page, where
    // the look at the page's state was that marked a block on a compressed
    // page for the fault handler; that mark is what is left with
    // SMASH_ALLOC_SETTLE=0. Nothing before a page may have left ACTIVE
    // (g_alloc_settle_armed).
    [[gnu::always_inline]] void noteBlockOnHeldPages(void* p, size_t size) {
        if (!g_alloc_settle_armed.load(std::memory_order_relaxed)) return;
        const auto a = reinterpret_cast<uintptr_t>(p);
        if (!vm_region_.inContigArena(a)) return;
        const size_t first = vm_region_.contigPageIndex(a);
        const size_t last = vm_region_.contigPageIndex(a + size - 1);
        // This heap's words, not the lean entries' table: a test runs a
        // second heap in one process, and the table is the first one's.
        const uint32_t* const holds = compressor_.holdWords();
        for (size_t i = first; i <= last; ++i) {
            if (holds ? !hold::allocHeld(__atomic_load_n(&holds[i], __ATOMIC_RELAXED))
                      : page_states_.getRelaxed(i) != PageState::ACTIVE) [[unlikely]]
                blockOnHeldPage(page_states_, i == first ? a : (a & ~(uintptr_t{kPageSize} - 1)) + ((i - first) << kPageShift), i);
        }
    }
    // The same for a block from a mid-size bin, whose free slots stay in a
    // chunk the compressor walks. Here by the pages' states, and only a page
    // that is not ACTIVE is settled: a settle stores into its page, and a
    // block of up to 1 MiB may have pages its owner never touches.
    // (test_large_free_watched_mid_bins)
    void noteMidBlock(void* p, size_t size) {
        if (!g_alloc_settle_armed.load(std::memory_order_relaxed)) return;
        const auto a = reinterpret_cast<uintptr_t>(p);
        const size_t first = vm_region_.contigPageIndex(a);
        const size_t last = vm_region_.contigPageIndex(a + size - 1);
        if (page_states_.allActiveRelaxed(first, last - first + 1)) [[likely]] return;
        for (size_t i = first; i <= last; ++i)
            if (page_states_.getRelaxed(i) != PageState::ACTIVE)
                blockOnHeldPage(page_states_, i == first ? a : (a & ~(uintptr_t{kPageSize} - 1)) + ((i - first) << kPageShift), i);
    }
    // Page i has no hold (or, with the settle off, is not ACTIVE); b is a
    // byte of the block on it. Out of line: the lean malloc's noteHeld comes
    // here too.
    [[gnu::noinline, gnu::cold]] static void blockOnHeldPage(PageStateTable& states, uintptr_t b, size_t i) {
        if (auto settle = g_alloc_settle_page) {
            settle(b);
            return;
        }
        const PageState st = states.getRelaxed(i);
        if (st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW || st == PageState::COMPRESSING)
            states.markAllocReopened(i);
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
        const uintptr_t frame = takeArenaEntryFrame(currentStackPointer());
        if (fork_respawn_pending_.load(std::memory_order_relaxed)) [[unlikely]] respawnAfterFork(caller_ra);
        if (fullMallocPath() && size > 0 && size <= kMaxSmallSize) [[likely]] {
            uint8_t sc = sizeToClass(size);
            if (ThreadCache* tc = currentThreadCache()) [[likely]] {
                uint8_t arena = callsiteArena(sc, caller_ra, frame);
                if (arena == kStdioArena) [[unlikely]] return mallocSlow(size, caller_ra, nullptr, frame);
                if (void* ptr = tc->allocate(sc, arena)) [[likely]] {
                    noteBlockOnHeldPages(ptr, classSize(sc));
                    return ptr;
                }
                if (void* ptr = tc->refill(sc, arena, &slab(arena, sc))) {
                    noteBlockOnHeldPages(ptr, classSize(sc));
                    return ptr;
                }
            }
        }
        return mallocSlow(size, caller_ra, nullptr, frame);
    }

    // SMASH_AGE_ORDER (placement experiments, Slab::initAgeOrder): true when
    // the slot being freed must not go to a thread cache, which would hand
    // it to the next allocation of its size.
    [[gnu::always_inline]]
    static bool placementKeepsHole(const Span* span, const void* ptr) {
        if (!Slab::placementEnabled()) [[likely]] return false;
        return (Slab::ageOrderEnabled() && span->aged && !Slab::hotHoleReuse(span, ptr)) ||
               (Slab::tapEnabled() && Slab::tapColdSlot(span, ptr)) ||
               (Slab::densityEnabled() && Slab::densityKeepHole(span, ptr));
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
        if (span->is_mid) [[unlikely]] { mid_alloc_.deallocate(span, ptr); return; }
        const auto sc = span->size_class;
        const uint8_t arena = span->arena_id;
        if (placementKeepsHole(span, ptr)) [[unlikely]] {
            slab(arena, sc).deallocateDirect(span, ptr);
            return;
        }
        ThreadCache* tc = currentThreadCache();
        if (!tc) [[unlikely]] return freeSlow(ptr);
        if (!tc->deallocate(sc, arena, ptr)) { tc->drain(sc, arena, slabs(), &page_map_); tc->deallocate(sc, arena, ptr); }
    }

    // Cold path: full free() semantics for every mode. Never inlined.
    [[gnu::noinline, gnu::cold]]
    void freeSlow(void* ptr) {
        // A block from the early arena (an allocation made while smash was
        // being set up): never reused, nothing to do.
        if (early::owns(ptr)) [[unlikely]] return;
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
                if (!tc) [[unlikely]] {
                    // No cache to park it in: return the object straight to
                    // its slab instead of dropping it.
                    slab(sp->arena_id, sp->size_class).deallocate(sp, ptr);
                    return;
                }
                if (!tc->deallocate(sp->size_class, sp->arena_id, ptr)) {
                    tc->drain(sp->size_class, sp->arena_id, slabs(), &page_map_);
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
        if (span->is_mid) { mid_alloc_.deallocate(span, ptr); return; }
        uint8_t sc = span->size_class;
        uint8_t arena = span->arena_id;
        if (placementKeepsHole(span, ptr)) [[unlikely]] {
            slab(arena, sc).deallocateDirect(span, ptr);
            return;
        }
        ThreadCache* tc = getOrCreateThreadCache();
        if (!tc) [[unlikely]] { slab(arena, sc).deallocate(span, ptr); return; }
        if (!tc->deallocate(sc, arena, ptr)) { tc->drain(sc, arena, slabs(), &page_map_); tc->deallocate(sc, arena, ptr); }
    }

    void* memalign(size_t alignment, size_t size) {
        // glibc's memalign contract, which alloc8's memalign, __libc_memalign,
        // valloc and pvalloc pass on unchecked (only posix_memalign and
        // aligned_alloc validate): an alignment above SIZE_MAX / 2 + 1 is
        // EINVAL, one that is not a power of two is rounded up to the next, and
        // anything below the minimum is the minimum. Everything below assumes
        // a power of two, and the over-map arithmetic wrapped:
        // memalign(SIZE_MAX, 1) mapped 4095 bytes, unmapped 122 TiB from
        // 0x1000 and crashed. Normalised here, first, because the passthrough
        // and compress-only paths forward to posix_memalign, which rejects
        // alignments glibc's memalign accepts (returned NULL, errno 0).
        if (alignment > SIZE_MAX / 2 + 1) [[unlikely]] {
            errno = EINVAL;
            return nullptr;
        }
        if (alignment < kMinAlignment) alignment = kMinAlignment;
        else if (alignment & (alignment - 1)) [[unlikely]] alignment = std::bit_ceil(alignment);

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

        // A smash thread's memory comes from the system allocator, as in
        // mallocSlow. It did not here: an aligned block of any size came
        // from the slab or from LargeAlloc, in large-only mode too. And so
        // does the dynamic linker's (RtldText): an aligned TLS block, where
        // glibc still asks for one with memalign.
        if (g_smash_thread || g_rtld_text.contains(appCallerRA())) [[unlikely]] {
            if (!g_system_alloc.posix_memalign) g_system_alloc.resolve();
            void* ptr = nullptr;
            if (g_system_alloc.posix_memalign && g_system_alloc.posix_memalign(&ptr, alignment, size) == 0)
                return ptr;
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

        if (size == 0) size = 1;
        // Large-only: small aligned allocs go to system allocator
        if (isLargeOnlyMode() && largeOnlySystemSize(size)) {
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

        // An alignment that some size class already satisfies costs nothing
        // extra: allocate the smallest such class and the object is aligned by
        // construction (see alignedSizeClass). Routing it to LargeAlloc
        // instead rounds it up to a whole page — measured 65x amplification in
        // full mode for alignas(64) objects, which is what
        // test_aligned_alloc_footprint_full documents.
        //
        // Requesting classSize() bytes rather than adding a by-class entry
        // point is deliberate: sizeToClass(classSize(c)) == c, so this reuses
        // the ordinary small path exactly, and the result is an ordinary
        // object of an ordinary class that free(), getSize() and the thread
        // cache already handle. appCallerRA() reads alloc8's TLS hint, so
        // arena routing still sees the application's call site, not this one.
        // SMASH_ALIGN_SLOT_SEARCH: try the natural class first, taking a slot
        // whose index is a multiple of the stride that makes it aligned. This
        // avoids promoting the request, but only pays when ordinary
        // allocations of that class consume the slots it steps over — see the
        // note on alignSlotSearchEnabled(). Falls through to promotion when
        // the class has no aligned slot free.
        if (alignSlotSearchEnabled() && alignment <= kPageSize &&
            size <= kMaxSmallSize) {
            const uint8_t nc = sizeToClass(size);
            if (nc < kNumClasses) {
                const size_t csz = classSize(nc);
                const size_t g = std::gcd(csz, alignment);
                const size_t stride = alignment / g;
                if (stride == 1) {
                    // Every slot of this class is already aligned.
                    return this->malloc(size);
                }
                uint8_t arena = callsiteArena(nc, appCallerRA(), currentStackPointer());
                if (arena == kStdioArena) arena = 0;
                // Bypasses the thread cache on purpose: a cached pointer is an
                // arbitrary slot of the class and cannot be assumed aligned.
                if (void* p = slab(arena, nc).allocateAligned(
                        static_cast<uint32_t>(stride))) {
                    noteBlockOnHeldPages(p, csz);
                    return p;
                }
            }
        }

        if (alignSlabEnabled()) {
            const uint8_t acls = alignedSizeClass(size, alignment);
            if (acls < kNumClasses) return this->malloc(classSize(acls));
        }

        uintptr_t caller_ra = appCallerRA();
        uint8_t arena = callsiteArenaForLarge(caller_ra);
        void* ptr = allocateLarge(size, alignment, arena, nullptr);
        if (!ptr) [[unlikely]]
            reportAllocFailure("aligned (direct mmap)", size, alignment,
                               vm_region_.rawNextPage(), vm_region_.contigPages());
        return ptr;
    }

    // malloc_numa(): malloc whose pages are bound to one NUMA node. Only the
    // full and large-only heaps can own the block. Passthrough answers
    // malloc_usable_size() from the system allocator, and compress-only also
    // frees through it, so either would hand libc an mmap'd block it never made.
    void* mallocNuma(uint32_t node, size_t size) {
        if (isPassthroughMode() || isCompressOnlyMode()) {
            errno = ENOTSUP;
            return nullptr;
        }
        if (size == 0) size = 1;
#if defined(__linux__)
        return large_alloc_.allocateOnNode(size, node);
#else
        // No NUMA here: a single memory node, so node 0 is every page.
        if (node != 0) {
            errno = EINVAL;
            return nullptr;
        }
        return this->malloc(size);
#endif
    }

    // malloc_numa_aligned(): mallocNuma() with an alignment guarantee on the
    // returned address. `alignment` must be a power of two; anything below a
    // page is raised to one, since a node block is page-granular regardless.
    void* mallocNumaAligned(uint32_t node, size_t size, size_t alignment) {
        if (isPassthroughMode() || isCompressOnlyMode()) {
            errno = ENOTSUP;
            return nullptr;
        }
        if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
            errno = EINVAL;
            return nullptr;
        }
        if (size == 0) size = 1;
#if defined(__linux__)
        return large_alloc_.allocateOnNode(size, node, alignment);
#else
        if (node != 0) {
            errno = EINVAL;
            return nullptr;
        }
        return this->memalign(alignment, size);
#endif
    }

    bool numaArenaInfo(uint32_t node, size_t* carved, size_t* free_pages) {
        return vm_region_.nodeArenaInfo(node, carved, free_pages);
    }

    void* calloc(size_t count, size_t size) {
        // SMASH_PASSTHROUGH=1: pass calloc to system allocator.
        if (isPassthroughMode()) {
            if (!g_system_alloc.calloc) g_system_alloc.resolve();
            if (g_system_alloc.calloc) return g_system_alloc.calloc(count, size);
            return nullptr;
        }
        // A smash thread's memory comes from the system allocator,
        // untracked, as in mallocSlow.
        if (g_smash_thread) [[unlikely]] {
            if (!g_system_alloc.calloc) g_system_alloc.resolve();
            return g_system_alloc.calloc ? g_system_alloc.calloc(count, size) : nullptr;
        }
        if (isCompressOnlyMode()) {
            if (!g_system_alloc.calloc) return nullptr;
            void* ptr = g_system_alloc.calloc(count, size);
            trackAllocation(ptr, count * size);
            return ptr;
        }
        // count * size can wrap: calloc(2^60 + 1, 16) would otherwise hand back
        // a 16-byte block to a caller that believes it owns 2^60 elements.
        // alloc8's wrapper checked too, but returned null with errno untouched.
        // Verified against glibc on the wrapping shapes, including products
        // that wrap to 16 and 256 bytes.
        size_t total = 0;
        if (__builtin_mul_overflow(count, size, &total)) {
            errno = ENOMEM;
            return nullptr;
        }
        // Large-only: small callocs go to system allocator
        if (isLargeOnlyMode() && largeOnlySystemSize(total) && g_system_alloc.calloc) {
            return g_system_alloc.calloc(count, size);
        }
        // A large block whose pages read as zero already (a fresh mapping, or
        // an arena run never used or decommitted) is not written: the memset
        // faulted in every page, so calloc(1 GiB) took 0.7 s and made 960 MiB
        // resident where glibc's fresh mapping costs neither. Everything else
        // (slab slots, mid bins, dirty and cached runs) is cleared.
        if (total > kMaxSmallSize) {
            bool zeroed = false;
            void* ptr = mallocSlow(total, 0, &zeroed);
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
            if (old_ptr && early::owns(old_ptr)) [[unlikely]] {
                if (size == 0) return nullptr;
                return reallocEarly(old_ptr, size);
            }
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
                        size_t old_size = blockSize(sp);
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
            if (old_ptr && early::owns(old_ptr)) [[unlikely]] {
                if (size == 0) return nullptr;
                return reallocEarly(old_ptr, size);
            }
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
        if (early::owns(old_ptr)) [[unlikely]] return reallocEarly(old_ptr, size);
        uintptr_t addr = reinterpret_cast<uintptr_t>(old_ptr);
        Span* sp = vm_region_.inContigArena(addr) && vm_region_.hasSpanTable()
            ? vm_region_.getSpan(vm_region_.contigPageIndex(addr))
            : page_map_.get(addr);
        if (!sp) {
            if (!g_system_alloc.realloc) g_system_alloc.resolve();
            // A system block growing to a compressible size moves to the arena
            // once: left with glibc, a buffer grown by realloc was never
            // compressed, whatever size it reached.
            if (isLargeOnlyMode() && size > kMaxSmallSize && !largeOnlySystemSize(size) &&
                g_system_alloc.malloc_size && g_system_alloc.free) {
                const size_t old_usable = g_system_alloc.malloc_size(old_ptr);
                void* new_ptr = this->malloc(size);
                if (!new_ptr) return nullptr;
                __builtin_memcpy(new_ptr, old_ptr, old_usable < size ? old_usable : size);
                g_system_alloc.free(old_ptr);
                return new_ptr;
            }
            if (g_system_alloc.realloc) return g_system_alloc.realloc(old_ptr, size);
            return nullptr;
        }
        size_t old_size = blockSize(sp);
        // In place when it can be: a large block shrinks by releasing its
        // tail, grows into free pages behind it, or just changes size within
        // its pages (LargeAlloc::resizeInPlace); a small or mid block stays
        // where it is when the new size fits and uses more than half of it.
        // Every realloc used to be malloc + memcpy + free, so shrinking a
        // 1 GiB block to 512 MiB copied 512 MiB and briefly held 1.5 GiB.
        if (sp->is_large) {
            // Off the start of its first page: a staggered block.
            const size_t lead = old_ptr == sp->base ? 0 : kStaggerReserve;
            if (large_alloc_.resizeInPlace(sp, size, lead)) return old_ptr;
        } else if (size <= old_size && size * 2 > old_size) {
            return old_ptr;
        }
        void* new_ptr = this->malloc(size);
        if (new_ptr) {
            __builtin_memcpy(new_ptr, old_ptr, old_size < size ? old_size : size);
            this->free(old_ptr);
        }
        return new_ptr;
    }

    // realloc of an early-arena block: copy it out (its size is in its
    // header) and leave the old block where it is.
    void* reallocEarly(void* old_ptr, size_t size) {
        void* new_ptr = this->malloc(size);
        if (new_ptr) {
            const size_t old_size = early::sizeOf(old_ptr);
            __builtin_memcpy(new_ptr, old_ptr, old_size < size ? old_size : size);
        }
        return new_ptr;
    }

    size_t getSize(void* ptr) {
        if (early::owns(ptr)) [[unlikely]] return early::sizeOf(ptr);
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
        return blockSize(span);
    }

    // Usable size of a block owned by `span`. The one place that knows a span
    // can be any of three kinds: getSize() and both of realloc()'s copies go
    // through it, so they cannot disagree.
    static size_t blockSize(const Span* span) {
        if (span->is_large) return span->large_size;
        // A mid-size chunk's blocks are its object_size, not a slab class:
        // size_class on these spans is the large-alloc tracking bucket (a page
        // count), and classSize() of it reads past the end of the class table.
        // realloc used to do exactly that, and in the build where it was found
        // the garbage was ~4 GiB, so growing a block copied the whole new size
        // and read straight through its neighbours.
        if (span->is_mid) return span->object_size;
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

    // Diagnostic / test hook behind smash_in_arena(): is this address in the
    // compressible VmRegion arena (as opposed to a direct-mmap fallback,
    // BootstrapAlloc, or foreign memory)? Measures whether freed memory is
    // actually reused by the arena rather than spilling past it.
    bool subArenaInfo(uint64_t* dirty_bytes, uint64_t* purged_runs) {
        return compression_inited_ && vm_region_.subArenaInfo(dirty_bytes, purged_runs);
    }
    bool subArenaPressure(uint64_t* peak_dirty_bytes, uint64_t* inline_purges) {
        return compression_inited_ && vm_region_.subArenaPressure(peak_dirty_bytes, inline_purges);
    }
    void sharedArenaInfo(size_t* used, size_t* free_pages) {
        vm_region_.sharedArenaInfo(used, free_pages);
    }
    bool snapshotInfo(uint64_t* direct, uint64_t* direct_faults, uint64_t* via_mem) const {
        if (!compression_inited_) return false;
        compressor_.snapshotCounters(direct, direct_faults, via_mem);
        return true;
    }
    const char* writeTrackerName() const { return compression_inited_ ? compressor_.trackerName() : "none"; }
    int thpUnitInfo(uint64_t* compressed, uint64_t* reclaimed, uint64_t* restored, uint64_t* rolled_back) const {
        if (!compression_inited_) return -1;
        return compressor_.unitCounters(compressed, reclaimed, restored, rolled_back);
    }
    int idleScanInfo(uint64_t* pagemap_reads, uint64_t* pages, uint64_t* ticks) const {
        if (!compression_inited_) return -1;
        return compressor_.idleScanCounters(pagemap_reads, pages, ticks);
    }
    // Hints for applications that move their own objects (smash_migrate_hint
    // and smash_migrate_map in smash_heap.cpp; upstream #100).
    unsigned migrate_page_pct_ = 25;  // SMASH_MIGRATE_PAGE_PCT, read at init
    int migrateMap(const uint64_t** bits, uintptr_t* base, size_t* npages) {
        if (!compression_inited_ || isCompressOnlyMode() || isPassthroughMode()) return 0;
        if (!vm_region_.hasSpanTable() || !compressor_.migrateActivate()) return 0;
        static_assert(sizeof(std::atomic<uint64_t>) == sizeof(uint64_t), "bitset layout");
        *bits = reinterpret_cast<const uint64_t*>(compressor_.migBits());
        *base = reinterpret_cast<uintptr_t>(vm_region_.base());
        *npages = vm_region_.contigPages();
        return 1;
    }
    // ── Kill switch (smash_disable / smash_enable; compress/safety.h; from
    // upstream #120) ──
    // 0 once compression is off and every page is plain memory, 1 if the
    // drain is still running after timeout_ms (it goes on), -1 if this
    // process has no compressor.
    int killSwitchDisable(int reason, int timeout_ms) {
        if (!compression_inited_) return -1;
        if (!compressor_.coordinatorRunning()) {
            compressor_.disableBeforeStart(reason);
            if (compressor_.killSwitchDisabled() && compressor_.killSwitchInert()) return 0;
            safety::post(safety::kDisable, reason);  // taken when it starts
            return 1;
        }
        safety::post(safety::kDisable, reason);
        if (g_smash_thread) return 1;   // a smash thread never waits for the coordinator
        for (int waited = 0; waited < timeout_ms; ++waited) {
            if (compressor_.killSwitchDisabled() && compressor_.killSwitchInert() &&
                !(safety::g_request.load(std::memory_order_acquire) & 0xf))
                return 0;
            usleep(1000);
        }
        return 1;
    }
    // 0 once compression is back on, 1 on timeout, -1 with no compressor.
    int killSwitchEnable(int reason, int timeout_ms) {
        if (!compression_inited_) return -1;
        if (!compressor_.coordinatorRunning()) {
            compressor_.enableBeforeStart();
            return 0;
        }
        safety::post(safety::kEnable, reason);
        if (g_smash_thread) return 1;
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

    int migrateHint(const void* ptr) {
        if (!ptr || !compression_inited_ || isCompressOnlyMode() || isPassthroughMode()) return 0;
        const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
        if (!vm_region_.inContigArena(addr)) return 0;
        if (!compressor_.migrateActivate()) return 0;
        const size_t page = vm_region_.contigPageIndex(addr);
        if (!compressor_.migrateCandidate(page)) return 0;  // the common case: a hot page
        if (!vm_region_.hasSpanTable()) return 0;
        const Span* span = vm_region_.getSpan(page);
        if (!span || span->object_size == 0 || span->object_size >= kPageSize) return 0;
        // At most SMASH_MIGRATE_PAGE_PCT % of a page's slots (default 25).
        unsigned cap = static_cast<unsigned>(kPageSize / span->object_size) * migrate_page_pct_ / 100;
        if (cap > 255) cap = 255;
        return compressor_.migrateHint(page, cap) ? 1 : 0;
    }
    bool vmaBudgetInfo(uint64_t* skips) const {
        if (!compression_inited_) return false;
        *skips = compressor_.vmaBudgetSkips();
        return true;
    }
    bool peakInfo(CompressorThread::PeakInfo* out) const {
        if (!compression_inited_ || !out) return false;
        *out = compressor_.peakInfo();
        return true;
    }
#ifdef SMASH_TEST_HOOKS
    SmashTestHooks* testForkHooks() { return &compressor_.test_fork_; }
    // libsmash_testhooks only (CompressorThread::testReopened).
    void testSetReopenCallback(void (*cb)(void*)) {
        compressor_.test_reopen_cb_.store(cb, std::memory_order_release);
    }
    uint64_t testReopens() const {
        return compressor_.test_reopens_.load(std::memory_order_relaxed);
    }
#endif
    bool holdInfo(uint64_t* pages) const {
        if (!compression_inited_ || !pages) return false;
        *pages = compressor_.heldPages();
        return true;
    }
    bool faultSlotInfo(uint64_t* total, uint64_t* built) const {
        if (!compression_inited_) return false;
        compressor_.faultSlotInfo(total, built);
        return true;
    }
    bool cgroupInfo(CompressorThread::CgroupInfo* out) const {
        if (!compression_inited_ || !out) return false;
        *out = compressor_.cgroupInfo();
        return true;
    }
    bool shadowCapInfo(uint64_t* div, uint64_t* cap_bytes, uint64_t* out_max, uint64_t* turned_away) const {
        if (!compression_inited_) return false;
        compressor_.shadowCapCounters(div, cap_bytes, out_max, turned_away);
        return true;
    }
    bool tickBudgetInfo(uint64_t* budget, uint64_t* max_per_tick, uint64_t* turned_away) const {
        if (!compression_inited_) return false;
        compressor_.tickBudgetCounters(budget, max_per_tick, turned_away);
        return true;
    }
    bool workerBalanceInfo(uint64_t* total, uint64_t* max_one, uint32_t* workers) const {
        if (!compression_inited_) return false;
        compressor_.workerBalance(total, max_one, workers);
        return true;
    }
    bool numaRouteInfo(uint64_t* queued, uint64_t* queue_full) const {
        if (!compression_inited_) return false;
        compressor_.numaRouteCounters(queued, queue_full);
        return true;
    }
    bool workShareInfo(uint64_t* queue_helped, uint64_t* shared_by_node, uint64_t* units_helped) const {
        if (!compression_inited_) return false;
        compressor_.workShareCounters(queue_helped, shared_by_node, units_helped);
        return true;
    }

    bool tickCostInfo(uint64_t* sweep_pages, uint64_t* memread_calls, uint64_t* ticks) const {
        if (!compression_inited_) return false;
        compressor_.tickCost(sweep_pages, memread_calls, ticks);
        return true;
    }
    bool resilienceInfo(uint64_t* store_fail, uint64_t* restore_retries) const {
        if (!compression_inited_) return false;
        compressor_.resilienceCounters(store_fail, restore_retries);
        return true;
    }
    bool blobUsage(size_t* live, size_t* held) {
        if (!compression_inited_) return false;
        size_t regions = 0, draining = 0;
        *live = *held = 0;
        compressor_.blobUsage(live, held, &regions, &draining);
        return true;
    }
    bool releaseHookInfo(uint64_t* walked, uint64_t* bulk) const {
        if (!compression_inited_) return false;
        compressor_.releaseCounters(walked, bulk);
        return true;
    }

    bool runCacheInfo(uint64_t* hits, uint64_t* bytes) const {
        return compression_inited_ && vm_region_.runCacheInfo(hits, bytes);
    }

    bool inArena(const void* ptr) const {
        return ptr && vm_region_.inContigArena(reinterpret_cast<uintptr_t>(ptr));
    }

    // Diagnostic / test hook behind smash_page_info(): the compressor's view of
    // the page holding `ptr` -- its PageState, cold-tick count and
    // recompression count. False for an address outside the arena or before
    // the compressor's tables exist. Racy snapshots, like every reader of
    // these bytes outside the compressor.
    bool pageInfo(const void* ptr, int* state, int* cold, int* recompress) const {
        // A page of the arena, or one of a tracked external mapping
        // (SMASH_TRACK_EXTERNAL): pageIndex is 0 for anything else.
        if (!compression_inited_) return false;
        const Relaxed<uint8_t>* cc = compressor_.coldCounts();
        const Relaxed<uint8_t>* rc = compressor_.recompressCounts();
        if (!cc || !rc) return false;
        const size_t i = vm_region_.pageIndex(reinterpret_cast<uintptr_t>(ptr));
        if (!inArena(ptr) && i < vm_region_.contigPages()) return false;
        if (state) *state = static_cast<int>(page_states_.get(i));
        if (cold) *cold = cc[i];
        if (recompress) *recompress = rc[i];
        return true;
    }

    // Back the diagnostic exports smash_numa_compressor_info() and
    // smash_compressed_blob_for().
#if defined(__linux__)
    bool numaCompressorStats(uint32_t node, CompressorThread::NodeGroupStats* out) const {
        return compression_inited_ && compressor_.nodeGroupStats(node, out);
    }
#endif
    void* compressedBlobFor(const void* ptr) {
        return compression_inited_
            ? compressor_.compressedBlobFor(reinterpret_cast<uintptr_t>(ptr)) : nullptr;
    }

    // Whole-heap lock/unlock used by the pthread_atfork prepare/parent handlers
    // to quiesce every slab + the large-alloc lock across fork(). Clang Thread
    // Safety Analysis cannot reason about acquiring an *array* of mutexes in a
    // loop (runtime-indexed capabilities are not statically tractable — the
    // "locks in a loop" limitation in the clang docs), so these two functions
    // are exempted. They are exact mirrors (lock all ascending; unlock large
    // then all descending) and both short-circuit identically in compress-only
    // mode, so the pairing is balanced by construction.
    // The fork quiesce (alloc8 calls lock() in its atfork prepare handler and
    // unlock() in the parent and the child): pause the compressor's tick,
    // then take every allocator lock (util/fork_locks.h). Before, this took
    // the slabs and LargeAlloc only, so a child whose first allocation needed
    // a span shard, a free map, the commit lock, a mid class, the thread
    // cache pool, the metadata arena's lock or a blob store shard that
    // another parent thread held at the fork spun for ever. In the child
    // unlock() releases what was taken, and forkChild() re-initialises the
    // rest.
    // The first half on its own, before any other library's prepare handler:
    // no tick runs from here to unlock(), and no lock is taken. Not in
    // compress-only mode, where unlock() does not resume the ticks.
    void quiesceForFork() {
        if (compression_inited_ && !isCompressOnlyMode()) compressor_.pauseForFork();
    }
    void lock() SMASH_NO_TS_ANALYSIS {
        // First, before any lock: wait for the application threads that are
        // inside a page transition and keep new ones out until unlock()
        // (CompressorThread::fork_gate_): a fork must not land between a
        // restore's making its page accessible and its storing ACTIVE. In
        // compress-only mode too, where nothing else is done here.
        if (compression_inited_) compressor_.closeForkGate();
        if (isCompressOnlyMode()) return;
        if (compression_inited_) compressor_.pauseForFork();
        collectForkLocks(fork_locks_);
        g_fork_set_held = fork_locks_.lockAll();
#ifdef SMASH_TEST_HOOKS
        if (compression_inited_) compressor_.testForkHoldNow();
#endif
    }
    void unlock() SMASH_NO_TS_ANALYSIS {
        if (isCompressOnlyMode()) {
            if (compression_inited_) compressor_.openForkGate();
            return;
        }
        g_fork_set_held = false;
        fork_locks_.unlockAll();
        if (compression_inited_) compressor_.resumeAfterFork();
        if (compression_inited_) compressor_.openForkGate();
    }
    // A fault on the thread that holds the fork lock set. libc's fork()
    // runs code of its own between the atfork handlers, with the set held:
    // in the child, ahead of every child handler, it resets the lock of
    // each stdio stream, and a FILE is a small object, on a page that may
    // be compressed; in the parent it reads its name-service state. The
    // restore needs a blob store's lock, which this thread took in the
    // prepare handler: it slept on its own lock for good. The set is let
    // go for the length of the fault and taken again, so fork() goes on
    // with every lock held as before; in the parent other threads run in
    // between, which is what they would have done had the fork come later.
    __attribute__((noinline, cold)) bool faultInForkWindow(uintptr_t fault_addr) SMASH_NO_TS_ANALYSIS {
        g_fork_set_held = false;
        fork_locks_.unlockAll();
        const bool handled = compressor_.handleFault(fault_addr);
        collectForkLocks(fork_locks_);
        g_fork_set_held = fork_locks_.lockAll();
        return handled;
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
        // Before any early return: a thread that never allocates, and a thread
        // in a mode with no cache at all, still has to be seen exiting.
        armExitWatch();
        // Its alternate signal stack, while the fault handler is installed
        // (SA_ONSTACK); released by onThreadExiting.
        if (compression_inited_ && fault_handler_.running()) vm::FaultHandler::ensureAltStackForThread();
        if (noThreadHooks()) return;
        if (!isCompressOnlyMode()) {
            getOrCreateThreadCache();
        }
#if defined(__linux__)
        // The thread's stack base, now, before any code of the program's
        // runs on it. Found at the thread's first allocation instead, it
        // could be asked for from inside the program's own
        // pthread_getattr_np: glibc holds the thread's lock there while it
        // reallocs the affinity mask, and computeThreadStackBase, called
        // for that allocation, calls pthread_getattr_np for the same
        // thread and waits for the lock for ever. Rust's std asks for a
        // new thread's stack as the first thing the thread does: every
        // thread a Rust program spawned hung there, in full mode.
        if (!g_smash_thread && !isCompressOnlyMode() && g_arena_stack_base == 0) (void)threadStackBase();
#endif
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
        if (noThreadHooks()) return;
        if (isCompressOnlyMode()) return;
        ThreadCache*& tc = currentThreadCache();
        g_fast_tc = nullptr;   // before the cache goes back to the pool
        if (tc) {
            tc->drainAll(slabs(), &page_map_);
            returnThreadCache(tc);
            tc = nullptr;
            // Disarm the TLS destructor: it must not pool the same cache twice.
            pthread_setspecific(s_tc_key_, nullptr);
        }
    }

    CohortPage* cohortPages() const { return cohort_pages_; }
    size_t cohortPagesLen() const { return cohort_pages_len_; }
};
} // namespace smash
