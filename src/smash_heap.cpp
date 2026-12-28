// smash/src/smash_heap.cpp - SmashHeap alloc8 integration + thread cache methods
#include <new>
#include "smash_heap.h"
#include "smash/smash.h"
#include "vm/syscall_compat.h"
#include "external_track.h"
#include "wait_pin.h"
#include <alloc8/alloc8.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <unistd.h>
#if defined(__linux__)
#include <elf.h>
#include <link.h>      // ElfW
#include <sys/auxv.h>  // getauxval(AT_BASE): ld.so's load address
#include <fcntl.h>     // open: the stdio allocation-site probe
#include <dlfcn.h>     // dladdr1: popen's code range
#endif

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
#include <crt_externs.h>  // _NSGetEnviron (execv / execvp)
#include <sys/ioctl.h>
#include <spawn.h>
#include <type_traits>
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

// ld.so's executable segment (see fromDynamicLinker in smash_heap.h). From
// the auxiliary vector and the ELF headers ld.so has mapped: no allocation,
// no libc lock, safe this early.
smash::RtldRange smash::g_rtld_text;
void smash::initRtldRange() {
#if defined(__linux__)
    const char* off = std::getenv("SMASH_RTLD_SYSTEM_ALLOC");
    if (off && off[0] == '0') return;
    const uintptr_t base = static_cast<uintptr_t>(getauxval(AT_BASE));
    if (!base) return;  // statically linked, or ld.so run as a program
    const auto* eh = reinterpret_cast<const ElfW(Ehdr)*>(base);
    if (std::memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0) return;
    const auto* ph = reinterpret_cast<const ElfW(Phdr)*>(base + eh->e_phoff);
    uintptr_t lo = 0, hi = 0;
    for (int i = 0; i < eh->e_phnum; ++i) {
        if (ph[i].p_type != PT_LOAD || !(ph[i].p_flags & PF_X)) continue;
        const uintptr_t a = base + ph[i].p_vaddr, b = a + ph[i].p_memsz;
        if (!lo || a < lo) lo = a;
        if (b > hi) hi = b;
    }
    if (lo < hi) {
        g_rtld_text.lo = lo;
        g_rtld_text.hi = hi;
    }
#endif
}

// glibc stdio's FILE / buffer allocation sites (see fromStdioAllocSite in
// smash_heap.h).
smash::StdioAllocSites smash::g_stdio_sites;
#if defined(__linux__)
namespace smash {
// This thread's call-site arena memo (callsiteArena), emptied.
static void clearArenaMemo() {
    for (size_t i = 0; i < kArenaMemoSlots; ++i) g_arena_memo[i].valid = false;
}
}  // namespace smash
#endif
void smash::probeStdioAllocSites() {
#if defined(__linux__)
    const char* off = std::getenv("SMASH_STDIO_SYSTEM_ALLOC");
    if (off && off[0] == '0') return;
    // The system allocator may not be resolved yet this early.
    if (!g_system_alloc.malloc) g_system_alloc.resolve();
    if (!g_system_alloc.malloc) {
        if (const char* dbg = std::getenv("SMASH_DEBUG"); dbg && dbg[0] && dbg[0] != '0') {
            static const char m[] = "[smash] stdio alloc sites: probe skipped (system allocator not resolved)\n";
            (void)!::write(2, m, sizeof(m) - 1);
        }
        return;
    }
    if (g_stdio_sites.n > 0) return;  // already probed
    auto& g = g_stdio_sites;
    // Keep the call site of the recorded allocation that holds `want`.
    // Only call sites inside libc itself: a generic allocation shim between
    // libc and malloc (macOS 26's _malloc_type_malloc_outlined is one) would
    // otherwise send every allocation that passes through it to the system
    // allocator.
    Dl_info libc_info{};
    void* libc_fopen = dlsym(RTLD_NEXT, "fopen");  // libc's (smash wraps fopen too)
    const void* libc_base = libc_fopen && dladdr(libc_fopen, &libc_info) ? libc_info.dli_fbase : nullptr;
    // SMASH_STDIO_PROBE_FAIL=1 (tests only): the probe runs but matches
    // nothing, as when a libc allocates its streams some other way.
    const char* fail = std::getenv("SMASH_STDIO_PROBE_FAIL");
    const bool forced_fail = fail && fail[0] == '1';
    auto keep = [&](const void* want) -> bool {
        if (!want || !libc_base || forced_fail) return false;
        const auto w = reinterpret_cast<uintptr_t>(want);
        for (int i = 0; i < g.rec_n; ++i) {
            const auto lo = reinterpret_cast<uintptr_t>(g.rec_ptr[i]);
            if (!lo || w < lo || w >= lo + g.rec_size[i]) continue;
            Dl_info ri{};
            if (!dladdr(reinterpret_cast<void*>(g.rec_ra[i]), &ri) || ri.dli_fbase != libc_base) return false;
            for (int k = 0; k < g.n; ++k)
                if (g.ra[k] == g.rec_ra[i]) return true;
            if (g.n >= StdioAllocSites::kMax) return false;
            g.ra[g.n++] = g.rec_ra[i];
            return true;
        }
        return false;
    };
    const int saved = errno;
    g.prober = pthread_self();
    g.rec_n = 0;
    g.probing.store(true, std::memory_order_release);
    // The lean malloc path (SmashFastRedirect) serves a small allocation from
    // this thread's arena memo without the systemAllocCaller check. If
    // anything fopen()ed on this thread before the probe (threadStackBase's
    // pthread_getattr_np reads /proc/self/maps with fopen, the likely one),
    // the memo can already hold an entry for fopen's call site, and the
    // probe's FILE then came from smash's heap, unrecorded: the probe missed
    // the FILE site in 19 of 60 runs of /bin/echo on the x86-64 test host, and in none
    // with this. Clear the memo before probing, and again after, so no entry
    // for a site the probe finds outlives it (every later allocation from one
    // takes the full path). The memo caches a deterministic function of its
    // key: clearing it only costs a recomputation.
    clearArenaMemo();
    // fopen allocates the FILE (glibc: __fopen_internal); the first read
    // allocates its buffer (glibc: _IO_file_doallocate; macOS: __smakebuf).
    FILE* f = std::fopen("/dev/null", "r");
    const void* f_buf = nullptr;
    if (f) {
        (void)std::fgetc(f);
        f_buf = f->_IO_buf_base;
    }
    // fdopen mallocs its FILE itself (_IO_new_fdopen); tmpfile goes through it.
    constexpr int kStreams = 1;
    FILE* d[kStreams] = {};
    for (int i = 0; i < kStreams; ++i) {
        const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (fd < 0) break;
        d[i] = ::fdopen(fd, "r");
        if (!d[i]) { ::close(fd); break; }
    }
    g.probing.store(false, std::memory_order_release);
    clearArenaMemo();
    g.found_file = keep(f);
    g.found_buf = keep(f_buf);
    g.found_fdopen = kStreams > 0;
    for (int i = 0; i < kStreams; ++i) g.found_fdopen &= keep(d[i]);
    if (f) std::fclose(f);
    for (int i = 0; i < kStreams; ++i)
        if (d[i]) std::fclose(d[i]);
    // popen's FILE: its code range (probing it would spawn a shell).
    Dl_info info{};
    void* symp = nullptr;
    void* pf = dlsym(RTLD_NEXT, "popen");
    const auto* sym = (pf && dladdr1(pf, &info, &symp, RTLD_DL_SYMENT)) ? static_cast<const ElfW(Sym)*>(symp) : nullptr;
    if (sym && sym->st_size) {
        g.lo = reinterpret_cast<uintptr_t>(pf);
        g.hi = g.lo + sym->st_size;
    }
    // SMASH_DEBUG=1: what the probe matched (an empty result means libc's
    // stream buffers stay in smash's heap).
    if (const char* dbg = std::getenv("SMASH_DEBUG"); dbg && dbg[0] && dbg[0] != '0') {
        char buf[256];
        int len = smash::safe_snprintf(buf, sizeof(buf),
            "[smash] stdio alloc sites: %d (recorded %d allocations; FILE %p buf %p)\n",
            g.n, g.rec_n, static_cast<void*>(f), const_cast<void*>(f_buf));
        if (len > 0) (void)!::write(2, buf, static_cast<size_t>(len));
        for (int i = 0; i < g.n; ++i) {
            Dl_info di{};
            const char* sym = dladdr(reinterpret_cast<void*>(g.ra[i]), &di) && di.dli_sname ? di.dli_sname : "?";
            len = smash::safe_snprintf(buf, sizeof(buf), "[smash]   site %d: %p (%s)\n", i,
                                       reinterpret_cast<void*>(g.ra[i]), sym);
            if (len > 0) (void)!::write(2, buf, static_cast<size_t>(len));
        }
    }
    errno = saved;
#endif
}

#if defined(__linux__)
extern "C" {
// glibc's list of open streams (exported, GLIBC_2.2.5; struct _IO_FILE_plus
// begins with the FILE, linked through _chain).
extern FILE* _IO_list_all;
void _IO_list_lock(void);
void _IO_list_unlock(void);
}
#endif

