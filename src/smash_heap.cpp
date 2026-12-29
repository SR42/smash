// smash/src/smash_heap.cpp - SmashHeap alloc8 integration + thread cache methods
#include <new>
#include "smash_heap.h"
#include "vm/syscall_compat.h"
#include "smash/smash.h"
#include "external_track.h"
#include <alloc8/alloc8.h>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <unistd.h>

#ifdef __APPLE__
#include <sys/types.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <cstdarg>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/attr.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <poll.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif

// ── Thread init counter for deferred compression start ──────────────────────
// pthread_create during early DYLD_INSERT init crashes the ObjC runtime's
// task_restartable_ranges_register on macOS. We count threadInit() calls
// and only start compression after the second call (first = main thread
// during early init, subsequent = real threads after init is complete).

std::atomic<int> smash::g_thread_init_count{0};

// mpaland/printf requires _putchar() to satisfy printf_() / vprintf_() which
// are referenced unconditionally inside printf.cpp. We never call those
// stdout-facing forms (we only use snprintf_/vsnprintf_ via safe_printf.h),
// so this implementation is a stub: write the byte to stderr through write(2)
// without going through stdio.
extern "C" void _putchar(char c) {
    (void)::write(STDERR_FILENO, &c, 1);
}

// ── System allocator function pointers for compress-only mode ───────────────
smash::SystemAllocFns smash::g_system_alloc;
smash::StdioBufferCaller smash::g_stdio_buffer_caller;
smash::RtldText smash::g_rtld_text;
smash::SystemAllocHull smash::g_system_alloc_hull;

// Early init: resolve system malloc/free before alloc8 interposition.
// Needed for compress-only mode and large-only mode (small alloc passthrough).
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wprio-ctor-dtor"
__attribute__((constructor(50)))  // Run before alloc8 (priority 101)
static void smash_resolve_system_alloc() {
    smash::g_system_alloc.resolve();
    smash::g_stdio_buffer_caller.resolve();
    smash::g_rtld_text.resolve();
    smash::g_system_alloc_hull.compute();
}

// SMASH_BANNER=1: print a one-line banner at library-load time so it's
// visible whether DYLD_INSERT_LIBRARIES / LD_PRELOAD actually loaded
// libsmash. Especially useful for multi-process apps like Firefox where
// the launcher may exec a different binary or the path may not be picked
// up at all. Prints to stderr via direct write() to be safe in early
// init (before stdio is fully wired up).
__attribute__((constructor(60)))
static void smash_print_banner() {
    const char* on = std::getenv("SMASH_BANNER");
    if (!on || on[0] != '1') return;
    char ts[32] = {};
    smash::vm::formatTimestamp(ts, sizeof(ts));
    char buf[320];
    int n = std::snprintf(buf, sizeof(buf),
        "[smash] [%s] loaded pid=%d ppid=%d "
#ifdef __APPLE__
        "platform=darwin"
#else
        "platform=linux"
#endif
        // Whether the two call-site ranges that route allocations to the
        // system allocator were found (StdioBufferCaller, RtldText). With
        // stdio_site=0 a stream's buffer is smash's, and a stdio call that
        // blocks past the cold floor can fail with EFAULT; `smash doctor`
        // says so. (Upstream #187 answers a probe that found nothing with
        // a per-call pin in some sixty wrappers; here it is reported.)
        " stdio_site=%d rtld=%d\n",
        ts, (int)getpid(), (int)getppid(),
        smash::g_stdio_buffer_caller.len != 0, smash::g_rtld_text.len != 0);
    if (n > 0) (void)!write(2, buf, (size_t)n);
}
#pragma GCC diagnostic pop

// ── Thread cache methods that depend on Slab ─────────────────────────────────

namespace smash {

void* ThreadCache::refill(uint8_t sc, uint8_t arena, Slab* slab) {
    // Batch-allocate from slab into the arena-specific lane
    auto c = lane(idx(arena, sc));
    size_t batch = kThreadCacheBatchSize;
    if (batch > kLaneDepth) batch = kLaneDepth;

    // Magazine fast path: try to satisfy the refill from the lock-free depot
    // (a batch a peer thread freed). No slab lock_, no bitmap scan.
    if (Slab::magazineEnabled()) {
        size_t got = slab->allocateBatchMag(c.ptrs);
        if (got > 0) {
            c.count = static_cast<uint16_t>(got - 1);
            return c.ptrs[got - 1];
        }
    }

    size_t got = slab->allocateBatch(c.ptrs, batch);
    if (got == 0) return nullptr;

    // Return one, keep the rest in cache
    c.count = static_cast<uint16_t>(got - 1);
    return c.ptrs[got - 1];
}

namespace {

// Hand one arena's resolved batch to its slab.
void dispatchToSlab(Slab& slab, void** ptrs, Span** spans, size_t n) {
    // SMASH_DEFER_FREE (default on): on slab-lock contention, push the resolved
    // batch onto the slab's lock-free pending stack instead of blocking. The
    // next lock holder applies it. Removes the per-arena slab lock from the
    // contended cross-thread-free path (Larson @ high thread counts). Off uses
    // the blocking resolved path for A/B comparison.
    // Hand-rolled lazy init (not a magic static): drains run on the
    // cross-thread-free path, so skip the guard-variable acquire-load.
    static std::atomic<int> defer_free_cached{-1};
    int defer_free = defer_free_cached.load(std::memory_order_relaxed);
    if (defer_free < 0) [[unlikely]] {
        const char* v = std::getenv("SMASH_DEFER_FREE");
        defer_free = (!v || v[0] != '0') ? 1 : 0;
        defer_free_cached.store(defer_free, std::memory_order_relaxed);
    }
    // Magazine fast path: stash the freed batch in the lock-free depot for a
    // peer thread's next refill. Falls through to the real free path only if
    // the depot is full (bounds memory).
    if (Slab::magazineEnabled() && slab.deallocateBatchMag(ptrs, spans, n))
        return;
    if (defer_free)
        slab.deallocateBatchDeferred(ptrs, spans, n);
    else
        slab.deallocateBatchResolved(ptrs, spans, n);
}

// Return the `n` pointers at `ptrs[start..start+n)` to their arenas' slabs for
// size class `sc`. Resolves each span exactly once. The common case -- every
// pointer from one arena (a lane holds one arena, unless SMASH_CACHE_LANES
// caps the lanes) -- goes straight to that slab; otherwise group by arena with a
// counting sort into small fixed-size stack buffers and dispatch one batch
// per non-empty arena. n is at most a stack (ThreadCache::kLaneDepth, which
// kThreadCacheMaxPerClass is asserted to cover), so all buffers are
// statically sized.
void drainRangeToSlabs(void** ptrs, size_t start, size_t n,
                       uint8_t sc, Slab* all_slabs, PageMap* page_map) {
    if (n == 0) return;
    const int total_arenas = getTotalArenas();

    Span* spans[kThreadCacheMaxPerClass];
    uint8_t arenas[kThreadCacheMaxPerClass];
    bool one_arena = true;
    for (size_t i = 0; i < n; ++i) {
        // getFast: one flat-table load for arena pointers instead of the radix
        // walk's two dependent loads. A drain resolves up to half a lane.
        Span* span = page_map->getFast(reinterpret_cast<uintptr_t>(ptrs[start + i]));
        // arena_id is in [0, getTotalArenas()) when cold-arena feedback is on.
        uint8_t arena = (span && !span->is_large) ? span->arena_id : 0;
        if (arena >= total_arenas) arena = 0;  // defensive
        spans[i] = span;
        arenas[i] = arena;
        one_arena &= (arena == arenas[0]);
    }
    if (one_arena) {
        dispatchToSlab(all_slabs[arenas[0] * kNumClasses + sc], ptrs + start, spans, n);
        return;
    }

    // Zero only the arenas this process actually has. `{}` on the full array
    // clears kTotalArenas entries — 1 KiB — on every drain, while
    // getTotalArenas() is typically 8. The rest is never read.
    uint32_t counts[kTotalArenas];
    for (int a = 0; a < total_arenas; ++a) counts[a] = 0;
    for (size_t i = 0; i < n; ++i) counts[arenas[i]]++;
    // Prefix sums → per-arena offsets, then scatter into arena-contiguous order.
    uint32_t offsets[kTotalArenas];
    uint32_t cursor[kTotalArenas];
    uint32_t acc = 0;
    for (int a = 0; a < total_arenas; ++a) { offsets[a] = acc; cursor[a] = acc; acc += counts[a]; }

    void* out_ptrs[kThreadCacheMaxPerClass];
    Span* out_spans[kThreadCacheMaxPerClass];
    for (size_t i = 0; i < n; ++i) {
        const uint32_t pos = cursor[arenas[i]]++;
        out_ptrs[pos] = ptrs[start + i];
        out_spans[pos] = spans[i];
    }
    for (int a = 0; a < total_arenas; ++a) {
        if (counts[a] == 0) continue;
        dispatchToSlab(all_slabs[a * kNumClasses + sc],
                       out_ptrs + offsets[a], out_spans + offsets[a], counts[a]);
    }
}

} // namespace

void ThreadCache::drain(uint8_t sc, uint8_t arena, Slab* all_slabs, PageMap* page_map) {
    auto c = lane(idx(arena, sc));
    // Drain half the lane
    size_t to_drain = c.count / 2;
    if (to_drain == 0) to_drain = c.count;
    const size_t start = c.count - to_drain;
    drainRangeToSlabs(c.ptrs, start, to_drain, sc, all_slabs, page_map);
    c.count = static_cast<uint16_t>(start);
}

void ThreadCache::drainAll(Slab* all_slabs, PageMap* page_map) {
    // Sweep every (lane, size class) stack, i = lane * kLaneStride + sc. The
    // old loop covered only lane 0's classes (i < kNumClasses), leaking every
    // non-zero-lane pointer on thread teardown. drainRangeToSlabs re-resolves
    // each span's true arena, so passing sc alone is sufficient for correct
    // routing back to the slabs.
    for (uint32_t i = 0; i < num_stacks_; ++i) {
        auto c = this->lane(i);
        if (c.count > 0) {
            drainRangeToSlabs(c.ptrs, 0, c.count, static_cast<uint8_t>(i & (kLaneStride - 1)), all_slabs, page_map);
            c.count = 0;
        }
    }
}

} // namespace smash

// ── Global VmRegion pointer for syscall wrappers ─────────────────────────────

smash::VmRegion* smash::g_smash_vm_region = nullptr;

// Set when compression is initialized; nullptr in pass-through builds where
// SmashHeap never wires up page_states_. The mmap / Mach VM interposers
// gate every state mutation on this being non-null.
smash::PageStateTable* smash::g_smash_page_states_for_external = nullptr;

// See header. Published alongside g_smash_page_states_for_external so the
// munmap / Mach VM deallocate interposers can take the per-page lock while
// untracking an external page, serializing against compressPage's snapshot.
smash::PageLockTable* smash::g_smash_page_locks_for_external = nullptr;
std::atomic<smash::ExternalDetachFn> smash::g_smash_external_detach{nullptr};
std::atomic<smash::ArenaSettleFn> smash::g_smash_arena_settle{nullptr};
std::atomic<smash::ArenaHoldFn> smash::g_smash_arena_hold{nullptr};
std::atomic<smash::WaitPinFn> smash::g_smash_wait_pin{nullptr};
std::atomic<smash::WaitUnpinFn> smash::g_smash_wait_unpin{nullptr};

// g_smash_skip_external_tracking is now an inline variable defined in
// compress/compressor_thread.h (single definition across libsmash and the
// compress-only build); no separate definition needed here.

// TLS for the malloc fast path.  initial-exec model: libsmash is always
// LD_PRELOAD'd, so its TLS block is part of the program's startup TLS
// reservation, and accesses use a direct tpidr_el0 + offset load instead
// of a __tls_get_addr indirection.
#if !defined(SMASH_USE_TSD)
__attribute__((tls_model("initial-exec")))
constinit thread_local smash::ThreadCache* smash::g_thread_cache = nullptr;

// constinit: keeps this out of the thread_local dynamic-init path, so reads do
// not go through the `_ZTH...` wrapper guard. See the declaration in
// smash_heap.h for what that guard costs and the GCC sanitizer bug it feeds.
__attribute__((tls_model("initial-exec")))
constinit thread_local int smash::g_full_mode_cached = -1;

__attribute__((tls_model("initial-exec")))
constinit thread_local smash::ThreadCache* smash::g_fast_tc = nullptr;

// g_smash_thread (the mark of smash's own threads) is an inline thread_local
// in util/thread_stack.h (C++17 inline variable, single definition).

__attribute__((tls_model("initial-exec")))
constinit thread_local uintptr_t smash::g_arena_stack_base = 0;

__attribute__((tls_model("initial-exec")))
constinit thread_local uintptr_t smash::g_arena_entry_frame = 0;

__attribute__((tls_model("initial-exec")))
constinit thread_local smash::ArenaMemo smash::g_arena_memo[smash::kArenaMemoSlots] = {};
#endif  // !SMASH_USE_TSD

// Not a ThreadState field: the early arena's depth is needed before any
// per-thread state exists, on every platform.
constinit thread_local int smash::early::t_early_depth = 0;

// ── Syscall interposition for kernel buffer compatibility ────────────────────
//
// Kernel syscalls access userspace buffers directly without triggering SIGSEGV.
// We interpose on syscalls that read/write userspace buffers and touch each
// Smash-managed page first to ensure PROT_READ|PROT_WRITE.

#ifdef __APPLE__

// ── Interpose data structure (same pattern as alloc8) ────────────────────────

typedef struct {
    void* replacement;
    void* original;
} smash_interpose_t;

#define SMASH_INTERPOSE(replacement, original) \
    __attribute__((used)) \
    static const smash_interpose_t smash_interpose_##replacement \
    __attribute__((section("__DATA, __interpose"))) = { \
        reinterpret_cast<void*>(replacement), \
        reinterpret_cast<void*>(original) \
    }

// To call the real (original) function from within an interpose wrapper, we
// read the .original field of the interpose struct. The linker resolves this
// to the real function address at load time, before dyld processes the section.
// This avoids dlsym(RTLD_NEXT) which returns our own wrapper on macOS.
//
// Pattern: forward-declare wrapper, define interpose entry, define wrapper
// body that reads interpose_entry.original.

// ── kevent ───────────────────────────────────────────────────────────────────

extern "C" int smash_kevent(int kq, const struct kevent* changelist, int nchanges,
                            struct kevent* eventlist, int nevents,
                            const struct timespec* timeout);
SMASH_INTERPOSE(smash_kevent, kevent);

using kevent_fn = int(*)(int, const struct kevent*, int, struct kevent*, int, const struct timespec*);

extern "C" int smash_kevent(int kq, const struct kevent* changelist, int nchanges,
                            struct kevent* eventlist, int nevents,
                            const struct timespec* timeout) {
    auto* vm = smash::g_smash_vm_region;
    int ret = smash::vm::retryWithDecompress(
        [&] {
            return reinterpret_cast<kevent_fn>(smash_interpose_smash_kevent.original)(
                kq, changelist, nchanges, eventlist, nevents, timeout);
        },
        [&] {
            if (vm) {
                if (changelist && nchanges > 0)
                    smash::vm::walkPagesForFault(changelist, nchanges * sizeof(struct kevent), vm);
                if (eventlist && nevents > 0)
                    smash::vm::walkPagesForFault(eventlist, nevents * sizeof(struct kevent), vm);
            }
        });
    return ret;
}