// Fail closed when the probe did not find every stream allocation site (see
// StdioAllocSites::fallback). Also when a stream opened before the probe ran
// (another library's constructor) has its FILE or buffer in smash's heap:
// those allocations were not routed, whatever the probe found.
void smash::decideStdioFallback(bool final) {
#if defined(__linux__)
    auto& g = g_stdio_sites;
    const char* off = std::getenv("SMASH_STDIO_FALLBACK");
    const bool disabled = off && off[0] == '0';
    const bool sites = g.found_file && g.found_buf && g.found_fdopen;
    bool early = false;  // an existing stream in smash's heap
    const char* early_why = "";
    if (sites && !disabled) {
        if (VmRegion* vm = g_smash_vm_region) {
            _IO_list_lock();
            for (FILE* f = _IO_list_all; f; f = f->_chain) {
                if (vm->contains(reinterpret_cast<uintptr_t>(f))) { early = true; early_why = "FILE"; break; }
                if (f->_IO_buf_base && vm->contains(reinterpret_cast<uintptr_t>(f->_IO_buf_base))) {
                    early = true;
                    early_why = "buffer";
                    break;
                }
            }
            _IO_list_unlock();
        }
    }
    const bool on = !disabled && (!sites || early);
    g.fallback.store(on, std::memory_order_relaxed);
    if (!final || !on) return;
    static bool warned = false;
    if (warned) return;
    warned = true;
    if (const char* dbg = std::getenv("SMASH_DEBUG"); dbg && dbg[0] && dbg[0] != '0') {
        char buf[320];
        int len;
        if (early)
            len = smash::safe_snprintf(buf, sizeof(buf),
                "[smash] WARNING: a stream opened before smash's stdio probe has its %s in smash's heap; "
                "stdio calls pin their stream buffer per call (slower)\n", early_why);
        else
            len = smash::safe_snprintf(buf, sizeof(buf),
                "[smash] WARNING: stdio probe did not find libc's stream allocation sites (FILE %d, buffer %d, "
                "fdopen %d); stdio calls pin their stream buffer per call (slower)\n",
                int(g.found_file), int(g.found_buf), int(g.found_fdopen));
        if (len > 0) (void)!::write(2, buf, static_cast<size_t>(len));
    }
#else
    (void)final;
#endif
}

// For tests: how many libc stdio allocation sites the startup probe found.
extern "C" __attribute__((visibility("default"))) int smash_stdio_alloc_sites(void) {
    return smash::g_stdio_sites.n;
}

// For tests: 1 if the stdio wrappers pin stream buffers per call (the probe
// did not find every site; see decideStdioFallback).
extern "C" __attribute__((visibility("default"))) int smash_stdio_fallback(void) {
#if defined(__linux__)
    return smash::stdioFallback() ? 1 : 0;
#else
    return 0;
#endif
}

#if defined(__linux__)
// After the TSD slot (101) that carries each malloc's caller RA, before any
// thread exists and before the app's own constructors use stdio.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wprio-ctor-dtor"
__attribute__((constructor(102)))
static void smash_probe_stdio_sites() {
    // The main thread's stack base, used to key arena routing, comes from
    // pthread_getattr_np, which for the main thread reads /proc/self/maps
    // with fopen/getdelim -- mallocing -- while holding the thread's lock.
    // Compute it now: if the first allocation that needs it were made
    // INSIDE the application's own pthread_getattr_np (Rust's std does that
    // at startup to place its stack guard), smash's call would self-deadlock
    // on that lock. The probe below routes its allocations past the arena
    // code, so without this the first one moved later (test_futex_rust hung).
    (void)smash::threadStackBase();
    smash::probeStdioAllocSites();
#ifdef SMASH_NO_THREAD_HOOKS_BUILD
    smash::decideStdioFallback(true);  // no second chance at 201
#else
    smash::decideStdioFallback(false);
#endif
}
#pragma GCC diagnostic pop
#endif

// Early init: resolve system malloc/free before alloc8 interposition.
// Needed for compress-only mode and large-only mode (small alloc passthrough).
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wprio-ctor-dtor"
__attribute__((constructor(50)))  // Run before alloc8 (priority 101)
static void smash_resolve_system_alloc() {
    smash::g_system_alloc.resolve();
    smash::initRtldRange();
}

#if defined(SMASH_USE_TSD)
// Compressor threads mark themselves in their ThreadState (isCompressorThread()
// in smash_heap.h); no thread_local on the malloc path. Installed before the
// compressor starts (constructor 201).
__attribute__((constructor(55)))
static void smash_install_compressor_mark() {
    smash::g_mark_compressor_thread_hook = [] {
        smash::threadState()->compressor_thread = true;
    };
}
#endif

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
        "\n",
        ts, (int)getpid(), (int)getppid());
    if (n > 0) (void)!write(2, buf, (size_t)n);
}
#pragma GCC diagnostic pop

// ── Thread cache methods that depend on Slab ─────────────────────────────────