// ── kevent64 ─────────────────────────────────────────────────────────────────
// Firefox's IPC I/O thread uses kevent64 (not kevent) on macOS via
// message_pump_kqueue.cc. The events_ buffer is a std::vector<kevent64_s>
// allocated through our malloc, so it lives in our VmRegion and the
// compressor can mprotect its pages. Without this interposer the kernel
// returns EFAULT on the page-fault path and Firefox MOZ_CRASHes.

extern "C" int smash_kevent64(int kq,
                              const struct kevent64_s* changelist, int nchanges,
                              struct kevent64_s* eventlist, int nevents,
                              unsigned int flags,
                              const struct timespec* timeout);
SMASH_INTERPOSE(smash_kevent64, kevent64);

using kevent64_fn = int(*)(int, const struct kevent64_s*, int,
                           struct kevent64_s*, int, unsigned int,
                           const struct timespec*);

extern "C" int smash_kevent64(int kq,
                              const struct kevent64_s* changelist, int nchanges,
                              struct kevent64_s* eventlist, int nevents,
                              unsigned int flags,
                              const struct timespec* timeout) {
    auto* vm = smash::g_smash_vm_region;
    int ret = smash::vm::retryWithDecompress(
        [&] {
            return reinterpret_cast<kevent64_fn>(smash_interpose_smash_kevent64.original)(
                kq, changelist, nchanges, eventlist, nevents, flags, timeout);
        },
        [&] {
            if (vm) {
                if (changelist && nchanges > 0)
                    smash::vm::walkPagesForFault(changelist, nchanges * sizeof(struct kevent64_s), vm);
                if (eventlist && nevents > 0)
                    smash::vm::walkPagesForFault(eventlist, nevents * sizeof(struct kevent64_s), vm);
            }
        });
    return ret;
}

// ── mach_msg ─────────────────────────────────────────────────────────────────
// CoreFoundation's runloop (CFRunLoopServiceMachPort) calls mach_msg with a
// caller-provided buffer. For receive, the kernel writes the message into the
// buffer; for send, it reads. If the buffer's pages are smash-managed and the
// compressor has stripped write access (Phase 3 PROT_READ for monitoring) or
// read access (Phase 2 PROT_NONE for compression), the kernel returns
// MACH_RCV_INVALID_DATA / MACH_SEND_INVALID_DATA and CF __builtin_traps via
// __CFRunLoopServiceMachPort.cold.1. Pin and warm the buffer pages so the
// compressor leaves them alone for the duration of the call.

using mach_msg_fn = mach_msg_return_t(*)(mach_msg_header_t*, mach_msg_option_t,
                                         mach_msg_size_t, mach_msg_size_t,
                                         mach_port_name_t, mach_msg_timeout_t,
                                         mach_port_name_t);

extern "C" mach_msg_return_t smash_mach_msg(mach_msg_header_t* msg,
                                            mach_msg_option_t option,
                                            mach_msg_size_t send_size,
                                            mach_msg_size_t rcv_size,
                                            mach_port_name_t rcv_name,
                                            mach_msg_timeout_t timeout,
                                            mach_port_name_t notify);
SMASH_INTERPOSE(smash_mach_msg, mach_msg);

// Up to this many OOL descriptors per message will get their target buffers
// pinned. CFRunLoop messages typically carry 0–1 OOL descriptors; raising
// this only matters for unusual senders. The cap keeps the unpin tracker
// on-stack and bounds worst-case latency.
static constexpr size_t kSmashMaxOolPins = 16;

struct OolPinTracker {
    struct Entry { void* addr; size_t size; };
    Entry entries[kSmashMaxOolPins];
    size_t count = 0;
    void add(void* addr, size_t size) {
        if (count < kSmashMaxOolPins) {
            entries[count].addr = addr;
            entries[count].size = size;
            ++count;
        }
    }
};

// Walk the descriptor body of a complex mach message, pin and warm each
// OOL descriptor's target buffer, and record it in `tracker` so we can
// unpin on return.
//
// Layout: after mach_msg_header_t comes mach_msg_body_t (a single u32
// descriptor count) when MACH_MSGH_BITS_COMPLEX is set in msgh_bits.
// Then `count` descriptors of varying sizes follow. Every descriptor
// shares the same prefix `mach_msg_type_descriptor_t` (12 bytes on
// LP64), with the type byte at offset 11. We use that to discriminate
// before reading the full descriptor struct.
static void smash_pin_ool_descriptors(mach_msg_header_t* msg,
                                      smash::VmRegion* vm,
                                      OolPinTracker& tracker) {
    if (!msg || !vm) return;
    if (!(msg->msgh_bits & MACH_MSGH_BITS_COMPLEX)) return;

    auto* body = reinterpret_cast<mach_msg_body_t*>(msg + 1);
    uint32_t desc_count = body->msgh_descriptor_count;
    auto* p = reinterpret_cast<uint8_t*>(body + 1);
    // Don't walk past the message body — guard against a corrupt count.
    auto* msg_end = reinterpret_cast<uint8_t*>(msg) + msg->msgh_size;

    for (uint32_t i = 0; i < desc_count; ++i) {
        if (p + 12 > msg_end) return;
        uint8_t type = p[11];  // type byte: same offset across all variants
        size_t advance = 0;
        switch (type) {
        case MACH_MSG_PORT_DESCRIPTOR:
            advance = sizeof(mach_msg_port_descriptor_t);
            break;
        case MACH_MSG_OOL_DESCRIPTOR:
        case MACH_MSG_OOL_VOLATILE_DESCRIPTOR: {
            auto* d = reinterpret_cast<mach_msg_ool_descriptor_t*>(p);
            if (d->address && d->size > 0) {
                smash::vm::warmPages(d->address, d->size, vm);
                tracker.add(d->address, d->size);
            }
            advance = sizeof(mach_msg_ool_descriptor_t);
            break;
        }
        case MACH_MSG_OOL_PORTS_DESCRIPTOR: {
            auto* d = reinterpret_cast<mach_msg_ool_ports_descriptor_t*>(p);
            if (d->address && d->count > 0) {
                size_t bytes = static_cast<size_t>(d->count) *
                               sizeof(mach_port_t);
                smash::vm::warmPages(d->address, bytes, vm);
                tracker.add(d->address, bytes);
            }
            advance = sizeof(mach_msg_ool_ports_descriptor_t);
            break;
        }
        case MACH_MSG_GUARDED_PORT_DESCRIPTOR:
            advance = sizeof(mach_msg_guarded_port_descriptor_t);
            break;
        default:
            // Unknown descriptor type — bail rather than guess. The
            // already-pinned descriptors will be unpinned on return.
            return;
        }
        if (p + advance > msg_end) return;
        p += advance;
    }
}

extern "C" mach_msg_return_t smash_mach_msg(mach_msg_header_t* msg,
                                            mach_msg_option_t option,
                                            mach_msg_size_t send_size,
                                            mach_msg_size_t rcv_size,
                                            mach_port_name_t rcv_name,
                                            mach_msg_timeout_t timeout,
                                            mach_port_name_t notify) {
    auto* vm = smash::g_smash_vm_region;
    // The buffer holds either send_size (send) or rcv_size (receive); cover
    // both by using the max so a combined send/receive is also safe.
    size_t buf_size = send_size > rcv_size ? send_size : rcv_size;
    // Walk descriptor body for OOL targets — the kernel reads/writes
    // those during message dispatch (mach_msg2_trap), and a compressed
    // page hit there is unrecoverable (kernel checks protection
    // synchronously). Only relevant for SEND; on RECEIVE the kernel
    // writes new descriptor entries and any OOL data is kernel-mapped
    // into us, not user-side.
    OolPinTracker ool_tracker;
    if (vm && msg && (option & MACH_SEND_MSG)) {
        smash_pin_ool_descriptors(msg, vm, ool_tracker);
    }
    // Retry on the buffer-validity errors specifically; other returns
    // (timeout, port died, etc.) are not buffer-related.
    mach_msg_return_t ret = smash::vm::retryMachOnInvalidData(
        [&] {
            return reinterpret_cast<mach_msg_fn>(smash_interpose_smash_mach_msg.original)(
                msg, option, send_size, rcv_size, rcv_name, timeout, notify);
        },
        [&] {
            if (vm && msg && buf_size > 0)
                smash::vm::walkPagesForFault(msg, buf_size, vm);
            for (size_t i = 0; i < ool_tracker.count; ++i)
                smash::vm::walkPagesForFault(ool_tracker.entries[i].addr,
                                              ool_tracker.entries[i].size, vm);
        });
    return ret;
}

// ── mach_msg_overwrite ──────────────────────────────────────────────────────
// Same hazard as mach_msg, but called by libxpc / libdispatch on a separate
// path. __DATA_INTERPOSE only catches cross-dylib calls, so libsystem-internal
// chains (mach_msg → mach_msg_overwrite → mach_msg2_internal → trap) bypass
// our smash_mach_msg interposer entirely. Adding this interposer catches
// libxpc/libdispatch direct calls to mach_msg_overwrite. Same buffer-pinning
// strategy: warm + pin send buffer, walk OOL descriptors on send, warm the
// separate receive buffer if one was supplied.

using mach_msg_overwrite_fn = mach_msg_return_t(*)(
    mach_msg_header_t*, mach_msg_option_t,
    mach_msg_size_t, mach_msg_size_t,
    mach_port_name_t, mach_msg_timeout_t,
    mach_port_name_t, mach_msg_header_t*, mach_msg_size_t);

extern "C" mach_msg_return_t smash_mach_msg_overwrite(
    mach_msg_header_t* msg, mach_msg_option_t option,
    mach_msg_size_t send_size, mach_msg_size_t rcv_size,
    mach_port_name_t rcv_name, mach_msg_timeout_t timeout,
    mach_port_name_t notify, mach_msg_header_t* rcv_msg,
    mach_msg_size_t rcv_limit);
SMASH_INTERPOSE(smash_mach_msg_overwrite, mach_msg_overwrite);

extern "C" mach_msg_return_t smash_mach_msg_overwrite(
    mach_msg_header_t* msg, mach_msg_option_t option,
    mach_msg_size_t send_size, mach_msg_size_t rcv_size,
    mach_port_name_t rcv_name, mach_msg_timeout_t timeout,
    mach_port_name_t notify, mach_msg_header_t* rcv_msg,
    mach_msg_size_t rcv_limit) {
    auto* vm = smash::g_smash_vm_region;
    size_t send_buf_size = send_size;
    size_t rcv_buf_size = rcv_msg ? rcv_limit : rcv_size;
    OolPinTracker ool_tracker;
    if (vm && msg && (option & MACH_SEND_MSG)) {
        smash_pin_ool_descriptors(msg, vm, ool_tracker);
    }
    mach_msg_return_t ret = smash::vm::retryMachOnInvalidData(
        [&] {
            return reinterpret_cast<mach_msg_overwrite_fn>(
                smash_interpose_smash_mach_msg_overwrite.original)(
                msg, option, send_size, rcv_size, rcv_name, timeout, notify,
                rcv_msg, rcv_limit);
        },
        [&] {
            if (vm) {
                if (msg && send_buf_size > 0)
                    smash::vm::walkPagesForFault(msg, send_buf_size, vm);
                if (rcv_msg && rcv_buf_size > 0)
                    smash::vm::walkPagesForFault(rcv_msg, rcv_buf_size, vm);
                for (size_t i = 0; i < ool_tracker.count; ++i)
                    smash::vm::walkPagesForFault(ool_tracker.entries[i].addr,
                                                  ool_tracker.entries[i].size, vm);
            }
        });
    return ret;
}

// ── mach_msg2_internal ───────────────────────────────────────────────────────
// The internal entry that mach_msg / mach_msg_overwrite / mach_msg2 all
// route through before invoking the kernel trap. Some libsystem-resident
// callers (libxpc, libdispatch) reach this via paths we can't see — but
// any *cross-dylib* call to mach_msg2_internal goes through interposition,
// so adding this catches the direct callers.
//
// Signature is from Apple's libsyscall/mach/mach_msg.c:
//   mach_msg_return_t mach_msg2_internal(void *data, uint64_t options,
//       uint64_t msgh_bits_and_send_size,
//       uint64_t msgh_remote_and_local_port,
//       uint64_t msgh_voucher_and_id,
//       uint64_t desc_count_and_rcv_size,
//       uint64_t rcv_name_and_timeout,
//       uint32_t priority);
//
// Send size is the low 32 bits of msgh_bits_and_send_size; receive size is
// the low 32 bits of desc_count_and_rcv_size. We pin the buffer over the
// max of the two so both directions are covered.

// mach_msg2_internal is exported from libsystem_kernel but not declared in
// any public header. Declare here so we can take its address for the
// interpose entry.
extern "C" mach_msg_return_t mach_msg2_internal(
    void* data, uint64_t options, uint64_t bits_and_send_size,
    uint64_t remote_and_local_port, uint64_t voucher_and_id,
    uint64_t desc_count_and_rcv_size, uint64_t rcv_name_and_timeout,
    uint32_t priority);

using mach_msg2_internal_fn = mach_msg_return_t(*)(
    void*, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint32_t);

extern "C" mach_msg_return_t smash_mach_msg2_internal(
    void* data, uint64_t options, uint64_t bits_and_send_size,
    uint64_t remote_and_local_port, uint64_t voucher_and_id,
    uint64_t desc_count_and_rcv_size, uint64_t rcv_name_and_timeout,
    uint32_t priority);
SMASH_INTERPOSE(smash_mach_msg2_internal, mach_msg2_internal);

extern "C" mach_msg_return_t smash_mach_msg2_internal(
    void* data, uint64_t options, uint64_t bits_and_send_size,
    uint64_t remote_and_local_port, uint64_t voucher_and_id,
    uint64_t desc_count_and_rcv_size, uint64_t rcv_name_and_timeout,
    uint32_t priority) {
    auto* vm = smash::g_smash_vm_region;
    uint32_t send_size = static_cast<uint32_t>(bits_and_send_size);
    uint32_t rcv_size = static_cast<uint32_t>(desc_count_and_rcv_size);
    size_t buf_size = send_size > rcv_size ? send_size : rcv_size;
    // OOL descriptor walking only makes sense if `data` looks like a
    // mach_msg_header_t with the COMPLEX bit set; cheap to check.
    OolPinTracker ool_tracker;
    if (vm && data && send_size >= sizeof(mach_msg_header_t)) {
        auto* hdr = static_cast<mach_msg_header_t*>(data);
        if (hdr->msgh_bits & MACH_MSGH_BITS_COMPLEX) {
            smash_pin_ool_descriptors(hdr, vm, ool_tracker);
        }
    }
    mach_msg_return_t ret = smash::vm::retryMachOnInvalidData(
        [&] {
            return reinterpret_cast<mach_msg2_internal_fn>(
                smash_interpose_smash_mach_msg2_internal.original)(
                data, options, bits_and_send_size, remote_and_local_port,
                voucher_and_id, desc_count_and_rcv_size, rcv_name_and_timeout,
                priority);
        },
        [&] {
            if (vm && data && buf_size > 0)
                smash::vm::walkPagesForFault(data, buf_size, vm);
            for (size_t i = 0; i < ool_tracker.count; ++i)
                smash::vm::walkPagesForFault(ool_tracker.entries[i].addr,
                                              ool_tracker.entries[i].size, vm);
        });
    return ret;
}

// ── recv / send ──────────────────────────────────────────────────────────────

using recv_fn = ssize_t(*)(int, void*, size_t, int);
using send_fn = ssize_t(*)(int, const void*, size_t, int);