namespace smash {

namespace {
// Settle every page the `n` slots of `obj_size` bytes at ptrs[] touch, so
// each is resident and writable by the kernel when the refill returns (see
// g_alloc_settle_page). Out of the slab lock: settling can fault and
// decompress, and takes page locks. Consecutive slots on one page settle it
// once; a page that comes up again later is settled again (harmless; a full
// dedupe measured slower).
[[gnu::noinline]] void settleRefillBatch(void* const* ptrs, size_t n, size_t obj_size,
                                         void (*settle)(uintptr_t)) {
    uintptr_t last = ~uintptr_t{0};
    for (size_t k = 0; k < n; ++k) {
        const uintptr_t a = reinterpret_cast<uintptr_t>(ptrs[k]);
        const uintptr_t end = a + obj_size;
        for (uintptr_t pg = a & ~(uintptr_t{kPageSize} - 1); pg < end; pg += kPageSize) {
            if (pg == last) continue;
            last = pg;
            settle(pg < a ? a : pg);  // a byte of this slot on page pg
        }
    }
}
}  // namespace

uint16_t ThreadCache::settleStaleLane(Lane c, uint8_t sc) {
    const uint16_t n = __atomic_load_n(&c.count, __ATOMIC_RELAXED) & kCountMask;
    if (auto settle = g_alloc_settle_page) settleRefillBatch(c.ptrs, n, classSize(sc), settle);
    // Clears the stale bit (the scan leaves a lane with the bit alone, so
    // this store overwrites nothing it set).
    __atomic_store_n(&c.count, n, __ATOMIC_RELAXED);
    return n;
}

void* ThreadCache::refill(uint8_t sc, uint8_t arena, Slab* slab) {
    // Batch-allocate from slab into the arena-specific lane
    auto c = lane(idx(arena, sc));
    // A stale lane (see kStaleBit) still holds slots: settle them, pop one.
    if (__atomic_load_n(&c.count, __ATOMIC_RELAXED) & kStaleBit) [[unlikely]] {
        if (const uint16_t n = settleStaleLane(c, sc)) {
            __atomic_store_n(&c.count, static_cast<uint16_t>(n - 1), __ATOMIC_RELAXED);
            return c.ptrs[n - 1];
        }
    }
    size_t batch = kThreadCacheBatchSize;
    if (batch > static_cast<size_t>(kPerLaneDepth)) batch = kPerLaneDepth;

    // The batch is built in a local buffer and published into the lane by
    // atomic stores (see putSlot): the compressor's scan may be reading the
    // lane's slots under a count it loaded before the lane emptied.
    void* buf[kPerLaneDepth];
    size_t got = 0;
    // Magazine fast path: try to satisfy the refill from the lock-free depot
    // (a batch a peer thread freed). No slab lock_, no bitmap scan.
    if (Slab::magazineEnabled()) got = slab->allocateBatchMag(buf);
    if (got == 0) got = slab->allocateBatch(buf, batch);
    if (got == 0) return nullptr;
    if (g_alloc_settle_armed.load(std::memory_order_relaxed)) {
        if (auto settle = g_alloc_settle_page)
            settleRefillBatch(buf, got, classSize(sc), settle);
    }

    // Return one, keep the rest in cache
    for (size_t k = 0; k + 1 < got; ++k) putSlot(&c.ptrs[k], buf[k]);
    putCount(c.count, static_cast<uint16_t>(got - 1));
    return buf[got - 1];
}

namespace {

// Return the `n` pointers at `ptrs[start..start+n)` to their arenas' slabs for
// size class `sc`. Resolves each span exactly once and groups by arena with a
// counting sort into small fixed-size stack buffers (~10 KB), then dispatches
// one deallocateBatchResolved() per non-empty arena.
//
// Replaces the previous approach, which (1) allocated a
// kTotalArenas x kThreadCacheMaxPerClass bucket matrix — 256 KB zeroed on every
// drain — and (2) re-resolved every pointer's span a second time inside
// deallocateBatch. n is bounded by kThreadCacheMaxPerClass (cache capacity),
// so all buffers are statically sized.
// Span of a small-object pointer: the flat contiguous-arena table when the
// pointer is in it (one load), else the PageMap radix walk.
inline Span* resolveSpanForDrain(PageMap* page_map, void* p) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(p);
    const uintptr_t off = a - g_fast_span_table.base;
    if (off < g_fast_span_table.size)
        return g_fast_span_table.table[off >> kPageShift].load(std::memory_order_acquire);
    return page_map->get(a);
}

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
// pointer from one arena (a lane holds one arena unless arenas outnumber
// lanes) -- goes straight to that slab; otherwise group by arena with a
// counting sort into small fixed-size stack buffers and dispatch one batch
// per non-empty arena. n is bounded by kThreadCacheMaxPerClass (cache
// capacity), so all buffers are statically sized.
void drainRangeToSlabs(void** ptrs, size_t start, size_t n,
                       uint8_t sc, Slab* all_slabs, PageMap* page_map) {
    if (n == 0) return;
    const int total_arenas = getTotalArenas();

    Span* spans[kThreadCacheMaxPerClass];
    uint8_t arenas[kThreadCacheMaxPerClass];
    bool one_arena = true;
    for (size_t i = 0; i < n; ++i) {
        Span* span = resolveSpanForDrain(page_map, ptrs[start + i]);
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

    uint32_t counts[kTotalArenas]{};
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
    // A stale lane (see kStaleBit): settle its slots and clear the bit, and
    // drain only if it is also full. Every count below is this one load (the
    // scan may set the bit at any time; a reload with it would index past
    // the lane).
    uint16_t n = __atomic_load_n(&c.count, __ATOMIC_RELAXED);
    if (n & kStaleBit) [[unlikely]] {
        n = settleStaleLane(c, sc);
        if (n < kPerLaneDepth) return;
    }
    // Drain half the lane
    size_t to_drain = n / 2;
    if (to_drain == 0) to_drain = n;
    const size_t start = n - to_drain;
    drainRangeToSlabs(c.ptrs, start, to_drain, sc, all_slabs, page_map);
    __atomic_store_n(&c.count, static_cast<uint16_t>(start), __ATOMIC_RELAXED);
}

void ThreadCache::drainAll(Slab* all_slabs, PageMap* page_map) {
    // Sweep every (lane, size class) — pointers live in lane(ln*kNumClasses+sc)
    // for lane = arena & (kCacheLanes-1). The old loop covered only lane 0's
    // classes (i < kNumClasses), leaking every non-zero-lane pointer on thread
    // teardown. drainRangeToSlabs re-resolves each span's true arena, so passing
    // sc alone is sufficient for correct routing back to the slabs.
    for (int ln = 0; ln < kCacheLanes; ++ln) {
        for (int sc = 0; sc < kNumClasses; ++sc) {
            auto c = this->lane(ln * kNumClasses + sc);
            // A stale lane drains as any other.
            const uint16_t n = __atomic_load_n(&c.count, __ATOMIC_RELAXED) & kCountMask;
            if (n > 0) drainRangeToSlabs(c.ptrs, 0, n, static_cast<uint8_t>(sc), all_slabs, page_map);
            putCount(c.count, 0);
        }
    }
}

} // namespace smash

#ifdef SMASH_TEST_HOOKS
// libsmash_testhooks only: a test registers its gap callback here (see
// CompressorThread::testRestoreGap).
extern "C" __attribute__((visibility("default"))) void smash_test_set_gap_callback(void (*cb)(void*)) {
    smash::CompressorThread::s_test_gap_cb_.store(cb, std::memory_order_release);
}
#endif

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
thread_local smash::ThreadCache* smash::g_thread_cache = nullptr;

__attribute__((tls_model("initial-exec")))
thread_local int smash::g_full_mode_cached = -1;

__attribute__((tls_model("initial-exec")))
thread_local smash::ThreadCache* smash::g_fast_tc = nullptr;

// g_compressor_thread is now defined as inline thread_local in
// compressor_thread.h (C++17 inline variable, single definition).

__attribute__((tls_model("initial-exec")))
thread_local uintptr_t smash::g_arena_stack_base = 0;

__attribute__((tls_model("initial-exec")))
thread_local uintptr_t smash::g_arena_entry_frame = 0;
#endif  // !SMASH_USE_TSD

#if !defined(SMASH_USE_TSD)
__attribute__((tls_model("initial-exec")))
thread_local smash::ArenaMemo smash::g_arena_memo[smash::kArenaMemoSlots] = {};
#endif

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

// ── The syscall guard (src/sysguard) for the hand-written interposers ─────
// Ids of the functions in the generated table (SG_DARWIN_NR); a function the
// table does not describe (recv, send, fopen, statvfs, ...: libsystem_c, not
// libsystem_kernel) passes -1, the guard's fallback. smash's own calls never
// come through these (DYLD does not interpose the interposing image), so no
// return-address check is needed. errno is preserved.
#define SG_DARWIN_FN(name, id) [[maybe_unused]] constexpr long sg_nr_##name = id;
#define SG_DARWIN_NR(name, id) [[maybe_unused]] constexpr long sg_nr_##name = id;
#define SG_DARWIN_NC(name, id)  // name$NOCANCEL: src/sysguard/darwin_wrappers.cpp
#include "sysguard/gen/darwin_fns.inc"
#undef SG_DARWIN_FN
#undef SG_DARWIN_NR
#undef SG_DARWIN_NC
namespace {
template <class T>
inline uint64_t sgU(T v) {
    if constexpr (std::is_pointer_v<T>)
        return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(v));
    else if constexpr (std::is_integral_v<T> || std::is_enum_v<T>)
        return static_cast<uint64_t>(v);
    else
        return 0;
}
template <class... T>
inline void sgGuard(smash::sysguard::Guard& g, long nr, T... v) {
    static_assert(sizeof...(T) <= 8, "at most eight arguments");
    if (!smash::g_smash_vm_region) return;
    const uint64_t a[8] = {sgU(v)...};
    const int saved = errno;
    g.enter(nr, a);
    errno = saved;
}
}  // namespace
#define SG_GUARD(nr, ...) \
    smash::sysguard::Guard sg_guard_; \
    sgGuard(sg_guard_, (nr), ##__VA_ARGS__)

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
    SG_GUARD(sg_nr_kevent, kq, changelist, nchanges, eventlist, nevents, timeout);
    auto* vm = smash::g_smash_vm_region;
    // The kernel consumes an event before copying the event list out; a
    // fault there loses it (EFAULT, see wait_pin.h): pin the list.
    smash::waitpin::KernelGuard kpin;
    if (eventlist && nevents > 0) kpin.add(eventlist, static_cast<size_t>(nevents) * sizeof(struct kevent));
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

// EVFILT_MACHPORT with MACH_RCV_MSG makes kevent64 receive the message into
// the buffer named by ext[0]/ext[1] at registration (Firefox's IPC I/O pump
// does this for its wakeup port, MessagePumpKqueue::wakeup_buffer_). The
// receive happens in some LATER kevent64 call on that kqueue, so the buffer
// stays pinned while it is registered: added on EV_ADD, released on
// EV_DELETE of the same (kq, port). A small fixed table; when full, a
// registration is only touched (best effort).
namespace {
struct MachRcvReg {
    int kq;
    uint64_t ident;
    size_t idx[2];
    int n;
};
constexpr int kMaxMachRcvRegs = 64;
MachRcvReg g_mach_rcv_regs[kMaxMachRcvRegs];
smash::Spinlock g_mach_rcv_regs_lock;

void machRcvRegsUpdate(int kq, const struct kevent64_s* ch, int n) {
    auto* vm = smash::g_smash_vm_region;
    if (!vm || !smash::waitpin::kpinEnabled()) return;
    auto pin = smash::g_smash_wait_pin.load(std::memory_order_acquire);
    auto unpin = smash::g_smash_wait_unpin.load(std::memory_order_acquire);
    if (!pin || !unpin) return;
    for (int i = 0; i < n; ++i) {
        const auto& e = ch[i];
        if (e.filter != EVFILT_MACHPORT) continue;
        const bool add = (e.flags & EV_ADD) && (e.fflags & MACH_RCV_MSG) && e.ext[0] && e.ext[1];
        const bool del = (e.flags & EV_DELETE) || ((e.flags & EV_ADD) && !(e.fflags & MACH_RCV_MSG));
        if (!add && !del) continue;
        const uintptr_t lo = static_cast<uintptr_t>(e.ext[0]);
        const uintptr_t hi = add ? lo + static_cast<uintptr_t>(e.ext[1]) - 1 : lo;
        smash::LockGuard g(g_mach_rcv_regs_lock);
        // Drop any previous registration of this (kq, port) first.
        for (auto& r : g_mach_rcv_regs) {
            if (r.n && r.kq == kq && r.ident == e.ident) {
                for (int k = 0; k < r.n; ++k) unpin(r.idx[k]);
                r.n = 0;
            }
        }
        if (!add || (!vm->contains(lo) && !vm->contains(hi))) continue;
        MachRcvReg* slot = nullptr;
        for (auto& r : g_mach_rcv_regs) if (!r.n) { slot = &r; break; }
        const uintptr_t ends[2] = {lo, hi};
        size_t got[2]; int ng = 0;
        for (int k = 0; k < 2; ++k) {
            const uintptr_t pg = ends[k] & ~(uintptr_t{smash::kPageSize} - 1);
            if (k == 1 && pg == (lo & ~(uintptr_t{smash::kPageSize} - 1))) break;  // one page
            if (!vm->contains(ends[k])) continue;
            size_t idx = 0;
            if (slot && pin(ends[k], &idx)) got[ng++] = idx;
            else smash::waitpin::touchForWrite(ends[k]);
        }
        if (slot && ng) { slot->kq = kq; slot->ident = e.ident; slot->n = ng; slot->idx[0] = got[0]; slot->idx[1] = ng > 1 ? got[1] : 0; }
    }
}
}  // namespace

extern "C" int smash_kevent64(int kq,
                              const struct kevent64_s* changelist, int nchanges,
                              struct kevent64_s* eventlist, int nevents,
                              unsigned int flags,
                              const struct timespec* timeout) {
    SG_GUARD(sg_nr_kevent64, kq, changelist, nchanges, eventlist, nevents, flags, timeout);
    auto* vm = smash::g_smash_vm_region;
    // The kernel consumes an event (an EV_CLEAR edge, a MACH_RCV_MSG receive)
    // before copying the event list out; a fault there loses it (EFAULT, see
    // wait_pin.h). Pin the list for the call.
    smash::waitpin::KernelGuard kpin;
    if (eventlist && nevents > 0) kpin.add(eventlist, static_cast<size_t>(nevents) * sizeof(struct kevent64_s));
    if (changelist && nchanges > 0 && vm) machRcvRegsUpdate(kq, changelist, nchanges);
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
// For a receive the kernel dequeues the message, then copies it out to the
// caller's buffer; a fault on that copyout returns MACH_RCV_INVALID_DATA and
// the kernel DESTROYS the message (osfmk/ipc/ipc_kmsg.c
// ipc_kmsg_put_to_user). No retry can bring it back, and on a combined
// send+receive a retry would send the request twice. So the buffers the
// kernel writes are pinned for the call (waitpin::KernelGuard): the receive
// buffer, and libsyscall's per-thread aux buffer.
//
// The aux buffer: every MACH_RCV_VOUCHER receive (CoreFoundation's run loop
// passes it on every iteration) goes out as a vector receive whose aux
// buffer libsyscall mallocs once per thread and caches in TSD slot
// __TSD_MACH_MSG_AUX (libsyscall/mach/mach_msg.c, mach_msg_overwrite). Under
// interposition that malloc is smash's, the kernel always copies at least an
// EOF aux header into it, and a run-loop thread that sits in mach_msg goes
// cold with it: Firefox's run loops lost a message per iteration and CF trapped
// in __CFRunLoopServiceMachPort (it accepts only success, MACH_RCV_TIMED_OUT
// and MACH_RCV_TOO_LARGE).
//
// For a send the kernel only reads: a PROT_READ page is fine, a PROT_NONE one
// fails before anything is queued (MACH_SEND_INVALID_DATA, retried below) or,
// for out-of-line memory, with MACH_SEND_INVALID_MEMORY after the header
// rights were copied in. The send buffer and OOL regions are pinned too.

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

namespace {

// libsyscall/os/tsd.h, osfmk/mach/message.h.
constexpr unsigned long kTsdMachMsgAux = 123;      // __TSD_MACH_MSG_AUX
constexpr size_t kMachMsgAuxMaxSize = 128;         // LIBSYSCALL_MSGV_AUX_MAX_SIZE
constexpr uint64_t kMach64MsgVector = 1ull << 32;  // MACH64_MSG_VECTOR
struct MachMsgVector {                             // mach_msg_vector_t
    mach_vm_address_t msgv_data;
    mach_vm_address_t msgv_rcv_addr;
    mach_msg_size_t msgv_send_size;
    mach_msg_size_t msgv_rcv_size;
};

// This thread's libsyscall mach_msg aux buffer (nullptr until its first
// MACH_RCV_VOUCHER receive). KernelGuard only pins it if it is smash memory.
inline void* tsdMachMsgAux() {
#if defined(__arm64__)
    uint64_t tsd;
    __asm__("mrs %0, TPIDRRO_EL0" : "=r"(tsd));
    tsd &= ~uint64_t{7};
    return tsd ? reinterpret_cast<void**>(tsd)[kTsdMachMsgAux] : nullptr;
#else
    return nullptr;
#endif
}

// Pin the out-of-line regions a complex message being SENT points at.
// After mach_msg_header_t comes mach_msg_body_t (the descriptor count), then
// the descriptors; they share the 12-byte mach_msg_type_descriptor_t prefix
// with the type byte at offset 11.
void pinOolDescriptors(const mach_msg_header_t* msg, size_t send_size,
                       smash::waitpin::KernelGuard& kpin) {
    if (!msg || send_size < sizeof(mach_msg_header_t) + sizeof(mach_msg_body_t)) return;
    if (!(msg->msgh_bits & MACH_MSGH_BITS_COMPLEX)) return;
    auto* body = reinterpret_cast<const mach_msg_body_t*>(msg + 1);
    const uint32_t desc_count = body->msgh_descriptor_count;
    auto* p = reinterpret_cast<const uint8_t*>(body + 1);
    auto* msg_end = reinterpret_cast<const uint8_t*>(msg) + send_size;
    for (uint32_t i = 0; i < desc_count; ++i) {
        if (p + 12 > msg_end) return;
        const uint8_t type = p[11];
        size_t advance = 0;
        switch (type) {
        case MACH_MSG_PORT_DESCRIPTOR:
            advance = sizeof(mach_msg_port_descriptor_t);
            break;
        case MACH_MSG_OOL_DESCRIPTOR:
        case MACH_MSG_OOL_VOLATILE_DESCRIPTOR: {
            auto* d = reinterpret_cast<const mach_msg_ool_descriptor_t*>(p);
            if (p + sizeof(*d) <= msg_end && d->address && d->size > 0) kpin.add(d->address, d->size);
            advance = sizeof(mach_msg_ool_descriptor_t);
            break;
        }
        case MACH_MSG_OOL_PORTS_DESCRIPTOR: {
            auto* d = reinterpret_cast<const mach_msg_ool_ports_descriptor_t*>(p);
            if (p + sizeof(*d) <= msg_end && d->address && d->count > 0)
                kpin.add(d->address, static_cast<size_t>(d->count) * sizeof(mach_port_t));
            advance = sizeof(mach_msg_ool_ports_descriptor_t);
            break;
        }
        case MACH_MSG_GUARDED_PORT_DESCRIPTOR:
            advance = sizeof(mach_msg_guarded_port_descriptor_t);
            break;
        default:
            return;  // unknown descriptor type: stop rather than guess
        }
        p += advance;
    }
}

// Pins for one mach_msg-family call. snd/snd_size: the message sent (if
// MACH_SEND_MSG); rcv/rcv_size: the receive buffer (if MACH_RCV_MSG).
void pinMachMsgBuffers(smash::waitpin::KernelGuard& kpin, uint64_t option,
                       const void* snd, size_t snd_size, const void* rcv, size_t rcv_size) {
    if (!smash::g_smash_vm_region) return;
    if ((option & MACH_SEND_MSG) && snd && snd_size) {
        kpin.add(snd, snd_size);
        pinOolDescriptors(static_cast<const mach_msg_header_t*>(snd), snd_size, kpin);
    }
    if ((option & MACH_RCV_MSG) && rcv && rcv_size) kpin.add(rcv, rcv_size);
    // libsyscall reads the aux buffer for a send carrying voucher aux data
    // and writes it for a MACH_RCV_VOUCHER receive.
    if (void* aux = tsdMachMsgAux()) kpin.add(aux, kMachMsgAuxMaxSize);
}

// MACH_RCV_INVALID_DATA on a call that also SENT: the request went out and
// the reply was destroyed; retrying would send the request again.
inline bool machRetryable(mach_msg_return_t r, uint64_t option) {
    if (r == MACH_SEND_INVALID_DATA) return true;  // nothing was queued
    return r == MACH_RCV_INVALID_DATA && !(option & MACH_SEND_MSG);
}

template <typename Call, typename Walk>
mach_msg_return_t retryMach(uint64_t option, Call call, Walk walk) {
    mach_msg_return_t ret = call();
    long backoff_ns = 1000;
    for (int attempt = 0; machRetryable(ret, option) && attempt < 8; ++attempt) {
        walk();
        if (attempt > 0) {
            struct timespec ts = {0, backoff_ns};
            nanosleep(&ts, nullptr);
            backoff_ns *= 2;
        }
        ret = call();
    }
    return ret;
}

}  // namespace

extern "C" mach_msg_return_t smash_mach_msg(mach_msg_header_t* msg,
                                            mach_msg_option_t option,
                                            mach_msg_size_t send_size,
                                            mach_msg_size_t rcv_size,
                                            mach_port_name_t rcv_name,
                                            mach_msg_timeout_t timeout,
                                            mach_port_name_t notify) {
    auto* vm = smash::g_smash_vm_region;
    smash::waitpin::KernelGuard kpin;
    pinMachMsgBuffers(kpin, static_cast<uint32_t>(option), msg, send_size, msg, rcv_size);
    const size_t buf_size = send_size > rcv_size ? send_size : rcv_size;
    return retryMach(
        static_cast<uint32_t>(option),
        [&] {
            return reinterpret_cast<mach_msg_fn>(smash_interpose_smash_mach_msg.original)(
                msg, option, send_size, rcv_size, rcv_name, timeout, notify);
        },
        [&] {
            if (vm && msg && buf_size > 0) smash::vm::walkPagesForFault(msg, buf_size, vm);
        });
}

// ── mach_msg_overwrite ──────────────────────────────────────────────────────
// Same hazard as mach_msg, called directly by libxpc / libdispatch
// (__DATA_INTERPOSE only catches cross-dylib calls: mach_msg's own internal
// call to mach_msg_overwrite bypasses this). The receive buffer is rcv_msg
// when given, else msg; its size is rcv_size (the 9th argument is libsyscall's
// unused rcv_scatter_size).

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
    mach_msg_size_t rcv_scatter_size);
SMASH_INTERPOSE(smash_mach_msg_overwrite, mach_msg_overwrite);

extern "C" mach_msg_return_t smash_mach_msg_overwrite(
    mach_msg_header_t* msg, mach_msg_option_t option,
    mach_msg_size_t send_size, mach_msg_size_t rcv_size,
    mach_port_name_t rcv_name, mach_msg_timeout_t timeout,
    mach_port_name_t notify, mach_msg_header_t* rcv_msg,
    mach_msg_size_t rcv_scatter_size) {
    auto* vm = smash::g_smash_vm_region;
    mach_msg_header_t* rcv_buf = rcv_msg ? rcv_msg : msg;
    smash::waitpin::KernelGuard kpin;
    pinMachMsgBuffers(kpin, static_cast<uint32_t>(option), msg, send_size, rcv_buf, rcv_size);
    return retryMach(
        static_cast<uint32_t>(option),
        [&] {
            return reinterpret_cast<mach_msg_overwrite_fn>(
                smash_interpose_smash_mach_msg_overwrite.original)(
                msg, option, send_size, rcv_size, rcv_name, timeout, notify,
                rcv_msg, rcv_scatter_size);
        },
        [&] {
            if (!vm) return;
            if (msg && send_size > 0) smash::vm::walkPagesForFault(msg, send_size, vm);
            if (rcv_buf && rcv_size > 0) smash::vm::walkPagesForFault(rcv_buf, rcv_size, vm);
        });
}

// ── mach_msg2_internal ───────────────────────────────────────────────────────
// The private entry under mach_msg / mach_msg_overwrite and the inline
// mach_msg2() (osfmk/mach/message.h). Cross-dylib callers (libxpc,
// libdispatch) reach it through interposition. Arguments, from
// libsyscall/mach/mach_msg.c and the mach_msg2() packing:
//   (data, option64, msgh_bits | send_size << 32,
//    remote_port | local_port << 32, voucher_port | msgh_id << 32,
//    desc_count | rcv_name << 32, rcv_size | priority << 32, timeout)
// With MACH64_MSG_VECTOR, data is mach_msg_vector_t[2] (message, aux) and
// the sizes live in the vectors.

extern "C" mach_msg_return_t mach_msg2_internal(
    void* data, uint64_t option64, uint64_t bits_and_send_size,
    uint64_t remote_and_local_port, uint64_t voucher_and_id,
    uint64_t desc_count_and_rcv_name, uint64_t rcv_size_and_priority,
    uint64_t timeout);

using mach_msg2_internal_fn = mach_msg_return_t(*)(
    void*, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t);

extern "C" mach_msg_return_t smash_mach_msg2_internal(
    void* data, uint64_t option64, uint64_t bits_and_send_size,
    uint64_t remote_and_local_port, uint64_t voucher_and_id,
    uint64_t desc_count_and_rcv_name, uint64_t rcv_size_and_priority,
    uint64_t timeout);
SMASH_INTERPOSE(smash_mach_msg2_internal, mach_msg2_internal);

extern "C" mach_msg_return_t smash_mach_msg2_internal(
    void* data, uint64_t option64, uint64_t bits_and_send_size,
    uint64_t remote_and_local_port, uint64_t voucher_and_id,
    uint64_t desc_count_and_rcv_name, uint64_t rcv_size_and_priority,
    uint64_t timeout) {
    auto* vm = smash::g_smash_vm_region;
    const void* snd = nullptr; size_t snd_size = 0;
    const void* rcv = nullptr; size_t rcv_size = 0;
    const void* aux = nullptr; size_t aux_size = 0;
    smash::waitpin::KernelGuard kpin;
    if (vm && data) {
        if (option64 & kMach64MsgVector) {
            auto* v = static_cast<const MachMsgVector*>(data);
            snd = reinterpret_cast<const void*>(v[0].msgv_data);
            snd_size = v[0].msgv_send_size;
            rcv = reinterpret_cast<const void*>(v[0].msgv_rcv_addr ? v[0].msgv_rcv_addr : v[0].msgv_data);
            rcv_size = v[0].msgv_rcv_size;
            aux = reinterpret_cast<const void*>(v[1].msgv_rcv_addr ? v[1].msgv_rcv_addr : v[1].msgv_data);
            aux_size = v[1].msgv_send_size > v[1].msgv_rcv_size ? v[1].msgv_send_size : v[1].msgv_rcv_size;
        } else {
            snd = rcv = data;
            snd_size = static_cast<uint32_t>(bits_and_send_size >> 32);
            rcv_size = static_cast<uint32_t>(rcv_size_and_priority);
        }
        pinMachMsgBuffers(kpin, option64, snd, snd_size, rcv, rcv_size);
        if (aux && aux_size) kpin.add(aux, aux_size);
    }
    return retryMach(
        option64,
        [&] {
            return reinterpret_cast<mach_msg2_internal_fn>(
                smash_interpose_smash_mach_msg2_internal.original)(
                data, option64, bits_and_send_size, remote_and_local_port,
                voucher_and_id, desc_count_and_rcv_name, rcv_size_and_priority,
                timeout);
        },
        [&] {
            if (!vm) return;
            if (snd && snd_size) smash::vm::walkPagesForFault(snd, snd_size, vm);
            if (rcv && rcv_size) smash::vm::walkPagesForFault(rcv, rcv_size, vm);
            if (aux && aux_size) smash::vm::walkPagesForFault(aux, aux_size, vm);
        });
}

// ── recv / send ──────────────────────────────────────────────────────────────

using recv_fn = ssize_t(*)(int, void*, size_t, int);
using send_fn = ssize_t(*)(int, const void*, size_t, int);

extern "C" ssize_t smash_recv(int s, void* buf, size_t len, int flags);
SMASH_INTERPOSE(smash_recv, recv);
extern "C" ssize_t smash_recv(int s, void* buf, size_t len, int flags) {
    SG_GUARD(sg_nr_recvfrom, s, buf, len, flags, nullptr, nullptr);  // recv is recvfrom
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<recv_fn>(smash_interpose_smash_recv.original)(s, buf, len, flags); },
        buf, len);
}