extern "C" ssize_t smash_recv(int s, void* buf, size_t len, int flags);
SMASH_INTERPOSE(smash_recv, recv);
extern "C" ssize_t smash_recv(int s, void* buf, size_t len, int flags) {
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<recv_fn>(smash_interpose_smash_recv.original)(s, buf, len, flags); },
        buf, len);
}

extern "C" ssize_t smash_send(int s, const void* buf, size_t len, int flags);
SMASH_INTERPOSE(smash_send, send);
extern "C" ssize_t smash_send(int s, const void* buf, size_t len, int flags) {
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<send_fn>(smash_interpose_smash_send.original)(s, buf, len, flags); },
        buf, len);
}

// ── recvfrom / sendto ────────────────────────────────────────────────────────

using recvfrom_fn = ssize_t(*)(int, void*, size_t, int, struct sockaddr*, socklen_t*);
using sendto_fn = ssize_t(*)(int, const void*, size_t, int, const struct sockaddr*, socklen_t);

extern "C" ssize_t smash_recvfrom(int s, void* buf, size_t len, int flags,
                                   struct sockaddr* from, socklen_t* fromlen);
SMASH_INTERPOSE(smash_recvfrom, recvfrom);
extern "C" ssize_t smash_recvfrom(int s, void* buf, size_t len, int flags,
                                   struct sockaddr* from, socklen_t* fromlen) {
    auto* vm = smash::g_smash_vm_region;
    ssize_t ret = smash::vm::retryWithDecompress(
        [&] { return reinterpret_cast<recvfrom_fn>(smash_interpose_smash_recvfrom.original)(
            s, buf, len, flags, from, fromlen); },
        [&] { if (vm && buf && len) smash::vm::walkPagesForFault(buf, len, vm); });
    return ret;
}

extern "C" ssize_t smash_sendto(int s, const void* buf, size_t len, int flags,
                                 const struct sockaddr* to, socklen_t tolen);
SMASH_INTERPOSE(smash_sendto, sendto);
extern "C" ssize_t smash_sendto(int s, const void* buf, size_t len, int flags,
                                 const struct sockaddr* to, socklen_t tolen) {
    auto* vm = smash::g_smash_vm_region;
    ssize_t ret = smash::vm::retryWithDecompress(
        [&] { return reinterpret_cast<sendto_fn>(smash_interpose_smash_sendto.original)(
            s, buf, len, flags, to, tolen); },
        [&] { if (vm && buf && len) smash::vm::walkPagesForFault(buf, len, vm); });
    return ret;
}

// ── recvmsg / sendmsg ────────────────────────────────────────────────────────

using recvmsg_fn = ssize_t(*)(int, struct msghdr*, int);
using sendmsg_fn = ssize_t(*)(int, const struct msghdr*, int);

extern "C" ssize_t smash_recvmsg(int s, struct msghdr* msg, int flags);
SMASH_INTERPOSE(smash_recvmsg, recvmsg);
extern "C" ssize_t smash_recvmsg(int s, struct msghdr* msg, int flags) {
    auto* vm = smash::g_smash_vm_region;
    ssize_t ret = smash::vm::retryWithDecompress(
        [&] { return reinterpret_cast<recvmsg_fn>(smash_interpose_smash_recvmsg.original)(s, msg, flags); },
        [&] {
            if (vm && msg && msg->msg_iov && msg->msg_iovlen > 0)
                smash::vm::walkIovecForFault(msg->msg_iov, static_cast<int>(msg->msg_iovlen), vm);
        });
    return ret;
}

extern "C" ssize_t smash_sendmsg(int s, const struct msghdr* msg, int flags);
SMASH_INTERPOSE(smash_sendmsg, sendmsg);
extern "C" ssize_t smash_sendmsg(int s, const struct msghdr* msg, int flags) {
    auto* vm = smash::g_smash_vm_region;
    ssize_t ret = smash::vm::retryWithDecompress(
        [&] { return reinterpret_cast<sendmsg_fn>(smash_interpose_smash_sendmsg.original)(s, msg, flags); },
        [&] {
            if (vm && msg && msg->msg_iov && msg->msg_iovlen > 0)
                smash::vm::walkIovecForFault(msg->msg_iov, static_cast<int>(msg->msg_iovlen), vm);
        });
    return ret;
}

// ── poll ─────────────────────────────────────────────────────────────────────

using poll_fn = int(*)(struct pollfd*, nfds_t, int);

extern "C" int smash_poll(struct pollfd* fds, nfds_t nfds, int timeout);
SMASH_INTERPOSE(smash_poll, poll);
extern "C" int smash_poll(struct pollfd* fds, nfds_t nfds, int timeout) {
    auto* vm = smash::g_smash_vm_region;
    size_t fds_bytes = nfds * sizeof(struct pollfd);
    int ret = smash::vm::retryWithDecompress(
        [&] { return reinterpret_cast<poll_fn>(smash_interpose_smash_poll.original)(fds, nfds, timeout); },
        [&] { if (vm && fds && nfds > 0) smash::vm::walkPagesForFault(fds, fds_bytes, vm); });
    return ret;
}

// epoll_wait interposition is Linux-only (see linux_syscall_wrappers.cpp)

// ── fstat / fstatfs ─────────────────────────────────────────────────────────
// Both write a struct (stat / statfs) into a userspace buffer. The buffer
// is normally on the stack but heap-allocated struct stat / struct statfs
// is a real pattern (e.g., callers that pass a heap-allocated *st through
// many layers). With the EFAULT-retry pattern, adding wrappers is cheap.

using fstat_fn = int(*)(int, struct stat*);
using fstatfs_fn = int(*)(int, struct statfs*);

extern "C" int smash_fstat(int fd, struct stat* st);
SMASH_INTERPOSE(smash_fstat, fstat);
extern "C" int smash_fstat(int fd, struct stat* st) {
    auto* vm = smash::g_smash_vm_region;
    return smash::vm::retryWithDecompress(
        [&] { return reinterpret_cast<fstat_fn>(smash_interpose_smash_fstat.original)(fd, st); },
        [&] { if (vm && st) smash::vm::walkPagesForFault(st, sizeof(struct stat), vm); });
}

extern "C" int smash_fstatfs(int fd, struct statfs* st);
SMASH_INTERPOSE(smash_fstatfs, fstatfs);
extern "C" int smash_fstatfs(int fd, struct statfs* st) {
    auto* vm = smash::g_smash_vm_region;
    return smash::vm::retryWithDecompress(
        [&] { return reinterpret_cast<fstatfs_fn>(smash_interpose_smash_fstatfs.original)(fd, st); },
        [&] { if (vm && st) smash::vm::walkPagesForFault(st, sizeof(struct statfs), vm); });
}

// ── stat / lstat / fstatat ──────────────────────────────────────────────────
// Same hazard as fstat — kernel writes a struct stat into a userspace buffer.
// stat / lstat take a path and write to *st; fstatat takes a dirfd + path.

using stat_fn = int(*)(const char*, struct stat*);
using lstat_fn = int(*)(const char*, struct stat*);
using fstatat_fn = int(*)(int, const char*, struct stat*, int);

extern "C" int smash_stat(const char* path, struct stat* st);
SMASH_INTERPOSE(smash_stat, stat);
extern "C" int smash_stat(const char* path, struct stat* st) {
    smash::vm::warmString(path, smash::g_smash_vm_region);
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<stat_fn>(smash_interpose_smash_stat.original)(path, st); },
        st, sizeof(struct stat));
}

extern "C" int smash_lstat(const char* path, struct stat* st);
SMASH_INTERPOSE(smash_lstat, lstat);
extern "C" int smash_lstat(const char* path, struct stat* st) {
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<lstat_fn>(smash_interpose_smash_lstat.original)(path, st); },
        st, sizeof(struct stat));
}

extern "C" int smash_fstatat(int dirfd, const char* path, struct stat* st, int flags);
SMASH_INTERPOSE(smash_fstatat, fstatat);
extern "C" int smash_fstatat(int dirfd, const char* path, struct stat* st, int flags) {
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<fstatat_fn>(smash_interpose_smash_fstatat.original)(dirfd, path, st, flags); },
        st, sizeof(struct stat));
}

// ── readlink / readlinkat ───────────────────────────────────────────────────
// Kernel writes the symlink target string into the user buffer.

using readlink_fn = ssize_t(*)(const char*, char*, size_t);
using readlinkat_fn = ssize_t(*)(int, const char*, char*, size_t);

extern "C" ssize_t smash_readlink(const char* path, char* buf, size_t bufsize);
SMASH_INTERPOSE(smash_readlink, readlink);
extern "C" ssize_t smash_readlink(const char* path, char* buf, size_t bufsize) {
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<readlink_fn>(smash_interpose_smash_readlink.original)(path, buf, bufsize); },
        buf, bufsize);
}

extern "C" ssize_t smash_readlinkat(int dirfd, const char* path, char* buf, size_t bufsize);
SMASH_INTERPOSE(smash_readlinkat, readlinkat);
extern "C" ssize_t smash_readlinkat(int dirfd, const char* path, char* buf, size_t bufsize) {
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<readlinkat_fn>(smash_interpose_smash_readlinkat.original)(dirfd, path, buf, bufsize); },
        buf, bufsize);
}

// ── preadv / pwritev (positioned vectored I/O) ──────────────────────────────
using preadv_fn = ssize_t(*)(int, const struct iovec*, int, off_t);
using pwritev_fn = ssize_t(*)(int, const struct iovec*, int, off_t);

extern "C" ssize_t smash_preadv(int fd, const struct iovec* iov, int iovcnt, off_t offset);
SMASH_INTERPOSE(smash_preadv, preadv);
extern "C" ssize_t smash_preadv(int fd, const struct iovec* iov, int iovcnt, off_t offset) {
    return smash::vm::retryWithIovec(
        [&] { return reinterpret_cast<preadv_fn>(smash_interpose_smash_preadv.original)(fd, iov, iovcnt, offset); },
        iov, iovcnt);
}

extern "C" ssize_t smash_pwritev(int fd, const struct iovec* iov, int iovcnt, off_t offset);
SMASH_INTERPOSE(smash_pwritev, pwritev);
extern "C" ssize_t smash_pwritev(int fd, const struct iovec* iov, int iovcnt, off_t offset) {
    return smash::vm::retryWithIovec(
        [&] { return reinterpret_cast<pwritev_fn>(smash_interpose_smash_pwritev.original)(fd, iov, iovcnt, offset); },
        iov, iovcnt);
}

// ── getattrlist / getattrlistbulk (macOS Cocoa file APIs) ────────────────────
// NSFileManager / NSOpenPanel / Spotlight all funnel through these. Kernel
// writes a packed sequence of attribute values into the user-supplied
// `attrBuf` of size `attrBufSize` — that's the EFAULT risk.

using getattrlist_fn = int(*)(const char*, struct attrlist*, void*, size_t, unsigned long);
using getattrlistbulk_fn = int(*)(int, struct attrlist*, void*, size_t, uint64_t);

extern "C" int smash_getattrlist(const char* path, struct attrlist* alist,
                                  void* attrBuf, size_t attrBufSize,
                                  unsigned long options);
SMASH_INTERPOSE(smash_getattrlist, getattrlist);
extern "C" int smash_getattrlist(const char* path, struct attrlist* alist,
                                  void* attrBuf, size_t attrBufSize,
                                  unsigned long options) {
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<getattrlist_fn>(smash_interpose_smash_getattrlist.original)(
            path, alist, attrBuf, attrBufSize, options); },
        attrBuf, attrBufSize);
}

extern "C" int smash_getattrlistbulk(int dirfd, struct attrlist* alist,
                                      void* attrBuf, size_t attrBufSize,
                                      uint64_t options);
SMASH_INTERPOSE(smash_getattrlistbulk, getattrlistbulk);
extern "C" int smash_getattrlistbulk(int dirfd, struct attrlist* alist,
                                      void* attrBuf, size_t attrBufSize,
                                      uint64_t options) {
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<getattrlistbulk_fn>(smash_interpose_smash_getattrlistbulk.original)(
            dirfd, alist, attrBuf, attrBufSize, options); },
        attrBuf, attrBufSize);
}

// ── waitid / wait4 (process management) ─────────────────────────────────────
// waitid writes a 128-byte siginfo_t into *infop; wait4 writes int wstatus
// AND struct rusage. wstatus is usually stack (4 bytes); rusage may be heap
// for accumulating perf counters.

using waitid_fn = int(*)(idtype_t, id_t, siginfo_t*, int);
using wait4_fn = pid_t(*)(pid_t, int*, int, struct rusage*);

extern "C" int smash_waitid(idtype_t idtype, id_t id, siginfo_t* info, int options);
SMASH_INTERPOSE(smash_waitid, waitid);
extern "C" int smash_waitid(idtype_t idtype, id_t id, siginfo_t* info, int options) {
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<waitid_fn>(smash_interpose_smash_waitid.original)(idtype, id, info, options); },
        info, sizeof(siginfo_t));
}

extern "C" pid_t smash_wait4(pid_t pid, int* wstatus, int options, struct rusage* rusage);
SMASH_INTERPOSE(smash_wait4, wait4);
extern "C" pid_t smash_wait4(pid_t pid, int* wstatus, int options, struct rusage* rusage) {
    auto* vm = smash::g_smash_vm_region;
    return smash::vm::retryWithDecompress(
        [&] { return reinterpret_cast<wait4_fn>(smash_interpose_smash_wait4.original)(pid, wstatus, options, rusage); },
        [&] {
            if (vm) {
                if (wstatus) smash::vm::walkPagesForFault(wstatus, sizeof(int), vm);
                if (rusage) smash::vm::walkPagesForFault(rusage, sizeof(struct rusage), vm);
            }
        });
}

// ── statvfs / fstatvfs / getrusage ──────────────────────────────────────────
// Cross-platform output-buffer wrappers. xattr is intentionally not wrapped
// on macOS — the Apple API takes extra (position, options) parameters and
// is rarely called with heap-allocated values; do it later if needed.

using statvfs_fn = int(*)(const char*, struct statvfs*);
using fstatvfs_fn = int(*)(int, struct statvfs*);
using getrusage_fn = int(*)(int, struct rusage*);

extern "C" int smash_statvfs(const char* path, struct statvfs* st);
SMASH_INTERPOSE(smash_statvfs, statvfs);
extern "C" int smash_statvfs(const char* path, struct statvfs* st) {
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<statvfs_fn>(smash_interpose_smash_statvfs.original)(path, st); },
        st, sizeof(struct statvfs));
}

extern "C" int smash_fstatvfs(int fd, struct statvfs* st);
SMASH_INTERPOSE(smash_fstatvfs, fstatvfs);
extern "C" int smash_fstatvfs(int fd, struct statvfs* st) {
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<fstatvfs_fn>(smash_interpose_smash_fstatvfs.original)(fd, st); },
        st, sizeof(struct statvfs));
}

extern "C" int smash_getrusage(int who, struct rusage* usage);
SMASH_INTERPOSE(smash_getrusage, getrusage);
extern "C" int smash_getrusage(int who, struct rusage* usage) {
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<getrusage_fn>(smash_interpose_smash_getrusage.original)(who, usage); },
        usage, sizeof(struct rusage));
}

// ── read / write ────────────────────────────────────────────────────────────

using read_fn = ssize_t(*)(int, void*, size_t);
using write_fn = ssize_t(*)(int, const void*, size_t);

extern "C" ssize_t smash_read(int fd, void* buf, size_t count);
SMASH_INTERPOSE(smash_read, read);
extern "C" ssize_t smash_read(int fd, void* buf, size_t count) {
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<read_fn>(smash_interpose_smash_read.original)(fd, buf, count); },
        buf, count);
}