extern "C" ssize_t smash_send(int s, const void* buf, size_t len, int flags);
SMASH_INTERPOSE(smash_send, send);
extern "C" ssize_t smash_send(int s, const void* buf, size_t len, int flags) {
    SG_GUARD(sg_nr_sendto, s, buf, len, flags, nullptr, 0);  // send is sendto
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
    SG_GUARD(sg_nr_recvfrom, s, buf, len, flags, from, fromlen);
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
    SG_GUARD(sg_nr_sendto, s, buf, len, flags, to, tolen);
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
    SG_GUARD(sg_nr_recvmsg, s, msg, flags);
    auto* vm = smash::g_smash_vm_region;
    // msg_control / msg_name / the msghdr are written after the data and its
    // descriptors are consumed: a fault there loses both (wait_pin.h).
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
    SG_GUARD(sg_nr_sendmsg, s, msg, flags);
    auto* vm = smash::g_smash_vm_region;
    // Multi-page data: XNU queues a prefix (with the SCM_RIGHTS fds) and then
    // returns EFAULT, and a retry sends it twice (wait_pin.h). The control
    // buffer is read before anything is queued, so its retry is safe; walk it.
    ssize_t ret = smash::vm::retryWithDecompress(
        [&] { return reinterpret_cast<sendmsg_fn>(smash_interpose_smash_sendmsg.original)(s, msg, flags); },
        [&] {
            if (vm && msg && msg->msg_iov && msg->msg_iovlen > 0)
                smash::vm::walkIovecForFault(msg->msg_iov, static_cast<int>(msg->msg_iovlen), vm);
            if (vm && msg && msg->msg_control && msg->msg_controllen > 0)
                smash::vm::walkPagesForFault(msg->msg_control, msg->msg_controllen, vm);
        });
    return ret;
}

// ── poll ─────────────────────────────────────────────────────────────────────

using poll_fn = int(*)(struct pollfd*, nfds_t, int);

extern "C" int smash_poll(struct pollfd* fds, nfds_t nfds, int timeout);
SMASH_INTERPOSE(smash_poll, poll);
extern "C" int smash_poll(struct pollfd* fds, nfds_t nfds, int timeout) {
    SG_GUARD(sg_nr_poll, fds, nfds, timeout);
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
    SG_GUARD(sg_nr_fstat, fd, st);
    auto* vm = smash::g_smash_vm_region;
    return smash::vm::retryWithDecompress(
        [&] { return reinterpret_cast<fstat_fn>(smash_interpose_smash_fstat.original)(fd, st); },
        [&] { if (vm && st) smash::vm::walkPagesForFault(st, sizeof(struct stat), vm); });
}

extern "C" int smash_fstatfs(int fd, struct statfs* st);
SMASH_INTERPOSE(smash_fstatfs, fstatfs);
extern "C" int smash_fstatfs(int fd, struct statfs* st) {
    SG_GUARD(sg_nr_fstatfs, fd, st);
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
    SG_GUARD(sg_nr_stat, path, st);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<stat_fn>(smash_interpose_smash_stat.original)(path, st); },
        st, sizeof(struct stat));
}