extern "C" ssize_t smash_write(int fd, const void* buf, size_t count);
SMASH_INTERPOSE(smash_write, write);
extern "C" ssize_t smash_write(int fd, const void* buf, size_t count) {
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<write_fn>(smash_interpose_smash_write.original)(fd, buf, count); },
        buf, count);
}

// ── pread / pwrite ──────────────────────────────────────────────────────────

using pread_fn = ssize_t(*)(int, void*, size_t, off_t);
using pwrite_fn = ssize_t(*)(int, const void*, size_t, off_t);

extern "C" ssize_t smash_pread(int fd, void* buf, size_t count, off_t offset);
SMASH_INTERPOSE(smash_pread, pread);
extern "C" ssize_t smash_pread(int fd, void* buf, size_t count, off_t offset) {
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<pread_fn>(smash_interpose_smash_pread.original)(fd, buf, count, offset); },
        buf, count);
}

extern "C" ssize_t smash_pwrite(int fd, const void* buf, size_t count, off_t offset);
SMASH_INTERPOSE(smash_pwrite, pwrite);
extern "C" ssize_t smash_pwrite(int fd, const void* buf, size_t count, off_t offset) {
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<pwrite_fn>(smash_interpose_smash_pwrite.original)(fd, buf, count, offset); },
        buf, count);
}

// ── readv / writev ──────────────────────────────────────────────────────────

using readv_fn = ssize_t(*)(int, const struct iovec*, int);
using writev_fn = ssize_t(*)(int, const struct iovec*, int);

extern "C" ssize_t smash_readv(int fd, const struct iovec* iov, int iovcnt);
SMASH_INTERPOSE(smash_readv, readv);
extern "C" ssize_t smash_readv(int fd, const struct iovec* iov, int iovcnt) {
    return smash::vm::retryWithIovec(
        [&] { return reinterpret_cast<readv_fn>(smash_interpose_smash_readv.original)(fd, iov, iovcnt); },
        iov, iovcnt);
}

extern "C" ssize_t smash_writev(int fd, const struct iovec* iov, int iovcnt);
SMASH_INTERPOSE(smash_writev, writev);
extern "C" ssize_t smash_writev(int fd, const struct iovec* iov, int iovcnt) {
    return smash::vm::retryWithIovec(
        [&] { return reinterpret_cast<writev_fn>(smash_interpose_smash_writev.original)(fd, iov, iovcnt); },
        iov, iovcnt);
}

// ── fread / fgets (buffered I/O) ────────────────────────────────────────────
//
// DYLD interposition can't intercept intra-dylib calls. libc's fread/fgets
// call read() internally within libSystem, bypassing our smash_read.
// We interpose the higher-level functions to warm/pin the FILE's internal
// buffer before they call read() under the hood.

// Helper: warm and pin a FILE's internal read buffer
static inline void warmFileBuffer(FILE* stream, smash::VmRegion* vm) {
    // macOS FILE struct: _bf._base is the buffer, _bf._size is its length
    if (stream && stream->_bf._base && stream->_bf._size > 0) {
        smash::vm::warmPages(stream->_bf._base, stream->_bf._size, vm);
    }
}

using fread_fn = size_t(*)(void*, size_t, size_t, FILE*);
using fgets_fn = char*(*)(char*, int, FILE*);

// The stdio buffer is malloc'd lazily on a stream's first read, inside
// libSystem and after the warm above; a recycled chunk on a compressed page
// makes the internal read() fail with EFAULT (test_stdio_first_fill). If the
// stream had no buffer before the call and the call failed with EFAULT,
// nothing was delivered or consumed: clear the error, retry once (the warm
// then covers the new buffer). Same as the Linux wrappers.
static inline bool firstFillFaulted(FILE* stream, bool had_buf) {
    if (!stream || had_buf || !stream->_bf._base) return false;
    if (!ferror(stream) || errno != EFAULT) return false;
    clearerr(stream);
    return true;
}

extern "C" size_t smash_fread(void* ptr, size_t size, size_t nitems, FILE* stream);
SMASH_INTERPOSE(smash_fread, fread);
extern "C" size_t smash_fread(void* ptr, size_t size, size_t nitems, FILE* stream) {
    auto* vm = smash::g_smash_vm_region;
    size_t total = size * nitems;
    if (vm) {
        if (ptr && total) smash::vm::warmPages(ptr, total, vm);
        warmFileBuffer(stream, vm);
    }
    const bool had_buf = stream && stream->_bf._base;
    size_t ret = reinterpret_cast<fread_fn>(smash_interpose_smash_fread.original)(ptr, size, nitems, stream);
    if (vm && ret < nitems && firstFillFaulted(stream, had_buf)) {
        warmFileBuffer(stream, vm);
        ret = reinterpret_cast<fread_fn>(smash_interpose_smash_fread.original)(ptr, size, nitems, stream);
    }
    return ret;
}

extern "C" char* smash_fgets(char* str, int size, FILE* stream);
SMASH_INTERPOSE(smash_fgets, fgets);
extern "C" char* smash_fgets(char* str, int size, FILE* stream) {
    auto* vm = smash::g_smash_vm_region;
    if (vm) {
        if (str && size > 0) smash::vm::warmPages(str, size, vm);
        warmFileBuffer(stream, vm);
    }
    const bool had_buf = stream && stream->_bf._base;
    char* ret = reinterpret_cast<fgets_fn>(smash_interpose_smash_fgets.original)(str, size, stream);
    if (vm && !ret && firstFillFaulted(stream, had_buf)) {
        warmFileBuffer(stream, vm);
        ret = reinterpret_cast<fgets_fn>(smash_interpose_smash_fgets.original)(str, size, stream);
    }
    return ret;
}

// ── fgetc / getc (character-at-a-time input) ────────────────────────────────
//
// DuckDB and C++ iostream (std::cin) use fgetc/getc for character reads.
// These internally call read() within libSystem when the FILE buffer is empty.
// We warm/pin the FILE buffer before each call to prevent kernel EFAULT.

using fgetc_fn = int(*)(FILE*);
using getc_fn = int(*)(FILE*);

extern "C" int smash_fgetc(FILE* stream);
SMASH_INTERPOSE(smash_fgetc, fgetc);
extern "C" int smash_fgetc(FILE* stream) {
    auto* vm = smash::g_smash_vm_region;
    if (vm) warmFileBuffer(stream, vm);
    const bool had_buf = stream && stream->_bf._base;
    int ret = reinterpret_cast<fgetc_fn>(smash_interpose_smash_fgetc.original)(stream);
    if (vm && ret == EOF && firstFillFaulted(stream, had_buf)) {
        warmFileBuffer(stream, vm);
        ret = reinterpret_cast<fgetc_fn>(smash_interpose_smash_fgetc.original)(stream);
    }
    return ret;
}

extern "C" int smash_getc(FILE* stream);
SMASH_INTERPOSE(smash_getc, getc);
extern "C" int smash_getc(FILE* stream) {
    auto* vm = smash::g_smash_vm_region;
    if (vm) warmFileBuffer(stream, vm);
    const bool had_buf = stream && stream->_bf._base;
    int ret = reinterpret_cast<getc_fn>(smash_interpose_smash_getc.original)(stream);
    if (vm && ret == EOF && firstFillFaulted(stream, had_buf)) {
        warmFileBuffer(stream, vm);
        ret = reinterpret_cast<getc_fn>(smash_interpose_smash_getc.original)(stream);
    }
    return ret;
}

// ── fwrite / fflush (buffered output) ───────────────────────────────────────
//
// libc's fwrite/fflush internally call write() when flushing the buffer.
// If the FILE output buffer page is PROT_NONE (compressed), the kernel's
// copyin from the buffer would fail. Pin the FILE buffer during these calls.

using fwrite_fn = size_t(*)(const void*, size_t, size_t, FILE*);
using fflush_fn = int(*)(FILE*);

extern "C" size_t smash_fwrite(const void* ptr, size_t size, size_t nitems, FILE* stream);
SMASH_INTERPOSE(smash_fwrite, fwrite);
extern "C" size_t smash_fwrite(const void* ptr, size_t size, size_t nitems, FILE* stream) {
    auto* vm = smash::g_smash_vm_region;
    size_t total = size * nitems;
    if (vm) {
        if (ptr && total) smash::vm::warmPages(ptr, total, vm);
        warmFileBuffer(stream, vm);
    }
    size_t ret = reinterpret_cast<fwrite_fn>(smash_interpose_smash_fwrite.original)(ptr, size, nitems, stream);
    return ret;
}

extern "C" int smash_fflush(FILE* stream);
SMASH_INTERPOSE(smash_fflush, fflush);
extern "C" int smash_fflush(FILE* stream) {
    auto* vm = smash::g_smash_vm_region;
    if (vm) warmFileBuffer(stream, vm);
    int ret = reinterpret_cast<fflush_fn>(smash_interpose_smash_fflush.original)(stream);
    return ret;
}

// ── External-mapping interposers ────────────────────────────────────────────
//
// Application code that calls mmap() / vm_allocate() directly (bundled
// allocators, SpiderMonkey GC arenas, Skia surfaces) bypasses the malloc path
// and so escapes the compressor. With SMASH_TRACK_EXTERNAL=1 these
// interposers register such mappings via VmRegion's external-page hash, and
// munmap / madvise / mprotect / vm_deallocate first settle smash's state for
// tracked pages (free the blob, restore contents, untrack). Policy and the
// shared helpers live in external_track.h (same code as the Linux wrappers).
//
//   • mmap     — private anonymous, exactly PROT_READ|PROT_WRITE.
//   • mach_vm_allocate — anonymous by design; tracked in our own task.

namespace {

inline void registerExternalRange(smash::VmRegion* vm, void* base, size_t len) {
    smash::ext::registerRange(vm, base, len);
}

inline void deregisterExternalRange(smash::VmRegion* vm, void* base, size_t len) {
    smash::ext::detachRange(vm, base, len, smash::ext::kUnmap);
}

}  // namespace

// ── mmap / munmap / madvise / mprotect ──────────────────────────────────────

using mmap_fn = void*(*)(void*, size_t, int, int, int, off_t);
using munmap_fn = int(*)(void*, size_t);
using madvise_fn = int(*)(void*, size_t, int);
using mprotect_fn = int(*)(void*, size_t, int);

extern "C" void* smash_mmap(void* addr, size_t len, int prot, int flags, int fd, off_t offset);
SMASH_INTERPOSE(smash_mmap, mmap);
extern "C" void* smash_mmap(void* addr, size_t len, int prot, int flags, int fd, off_t offset) {
    auto* vm = smash::g_smash_vm_region;
    // MAP_FIXED replaces the old mapping; restore tracked pages first (if the
    // call fails the old mapping survives and must keep its data).
    if (vm && (flags & MAP_FIXED) && addr && len)
        smash::ext::detachRange(vm, addr, len, smash::ext::kRestore);
    void* ret = reinterpret_cast<mmap_fn>(smash_interpose_smash_mmap.original)(
        addr, len, prot, flags, fd, offset);
    if (ret == MAP_FAILED || len == 0) return ret;
    if (vm && smash::ext::eligibleMapping(prot, flags)) registerExternalRange(vm, ret, len);
    return ret;
}

extern "C" int smash_munmap(void* addr, size_t len);
SMASH_INTERPOSE(smash_munmap, munmap);
extern "C" int smash_munmap(void* addr, size_t len) {
    auto* vm = smash::g_smash_vm_region;
    if (vm && addr && len) deregisterExternalRange(vm, addr, len);
    return reinterpret_cast<munmap_fn>(smash_interpose_smash_munmap.original)(addr, len);
}

extern "C" int smash_madvise(void* addr, size_t len, int advice);
SMASH_INTERPOSE(smash_madvise, madvise);
extern "C" int smash_madvise(void* addr, size_t len, int advice) {
    auto* vm = smash::g_smash_vm_region;
    if (vm && addr && len && smash::ext::discardAdvice(advice))
        smash::ext::detachRange(vm, addr, len, smash::ext::kPurge);
    return reinterpret_cast<madvise_fn>(smash_interpose_smash_madvise.original)(addr, len, advice);
}

extern "C" int smash_mprotect(void* addr, size_t len, int prot);
SMASH_INTERPOSE(smash_mprotect, mprotect);
extern "C" int smash_mprotect(void* addr, size_t len, int prot) {
    auto* vm = smash::g_smash_vm_region;
    size_t tracked = 0;
    if (vm && addr && len)
        tracked = smash::ext::detachRange(vm, addr, len, smash::ext::kRestore);
    int rc = reinterpret_cast<mprotect_fn>(smash_interpose_smash_mprotect.original)(addr, len, prot);
    if (rc == 0 && tracked && prot == (PROT_READ | PROT_WRITE) &&
        tracked == (smash::ext::pageUp(addr, len) - smash::ext::pageDown(addr)) / smash::kPageSize)
        registerExternalRange(vm, addr, len);
    return rc;
}

// ── pthread_sigmask / sigprocmask ───────────────────────────────────────────
// Never let a thread block SIGSEGV/SIGBUS: a synchronous fault on a thread
// that blocks them is not delivered to smash's decompression handler, the
// process dies instead (jemalloc's background thread blocks every signal).
// See the Linux wrappers in linux_syscall_wrappers.cpp.
using sigmask_fn = int(*)(int, const sigset_t*, sigset_t*);
namespace {
inline const sigset_t* keepFaultSignals(int how, const sigset_t* set, sigset_t* copy) {
    if (!set || how == SIG_UNBLOCK) return set;
    if (!sigismember(set, SIGSEGV) && !sigismember(set, SIGBUS)) return set;
    *copy = *set;
    sigdelset(copy, SIGSEGV);
    sigdelset(copy, SIGBUS);
    return copy;
}
}  // namespace

extern "C" int smash_pthread_sigmask(int how, const sigset_t* set, sigset_t* old);
SMASH_INTERPOSE(smash_pthread_sigmask, pthread_sigmask);
extern "C" int smash_pthread_sigmask(int how, const sigset_t* set, sigset_t* old) {
    sigset_t copy;
    return reinterpret_cast<sigmask_fn>(smash_interpose_smash_pthread_sigmask.original)(
        how, keepFaultSignals(how, set, &copy), old);
}

extern "C" int smash_sigprocmask(int how, const sigset_t* set, sigset_t* old);
SMASH_INTERPOSE(smash_sigprocmask, sigprocmask);
extern "C" int smash_sigprocmask(int how, const sigset_t* set, sigset_t* old) {
    sigset_t copy;
    return reinterpret_cast<sigmask_fn>(smash_interpose_smash_sigprocmask.original)(
        how, keepFaultSignals(how, set, &copy), old);
}

// sigaltstack: never compress an alternate signal stack (handlers, smash's
// SA_ONSTACK one included, run on it). Same as the Linux wrapper.
using sigaltstack_fn = int(*)(const stack_t*, stack_t*);
extern "C" int smash_sigaltstack(const stack_t* ss, stack_t* old);
SMASH_INTERPOSE(smash_sigaltstack, sigaltstack);
extern "C" int smash_sigaltstack(const stack_t* ss, stack_t* old) {
    auto* vm = smash::g_smash_vm_region;
    if (vm && ss && !(ss->ss_flags & SS_DISABLE) && ss->ss_sp && ss->ss_size)
        smash::ext::detachRange(vm, ss->ss_sp, ss->ss_size, smash::ext::kRestore);
    return reinterpret_cast<sigaltstack_fn>(smash_interpose_smash_sigaltstack.original)(ss, old);
}

// mlock / mlockall: never compress locked memory (see the Linux wrappers).
using mlock_fn = int(*)(const void*, size_t);
using mlockall_fn = int(*)(int);
extern "C" int smash_mlock(const void* addr, size_t len);
SMASH_INTERPOSE(smash_mlock, mlock);
extern "C" int smash_mlock(const void* addr, size_t len) {
    auto* vm = smash::g_smash_vm_region;
    if (vm && addr && len)
        smash::ext::detachRange(vm, const_cast<void*>(addr), len, smash::ext::kRestore);
    return reinterpret_cast<mlock_fn>(smash_interpose_smash_mlock.original)(addr, len);
}
extern "C" int smash_mlockall(int flags);
SMASH_INTERPOSE(smash_mlockall, mlockall);
extern "C" int smash_mlockall(int flags) {
    if (flags & MCL_FUTURE) smash::ext::g_no_new_tracking.store(true, std::memory_order_relaxed);
    smash::ext::detachAll(smash::g_smash_vm_region);
    return reinterpret_cast<mlockall_fn>(smash_interpose_smash_mlockall.original)(flags);
}

// ── Path-argument syscalls ──────────────────────────────────────────────────
// A path on a compressed page makes the kernel's copyinstr fail with EFAULT
// (no signal). Warm the string first; see warmString in syscall_compat.h.
#define SMASH_WARM(p) smash::vm::warmString((p), smash::g_smash_vm_region)
using open_fn = int(*)(const char*, int, ...);
using openat_fn = int(*)(int, const char*, int, ...);
using path2_fn = int(*)(const char*, const char*);
using path1_fn = int(*)(const char*);
using pathmode_fn = int(*)(const char*, mode_t);
using pathint_fn = int(*)(const char*, int);

extern "C" int smash_open(const char* path, int flags, ...);
SMASH_INTERPOSE(smash_open, open);
extern "C" int smash_open(const char* path, int flags, ...) {
    int mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, int); va_end(ap); }
    SMASH_WARM(path);
    return reinterpret_cast<open_fn>(smash_interpose_smash_open.original)(path, flags, mode);
}
extern "C" int smash_openat(int fd, const char* path, int flags, ...);
SMASH_INTERPOSE(smash_openat, openat);
extern "C" int smash_openat(int fd, const char* path, int flags, ...) {
    int mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, int); va_end(ap); }
    SMASH_WARM(path);
    return reinterpret_cast<openat_fn>(smash_interpose_smash_openat.original)(fd, path, flags, mode);
}
extern "C" int smash_rename(const char* a, const char* b);
SMASH_INTERPOSE(smash_rename, rename);
extern "C" int smash_rename(const char* a, const char* b) {
    SMASH_WARM(a); SMASH_WARM(b);
    return reinterpret_cast<path2_fn>(smash_interpose_smash_rename.original)(a, b);
}
extern "C" int smash_unlink(const char* p);
SMASH_INTERPOSE(smash_unlink, unlink);
extern "C" int smash_unlink(const char* p) {
    SMASH_WARM(p);
    return reinterpret_cast<path1_fn>(smash_interpose_smash_unlink.original)(p);
}
extern "C" int smash_rmdir(const char* p);
SMASH_INTERPOSE(smash_rmdir, rmdir);
extern "C" int smash_rmdir(const char* p) {
    SMASH_WARM(p);
    return reinterpret_cast<path1_fn>(smash_interpose_smash_rmdir.original)(p);
}
extern "C" int smash_mkdir(const char* p, mode_t m);
SMASH_INTERPOSE(smash_mkdir, mkdir);
extern "C" int smash_mkdir(const char* p, mode_t m) {
    SMASH_WARM(p);
    return reinterpret_cast<pathmode_fn>(smash_interpose_smash_mkdir.original)(p, m);
}
extern "C" int smash_access(const char* p, int m);
SMASH_INTERPOSE(smash_access, access);
extern "C" int smash_access(const char* p, int m) {
    SMASH_WARM(p);
    return reinterpret_cast<pathint_fn>(smash_interpose_smash_access.original)(p, m);
}
using fopen_fn = FILE*(*)(const char*, const char*);
extern "C" FILE* smash_fopen(const char* p, const char* m);
SMASH_INTERPOSE(smash_fopen, fopen);
extern "C" FILE* smash_fopen(const char* p, const char* m) {
    SMASH_WARM(p);
    return reinterpret_cast<fopen_fn>(smash_interpose_smash_fopen.original)(p, m);
}
#undef SMASH_WARM

// ── mach_vm_allocate / mach_vm_deallocate ────────────────────────────────────
//
// SpiderMonkey on macOS uses mach_vm_allocate (not POSIX mmap) for its GC
// arenas. CoreGraphics/IOSurface paths also reach the kernel via Mach VM.
// mach_vm_allocate is anonymous-by-design (file-backed mappings go through
// mach_vm_map with a memory object); tracking is unconditional within Mach
// VM, gated only on the requested protection including write.
//
// Note: a few mach_vm_allocate callers immediately mach_vm_protect down to
// PROT_NONE. Tracking those is harmless — the compressor will see them as
// EMPTY-equivalent (no write-fault → no dirty bit → no compress).

using mach_vm_allocate_fn = kern_return_t(*)(vm_map_t, mach_vm_address_t*,
                                              mach_vm_size_t, int);
using mach_vm_deallocate_fn = kern_return_t(*)(vm_map_t, mach_vm_address_t,
                                                mach_vm_size_t);
using vm_allocate_fn = kern_return_t(*)(vm_map_t, vm_address_t*, vm_size_t, int);
using vm_deallocate_fn = kern_return_t(*)(vm_map_t, vm_address_t, vm_size_t);

extern "C" kern_return_t smash_mach_vm_allocate(vm_map_t target,
                                                 mach_vm_address_t* address,
                                                 mach_vm_size_t size, int flags);
SMASH_INTERPOSE(smash_mach_vm_allocate, mach_vm_allocate);
extern "C" kern_return_t smash_mach_vm_allocate(vm_map_t target,
                                                 mach_vm_address_t* address,
                                                 mach_vm_size_t size, int flags) {
    kern_return_t kr = reinterpret_cast<mach_vm_allocate_fn>(
        smash_interpose_smash_mach_vm_allocate.original)(target, address, size, flags);
    if (kr != KERN_SUCCESS || !address || size == 0) return kr;
    // Only track allocations in our own task — cross-task allocations
    // belong to a child process and we can't compress remote pages.
    if (target != mach_task_self()) return kr;
    auto* vm = smash::g_smash_vm_region;
    if (vm) registerExternalRange(vm, reinterpret_cast<void*>(*address),
                                   static_cast<size_t>(size));
    return kr;
}

extern "C" kern_return_t smash_mach_vm_deallocate(vm_map_t target,
                                                   mach_vm_address_t address,
                                                   mach_vm_size_t size);
SMASH_INTERPOSE(smash_mach_vm_deallocate, mach_vm_deallocate);
extern "C" kern_return_t smash_mach_vm_deallocate(vm_map_t target,
                                                   mach_vm_address_t address,
                                                   mach_vm_size_t size) {
    if (target == mach_task_self() && address && size) {
        auto* vm = smash::g_smash_vm_region;
        if (vm)
            deregisterExternalRange(vm, reinterpret_cast<void*>(address),
                                     static_cast<size_t>(size));
    }
    return reinterpret_cast<mach_vm_deallocate_fn>(
        smash_interpose_smash_mach_vm_deallocate.original)(target, address, size);
}

extern "C" kern_return_t smash_vm_allocate(vm_map_t target, vm_address_t* address,
                                            vm_size_t size, int flags);
SMASH_INTERPOSE(smash_vm_allocate, vm_allocate);
extern "C" kern_return_t smash_vm_allocate(vm_map_t target, vm_address_t* address,
                                            vm_size_t size, int flags) {
    kern_return_t kr = reinterpret_cast<vm_allocate_fn>(
        smash_interpose_smash_vm_allocate.original)(target, address, size, flags);
    if (kr != KERN_SUCCESS || !address || size == 0) return kr;
    if (target != mach_task_self()) return kr;
    auto* vm = smash::g_smash_vm_region;
    if (vm) registerExternalRange(vm, reinterpret_cast<void*>(*address),
                                   static_cast<size_t>(size));
    return kr;
}

extern "C" kern_return_t smash_vm_deallocate(vm_map_t target, vm_address_t address,
                                              vm_size_t size);
SMASH_INTERPOSE(smash_vm_deallocate, vm_deallocate);
extern "C" kern_return_t smash_vm_deallocate(vm_map_t target, vm_address_t address,
                                              vm_size_t size) {
    if (target == mach_task_self() && address && size) {
        auto* vm = smash::g_smash_vm_region;
        if (vm)
            deregisterExternalRange(vm, reinterpret_cast<void*>(address),
                                     static_cast<size_t>(size));
    }
    return reinterpret_cast<vm_deallocate_fn>(
        smash_interpose_smash_vm_deallocate.original)(target, address, size);
}

#endif // __APPLE__

// Linux syscall interposition is in src/linux_syscall_wrappers.cpp

// ── alloc8 integration ───────────────────────────────────────────────────────

// Required by alloc8's thread interposition for thread-created flag
extern "C" {
volatile int xxthread_created_flag = 0;
}

// alloc8's HeapRedirect::calloc is malloc + memset over the whole block and
// never asks the heap, so every calloc wrote every page it got (and in
// passthrough mode bypassed libc's calloc). SmashHeap::calloc clears only what
// is not zero already.
// A thread inside one of the set-up windows of core/early_alloc.h (SmashHeap's
// constructor on the constructing thread, SystemAllocFns::resolve) is served
// from the early arena before getHeap() is asked for anything: getHeap() would
// park the constructing thread for ever. free() of an early block is a no-op
// and realloc()/getSize() of one are handled inside SmashHeap, where the
// foreign-pointer paths are.
struct SmashRedirect : alloc8::HeapRedirect<smash::SmashHeap> {
    ALLOC8_ALWAYS_INLINE static void* malloc(size_t sz) {
        if (smash::early::inWindow()) [[unlikely]] return smash::early::allocate(sz, 16);
        return getHeap()->malloc(sz);
    }
    ALLOC8_ALWAYS_INLINE static void* calloc(size_t count, size_t size) {
        if (smash::early::inWindow()) [[unlikely]] {
            size_t total = 0;
            if (__builtin_mul_overflow(count, size, &total)) return nullptr;
            return smash::early::allocate(total, 16);   // zero already
        }
        return getHeap()->calloc(count, size);
    }
    ALLOC8_ALWAYS_INLINE static void* memalign(size_t alignment, size_t sz) {
        if (smash::early::inWindow()) [[unlikely]] return smash::early::allocate(sz, alignment);
        return getHeap()->memalign(alignment, sz);
    }
};

// Lean entry points for xxmalloc / xxfree. The common case -- a small
// object served from, or returned to, this thread's cache -- is handled here
// with a single per-thread gate (g_fast_tc, published only when that is valid)
// and no call; anything else tail-calls the full SmashHeap path, which
// handles every mode, first call, refill, drain and large block exactly as
// before. Keeping the fallbacks out of line lets the fast path run without
// saving callee-saved registers.
struct SmashFastRedirect : SmashRedirect {
    // On a cache line each, like the lean entries and LargeAlloc's two:
    // every malloc and free past the small sizes goes through them, and
    // where the linker put them was 8 ns of a 64 KiB malloc+free pair (36.3
    // ns with the two 48 and 32 bytes into a line, 43.6 at 32 and 16, 35.3
    // at 0 and 0; agents/performance.md, "Large-block entries on a line").
    //
    // Both look at g_large_only_direct first: here, and not in the lean
    // entries, whose code in full mode stays what it was. What they hand over
    // is what mallocSlow and freeSlow would, and those look at the same things
    // in the same order; the window is the early arena's (SmashRedirect).
    [[gnu::noinline]] __attribute__((aligned(64))) static void* mallocFull(size_t sz) {
        using namespace smash;
        if (const LargeOnlyDirect* d = g_large_only_direct.load(std::memory_order_acquire);
            d && sz - 1 < d->max && !early::inWindow())
            return g_system_alloc.malloc(sz);
        return SmashRedirect::malloc(sz);
    }
    [[gnu::noinline]] __attribute__((aligned(64))) static void freeFull(void* p) {
        using namespace smash;
        if (const LargeOnlyDirect* d = g_large_only_direct.load(std::memory_order_acquire);
            d && p && !d->page_map->get(reinterpret_cast<uintptr_t>(p)) && !early::owns(p) &&
            !BootstrapAlloc::instance().owns(p))
            return g_system_alloc.free(p);
        SmashRedirect::free(p);
    }

    // SmashHeap::noteBlockOnHeldPages for a block the lean malloc handed out
    // (see there): each page under the block must be vouched for by its
    // hold word (hold::allocHeld), and one that is not is settled. The lean
    // malloc looks at a block of one or two pages itself, once a page may
    // have left ACTIVE (g_alloc_settle_armed); a longer block comes here by
    // a tail call, and so does everything when there is no table of holds
    // (SMASH_ALLOC_SETTLE=0: a block on a page the compressor has is marked
    // for the fault handler, as before the port of upstream #201,
    // test_alloc_reopen_mark). A leaf while every page is vouched for: the
    // registers the settle needs are saved in noteHeldSlow, not here.
    // (Measured with the look on, against the call and the look at the
    // page's state that were here before: malloc(64)+free 6.79 -> 6.39 ns,
    // larson 117 -> 138 and linux-scalability 958 -> 1147 M ops/s;
    // agents/performance.md, "The look at the hand-out".)
    [[gnu::noinline]] static void* noteHeld(void* p, uint8_t sc) {
        using namespace smash;
        const uint32_t* const holds = g_fast_span_table.holds;
        const uintptr_t off = reinterpret_cast<uintptr_t>(p) - g_fast_span_table.base;
        if (!holds || off >= g_fast_span_table.size) [[unlikely]] return noteHeldSlow(p, sc);
        size_t i = off >> kPageShift;
        const size_t last = (off + classSize(sc) - 1) >> kPageShift;
        do {
            if (!hold::allocHeld(__atomic_load_n(&holds[i], __ATOMIC_RELAXED))) [[unlikely]]
                return noteHeldSlow(p, sc);
        } while (++i <= last);
        return p;
    }
    [[gnu::noinline, gnu::cold]] static void* noteHeldSlow(void* p, uint8_t sc) {
        using namespace smash;
        PageStateTable* states = g_fast_span_table.states;
        const uintptr_t off = reinterpret_cast<uintptr_t>(p) - g_fast_span_table.base;
        if (!states || off >= g_fast_span_table.size) return p;
        const size_t first = off >> kPageShift;
        const size_t last = (off + classSize(sc) - 1) >> kPageShift;
        const uint32_t* const holds = g_fast_span_table.holds;
        for (size_t i = first; i <= last; ++i) {
            if (holds ? !hold::allocHeld(__atomic_load_n(&holds[i], __ATOMIC_RELAXED))
                      : states->getRelaxed(i) != PageState::ACTIVE)
                SmashHeap::blockOnHeldPage(*states, i == first ? reinterpret_cast<uintptr_t>(p)
                                                               : g_fast_span_table.base + (i << kPageShift), i);
        }
        return p;
    }