extern "C" int smash_lstat(const char* path, struct stat* st);
SMASH_INTERPOSE(smash_lstat, lstat);
extern "C" int smash_lstat(const char* path, struct stat* st) {
    SG_GUARD(sg_nr_lstat, path, st);
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<lstat_fn>(smash_interpose_smash_lstat.original)(path, st); },
        st, sizeof(struct stat));
}

extern "C" int smash_fstatat(int dirfd, const char* path, struct stat* st, int flags);
SMASH_INTERPOSE(smash_fstatat, fstatat);
extern "C" int smash_fstatat(int dirfd, const char* path, struct stat* st, int flags) {
    SG_GUARD(sg_nr_fstatat, dirfd, path, st, flags);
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
    SG_GUARD(sg_nr_readlink, path, buf, bufsize);
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<readlink_fn>(smash_interpose_smash_readlink.original)(path, buf, bufsize); },
        buf, bufsize);
}

extern "C" ssize_t smash_readlinkat(int dirfd, const char* path, char* buf, size_t bufsize);
SMASH_INTERPOSE(smash_readlinkat, readlinkat);
extern "C" ssize_t smash_readlinkat(int dirfd, const char* path, char* buf, size_t bufsize) {
    SG_GUARD(sg_nr_readlinkat, dirfd, path, buf, bufsize);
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
    SG_GUARD(sg_nr_preadv, fd, iov, iovcnt, offset);
    return smash::vm::retryWithIovec(
        [&] { return reinterpret_cast<preadv_fn>(smash_interpose_smash_preadv.original)(fd, iov, iovcnt, offset); },
        iov, iovcnt);
}

extern "C" ssize_t smash_pwritev(int fd, const struct iovec* iov, int iovcnt, off_t offset);
SMASH_INTERPOSE(smash_pwritev, pwritev);
extern "C" ssize_t smash_pwritev(int fd, const struct iovec* iov, int iovcnt, off_t offset) {
    SG_GUARD(sg_nr_pwritev, fd, iov, iovcnt, offset);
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
    SG_GUARD(sg_nr_getattrlist, path, alist, attrBuf, attrBufSize, options);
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
    SG_GUARD(sg_nr_getattrlistbulk, dirfd, alist, attrBuf, attrBufSize, options);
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
    SG_GUARD(sg_nr_waitid, idtype, id, info, options);
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<waitid_fn>(smash_interpose_smash_waitid.original)(idtype, id, info, options); },
        info, sizeof(siginfo_t));
}

extern "C" pid_t smash_wait4(pid_t pid, int* wstatus, int options, struct rusage* rusage);
SMASH_INTERPOSE(smash_wait4, wait4);
extern "C" pid_t smash_wait4(pid_t pid, int* wstatus, int options, struct rusage* rusage) {
    SG_GUARD(sg_nr_wait4, pid, wstatus, options, rusage);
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
    SG_GUARD(-1L, path, st);
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<statvfs_fn>(smash_interpose_smash_statvfs.original)(path, st); },
        st, sizeof(struct statvfs));
}

extern "C" int smash_fstatvfs(int fd, struct statvfs* st);
SMASH_INTERPOSE(smash_fstatvfs, fstatvfs);
extern "C" int smash_fstatvfs(int fd, struct statvfs* st) {
    SG_GUARD(-1L, fd, st);
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<fstatvfs_fn>(smash_interpose_smash_fstatvfs.original)(fd, st); },
        st, sizeof(struct statvfs));
}

extern "C" int smash_getrusage(int who, struct rusage* usage);
SMASH_INTERPOSE(smash_getrusage, getrusage);
extern "C" int smash_getrusage(int who, struct rusage* usage) {
    SG_GUARD(sg_nr_getrusage, who, usage);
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
    SG_GUARD(sg_nr_read, fd, buf, count);
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<read_fn>(smash_interpose_smash_read.original)(fd, buf, count); },
        buf, count);
}

extern "C" ssize_t smash_write(int fd, const void* buf, size_t count);
SMASH_INTERPOSE(smash_write, write);
extern "C" ssize_t smash_write(int fd, const void* buf, size_t count) {
    SG_GUARD(sg_nr_write, fd, buf, count);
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
    SG_GUARD(sg_nr_pread, fd, buf, count, offset);
    return smash::vm::retryWith1Buf(
        [&] { return reinterpret_cast<pread_fn>(smash_interpose_smash_pread.original)(fd, buf, count, offset); },
        buf, count);
}

extern "C" ssize_t smash_pwrite(int fd, const void* buf, size_t count, off_t offset);
SMASH_INTERPOSE(smash_pwrite, pwrite);
extern "C" ssize_t smash_pwrite(int fd, const void* buf, size_t count, off_t offset) {
    SG_GUARD(sg_nr_pwrite, fd, buf, count, offset);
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
    SG_GUARD(sg_nr_readv, fd, iov, iovcnt);
    return smash::vm::retryWithIovec(
        [&] { return reinterpret_cast<readv_fn>(smash_interpose_smash_readv.original)(fd, iov, iovcnt); },
        iov, iovcnt);
}