    [[gnu::always_inline]] static void* malloc(size_t sz) {
        using namespace smash;
        ThreadCache* tc = g_fast_tc;
        if (tc && sz - 1 < kMaxSmallSize) [[likely]] {
#if defined(SMASH_USE_TSD)
            const auto ra = reinterpret_cast<uintptr_t>(threadState()->caller_ra);
#else
            const auto ra = reinterpret_cast<uintptr_t>(alloc8_caller_ra);
#endif
            const uint8_t sc = sizeToClass(sz);
            const uintptr_t frame = currentStackPointer();
            const uintptr_t key = arenaMemoKey(ra, sc, arenaKeyDepth(frame));
            const size_t slot = (key * 0x9E3779B97F4A7C15ULL >> 56) & (kArenaMemoSlots - 1);
            const ArenaMemo& m = g_arena_memo[slot];
            // kStdioArena: a stdio stream's buffer, which the full path hands
            // to the system allocator.
            if (ra && m.valid && m.key == key && m.base != kStdioArena) [[likely]] {
                if (void* p = tc->allocate(sc, m.base)) [[likely]] {
                    if (g_alloc_settle_armed.load(std::memory_order_relaxed)) {
                        // The first and the last page of the block, which
                        // are all its pages up to a size of one page.
                        const uintptr_t hoff = reinterpret_cast<uintptr_t>(p) - g_fast_span_table.base;
                        const uint32_t* const hw = g_fast_span_table.holds;
                        const size_t hfirst = hoff >> kPageShift;
                        const size_t hlast = (hoff + classSize(sc) - 1) >> kPageShift;
                        if (hw && hoff < g_fast_span_table.size && hlast - hfirst <= 1 &&
                            hold::allocHeld(__atomic_load_n(&hw[hfirst], __ATOMIC_RELAXED) &
                                            __atomic_load_n(&hw[hlast], __ATOMIC_RELAXED))) [[likely]]
                            return p;
                        return noteHeld(p, sc);
                    }
                    return p;
                }
            }
            // The full path measures depth from this frame too, so that it
            // fills the memo under this key (takeArenaEntryFrame).
            g_arena_entry_frame = frame;
        }
        return mallocFull(sz);
    }

    [[gnu::noinline]] static void* callocFull(size_t n, size_t sz) { return SmashRedirect::calloc(n, sz); }
    [[gnu::noinline]] static void* reallocFull(void* p, size_t sz) { return SmashRedirect::realloc(p, sz); }

    // Small calloc: the lean malloc plus a memset of the object.
    static void* calloc(size_t n, size_t sz) {
        using namespace smash;
        size_t total;
        if (!__builtin_mul_overflow(n, sz, &total) && g_fast_tc &&
            total - 1 < kMaxSmallSize) [[likely]] {
            void* p = malloc(total);
            if (p) __builtin_memset(p, 0, total);
            return p;
        }
        return callocFull(n, sz);
    }

    // Small-to-small realloc: the page tag gives the old block's class, so
    // stay in place when it still fits and uses more than half of it (the
    // full path's rule, SmashHeap::realloc), else move through the lean
    // malloc/free. Anything else takes the full path.
    static void* realloc(void* p, size_t sz) {
        using namespace smash;
        const uintptr_t off = reinterpret_cast<uintptr_t>(p) - g_fast_span_table.base;
        if (g_fast_tc && off < g_fast_span_table.size && sz - 1 < kMaxSmallSize) [[likely]] {
            const uint16_t tag =
                g_fast_span_table.tags[off >> kPageShift].load(std::memory_order_acquire);
            if (tag & VmRegion::kPageTagSmall) [[likely]] {
                const size_t cap = classSize(static_cast<uint8_t>(tag & 63));
                if (sz <= cap && sz * 2 > cap) return p;
                void* q = malloc(sz);
                if (q) {
                    __builtin_memcpy(q, p, cap < sz ? cap : sz);
                    free(p);
                }
                return q;
            }
        }
        return reallocFull(p, sz);
    }

    [[gnu::always_inline]] static void free(void* p) {
        using namespace smash;
        ThreadCache* tc = g_fast_tc;
        const uintptr_t off = reinterpret_cast<uintptr_t>(p) - g_fast_span_table.base;
        if (tc && off < g_fast_span_table.size) [[likely]] {
            // One 2-byte load names the lane; the Span is not touched.
            const uint16_t tag =
                g_fast_span_table.tags[off >> kPageShift].load(std::memory_order_acquire);
            if (tag & VmRegion::kPageTagSmall) [[likely]] {
                const uint8_t sc = tag & 63;
                const uint8_t arena = static_cast<uint8_t>(tag >> 6);
                // SMASH_AGE_ORDER 3, 4: a page whose holes are kept. The bit
                // is only ever set under those modes.
                if (tag & VmRegion::kPageTagCold) [[unlikely]]
                    return freeFull(p);
                if (tc->deallocateLean(sc, arena, p)) [[likely]] return;
            }
        }
        freeFull(p);
    }
};

// The lean entries start on a cache line. Where the linker put xxmalloc
// decided the speed of a malloc+free pair: the same instructions measured
// 7.4 ns with the entry 0 or 16 bytes into a line and 9.6 ns with it 32 bytes
// in (Zen 3; two commits that touched neither entry, each built with
// -falign-functions=32 and =64, agents/performance.md). Any relink could move
// it, and every such move read as a 29 % change on the fast path.
extern "C" {
__attribute__((aligned(64))) void* xxmalloc(size_t sz);
__attribute__((aligned(64))) void xxfree(void* ptr);
__attribute__((aligned(64))) void* xxcalloc(size_t count, size_t sz);
__attribute__((aligned(64))) void* xxrealloc(void* ptr, size_t sz);
}

// When SMASH_NO_THREAD_HOOKS_BUILD is defined (via -D), use ALLOC8_REDIRECT
// which doesn't register xxthread_init/xxthread_cleanup. This avoids alloc8's
// pthread_create interposition which can cause crashes during process shutdown.
#ifdef SMASH_NO_THREAD_HOOKS_BUILD
ALLOC8_REDIRECT(SmashFastRedirect);
#else
ALLOC8_REDIRECT(SmashFastRedirect)
ALLOC8_THREAD_REDIRECT(alloc8::ThreadRedirect<smash::SmashHeap>);
#endif

extern "C" bool xxowns_active() { return true; }

extern "C" bool xxowns(const void* ptr) {
    if (!ptr) return false;
    if (smash::BootstrapAlloc::instance().owns(ptr)) return true;
    auto* vm = smash::g_smash_vm_region;
    if (!vm) return false;
    auto addr = reinterpret_cast<uintptr_t>(ptr);
    // Ownership means "smash's malloc allocated this pointer, so smash must
    // free/realloc/size it" — i.e. the contiguous arena (full mode) or the
    // tracking hash when it IS the allocator (compress-only mode).
    //
    // Under SMASH_TRACK_EXTERNAL=1, VmRegion::contains() ALSO returns true for
    // application-direct mmap pages that smash merely *tracks* for the
    // compressor to scan — smash did NOT allocate them. Claiming ownership of
    // those routes the app's own free()/realloc() (e.g. libcrypto freeing a
    // pointer into an mmap'd OpenSSL config arena) into smash's slab path,
    // which has no valid span for the pointer → state corruption → SIGSEGV
    // (or a decommitPages OOB trap on the tracked page). Tracking is NOT
    // ownership: exclude externally-tracked pages from xxowns.
    if (vm->isTrackingMode())
        return vm->contains(addr);   // compress-only: hash IS the allocator
    if (vm->inContigArena(addr)) return true;  // full mode: smash's own arena
    // ...or a large block smash mmap'd itself (registered in page_map_).
    auto* heap = SmashRedirect::getHeap();
    return heap && heap->hasPageMapSpan(addr);
}

// ── Start compressor from constructor ─────────────────────────────────────────
// On macOS, threadInit() requires two calls before starting compression (to
// avoid crashing the ObjC runtime during early DYLD init — pthread_create in
// startCompression() triggers task_restartable_ranges_register before ObjC is
// ready). The alloc8 pthread hooks constructor at priority 200 guarantees that
// any threads created by the ObjC runtime during early init pass through
// without calling xxthread_init(). By priority 201, DYLD init is complete and
// it is safe to start the compressor. We call xxthread_init() twice to satisfy
// the >= 1 guard, ensuring compression starts even for non-ObjC programs
// (e.g. Python via DYLD_INSERT_LIBRARIES) and single-threaded programs.
// On Linux, the same applies: no threads are created during LD_PRELOAD init.
#ifndef SMASH_NO_THREAD_HOOKS_BUILD
__attribute__((constructor(201)))  // After alloc8 pthread hooks init (200)
static void smash_start_main_thread() {
    xxthread_init();
#ifdef __APPLE__
    // Second call satisfies the macOS >= 1 guard in threadInit().
    xxthread_init();
#endif
}
#endif  // SMASH_NO_THREAD_HOOKS_BUILD

// ── Per-thread state in a TSD slot (macOS; see util/tsd_slot.h) ─────────────
#if defined(SMASH_USE_TSD)
namespace {
// Fallback storage, used only if BootstrapAlloc cannot supply a ThreadState.
// The slot then stays null, so every access takes the slow call (+ a
// _tlv_get_addr): correct but slow -- a safety net, not a configuration. There
// is deliberately no runtime switch to fallback: the fast path reads the slot
// unconditionally, so it cannot be made to ignore a slot that is in use
// without paying a check on every access. Disable at build time instead
// (-DSMASH_TSD_SLOT=OFF) or pick another slot (-DSMASH_TSD_SLOT_INDEX=N).
thread_local smash::ThreadState g_tsd_fallback_state;
std::atomic<size_t> g_ts_fallbacks{0};

// Reclaimed ThreadStates. Threads come and go rarely relative to allocations,
// so a spinlocked list is plenty; it also avoids a lock-free stack's ABA.
smash::Spinlock g_ts_free_lock;
smash::ThreadState* g_ts_free = nullptr;
std::atomic<size_t> g_ts_allocated{0};   // ever carved from BootstrapAlloc
std::atomic<size_t> g_ts_live{0};        // currently owned by a thread

// Destructor key: its value is the thread's ThreadState, so pthread calls
// threadStateRelease at thread exit for EVERY thread -- including GCD
// workqueue threads, which never pass through alloc8's pthread_create
// trampoline (and so never get xxthread_cleanup).
std::atomic<bool> g_ts_key_ready{false};
pthread_key_t g_ts_key;

void threadStateRelease(void* p) {
    auto* ts = static_cast<smash::ThreadState*>(p);
    if (!ts || ts->magic != smash::kThreadStateMagic) return;
    // Drain a thread cache the alloc8 trampoline did not (GCD threads, or a
    // destructor that allocated after xxthread_cleanup). The slot still points
    // at ts here, so threadCleanup() sees this thread's cache.
    if (ts->thread_cache) {
        if (auto* heap = SmashRedirect::getHeap()) heap->threadCleanup();
    }
    // Clear the slot BEFORE publishing ts for reuse: a later destructor that
    // allocates then builds a fresh state (and re-arms this key; pthread
    // repeats destructors up to PTHREAD_DESTRUCTOR_ITERATIONS) instead of
    // touching one another thread may already own.
    smash::tsdSet(nullptr);
    {
        smash::LockGuard g(g_ts_free_lock);
        ts->next_free = g_ts_free;
        g_ts_free = ts;
    }
    g_ts_live.fetch_sub(1, std::memory_order_relaxed);
}
}  // namespace

smash::ThreadState* smash::threadStateSlow() {
    ThreadState* ts = nullptr;
    {
        LockGuard g(g_ts_free_lock);
        if ((ts = g_ts_free)) g_ts_free = ts->next_free;
    }
    if (!ts) {
        void* mem = BootstrapAlloc::instance().allocate(sizeof(ThreadState), 64);
        if (!mem) {                                // out of metadata: degrade, don't crash
            g_ts_fallbacks.fetch_add(1, std::memory_order_relaxed);
            return &g_tsd_fallback_state;
        }
        ts = static_cast<ThreadState*>(mem);
        g_ts_allocated.fetch_add(1, std::memory_order_relaxed);
    }
    new (ts) ThreadState();
    tsdSet(ts);
    g_ts_live.fetch_add(1, std::memory_order_relaxed);
    // Arm the exit-time destructor. (A thread that set up its state before
    // the key existed -- only the main thread, during dyld init -- has none;
    // the main thread never runs TSD destructors anyway.)
    if (g_ts_key_ready.load(std::memory_order_acquire))
        pthread_setspecific(g_ts_key, ts);
    return ts;
}

smash::Spinlock& smash::threadStateFreeLock() { return g_ts_free_lock; }

extern "C" void smash_tsd_store_caller_ra(void* ra) {
    smash::threadState()->caller_ra = ra;
}

// Runs early (before most other constructors), on the main thread.
__attribute__((constructor(101)))
static void smash_tsd_init() {
    // The slot is unofficial (reserved by libpthread, unused by the OS), so
    // another component could pick the same one -- e.g. a second malloc
    // replacement. If the main thread's slot already holds something that is
    // not our ThreadState, sharing it would corrupt both; refuse loudly.
    void* cur = smash::tsdGet();
    if (cur && static_cast<smash::ThreadState*>(cur)->magic != smash::kThreadStateMagic) {
        static const char msg[] =
            "[smash] FATAL: pthread TSD slot " SMASH_TSD_SLOT_STR " is already in use by another "
            "library (another malloc replacement loaded?). Rebuild smash with "
            "-DSMASH_TSD_SLOT_INDEX=<free slot> or -DSMASH_TSD_SLOT=OFF.\n";
        (void)!::write(STDERR_FILENO, msg, sizeof(msg) - 1);
        abort();
    }
    if (pthread_key_create(&g_ts_key, threadStateRelease) == 0)
        g_ts_key_ready.store(true, std::memory_order_release);
    // Arm the destructor for a state the main thread set up during dyld init
    // (harmless: the main thread does not run TSD destructors on exit()).
    if (cur && g_ts_key_ready.load(std::memory_order_relaxed))
        pthread_setspecific(g_ts_key, cur);
}

// Exported diagnostic / test hook: ThreadStates ever allocated, currently
// owned by a thread, and how often the thread_local fallback was used.
extern "C" __attribute__((visibility("default")))
void smash_tsd_stats(size_t* allocated, size_t* live, size_t* fallbacks) {
    if (allocated) *allocated = g_ts_allocated.load(std::memory_order_relaxed);
    if (live) *live = g_ts_live.load(std::memory_order_relaxed);
    if (fallbacks) *fallbacks = g_ts_fallbacks.load(std::memory_order_relaxed);
}
#endif  // SMASH_USE_TSD

// ── Restart the compressor after fork() ──────────────────────────────────────
// Linux fork() only clones the calling thread, so the compressor's coordinator
// + helper threads vanish in the child. Without this handler the child inherits
// `compression_started_=true` and dead pthread_t handles, so its first malloc's
// `if (!started) startCompression()` check short-circuits and the child runs
// with no compressor. Postgres backends, Redis daemonized children, etc. show
// committed=N / compressed=0 because of this. Re-init the bookkeeping in the
// child so the next allocation re-runs startCompression() with fresh threads.
//
// These run on macOS too: pthread_atfork handlers fire there, and a
// multi-threaded program may fork (the child is restricted to async-signal-
// safe calls until exec, but allocators still run in it -- e.g. Python's
// subprocess, test harnesses). Any lock another thread may hold at fork time
// must be taken in prepare and released in parent/child. Locks that
// allocations need are NOT taken here but in SmashHeap::lock()/unlock()
// (xxmalloc_lock), which alloc8 runs at the allocator's point in the fork
// sequence -- see the comment there.
extern "C" {
// The quiesce itself is SmashHeap::lock()/unlock(), which alloc8's own atfork
// handlers call (prepare: xxmalloc_lock; parent and child: xxmalloc_unlock).
static void smash_atfork_prepare() {}
static void smash_atfork_parent() {}
// Linux: runs before every other library's prepare handler, with no lock held
// (src/linux_foreign_malloc.cpp). lock() above comes after all of them.
void smash_atfork_quiesce() {
    auto* heap = SmashRedirect::getHeap();
    if (heap) heap->quiesceForFork();
}
static void smash_atfork_child() {
    // The HeapRedirect singleton is already constructed by the time anyone is
    // forking — we accessed it on the very first malloc in the parent. Calling
    // getHeap() here doesn't allocate.
    auto* heap = SmashRedirect::getHeap();
    if (heap) heap->forkChild();
    // Drop the parent's thread registry: none of those threads exist here.
    smash::exit_guard::resetAfterFork();
}
}

// Exported diagnostic / test hook. Returns the arena id a smash-managed
// pointer was routed to, or -1 for a non-smash pointer. Default visibility
// (the TU is built with -fvisibility=hidden) + a version-script entry on
// Linux make it dlsym-resolvable from a program running under LD_PRELOAD /
// DYLD_INSERT_LIBRARIES. Used by test_arena_routing to guard against a
// regression of the call-site-arena collapse (return-address capture bug).
extern "C" __attribute__((visibility("default")))
int smash_arena_for(const void* ptr) {
    auto* heap = SmashRedirect::getHeap();
    return heap ? heap->arenaFor(ptr) : -1;
}

// Exported diagnostic / test hook, same visibility scheme as smash_arena_for:
// 1 if `ptr` is in the compressible VmRegion arena, 0 otherwise (a
// direct-mmap fallback once the arena is exhausted, or not smash memory).
extern "C" __attribute__((visibility("default")))
int smash_in_arena(const void* ptr) {
    auto* heap = SmashRedirect::getHeap();
    return heap && heap->inArena(ptr) ? 1 : 0;
}

// Diagnostic / test hook (not public API): the compressor's view of the page
// holding `ptr` -- PageState (0 EMPTY, 1 ACTIVE, 2 COMPRESSED, 3 COMPRESSING,
// 4 ACTIVE_MONITORING, 5 COMPRESSED_SHADOW), cold-tick count and recompression
// count. 0 on success, -1 for an address outside the arena. Used by the
// placement tests (test_callsite_temperature, test_cooling_close,
// test_thrash_backoff) to tell when a page was compressed.
extern "C" __attribute__((visibility("default")))
int smash_page_info(const void* ptr, int* state, int* cold, int* recompress) {
    auto* heap = SmashRedirect::getHeap();
    return heap && heap->pageInfo(ptr, state, cold, recompress) ? 0 : -1;
}

// Diagnostic / test hook (not public API): the largest block that goes straight
// to the system allocator (SMASH_LARGE_ONLY_DIRECT), 0 while none does.
extern "C" __attribute__((visibility("default")))
size_t smash_large_only_direct_max(void) {
    const auto* d = smash::g_large_only_direct.load(std::memory_order_acquire);
    return d ? d->max : 0;
}

// Diagnostic / test hook (not public API): bytes held dirty in sub-arenas now
// and runs purged so far (SMASH_SUBARENAS). 0 if sub-arenas are on, -1 if not.
extern "C" __attribute__((visibility("default")))
int smash_subarena_info(uint64_t* dirty_bytes, uint64_t* purged_runs) {
    uint64_t d = 0, p = 0;
    auto* heap = SmashRedirect::getHeap();
    const bool on = heap && heap->subArenaInfo(&d, &p);
    if (dirty_bytes) *dirty_bytes = d;
    if (purged_runs) *purged_runs = p;
    return on ? 0 : -1;
}

// Diagnostic / test hook (not public API): the most bytes any one sub-arena
// has held dirty at once, and purges run inline by freeing threads (a free
// that takes its sub-arena past twice SMASH_DIRTY_MAX_MIB purges the excess
// itself). 0 if sub-arenas are on, -1 if not.
extern "C" __attribute__((visibility("default")))
int smash_subarena_pressure(uint64_t* peak_dirty_bytes, uint64_t* inline_purges) {
    uint64_t pk = 0, il = 0;
    auto* heap = SmashRedirect::getHeap();
    const bool on = heap && heap->subArenaPressure(&pk, &il);
    if (peak_dirty_bytes) *peak_dirty_bytes = pk;
    if (inline_purges) *inline_purges = il;
    return on ? 0 : -1;
}

// Diagnostic / test hook (not public API): pages the shared arena has taken
// from the compressible region (everything walked except NUMA node chunks),
// and how many of them are free right now — its free map plus, with
// SMASH_SUBARENAS, its sub-arenas' runs, tails and pooled chunks. With nothing
// allocated from it (large-only mode, every block freed and drained), the two
// are equal. 0 on success, -1 without a heap.
extern "C" __attribute__((visibility("default")))
int smash_shared_arena_info(size_t* used_pages, size_t* free_pages) {
    if (!used_pages || !free_pages) return -1;
    auto* heap = SmashRedirect::getHeap();
    if (!heap) return -1;
    heap->sharedArenaInfo(used_pages, free_pages);
    return 0;
}

// Diagnostic / test hook (not public API): blocks and bytes the early arena
// (core/early_alloc.h) has served to allocations made while smash was being
// set up. Always 0.
extern "C" __attribute__((visibility("default")))
int smash_early_arena_info(uint64_t* blocks, uint64_t* bytes) {
    if (blocks) *blocks = smash::early::g_arena_blocks.load(std::memory_order_relaxed);
    if (bytes) *bytes = smash::early::g_arena_used.load(std::memory_order_relaxed);
    return 0;
}

// Diagnostic / test hook (not public API): hold every allocator lock for `ms`
// milliseconds on the calling thread, as a thread a fork catches inside the
// allocator would (tests/fork_test.cpp). 0 on success.
extern "C" __attribute__((visibility("default")))
int smash_fork_lock_info(size_t* count, int* full) {
    auto* heap = SmashRedirect::getHeap();
    if (!heap || !count || !full) return -1;
    heap->forkLockInfo(count, full);
    return 0;
}

extern "C" __attribute__((visibility("default")))
int smash_debug_hold_locks(unsigned ms) {
    auto* heap = SmashRedirect::getHeap();
    if (!heap) return -1;
    heap->debugHoldLocks(ms);
    return 0;
}

// Diagnostic / test hook (not public API): hold the lock of the page `ptr` is
// on for `ms` on this thread, as a thread inside the fault handler does for
// microseconds (tests/fork_test.cpp). 0 on success, -1 if `ptr` is not on an
// arena page or compression is off.
extern "C" __attribute__((visibility("default")))
int smash_debug_hold_page_lock(const void* ptr, unsigned ms) {
    auto* heap = SmashRedirect::getHeap();
    return heap && heap->debugHoldPageLock(ptr, ms) ? 0 : -1;
}

// Diagnostic / test hook (not public API): snapshot copies made directly
// (scanning trackers), those whose read the fault handler had to make
// possible first, and reads through /proc/self/mem (tests/idle_direct_snapshot_test.cpp).
extern "C" __attribute__((visibility("default")))
int smash_snapshot_info(uint64_t* direct, uint64_t* direct_faults, uint64_t* via_mem) {
    uint64_t d = 0, f = 0, m = 0;
    auto* heap = SmashRedirect::getHeap();
    const bool ok = heap && heap->snapshotInfo(&d, &f, &m);
    if (direct) *direct = d;
    if (direct_faults) *direct_faults = f;
    if (via_mem) *via_mem = m;
    return ok ? 0 : -1;
}

// Diagnostic / test hook (not public API): the shadow cap's divisor
// (SMASH_SHADOW_CAP_DIV), the last tick's cap in bytes, the most blob bytes
// the reclaim phase ever left in shadow, and the pages the cap turned away
// (tests/shadow_cap_test.cpp).
extern "C" __attribute__((visibility("default")))
int smash_shadow_cap_info(uint64_t* div, uint64_t* cap_bytes, uint64_t* out_max, uint64_t* turned_away) {
    uint64_t d = 0, c = 0, m = 0, t = 0;
    auto* heap = SmashRedirect::getHeap();
    const bool ok = heap && heap->shadowCapInfo(&d, &c, &m, &t);
    if (div) *div = d;
    if (cap_bytes) *cap_bytes = c;
    if (out_max) *out_max = m;
    if (turned_away) *turned_away = t;
    return ok ? 0 : -1;
}

#ifdef SMASH_TEST_HOOKS
// libsmash_testhooks only (from upstream #167): a test hands over the
// function that is called with each page a restore, or the undo of a
// compression attempt, has just made accessible, and reads how many such
// points were passed. The test registers it; smash looks nothing up.
extern "C" __attribute__((visibility("default")))
void smash_test_set_gap_callback(void (*cb)(void*)) {
    if (auto* heap = SmashRedirect::getHeap()) heap->testSetReopenCallback(cb);
}
extern "C" __attribute__((visibility("default")))
uint64_t smash_test_reopens(void) {
    auto* heap = SmashRedirect::getHeap();
    return heap ? heap->testReopens() : 0;
}
// Kernel faults that reached smash's handler with an address tag in the top
// byte (arm64; tests/tagged_fault_test.cpp).
extern "C" __attribute__((visibility("default")))
uint64_t smash_test_tagged_faults(void) { return smash::vm::FaultHandler::testTaggedFaults(); }
// From upstream #165 (tests/fork_restore_race_test.cpp, util/test_hooks.h).
extern "C" __attribute__((visibility("default")))
SmashTestHooks* smash_test_hooks(void) {
    auto* heap = SmashRedirect::getHeap();
    return heap ? heap->testForkHooks() : nullptr;
}
#endif

// Diagnostic / test hook (not public API): SMASH_EAGER_FILL and
// SMASH_PEAK_GUARD. flags: bit 0 the heap is growing, bit 1 eager fill is on
// this tick, bit 2 the guard is on this tick. counters[0..4]: idle counts
// raised to the floor, of those pages compressed, of those seen resident
// again, pages the guard turned away, and the guard's budget in bytes at the
// start of the last tick.
extern "C" __attribute__((visibility("default")))
int smash_peak_info(unsigned* flags, uint64_t counters[5]) {
    smash::CompressorThread::PeakInfo p;
    auto* heap = SmashRedirect::getHeap();
    const bool ok = heap && heap->peakInfo(&p);
    if (flags) *flags = (p.growing ? 1u : 0u) | (p.eager_on ? 2u : 0u) | (p.guard_on ? 4u : 0u);
    if (counters) {
        counters[0] = p.raised;
        counters[1] = p.compressed;
        counters[2] = p.back;
        counters[3] = p.guard_turned_away;
        counters[4] = static_cast<uint64_t>(p.guard_budget);
    }
    return ok ? 0 : -1;
}

// Diagnostic / test hook (not public API): SMASH_CGROUP's state. *level is -1
// when the policy is off (no memory limit on the cgroup chain, or
// SMASH_CGROUP=0), else 0 none, 1 elevated, 2 critical; counters[0..3] are the
// ticks under pressure, heap pages left alone because they were swapped out,
// store pages kept warm and store pages asked back from swap.
extern "C" __attribute__((visibility("default")))
int smash_cgroup_info(int* level, long long* headroom_bytes, uint64_t counters[4]) {
    smash::CompressorThread::CgroupInfo c;
    auto* heap = SmashRedirect::getHeap();
    const bool ok = heap && heap->cgroupInfo(&c);
    if (level) *level = ok ? c.level : -1;
    if (headroom_bytes) *headroom_bytes = c.headroom;
    if (counters) {
        counters[0] = c.pressure_ticks;
        counters[1] = c.skipped;
        counters[2] = c.warm_pages;
        counters[3] = c.readback_pages;
    }
    return ok ? 0 : -1;
}

// Test hook (not public API): arena pages held against compression by a
// call of the application's (CompressorThread::holdRange;
// tests/arena_hold_test.cpp). -1: no compressor.
extern "C" __attribute__((visibility("default")))
int smash_hold_info(uint64_t* pages) {
    auto* heap = SmashRedirect::getHeap();
    uint64_t n = 0;
    const bool ok = heap && heap->holdInfo(&n);
    if (pages) *pages = n;
    return ok ? 0 : -1;
}

// Test hook (not public API): the fault slots and how many of them have had
// their decompression context built (tests/fault_slot_lazy_test.cpp).
extern "C" __attribute__((visibility("default")))
int smash_fault_slot_info(uint64_t* total, uint64_t* built) {
    auto* heap = SmashRedirect::getHeap();
    uint64_t t = 0, b = 0;
    const bool ok = heap && heap->faultSlotInfo(&t, &b);
    if (total) *total = t;
    if (built) *built = b;
    return ok ? 0 : -1;
}

// Test hook (not public API): keep-warm passes made between ticks
// (SMASH_CGROUP_WARM_MS; tests/cgroup_policy_test.cpp). -1: the policy is off.
extern "C" __attribute__((visibility("default")))
int smash_cgroup_warm_info(uint64_t* sub_passes) {
    smash::CompressorThread::CgroupInfo c;
    auto* heap = SmashRedirect::getHeap();
    const bool ok = heap && heap->cgroupInfo(&c);
    if (sub_passes) *sub_passes = c.warm_sub_passes;
    return ok ? 0 : -1;
}

// Diagnostic / test hook (not public API): where the slab table is, its size,
// and how much of it belongs to the arenas this process uses
// (tests/slab_table_test.cpp).
extern "C" __attribute__((visibility("default")))
int smash_slab_table_info(uintptr_t* addr, uint64_t* bytes, uint64_t* used_bytes) {
    uintptr_t a = 0;
    uint64_t b = 0, u = 0;
    auto* heap = SmashRedirect::getHeap();
    if (heap) heap->slabTableInfo(&a, &b, &u);
    if (addr) *addr = a;
    if (bytes) *bytes = b;
    if (used_bytes) *used_bytes = u;
    return heap ? 0 : -1;
}

// Diagnostic / test hook (not public API): SMASH_TICK_PAGE_BUDGET as read, the
// most pages any tick compressed, and the eligible pages the budget turned
// away (tests/tick_budget_test.cpp).
extern "C" __attribute__((visibility("default")))
int smash_tick_budget_info(uint64_t* budget, uint64_t* max_per_tick, uint64_t* turned_away) {
    uint64_t b = 0, m = 0, t = 0;
    auto* heap = SmashRedirect::getHeap();
    const bool ok = heap && heap->tickBudgetInfo(&b, &m, &t);
    if (budget) *budget = b;
    if (max_per_tick) *max_per_tick = m;
    if (turned_away) *turned_away = t;
    return ok ? 0 : -1;
}

// Hint for applications that can move their own objects (from upstream #100):
// 1 if the object at `ptr` sits on a page that is mostly cold (compressed, or
// restored from compressed within the last few compressor ticks), so that an
// application touching it now, for which it is hot, should move it to a
// fresh allocation. Two loads when the answer is 0. It limits itself: once
// hot objects share fresh pages those pages are not compressed, and the hint
// stays 0 for them. The first call switches the bookkeeping on and answers
// 0; hints are granted from the next compressor tick.
extern "C" __attribute__((visibility("default")))
int smash_migrate_hint(const void* ptr) {
    auto* heap = SmashRedirect::getHeap();
    return heap ? heap->migrateHint(ptr) : 0;
}