extern "C" ssize_t smash_writev(int fd, const struct iovec* iov, int iovcnt);
SMASH_INTERPOSE(smash_writev, writev);
extern "C" ssize_t smash_writev(int fd, const struct iovec* iov, int iovcnt) {
    SG_GUARD(sg_nr_writev, fd, iov, iovcnt);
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

// sigaction: two rules for SIGSEGV/SIGBUS. (1) Never let a handler's sa_mask
// block them (a handler that touches a compressed page would be killed);
// SMASH_SIGACTION_MASK=0 keeps the mask as given (negative test only).
// (2) An application's SIGSEGV/SIGBUS handler is chained to, not installed,
// and the application never sees smash's handler as the old one
// (FaultHandler::appSigaction). Same as the Linux wrapper. libSystem's
// signal() and sigset() do not call through this interposer (measured on
// macOS 26); they install an empty sa_mask, and ensureInstalled() takes such
// a handler back as before, the chain-cycle breaker covering it.
using sigaction_fn = int(*)(int, const struct sigaction*, struct sigaction*);
extern "C" int smash_sigaction(int sig, const struct sigaction* act, struct sigaction* old);
SMASH_INTERPOSE(smash_sigaction, sigaction);
extern "C" int smash_sigaction(int sig, const struct sigaction* act, struct sigaction* old) {
    static const bool on = [] {
        const char* e = getenv("SMASH_SIGACTION_MASK");
        return !(e && e[0] == '0');
    }();
    struct sigaction copy;
    if (on && act && (sigismember(&act->sa_mask, SIGSEGV) || sigismember(&act->sa_mask, SIGBUS))) {
        copy = *act;
        sigdelset(&copy.sa_mask, SIGSEGV);
        sigdelset(&copy.sa_mask, SIGBUS);
        act = &copy;
    }
    if (smash::vm::FaultHandler::appSigaction(sig, act, old)) return 0;
    return reinterpret_cast<sigaction_fn>(smash_interpose_smash_sigaction.original)(sig, act, old);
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
    return smash::sigaltstackPinned(
        ss, old, reinterpret_cast<sigaltstack_fn>(smash_interpose_smash_sigaltstack.original));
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

// minherit: anything but VM_INHERIT_COPY changes what a fork child sees —
// VM_INHERIT_SHARE shares the pages (a parent blob goes stale when the child
// writes, as for MAP_SHARED), VM_INHERIT_NONE leaves the child no mapping
// for its compressor to touch. Untrack (restoring) first; never re-tracked.
using minherit_fn = int(*)(void*, size_t, int);
extern "C" int smash_minherit(void* addr, size_t len, int inherit);
SMASH_INTERPOSE(smash_minherit, minherit);
extern "C" int smash_minherit(void* addr, size_t len, int inherit) {
    auto* vm = smash::g_smash_vm_region;
    if (vm && addr && len && inherit != VM_INHERIT_COPY)
        smash::ext::detachRange(vm, addr, len, smash::ext::kRestore);
    return reinterpret_cast<minherit_fn>(smash_interpose_smash_minherit.original)(addr, len, inherit);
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
    SG_GUARD(sg_nr_open, path, flags);
    int mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, int); va_end(ap); }
    SMASH_WARM(path);
    return reinterpret_cast<open_fn>(smash_interpose_smash_open.original)(path, flags, mode);
}
extern "C" int smash_openat(int fd, const char* path, int flags, ...);
SMASH_INTERPOSE(smash_openat, openat);
extern "C" int smash_openat(int fd, const char* path, int flags, ...) {
    SG_GUARD(sg_nr_openat, fd, path, flags);
    int mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, int); va_end(ap); }
    SMASH_WARM(path);
    return reinterpret_cast<openat_fn>(smash_interpose_smash_openat.original)(fd, path, flags, mode);
}
extern "C" int smash_rename(const char* a, const char* b);
SMASH_INTERPOSE(smash_rename, rename);
extern "C" int smash_rename(const char* a, const char* b) {
    SG_GUARD(-1L, a, b);
    SMASH_WARM(a); SMASH_WARM(b);
    return reinterpret_cast<path2_fn>(smash_interpose_smash_rename.original)(a, b);
}
extern "C" int smash_unlink(const char* p);
SMASH_INTERPOSE(smash_unlink, unlink);
extern "C" int smash_unlink(const char* p) {
    SG_GUARD(sg_nr_unlink, p);
    SMASH_WARM(p);
    return reinterpret_cast<path1_fn>(smash_interpose_smash_unlink.original)(p);
}
extern "C" int smash_rmdir(const char* p);
SMASH_INTERPOSE(smash_rmdir, rmdir);
extern "C" int smash_rmdir(const char* p) {
    SG_GUARD(sg_nr_rmdir, p);
    SMASH_WARM(p);
    return reinterpret_cast<path1_fn>(smash_interpose_smash_rmdir.original)(p);
}
extern "C" int smash_mkdir(const char* p, mode_t m);
SMASH_INTERPOSE(smash_mkdir, mkdir);
extern "C" int smash_mkdir(const char* p, mode_t m) {
    SG_GUARD(sg_nr_mkdir, p, m);
    SMASH_WARM(p);
    return reinterpret_cast<pathmode_fn>(smash_interpose_smash_mkdir.original)(p, m);
}
extern "C" int smash_access(const char* p, int m);
SMASH_INTERPOSE(smash_access, access);
extern "C" int smash_access(const char* p, int m) {
    SG_GUARD(sg_nr_access, p, m);
    SMASH_WARM(p);
    return reinterpret_cast<pathint_fn>(smash_interpose_smash_access.original)(p, m);
}
using fopen_fn = FILE*(*)(const char*, const char*);
extern "C" FILE* smash_fopen(const char* p, const char* m);
SMASH_INTERPOSE(smash_fopen, fopen);
extern "C" FILE* smash_fopen(const char* p, const char* m) {
    SG_GUARD(-1L, p, m);
    SMASH_WARM(p);
    return reinterpret_cast<fopen_fn>(smash_interpose_smash_fopen.original)(p, m);
}
#undef SMASH_WARM

// ── posix_spawn / posix_spawnp / execv* ──────────────────────────────────
//
// posix_spawn copies in the path, argv / envp and their strings, and the
// file-action and attribute objects. posix_spawn_file_actions_t and
// posix_spawnattr_t are pointers to malloc'd objects (smash memory): the
// file actions hold their paths inline; the attributes hold pointers to
// more malloc'd blocks (port actions, MAC extensions, coalition / persona
// info), which the kernel copies in as well -- scanned two levels deep.
// posix_spawnp, execv, execvp and execvP live in libsystem_c and call
// posix_spawn / execve inside the shared cache, where DYLD's interposition
// does not reach, so they are wrapped here too (execve itself is generated).
namespace {
void sgSpawn(smash::sysguard::Guard& g, pid_t* pid, const char* path, const posix_spawn_file_actions_t* fa,
             const posix_spawnattr_t* attr, char* const argv[], char* const envp[]) {
    if (!smash::g_smash_vm_region) return;
    const int saved = errno;
    const uint64_t a[8] = {sgU(pid), sgU(path), sgU(fa), sgU(attr), sgU(argv), sgU(envp), 0, 0};
    g.enter(sg_nr_posix_spawn, a);
    uint64_t obj = 0;
    if (fa && g.load(sgU(fa), sizeof(void*), &obj) && obj) g.scan(static_cast<uintptr_t>(obj), ~size_t{0}, 0);
    if (attr && g.load(sgU(attr), sizeof(void*), &obj) && obj) g.scan(static_cast<uintptr_t>(obj), ~size_t{0}, 2);
    errno = saved;
}
void sgExec(smash::sysguard::Guard& g, const char* path, char* const argv[], char* const envp[]) {
    if (!smash::g_smash_vm_region) return;
    const int saved = errno;
    const uint64_t a[8] = {sgU(path), sgU(argv), sgU(envp), 0, 0, 0, 0, 0};
    g.enter(sg_nr_execve, a);
    errno = saved;
}
}  // namespace

using posix_spawn_fn = int (*)(pid_t*, const char*, const posix_spawn_file_actions_t*, const posix_spawnattr_t*,
                               char* const[], char* const[]);
extern "C" int smash_posix_spawn(pid_t* pid, const char* path, const posix_spawn_file_actions_t* fa,
                                 const posix_spawnattr_t* attr, char* const argv[], char* const envp[]);
SMASH_INTERPOSE(smash_posix_spawn, posix_spawn);
extern "C" int smash_posix_spawn(pid_t* pid, const char* path, const posix_spawn_file_actions_t* fa,
                                 const posix_spawnattr_t* attr, char* const argv[], char* const envp[]) {
    smash::sysguard::Guard g;
    sgSpawn(g, pid, path, fa, attr, argv, envp);
    return reinterpret_cast<posix_spawn_fn>(smash_interpose_smash_posix_spawn.original)(pid, path, fa, attr, argv, envp);
}
extern "C" int smash_posix_spawnp(pid_t* pid, const char* file, const posix_spawn_file_actions_t* fa,
                                  const posix_spawnattr_t* attr, char* const argv[], char* const envp[]);
SMASH_INTERPOSE(smash_posix_spawnp, posix_spawnp);
extern "C" int smash_posix_spawnp(pid_t* pid, const char* file, const posix_spawn_file_actions_t* fa,
                                  const posix_spawnattr_t* attr, char* const argv[], char* const envp[]) {
    smash::sysguard::Guard g;
    sgSpawn(g, pid, file, fa, attr, argv, envp);
    return reinterpret_cast<posix_spawn_fn>(smash_interpose_smash_posix_spawnp.original)(pid, file, fa, attr, argv, envp);
}

// ioctl / fcntl: variadic, so hand-written (Apple arm64 passes variadic
// arguments on the stack; the generated wrappers are fixed-arity). The
// guard's fallback pins the argument: for ioctl, the size the command
// encodes (IOCPARM_LEN, when IOC_IN / IOC_OUT is set) plus the heap pointers
// in it; for fcntl (F_GETPATH's buffer, F_PREALLOCATE's fstore_t, ...), the
// argument to the end of its heap object.
using ioctl_fn = int (*)(int, unsigned long, ...);
using fcntl_fn = int (*)(int, int, ...);
extern "C" int smash_ioctl(int fd, unsigned long req, ...);
SMASH_INTERPOSE(smash_ioctl, ioctl);
extern "C" int smash_ioctl(int fd, unsigned long req, ...) {
    va_list ap;
    va_start(ap, req);
    void* arg = va_arg(ap, void*);
    va_end(ap);
    SG_GUARD(smash::sysguard::kDarwinIoctlNr, fd, req, arg);
    return reinterpret_cast<ioctl_fn>(smash_interpose_smash_ioctl.original)(fd, req, arg);
}
extern "C" int smash_fcntl(int fd, int cmd, ...);
SMASH_INTERPOSE(smash_fcntl, fcntl);
extern "C" int smash_fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    void* arg = va_arg(ap, void*);
    va_end(ap);
    SG_GUARD(-1L, fd, cmd, arg);
    return reinterpret_cast<fcntl_fn>(smash_interpose_smash_fcntl.original)(fd, cmd, arg);
}

using execv_fn = int (*)(const char*, char* const[]);
using execvP_fn = int (*)(const char*, const char*, char* const[]);
extern "C" int smash_execv(const char* path, char* const argv[]);
SMASH_INTERPOSE(smash_execv, execv);
extern "C" int smash_execv(const char* path, char* const argv[]) {
    smash::sysguard::Guard g;
    sgExec(g, path, argv, *_NSGetEnviron());
    return reinterpret_cast<execv_fn>(smash_interpose_smash_execv.original)(path, argv);
}
extern "C" int smash_execvp(const char* file, char* const argv[]);
SMASH_INTERPOSE(smash_execvp, execvp);
extern "C" int smash_execvp(const char* file, char* const argv[]) {
    smash::sysguard::Guard g;
    sgExec(g, file, argv, *_NSGetEnviron());
    return reinterpret_cast<execv_fn>(smash_interpose_smash_execvp.original)(file, argv);
}
extern "C" int smash_execvP(const char* file, const char* search_path, char* const argv[]);
SMASH_INTERPOSE(smash_execvP, execvP);
extern "C" int smash_execvP(const char* file, const char* search_path, char* const argv[]) {
    smash::sysguard::Guard g;
    sgExec(g, file, argv, *_NSGetEnviron());
    g.pinString(sgU(search_path));
    return reinterpret_cast<execvP_fn>(smash_interpose_smash_execvP.original)(file, search_path, argv);
}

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