// ── Kill switch and safety status (include/smash/smash.h; from upstream
// #120) ──
extern "C" __attribute__((visibility("default")))
int smash_disable(void) {
    auto* heap = SmashRedirect::getHeap();
    return heap ? heap->killSwitchDisable(smash::safety::kReasonApi, 30000) : -1;
}
extern "C" __attribute__((visibility("default")))
int smash_enable(void) {
    auto* heap = SmashRedirect::getHeap();
    return heap ? heap->killSwitchEnable(smash::safety::kReasonApi, 30000) : -1;
}
extern "C" __attribute__((visibility("default")))
int smash_safety_status(SmashSafetyStatus* st) {
    auto* heap = SmashRedirect::getHeap();
    smash::CompressorThread::SafetyStatus s;
    if (!st || !heap || !heap->safetyStatus(&s)) return -1;
    st->disabled = s.disabled ? 1 : 0;
    st->inert = s.inert ? 1 : 0;
    st->compressed_pages = s.compressed;
    st->reclaimed_pages = s.reclaimed;
    st->faults = s.faults;
    st->decompress_faults = s.decomp_faults;
    st->decompress_failures = s.decomp_failures;
    st->watchdog_trips = s.trips;
    st->cold_floor_ticks = s.cold_floor;
    st->slo_multiplier_x256 = s.slo_mult_x256;
    st->fault_rate = s.fault_rate;
    st->fault_p99_us = s.p99_us;
    size_t k = 0;
    for (; s.reason && s.reason[k] && k + 1 < sizeof(st->reason); ++k) st->reason[k] = s.reason[k];
    st->reason[k] = 0;
    return 0;
}

// Hints and statistics (include/smash/smash.h; from upstream #124).
extern "C" __attribute__((visibility("default")))
void smash_hint_cold(void* ptr, size_t size) {
    if (auto* heap = SmashRedirect::getHeap()) heap->hintRange(ptr, size, true);
}
extern "C" __attribute__((visibility("default")))
void smash_hint_hot(void* ptr, size_t size) {
    if (auto* heap = SmashRedirect::getHeap()) heap->hintRange(ptr, size, false);
}
extern "C" __attribute__((visibility("default")))
int smash_get_stats(SmashStats* st) {
    auto* heap = SmashRedirect::getHeap();
    smash::CompressorThread::ApiStats a;
    if (!st || !heap || !heap->apiStats(&a)) return -1;
    st->managed_bytes = a.managed_bytes;
    st->compressed_pages = a.compressed_pages;
    st->compressed_bytes = a.compressed_bytes;
    st->stored_bytes = a.stored_bytes;
    st->compressions = a.compressions;
    st->decompress_faults = a.decompress_faults;
    return 0;
}

// Pre-filter for smash_migrate_hint: on success (1) *bits is a bit set with
// one bit per page of [*base, *base + *npages * 4096); a clear bit means the
// hint would return 0, a set bit only that it may not. The pointers stay
// valid for the life of the process; the bits are read racily by design.
// 0 when unavailable.
extern "C" __attribute__((visibility("default")))
int smash_migrate_map(const uint64_t** bits, uintptr_t* base, size_t* npages) {
    auto* heap = SmashRedirect::getHeap();
    return heap && bits && base && npages ? heap->migrateMap(bits, base, npages) : 0;
}

// Diagnostic / test hook (not public API): smash's own madvise calls go to
// `fn`, which makes the call, until the hook is set back to null
// (vm::g_madvise_hook; tests/slab_purge_test.cpp, smash_thread_alloc_test.cpp).
#if defined(__linux__)
extern "C" __attribute__((visibility("default")))
void smash_set_madvise_hook(int (*fn)(void*, size_t, int)) {
    smash::vm::g_madvise_hook.store(fn, std::memory_order_release);
}
#endif

// Diagnostic / test hook (not public API): protection changes Phases 2 and 3
// skipped because the tick's VMA budget was spent (tests/vma_run_charge_test.cpp).
extern "C" __attribute__((visibility("default")))
int smash_vma_budget_info(uint64_t* skips) {
    uint64_t n = 0;
    auto* heap = SmashRedirect::getHeap();
    const bool ok = heap && heap->vmaBudgetInfo(&n);
    if (skips) *skips = n;
    return ok ? 0 : -1;
}

// Diagnostic / test hook (not public API): pages compressed by the default
// workers over the run, in total and by the busiest one, and the active
// worker count (tests/worker_balance_test.cpp).
extern "C" __attribute__((visibility("default")))
int smash_worker_balance_info(uint64_t* total, uint64_t* max_one_worker, uint32_t* workers) {
    uint64_t t = 0, m = 0; uint32_t w = 0;
    auto* heap = SmashRedirect::getHeap();
    const bool ok = heap && heap->workerBalanceInfo(&t, &m, &w);
    if (total) *total = t;
    if (max_one_worker) *max_one_worker = m;
    if (workers) *workers = w;
    return ok ? 0 : -1;
}

// Diagnostic / test hook (not public API): pages handed to their node's
// group queue, and pages that found that queue full (and were compressed by
// the routing worker into the node's store) -- tests/numa_queue_overflow_test.cpp.
extern "C" __attribute__((visibility("default")))
int smash_numa_route_info(uint64_t* queued, uint64_t* queue_full) {
    uint64_t q = 0, f = 0;
    auto* heap = SmashRedirect::getHeap();
    const bool ok = heap && heap->numaRouteInfo(&q, &f);
    if (queued) *queued = q;
    if (queue_full) *queue_full = f;
    return ok ? 0 : -1;
}

// Diagnostic / test hook (not public API): work shared across the compressor's
// ownership split -- queued pages compressed into a node's store by a thread
// outside its group, slices of the shared range taken by node group threads,
// node arena units taken by threads outside the group
// (tests/numa_work_sharing_test.cpp).
extern "C" __attribute__((visibility("default")))
int smash_work_share_info(uint64_t* queue_helped, uint64_t* shared_by_node, uint64_t* units_helped) {
    uint64_t q = 0, s = 0, u = 0;
    auto* heap = SmashRedirect::getHeap();
    const bool ok = heap && heap->workShareInfo(&q, &s, &u);
    if (queue_helped) *queue_helped = q;
    if (shared_by_node) *shared_by_node = s;
    if (units_helped) *units_helped = u;
    return ok ? 0 : -1;
}

// Diagnostic / test hook (not public API): the write tracker in use
// ("softdirty", "uffd", "none", "protread", "idle", "yt"; "none" before the
// compressor starts).
extern "C" __attribute__((visibility("default")))
const char* smash_write_tracker() {
    auto* heap = SmashRedirect::getHeap();
    return heap ? heap->writeTrackerName() : "none";
}

// Diagnostic / test hook (not public API): SMASH_THP_UNIT's units compressed,
// reclaimed, restored and rolled back as one. Returns 1 when the option is in
// effect, 0 when it is not, -1 before the compressor exists
// (tests/thp_unit_test.cpp).
extern "C" __attribute__((visibility("default")))
int smash_thp_unit_info(uint64_t* compressed, uint64_t* reclaimed, uint64_t* restored, uint64_t* rolled_back) {
    uint64_t c = 0, r = 0, s = 0, b = 0;
    auto* heap = SmashRedirect::getHeap();
    const int on = heap ? heap->thpUnitInfo(&c, &r, &s, &b) : -1;
    if (compressed) *compressed = c;
    if (reclaimed) *reclaimed = r;
    if (restored) *restored = s;
    if (rolled_back) *rolled_back = b;
    return on;
}

// Diagnostic / test hook (not public API): the idle tracker's pagemap reads
// and pages scanned so far, and the ticks run. Returns 1 when the tracker is
// `idle`, 0 when it is another, -1 before the compressor exists
// (tests/idle_scan_live_test.cpp).
extern "C" __attribute__((visibility("default")))
int smash_idle_scan_info(uint64_t* pagemap_reads, uint64_t* pages, uint64_t* ticks) {
    uint64_t r = 0, p = 0, t = 0;
    auto* heap = SmashRedirect::getHeap();
    const int on = heap ? heap->idleScanInfo(&r, &p, &t) : -1;
    if (pagemap_reads) *pagemap_reads = r;
    if (pages) *pages = p;
    if (ticks) *ticks = t;
    return on;
}

// Diagnostic / test hook (not public API): what the compressor's ticks have
// read so far -- page bits scanned by the deferred-madvise sweep, pages read
// through /proc/self/mem for snapshots -- and how many ticks ran. 0 on
// success, -1 without a compressor.
extern "C" __attribute__((visibility("default")))
int smash_tick_cost_info(uint64_t* sweep_pages, uint64_t* memread_calls, uint64_t* ticks) {
    uint64_t sp = 0, mr = 0, t = 0;
    auto* heap = SmashRedirect::getHeap();
    const bool ok = heap && heap->tickCostInfo(&sp, &mr, &t);
    if (sweep_pages) *sweep_pages = sp;
    if (memread_calls) *memread_calls = mr;
    if (ticks) *ticks = t;
    return ok ? 0 : -1;
}

// Diagnostic / test hook (not public API): compressed pages the blob store
// refused (SMASH_BLOB_MAX_MIB, or a region it could not map) and faults that
// had to retry at the VMA cap (capStall: neither the page's run nor its whole
// VMA could be restored at once). 0 on success, -1 without a compressor.
extern "C" __attribute__((visibility("default")))
int smash_resilience_info(uint64_t* store_fail, uint64_t* restore_retries) {
    uint64_t sf = 0, rr = 0;
    auto* heap = SmashRedirect::getHeap();
    const bool ok = heap && heap->resilienceInfo(&sf, &rr);
    if (store_fail) *store_fail = sf;
    if (restore_retries) *restore_retries = rr;
    return ok ? 0 : -1;
}

// Diagnostic / test hook (not public API): bytes of blobs stored now (live)
// and bytes the blob stores keep resident (held: below every region's bump
// pointer), across every store. 0 on success, -1 without a compressor.
extern "C" __attribute__((visibility("default")))
int smash_blob_usage(size_t* live, size_t* held) {
    size_t l = 0, h = 0;
    auto* heap = SmashRedirect::getHeap();
    const bool ok = heap && heap->blobUsage(&l, &h);
    if (live) *live = l;
    if (held) *held = h;
    return ok ? 0 : -1;
}

// Diagnostic / test hook (not public API): pages of freed large blocks the
// compressor's release hook has walked page by page, and pages it released in
// bulk because no compressor thread had ever started (SMASH_NO_COMPRESSOR=1,
// or a free before start()). 0 on success, -1 without a compressor.
extern "C" __attribute__((visibility("default")))
int smash_release_hook_info(uint64_t* walked_pages, uint64_t* bulk_pages) {
    uint64_t w = 0, b = 0;
    auto* heap = SmashRedirect::getHeap();
    const bool ok = heap && heap->releaseHookInfo(&w, &b);
    if (walked_pages) *walked_pages = w;
    if (bulk_pages) *bulk_pages = b;
    return ok ? 0 : -1;
}

// Diagnostic / test hook (not public API): hits served by the per-CPU run
// cache so far, and bytes parked in it now. 0 if the cache is enabled
// (SMASH_RUN_CACHE_MIB), -1 if not; the counters are filled either way.
extern "C" __attribute__((visibility("default")))
int smash_run_cache_info(uint64_t* hits, uint64_t* cached_bytes) {
    uint64_t h = 0, b = 0;
    auto* heap = SmashRedirect::getHeap();
    const bool on = heap && heap->runCacheInfo(&h, &b);
    if (hits) *hits = h;
    if (cached_bytes) *cached_bytes = b;
    return on ? 0 : -1;
}

// Public NUMA allocation API, declared in smash/smash.h. Exported the same way
// as smash_arena_for: default visibility plus a version-script entry.
extern "C" __attribute__((visibility("default")))
void* malloc_numa(uint32_t numa, size_t size) {
    return SmashRedirect::getHeap()->mallocNuma(numa, size);
}

// Diagnostic / test hook (not public API): pages node `numa`'s arena has taken
// from the compressible region, and how many are free. carved - free is what
// that node's live blocks actually cost. 0 on success, -1 if the node has no
// arena yet or the id is out of range.
extern "C" __attribute__((visibility("default")))
int smash_numa_arena_info(uint32_t numa, size_t* carved_pages, size_t* free_pages) {
    if (!carved_pages || !free_pages) return -1;
    auto* heap = SmashRedirect::getHeap();
    return heap && heap->numaArenaInfo(numa, carved_pages, free_pages) ? 0 : -1;
}

extern "C" __attribute__((visibility("default")))
void* malloc_numa_aligned(uint32_t numa, size_t size, size_t aligned) {
    return SmashRedirect::getHeap()->mallocNumaAligned(numa, size, aligned);
}

// Diagnostic / test hooks for the NUMA compressor groups (not public API).
// test_numa_compressor declares the same struct; `size` guards the layout.
struct SmashNumaCompressorInfo {
    uint32_t size;                  // set by the caller to sizeof(struct)
    uint32_t workers;               // running compressor threads for the node
    int32_t  tids[8];
    uint64_t pages_compressed;
    uint64_t off_node_compressions; // compressions that ran off the node's CPUs
    void*    memory[8][4];          // per worker: state, page buf, compress buf, zstd ctx
    uint64_t helped_compressions;   // this node's queued pages compressed by other threads
};

// 0 on success, -1 if `node` has no compressor group, -2 on a layout mismatch.
extern "C" __attribute__((visibility("default")))
int smash_numa_compressor_info(uint32_t node, SmashNumaCompressorInfo* out) {
    if (!out || out->size != sizeof(SmashNumaCompressorInfo)) return -2;
#if defined(__linux__)
    smash::CompressorThread::NodeGroupStats s;
    static_assert(sizeof(s.tids) == sizeof(out->tids) &&
                  sizeof(s.memory) == sizeof(out->memory));
    if (!SmashRedirect::getHeap()->numaCompressorStats(node, &s)) return -1;
    out->workers = s.workers;
    __builtin_memcpy(out->tids, s.tids, sizeof(out->tids));
    out->pages_compressed = s.pages_compressed;
    out->off_node_compressions = s.off_node_compressions;
    out->helped_compressions = s.helped_compressions;
    __builtin_memcpy(out->memory, s.memory, sizeof(out->memory));
    return 0;
#else
    (void)node;
    return -1;
#endif
}

// The blob holding a compressed page's data, or NULL if `addr` is not a
// compressed smash page.
extern "C" __attribute__((visibility("default")))
void* smash_compressed_blob_for(const void* addr) {
    return SmashRedirect::getHeap()->compressedBlobFor(addr);
}

__attribute__((constructor(202)))  // After smash_start_main_thread (201)
static void smash_register_atfork() {
    pthread_atfork(smash_atfork_prepare,
                   smash_atfork_parent,
                   smash_atfork_child);
}

// High-priority destructor: runs BEFORE other destructors in
// __cxa_finalize order (lower priority number = later registration =
// runs first). Priority 101 puts this ahead of typical static-storage
// destructors and Python's interpreter teardown C-side cleanup, so
// compressed pages are drained back to PROT_RW while the compressor
// machinery is still alive. Without this, CPython's interpreter shutdown
// touches a still-COMPRESSED page, faults, the handler runs, decompresses
// using stale state, and we crash with SIGSEGV (F139).
__attribute__((destructor(101)))
static void smash_shutdown_compressor() {
    auto* heap = SmashRedirect::getHeap();
    if (heap) heap->shutdownCompressor();
}

// Firefox replace-malloc hook (replace_init): serve mozjemalloc's callers.
#include "integrations/moz_replace_malloc.inc"