using SmashRedirect = alloc8::HeapRedirect<smash::SmashHeap>;

// Lean entry points for xxmalloc / xxfree. The common case -- a small
// object served from, or returned to, this thread's cache -- is handled here
// with a single per-thread gate (g_fast_tc, published only when that is valid)
// and no call; anything else tail-calls the full SmashHeap path, which
// handles every mode, first call, refill, drain and large block exactly as
// before. Keeping the fallbacks out of line lets the fast path run without
// saving callee-saved registers.
struct SmashFastRedirect : SmashRedirect {
    [[gnu::noinline]] static void* mallocFull(size_t sz) { return SmashRedirect::malloc(sz); }
    [[gnu::noinline]] static void freeFull(void* p) { SmashRedirect::free(p); }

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
            if (ra && m.valid && m.key == key) [[likely]] {
                if (void* p = tc->allocate(sc, m.base)) [[likely]] return p;
            }
            // Measure depth from this frame on the full path too (see
            // takeArenaEntryFrame), so it fills the memo under this key.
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
    // stay in place when it still fits and is at least half used, else move
    // through the lean malloc/free. Anything else takes the full path.
    static void* realloc(void* p, size_t sz) {
        using namespace smash;
        const uintptr_t off = reinterpret_cast<uintptr_t>(p) - g_fast_span_table.base;
        if (g_fast_tc && off < g_fast_span_table.size && sz - 1 < kMaxSmallSize) [[likely]] {
            const uint16_t tag =
                g_fast_span_table.tags[off >> kPageShift].load(std::memory_order_acquire);
            if (tag & VmRegion::kPageTagSmall) [[likely]] {
                const size_t cap = classSize(static_cast<uint8_t>(tag & 63));
                if (sz <= cap && sz >= cap / 2) return p;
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
                // TAP: cold page → slow path (the bit is only ever set under
                // SMASH_AGE_ORDER=3, the default).
                if (tag & VmRegion::kPageTagCold) [[unlikely]]
                    return freeFull(p);
                if (tc->deallocate(sc, arena, p)) [[likely]] return;
            }
        }
        freeFull(p);
    }

    [[gnu::noinline]] static size_t getSizeFull(void* p) { return SmashRedirect::getSize(p); }

    // malloc_usable_size: the page tag names the size class, like free(); the
    // Span (usually a cache miss of its own) is not touched. g_fast_tc stands
    // for "the lean path is valid" here too.
    static size_t getSize(void* p) {
        using namespace smash;
        const uintptr_t off = reinterpret_cast<uintptr_t>(p) - g_fast_span_table.base;
        if (g_fast_tc && off < g_fast_span_table.size) [[likely]] {
            const uint16_t tag =
                g_fast_span_table.tags[off >> kPageShift].load(std::memory_order_acquire);
            if (tag & VmRegion::kPageTagSmall) [[likely]] return classSize(static_cast<uint8_t>(tag & 63));
        }
        return getSizeFull(p);
    }
};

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
    // Second chance for the stdio allocation-site probe (no-op if it already
    // found the sites at priority 102), before the compressor starts.
    smash::probeStdioAllocSites();
    smash::decideStdioFallback(true);
    xxthread_init();
#ifdef __APPLE__
    // Second call satisfies the macOS >= 1 guard in threadInit().
    xxthread_init();
#endif
}
#endif  // SMASH_NO_THREAD_HOOKS_BUILD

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
        void* mem = BootstrapAlloc::instance().allocate(sizeof(ThreadState), 64, "thread_state");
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

void smash::threadStateAtforkPrepare() { g_ts_free_lock.lock(); }
void smash::threadStateAtforkParent() { g_ts_free_lock.unlock(); }
void smash::threadStateAtforkChild() {
    // Only the forking thread survives; it held the lock across fork.
    g_ts_free_lock.unlock();
}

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

extern "C" {
// Linux: runs before every other library's prepare handler, with no lock held
// (src/linux_foreign_malloc.cpp).
void smash_atfork_quiesce() {
    auto* heap = SmashRedirect::getHeap();
    if (heap) heap->quiesceForFork();
}
static void smash_atfork_prepare() {
    auto* heap = SmashRedirect::getHeap();
    if (heap) heap->preparePauseForFork();
}
static void smash_atfork_parent() {
    auto* heap = SmashRedirect::getHeap();
    if (heap) heap->resumeAfterFork();
}
static void smash_atfork_child() {
    // The HeapRedirect singleton is already constructed by the time anyone is
    // forking — we accessed it on the very first malloc in the parent. Calling
    // getHeap() here doesn't allocate.
    auto* heap = SmashRedirect::getHeap();
    if (heap) heap->resetForFork();
}
}

// Exported hint for smash-friendly applications: 1 if the object at `ptr`
// sits on a page that is mostly cold (compressed, or restored from
// compressed within the last few compressor ticks), so an application that
// is touching it now (i.e. it is hot) should move it to a fresh allocation.
// Cheap (two loads). Self-limiting: once hot objects share fresh pages,
// those pages are not compressed and the hint stays 0 for them.
extern "C" __attribute__((visibility("default")))
int smash_migrate_hint(const void* ptr) {
    auto* heap = SmashRedirect::getHeap();
    return heap ? heap->migrateHint(ptr) : 0;
}

// Pre-filter for smash_migrate_hint: on success (1) *bits is a bitset with
// one bit per page of [*base, *base + *npages * 4096); a clear bit means the
// hint would return 0, so the caller may skip the call. A set bit is only a
// maybe (call the hint). The pointers stay valid for the process lifetime;
// bits are read racily (relaxed) by design. Returns 0 when unavailable.
extern "C" __attribute__((visibility("default")))
int smash_migrate_map(const uint64_t** bits, uintptr_t* base, size_t* npages) {
    auto* heap = SmashRedirect::getHeap();
    return heap && bits && base && npages ? heap->migrateMap(bits, base, npages) : 0;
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

// ── Kill switch / safety status (include/smash/smash.h) ─────────────────────
// Default visibility + version-script entries so a program running under
// LD_PRELOAD / DYLD_INSERT_LIBRARIES can dlsym them (or link against them).
#ifdef SMASH_TEST_HOOKS
// libsmash_testhooks only (tests/fork_restore_race_test.cpp).
extern "C" __attribute__((visibility("default")))
SmashTestHooks* smash_test_hooks(void) { return &smash::testHooks(); }
extern "C" __attribute__((visibility("default")))
int smash_test_page_state(const void* p) {
    auto* heap = SmashRedirect::getHeap();
    return heap ? heap->testPageState(p) : -1;
}
// tests/guard_settle_retry_test.cpp: arm the page holding p PROT_READ /
// ACTIVE_MONITORING (1: armed), and make the next n makeResidentPageWritable
// mprotects "fail" (the VMA cap; SMASH_TEST_FAIL_RESIDENT_MPROTECT, at run time).
extern "C" __attribute__((visibility("default")))
int smash_test_arm_readonly(const void* p) {
    auto* heap = SmashRedirect::getHeap();
    return heap && heap->testArmReadOnly(p) ? 1 : 0;
}
extern "C" __attribute__((visibility("default")))
void smash_test_fail_resident(long long n) {
    smash::CompressorThread::s_test_fail_resident_.store(n, std::memory_order_relaxed);
}
#endif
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

// ── Hints and statistics (include/smash/smash.h) ────────────────────────────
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

__attribute__((constructor(202)))  // After smash_start_main_thread (201)
static void smash_register_atfork() {
    pthread_atfork(smash_atfork_prepare,
                   smash_atfork_parent,
                   smash_atfork_child);
}

// High-priority destructor: runs BEFORE other destructors in
// __cxa_finalize order (lower priority number = later registration =
// runs first). Priority 101 stops the compressor threads ahead of typical
// static-storage destructors and Python's interpreter teardown, so no tick
// races that teardown. Compressed pages are not drained: the fault handler
// stays installed and serves late accesses (CompressorThread::stop()).
// SMASH_EXIT_DRAIN=1 restores the old drain, added for a SIGSEGV in
// CPython's interpreter shutdown (F139).
__attribute__((destructor(101)))
static void smash_shutdown_compressor() {
    auto* heap = SmashRedirect::getHeap();
    if (heap) heap->shutdownCompressor();
}

// Firefox replace-malloc hook (replace_init): serve mozjemalloc's callers.
#include "integrations/moz_replace_malloc.inc"
