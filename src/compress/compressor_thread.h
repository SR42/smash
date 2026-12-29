// smash/src/compress/compressor_thread.h - Background scan-and-compress loop
//
// Integrates cold page detection (access tracking) and multi-algorithm
// compression (LZ4/zstd/zstd+dict). Supports adaptive algorithm selection
// based on cold duration, per-size-class dictionary training, prefetching
// of adjacent pages on fault, and batch decommit.
//
// Parallelism: adaptive worker pool (Little's Law) processes disjoint page ranges.
// Chunk bitmap skips EMPTY pages. Per-fault-slot DCtx avoids decompress races.
// Sharded CompressStore eliminates single lock bottleneck.
#pragma once

#include "smash/config.h"
#include "compress_store.h"
#include "spill_store.h"
#include "compress_engine.h"
#include "compression_roi.h"
#include "worker_scaling.h"
#include "safety.h"               // kill switch, watchdog, refault budget
#include "retention.h"            // SMASH_RETENTION=breakeven: a page's own window
#include "../util/cgroup_monitor.h"  // SMASH_CGROUP: a container's memory limit
#include "yt_stream.h"
#include "../vm/vm_region.h"
#include "../vm/page_state.h"
#include "../vm/platform_mem.h"
#include "../core/bootstrap_alloc.h"
#include "../core/page_map.h"
#include "../core/thread_cache.h"   // g_alloc_settle_armed
#include "../util/spinlock.h"
#include "../util/relaxed.h"
#include <climits>
#include "../util/fork_locks.h"
#include "../util/fork_gate.h"       // fork() against page transitions on application threads
#include "../util/test_hooks.h"      // SMASH_TEST_HOOKS: fork/restore fault injection
#include "../util/cpu_shard.h"
#include "../util/exit_guard.h"
#include "../util/safe_printf.h"
#include "../util/thread_stack.h"
#include "../util/park.h"
#include "../util/fd_guard.h"       // the descriptors kept open stay smash's
#include "../vm/uffd_uapi.h"  // signal-handler-safe snprintf for SIGUSR2 stats

namespace smash {
// Set true when a loaded profile says external pages were hot, so the mmap/
// mach_vm interposers skip external-page tracking. Defined here as a C++17
// inline variable (single definition across all TUs) so it links in both the
// main libsmash build (smash_heap.cpp) AND the compress-only build
// (co_interpose_*.cpp), which compiles compressor_thread.h but not
// smash_heap.cpp — the latter previously left this symbol undefined on
// macOS's strict linker (Linux happened to tolerate it).
inline std::atomic<bool> g_smash_skip_external_tracking{false};
}

#include <csignal>
#include <cstdio>
#include "../vm/fault_handler.h"
#include "../vm/syscall_compat.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <pthread.h>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <dirent.h>
#include <sys/file.h>         // flock — cross-process profile-merge lock
#include <sys/resource.h>     // getrusage (SMASH_PRESSURE_LOG)
#include "../util/pressure_stats.h"
#include "../util/log_sink.h"     // output files: %p, who owns a snapshot path
#include "../util/run_stats.h"    // SMASH_REPORT / SMASH_METRICS_FILE
#if defined(__linux__)
#include <sys/uio.h>          // process_vm_readv
#include <fcntl.h>
#include <sys/resource.h>   // getrusage(RUSAGE_THREAD) for the phase-1 counters
#include <sys/stat.h>
#include <sys/mman.h>         // mmap/munmap for the spill mapping
#include <sys/vfs.h>          // statfs — reject tmpfs/ramfs spill dirs
#include <sys/syscall.h>      // SYS_membarrier
#include <sys/socket.h>       // smash-idled client
#include <sys/un.h>
#include "smash/idled_protocol.h"
#include "../vm/page_idle.h"
#include <linux/membarrier.h> // MEMBARRIER_CMD_*
#include <linux/futex.h>      // FUTEX_* for the NUMA group handshake
#include <sched.h>            // cpu_set_t, sched_getcpu
#include "../vm/node_memory.h"
#ifndef TMPFS_MAGIC
#define TMPFS_MAGIC 0x01021994
#endif
#ifndef RAMFS_MAGIC
#define RAMFS_MAGIC 0x858458f6
#endif
#endif
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>  // mach_vm_region (the kill switch's protection sweep)
#endif

#include <cstdio>
#include <lz4.h>
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>

#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>  // _mm_stream_si64, _mm_sfence
#endif

namespace smash {

// SMASH_AGE_ORDER=3 (TAP) refault probation, set by SmashHeap at init. A page
// a fault just restored is not proof of a hot page: the access may be the
// application reading an object header on its way to free(), or the page may
// be a prefetched or near-cap neighbour nobody touched. With probation the
// page restarts its cold count at the cooling threshold instead of 0, so
// placement treats it as cooling (its holes are not refilled) until a write
// or a read proves it hot again; if nothing does, it is compressed again.
inline bool g_refault_probation = false;
// SMASH_AGE_ORDER=4: publish "dense page of an aged span" in the page tag
// (VmRegion::kPageTagCold, which the lean free reads as "do not cache").
inline bool g_tag_density = false;


// ── Optional remote-core store-drain barrier ───────────────────────────────
// SMASH_PROT_READ_BARRIER=1 enables a syscall after mprotect(PROT_READ)
// (and before the snapshot memcpy) that forces all other application threads
// to drain their store buffers. Without this, an in-flight store on a remote
// core can retire after the local mprotect IPI ack but before the store buffer
// is drained, leaving the snapshot reading stale bytes — and a later
// decompress-on-fault silently reverts the writer's update.
//
// On Linux ≥ 4.14 we use membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED, …),
// which IPIs every other thread of this process and waits for them to issue
// a full barrier before returning. Cost: ~5–20 µs per call; we amortize by
// only calling once per chunked PROT_READ run. On non-Linux it's a no-op.
//
// Registration (MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED) happens lazily on
// first use; if registration or the syscall fails we fall back to a local
// __sync_synchronize and disable further attempts.
[[gnu::always_inline]]
inline bool protReadBarrierEnabled() {
    static const bool enabled = []{
        const char* v = std::getenv("SMASH_PROT_READ_BARRIER");
        return v && v[0] == '1';
    }();
    return enabled;
}

// Drain remote-core store buffers so any in-flight store from a writer
// thread is forced to retire (or fault, if its target page is already
// PROT_NONE). Used between mprotect(PROT_NONE) and madvise(DONTNEED) to
// close the post-snapshot TLB-lag store-loss window. This is correctness,
// not perf — the syscall is mandatory under FixAv. Linux only; macOS
// fallback is a local fence (incomplete; see project notes).
inline void membarrierSyncCore() {
#if defined(__linux__) && defined(SYS_membarrier)
    static std::atomic<int> state{0};  // 0=unknown, 1=ok, -1=disabled
    int s = state.load(std::memory_order_relaxed);
    if (s < 0) { __sync_synchronize(); return; }
    if (s == 0) {
        long r = syscall(SYS_membarrier,
                         MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0);
        if (r != 0) {
            state.store(-1, std::memory_order_relaxed);
            __sync_synchronize();
            return;
        }
        state.store(1, std::memory_order_relaxed);
    }
    long r = syscall(SYS_membarrier,
                     MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0);
    if (r != 0) {
        state.store(-1, std::memory_order_relaxed);
        __sync_synchronize();
    }
#else
    __sync_synchronize();
#endif
}

inline void protReadBarrier() {
    // Env-gated wrapper around the unconditional core. SMASH_PROT_READ_BARRIER
    // controls only whether protect-read sites pay the syscall; FixAv's
    // mprotect(PROT_NONE)→madvise sequence calls membarrierSyncCore directly
    // because that one is correctness-mandatory, not opt-in.
    if (!protReadBarrierEnabled()) return;
    membarrierSyncCore();
}

// FixAv: verify-then-flip ordering — snapshot under PROT_READ → compress →
// snapshot-verify → state=COMPRESSED → mprotect(PROT_NONE) → membarrier →
// madvise(DONTNEED). Setting PROT_NONE before madvise prevents readers from
// observing a DROPPED+RO page (kernel zero-faults). Membarrier drains
// in-flight stores; those that retire after PROT_NONE fault visibly and the
// fault handler decompresses. Snapshot-verify (always-on under FixAv) closes
// the residual writer race where a store retires inside the snapshot window.
// SMASH_FIXAV=1 enables the new ordering and the unconditional verify; off
// keeps legacy behavior so we can validate before flipping the default.
[[gnu::always_inline]]
inline bool fixavEnabled() {
    static const bool enabled = []{
        const char* v = std::getenv("SMASH_FIXAV");
        if (v) return v[0] != '0';
        // Default ON. Soft-dirty prevents compressing recently-written pages
        // but cannot close the micro-race where a write lands DURING the
        // snapshot memcpy (same tick, between the per-page lock acquire and
        // the memcpy completion). The post-snapshot verify is the only
        // defense: re-read the page and abort if it differs from the snapshot.
        // Cost: one extra memcpy + memcmp per compressed page (~2 us/page on
        // modern CPUs — negligible vs zstd compression at ~10 us/page).
        return true;
    }();
    return enabled;
}

// Deferred madvise: decouple mprotect(PROT_NONE) from madvise(DONTNEED) by
// a temporal gap. mprotect runs immediately to give us fault-driven
// decompression; madvise is queued and only runs once the page has stayed
// quiescent (no fault) for kDeferredMadviseTicks ticks. Closes the residual
// SMASH_COLD_TIMEOUT_SEC=1 corruption where in-flight loads from a stale
// TLB observed a (PROT_*, DROPPED) page and saw kernel-zero-faulted bytes.
[[gnu::always_inline]]
inline bool deferMadviseEnabled() {
    // Default ON: 9/9 PASS at SMASH_COLD_TIMEOUT_SEC ∈ {1,5,10} on
    // test7_full closes the residual mprotect→madvise corruption surface
    // (in-flight loads with stale TLB observing DROPPED pages). Set
    // SMASH_DEFER_MADVISE=0 to revert to the legacy immediate-madvise path
    // for diagnostic comparison.
    static const bool enabled = []{
        const char* v = std::getenv("SMASH_DEFER_MADVISE");
        if (v) return v[0] == '1';
        return true;
    }();
    return enabled;
}

// SMASH_PROFILE_THRASH_BACKOFF (default OFF): when a persisted profile records
// that an (arena, size_class) bucket thrashed last run (high compress→
// decompress churn), phase2 multiplies that bucket's cold floor so its pages
// must stay quiescent much longer before becoming eligible again.
//
// MEASURED NET-NEGATIVE on neuron-cc test7_full (2026-06-05): enabling it made
// the compile *slower* (950s vs 721s control, +32%) and slightly *increased*
// churn (23.5% vs 22.9%). Deferring compression keeps thrashy pages ACTIVE
// longer, so the per-tick scan visits more uncompressed pages every tick and a
// large wave compresses at once when the inflated floor is finally crossed —
// the opposite of the intended effect. Kept as an opt-in knob (=1) to document
// the negative result and allow re-testing on other workloads; default OFF.
inline bool profileThrashBackoffEnabled() {
    static const bool enabled = []{
        const char* v = std::getenv("SMASH_PROFILE_THRASH_BACKOFF");
        return v && v[0] == '1';
    }();
    return enabled;
}

inline uint32_t deferMadviseTicks() {
    static const uint32_t ticks = []() -> uint32_t {
        const char* v = std::getenv("SMASH_DEFER_MADVISE_TICKS");
        if (v) {
            int n = std::atoi(v);
            if (n > 0 && n < 100000) return static_cast<uint32_t>(n);
        }
        // REGRESSION FIX (2026-06-06): the old default of 50 was documented as
        // "~500ms at 10ms tick rate" — but the compressor tick interval is
        // kCompressIntervalMs = 1000ms, so 50 ticks = 50 SECONDS. That meant a
        // just-compressed page's physical backing was not dropped for 50s.
        // Any workload whose cooling window is shorter than 50s therefore saw
        // ZERO RSS reduction (pages COMPRESSED but still resident), making
        // smash look strictly worse than the baseline allocators. Bisected to
        // 823515f, which introduced the deferred-madvise sweep with this
        // mismatched constant. The deferral exists to close a TLB-lag
        // corruption window (a few ticks is ample); 2 ticks (~2s) keeps that
        // safety margin while letting reclaim actually happen within a normal
        // cooling phase. Override with SMASH_DEFER_MADVISE_TICKS.
        return 2;  // ~2s at the 1s compressor tick rate
    }();
    return ticks;
}

// Force-initialize all function-local statics that call getenv().
// Must be called before the fault handler is installed (i.e., during
// CompressorThread::init()). Without this, a first-time call on the
// compressor thread that happens to fault → signal handler → the lazy
// static init calls getenv() → getenv traverses environ on a page
// that smash compressed (PROT_NONE) → recursive SIGSEGV → crash.
// Diagnosed from Redis crash: 1M-key fill, compressor thread faults
// during memcpy of a freed page, signal handler chains to default,
// but the lazy static in the handler's callee hadn't initialized yet.
inline void warmupEnvStatics() {
    (void)protReadBarrierEnabled();
    (void)fixavEnabled();
    (void)deferMadviseEnabled();
    (void)profileThrashBackoffEnabled();
    (void)deferMadviseTicks();
    (void)isDeferredReclaimMode();
    (void)getDeferredReclaimDelay();
    (void)getColdTicks();
    (void)getSmashMode();
    (void)isObserveMode();
    (void)isLargeOnlyMode();
    (void)vm::noDecommitEnabled();
    (void)vm::madvMode();
}

// The page (index + 1, 0 for none) a compressor worker is copying directly
// for its snapshot. A direct read of an ACTIVE page that an earlier reclaim
// left PROT_NONE faults on the worker, which holds the page's lock; the
// handler, seeing both, makes the page PROT_RW and lets the read run instead
// of treating the fault as the state-machine error it would otherwise be.
//
// volatile: the only reader is the signal handler, which the compiler does
// not see. To it, the store before the read and the store of 0 after are
// two stores with nothing between that could read the variable, and the
// first is dead. Around a memcpy from an address it knows nothing about it
// kept the store; around a call it could see through (readsAsZero) it
// removed it, and the worker's fault was fatal.
inline __attribute__((tls_model("initial-exec"))) constinit thread_local volatile size_t t_snapshot_page_plus1 = 0;

// A faulting thread that cannot make its page accessible at vm.max_map_count
// (CompressorThread::capStall): when its retries started (CLOCK_MONOTONIC
// ms | 1, 0 = not stalled) and how many it has made.
inline __attribute__((tls_model("initial-exec"))) constinit thread_local uint64_t t_cap_stall_since_ms = 0;
inline __attribute__((tls_model("initial-exec"))) constinit thread_local uint32_t t_cap_stall_n = 0;

// Why a page of the arena is held (CompressorThread::holdRange): one bit
// for each rule the application can put it under, so that taking one back
// leaves the others.
namespace hold {
inline constexpr uint8_t kPin = 1;         // io_uring fixed buffer: until the page is freed
inline constexpr uint8_t kWipeOnFork = 2;  // MADV_WIPEONFORK, until MADV_KEEPONFORK
inline constexpr uint8_t kDontFork = 4;    // MADV_DONTFORK, until MADV_DOFORK
inline constexpr uint8_t kGuard = 8;       // MADV_GUARD_INSTALL, until MADV_GUARD_REMOVE
inline constexpr uint8_t kUffd = 16;       // UFFDIO_REGISTER, until UFFDIO_UNREGISTER
inline constexpr uint8_t kStdio = 32;      // a stream's buffer (setvbuf), until the stream lets it go
// The word a page's hold is kept in: the reasons above in its low byte,
// then how many threads are blocked on a pthread or semaphore object on
// the page (pinWaitPage, 15 bits), the mark of a finished settle, and in
// the top byte the fork generation that count was taken in.
inline constexpr uint32_t kReasons = 0x3f;
// Above the reasons, the ticks an allocation's hold has left
// (settleAllocPage): Phase 1 takes one a tick.
inline constexpr uint32_t kAllocOne = 0x40;
inline constexpr uint32_t kAllocMask = 0xc0;
inline constexpr uint32_t kLow = kReasons | kAllocMask;   // all but the waiters and their generation
inline constexpr uint32_t kWaitOne = 1u << 8;
inline constexpr uint32_t kWaitMask = 0x7fffu << 8;
// "A settle has finished under this hold": set by settleAllocPage once the
// page is writable, in the exchange that finds two ticks or more left, and
// taken away by Phase 1 with the tick that leaves fewer. So the bit says
// that the page was made writable under a hold that has not lapsed since
// and will not before the next tick is over, which is all the hand-out
// asks (allocHeld). A hold alone does not say it: another thread's settle
// may be in the middle of bringing the page back.
inline constexpr uint32_t kSettled = 1u << 23;
inline constexpr bool allocHeld(uint32_t w) { return (w & kSettled) != 0; }
inline constexpr unsigned kGenShift = 24;
}  // namespace hold

class CompressorThread {
    // ── Shared state ──────────────────────────────────────────────────────
    VmRegion* vm_ = nullptr;
    PageStateTable* states_ = nullptr;
    PageLockTable* locks_ = nullptr;
    CompressStore* store_ = nullptr;
    CompressEngine* engine_ = nullptr;      // shared: dict training, dict lookup

    // File-backed spill for very-cold blobs (SMASH_SPILL). When ready, very-cold
    // deep-tier blobs are stored here (clean, kernel-evictable page cache)
    // instead of anonymous RAM. Lazily set up on first very-cold store; all
    // null/!ready means the feature is off and behavior is byte-identical.
    SpillStore spill_;
    int spill_fd_ = -1;                 // unlinked spill file
    void* spill_map_ = nullptr;         // MAP_SHARED mapping base
    size_t spill_map_size_ = 0;         // mapping size
    SpillStore::Region* spill_meta_ = nullptr;  // out-of-band region metadata (bootstrap)
    bool spill_init_done_ = false;      // one-shot setup attempted (success or give-up)
    std::atomic<size_t> spilled_count_{0};  // live kTierSpilled pages (fork fast-path guard)
    PageMap* page_map_ = nullptr;
    vm::FaultHandler* fault_handler_ = nullptr;

    // Optional pre-tick callback (e.g., for VM region scanning in compress-only mode)
    using PreTickFn = void(*)(void*);
    PreTickFn pre_tick_fn_ = nullptr;
    void* pre_tick_ctx_ = nullptr;

    // Optional callback invoked once per successful page compression.
    // Used by SmashHeap to drive the A3 cold-arena feedback loop:
    // arena_id and size_class identify the originating slab.
    using CompressedFn = void(*)(size_t page_idx, uint8_t arena_id,
                                 uint8_t sc, void* ctx);
    CompressedFn compressed_fn_ = nullptr;
    void* compressed_ctx_ = nullptr;

    // Decompressed-page hook (COMPRESSED → ACTIVE on fault).  A "re-warm"
    // is direct evidence the (arena, sc) bucket is hot for this page; the
    // heap uses it to drive adaptive under-packing.
    using DecompressedFn = void(*)(size_t page_idx, uint8_t arena_id,
                                   uint8_t sc, void* ctx);
    DecompressedFn decompressed_fn_ = nullptr;
    void* decompressed_ctx_ = nullptr;

    // Tier-upgrade telemetry: cumulative counts since process start.
    // tier_upgrade_attempts_: every page eligible for upgrade we visited.
    // tier_upgrade_success_:  upgrade actually wrote a smaller blob.
    std::atomic<uint64_t> tier_upgrade_attempts_{0};
    std::atomic<uint64_t> tier_upgrade_success_{0};

    // SMASH_SNAPSHOT_VERIFY telemetry. Counts of page snapshots that were
    // re-read after the snapshot memcpy. *_fails_ increments when the
    // re-read differs from the snapshot — a store retired in our window
    // and we abandoned the attempt. *_passes_ increments when the re-read
    // matches and we proceed.
    std::atomic<uint64_t> snapshot_verify_fails_{0};
    std::atomic<uint64_t> snapshot_verify_passes_{0};

    // Pages found entirely zero at compress time and stored as the no-blob
    // sentinel (data=nullptr, algo=NONE) instead of a CompressStore slot.
    std::atomic<uint64_t> zero_pages_{0};

    // Per-page metadata (allocated from bootstrap, indexed by VmRegion page index)
    CompressedPageInfo* compressed_ = nullptr;
    std::atomic<bool>* accessed_ = nullptr;
    Relaxed<uint8_t>* cold_count_ = nullptr;
    void* eff_aggs_ = nullptr;   // recomputeMarginalEfficiency's scratch (coordinator only)

    // ── Migration hints (smash_migrate_hint; from upstream #100) ─────────
    // An application that is touching an object may ask whether the object
    // sits on a page that is mostly cold: compressed, or restored within the
    // last few ticks (the object is then a hot passenger on a cold page) and
    // worth moving to a fresh allocation. Once hot objects share fresh pages
    // those pages are not compressed and the hint stays 0 for them.
    //
    // Off until asked for. Upstream keeps the marks and the bit set for
    // every process on every tick; here nothing is touched until the first
    // smash_migrate_hint / smash_migrate_map call (or a probe percentage)
    // switches it on, and the first tick after that builds the bit set.
    std::atomic<bool> mig_on_{false};
    // smash_hint_cold / smash_hint_hot: one byte per page, set by the
    // application's thread and taken by the page's next Phase 1 scan
    // (hintRange); until then a hot mark also keeps the page from being
    // claimed for compression. Zero pages nobody reads until the first hint
    // (hint_on_).
    static constexpr uint8_t kHintCold = 1, kHintHot = 2;
    uint8_t* hint_cold_ = nullptr;
    std::atomic<bool> hint_on_{false};
    // Pages of the arena the application has put under a rule of the
    // kernel's that a compressed page breaks (holdRange; the bits are
    // hold::k*). Never compressed while a bit is set; cleared when the page
    // is freed. Zero pages nobody reads until the first hold (hold_on_).
    // Above the bits, the count of threads waiting on the page (wait pins,
    // pinWaitPage): held like any other while the count is this process's.
    uint32_t* hold_ = nullptr;
    uint32_t hold_gen_ = 0;             // 0..255, one more in a fork child
    std::atomic<bool> hold_on_{false};
    void (*test_snapshot_gap_)(void*, size_t) = nullptr;   // setTestSnapshotGap
    void* test_snapshot_gap_arg_ = nullptr;
    // A reason bit has been set (holdRange): what a free looks at. Not
    // hold_on_, which the first thread to wait on a heap object sets in
    // most programs with threads, and a free has nothing to do for a count.
    std::atomic<bool> hold_bits_on_{false};
    std::atomic<size_t> held_pages_{0};
    bool waitPinnedWord(uint32_t w) const {
        return (w & hold::kWaitMask) != 0 && (w >> hold::kGenShift) == hold_gen_;
    }
    // Is page i held (a reason bit, or a waiter of this process)? Callers
    // have looked at hold_on_.
    bool held(size_t i) const {
        const uint32_t w = __atomic_load_n(&hold_[i], __ATOMIC_RELAXED);
        return w != 0 && ((w & hold::kLow) != 0 || waitPinnedWord(w));
    }
    // Must page i stay writable, not only uncompressed? The kernel writes
    // to it through the program's mapping with nothing of smash's in
    // between: a blocked thread's futex word (a waiter's pin), a block
    // malloc has just handed out (an allocation's hold), or a
    // stream's buffer that glibc's own read() fills (hold::kStdio). A page
    // held for another reason may be watched PROT_READ: a store by the
    // program is a fault the handler answers. What Phase 3 and the
    // snapshot's protection look at; before kStdio it was the waiters
    // alone, and a held setvbuf buffer under the PROT_READ watch still
    // failed a blocked getline with EFAULT (test_stdio_blocked_read_protread).
    bool keptWritable(size_t i) const {
        const uint32_t w = __atomic_load_n(&hold_[i], __ATOMIC_RELAXED);
        return w != 0 && ((w & (hold::kStdio | hold::kAllocMask)) != 0 || waitPinnedWord(w));
    }
    // Ticks left in which page i counts as just restored (set by a restore,
    // counted down by Phase 1). SMASH_RESTORE_MARK_TICKS, default 3; read in
    // init(), since it is used on the fault path.
    Relaxed<uint8_t>* restore_mark_ = nullptr;
    uint8_t restore_mark_ticks_ = 3;
    // Hints granted for page i since its last restore. A page whose objects
    // are all being read (a scan) is hot, not a cold page with hot
    // passengers: past `cap` grants the page gives no more.
    Relaxed<uint8_t>* migrate_count_ = nullptr;
    // Pre-filter, one bit per page: set while the page may grant a hint
    // (compressing, compressed, shadow, or its restore mark open). Kept by
    // Phase 1 page by page, and set at once by a restore. Upstream clears a
    // range's words and sets them again; here a node group's thread may
    // have walked some of those pages already, and a store of zeros over a
    // set that is all zero would make every page of it the process's own.
    std::atomic<uint64_t>* mig_bits_ = nullptr;
    void migBitPut(size_t i, bool on) {
        std::atomic<uint64_t>& w = mig_bits_[i >> 6];
        const uint64_t bit = 1ULL << (i & 63);
        const bool is = (w.load(std::memory_order_relaxed) & bit) != 0;
        if (is == on) return;
        if (on) w.fetch_or(bit, std::memory_order_relaxed);
        else w.fetch_and(~bit, std::memory_order_relaxed);
    }
    // A restore of page i (fault, prefetch, near the VMA cap, a unit): its
    // migration window opens. Page lock held.
    void noteRestored(size_t i) {
        if (!mig_on_.load(std::memory_order_relaxed)) return;
        restore_mark_[i] = restore_mark_ticks_;
        migrate_count_[i] = 0;
        if (probed_) probed_[i] = 0;
        migBitPut(i, true);
    }
    // Probing (SMASH_MIGRATE_PROBE_PCT, default 0 = off). A page with a few
    // hot objects among many cold ones never goes cold, is never compressed,
    // and so never grants a hint. Each tick the window is opened on a
    // rotating share of the resident pages without compressing them: hot
    // objects the application reads in the window move off, cold ones stay.
    // A page that gives up its whole cap is dense with hot objects (a
    // migration's destination, say) and backs off exponentially.
    unsigned probe_pct_ = 0;
    size_t probe_cursor_ = 0;
    uint8_t* probe_level_ = nullptr;
    uint8_t* probe_skip_ = nullptr;
    Relaxed<uint8_t>* probed_ = nullptr;
    void probeMigration() {
        if (probe_pct_ == 0 || !mig_on_.load(std::memory_order_relaxed)) return;
        const size_t committed = vm_->committedPages();
        if (committed == 0) return;
        size_t budget = committed * probe_pct_ / 100;
        if (budget < 64) budget = 64;
        size_t scanned = 0, opened = 0;
        while (scanned < committed && opened < budget) {
            if (probe_cursor_ >= committed) probe_cursor_ = 0;
            const size_t i = probe_cursor_++;
            ++scanned;
            const PageState st = states_->get(i);
            if (st != PageState::ACTIVE && st != PageState::ACTIVE_MONITORING) continue;
            if (restore_mark_[i]) continue;
            if (probe_skip_[i]) { --probe_skip_[i]; continue; }
            restore_mark_[i] = restore_mark_ticks_;
            migBitPut(i, true);
            migrate_count_[i] = 0;
            probed_[i] = 1;
            ++opened;
        }
    }
    // Page i's cap is reached.
    void probeCapHit(size_t i) {
        if (!probed_ || !probed_[i]) return;
        probed_[i] = 0;
        if (probe_level_[i] < 6) ++probe_level_[i];
        probe_skip_[i] = static_cast<uint8_t>((1u << probe_level_[i]) - 1);
    }
    // NUMA bookkeeping, one byte per page. page_node_ is a hint: the node the
    // page was last seen on (0 = unknown, node+1 otherwise), used only to pick
    // a compressor group, so a stale value costs locality and never
    // correctness. blob_node_ records which store actually holds the page's
    // blob, because an ordinary heap page migrates — a restored page lands on
    // the faulting thread's node — and a release must still find the store
    // that took the blob.
    Relaxed<uint8_t>* page_node_ = nullptr;
    Relaxed<uint8_t>* blob_node_ = nullptr;

    // Per-page tier marker for tiered recompression.  0 = no blob (page in
    // ACTIVE/COMPRESSING/etc.), 1 = fast-tier blob (LZ4 or zstd-1, eligible
    // for upgrade), 2 = deep-tier blob (zstd-9 or ZSTD_DICT, terminal).
    // Set when compressPage / recompressPage publishes a blob; checked in
    // phase2 to find upgrade candidates without re-running compression.
    enum TierLevel : uint8_t {
        kTierNone = 0,
        kTierFast = 1,
        kTierDeep = 2,
        // Tried upgrading from fast to deep tier but the result wasn't
        // ≥20% smaller. Phase 2 skips these in subsequent ticks so we
        // don't redo the (decompress-then-recompress) work every tick
        // for zero benefit. On long compiles (test7_full ~6 min, where
        // very_cold_ticks=60 fires multiple times per page) this saves
        // serious wall time.
        kTierFastTried = 3,
        // Blob lives in the file-backed SpillStore (SMASH_SPILL): a very-cold
        // deep-tier blob whose bytes were moved out of anonymous RAM into the
        // spill file so the kernel can evict them as clean page cache.
        // compressed_[i].data still points at the bytes (into the spill mmap),
        // so decompress is unchanged; only the RELEASE path dispatches on this.
        kTierSpilled = 4,
    };
    Relaxed<uint8_t>* page_tier_ = nullptr;
    // Per-page recompression count: bumped on every COMPRESSED → ACTIVE
    // fault, decayed in phase1Range when the page settles cold.  phase2Range
    // raises the effective cold-tick floor by 2^min(rc + bucket_bias, kMaxBackoffShift).
    // Saturating uint8_t.
    Relaxed<uint8_t>* recompress_count_ = nullptr;

    // Ticks a COMPRESSED page has stayed compressed this time, counted by
    // phase1Range (to 255) and reset there whenever it sees the page
    // uncompressed (it always does between a restore and the next
    // compression: only Phase 1 advances the cold count Phase 2 needs). On
    // reaching kRcDecayColdTicks the page counts as "stayed" for its bucket
    // -- see noteBucketOutcome.
    Relaxed<uint8_t>* settle_ticks_ = nullptr;

    // What counts as coming back (the idea from upstream #154; the window
    // and where it applies are this branch's). A page that comes back backs
    // off, itself (recompress_count_) and through its bucket
    // (noteBucketOutcome), only if it had been compressed for fewer than
    // thrash_window_ ticks. One that stayed compressed for the window was
    // cold and has been touched; compressing it paid, and it will again. It
    // used to count whatever the stay: 256 MiB read in order every 30 s at
    // the default floor of 10 s were compressed in every other cycle
    // (186 MB resident on average between the scans) where it is every
    // cycle now (131 MB), for 0.17 s more of each scan.
    //
    // The window is kRcDecayColdTicks, the stay after which a page counts
    // as kept for its bucket, so a page is kept or come back and no longer
    // both. SMASH_THRASH_WINDOW_TICKS=N sets it; 0 = every come-back counts.
    // Upstream's window is the cold floor, which at a floor of 2 s takes 2 s
    // of compression for paid: 256 MiB scanned every 6 s were then
    // compressed again every other cycle (scans 3.79 s against 3.37, 266 000
    // compressions against 200 000). And upstream exempts a fault that
    // joins a prefetch stream, which this branch does not: there every
    // cycle recompressed everything (5.57 s, 532 000). See
    // agents/performance.md, "What counts as coming back".
    uint32_t thrash_window_ = kRcDecayColdTicks;

    // SMASH_RETENTION=breakeven (from upstream #194; src/compress/retention.h):
    // a page's window is its bucket's break-even gap, the stay below which
    // compressing the page cost more CPU than the memory was worth at the
    // price given (SMASH_RETENTION_PRICE), stamped on the page when it is
    // compressed (be_win_, ticks; 0: its bucket had none yet, so the shared
    // window). Never shorter than the shared window unless
    // SMASH_RETENTION_WMIN_SEC says so. Off unless set: be_win_ is null and
    // nothing here runs.
    //
    // This branch's, where upstream changes the classification alone: the
    // stamped window is also the stay after which the page counts as kept
    // for its bucket, and from which its back-off decays (keptAfter), so a
    // page is still kept or come back and not both. With both left at
    // kRcDecayColdTicks, a page that came back after 12 ticks of a 20-tick
    // window had counted as kept and earned its back-off back at 8: it
    // never waited longer than twice the floor
    // (test_retention_breakeven, the second come-back).
    // (The state is at the end of the class, be_*: see there.)
    static constexpr uint32_t kBeRecomputeTicks = 16;   // upstream's kBucketThrashHalfLifeTicks

    // A shared window of 0 (every come-back counts) overrides the stamps.
    uint32_t pageThrashWindow(size_t i) const {
        if (be_win_ && thrash_window_) [[unlikely]] {
            const uint32_t w = be_win_[i];
            if (w) return w;
        }
        return thrash_window_;
    }
    bool cameBackSoon(size_t i) const {
        const uint32_t w = pageThrashWindow(i);
        return w == 0 || settle_ticks_[i] < w;
    }
    // The stay after which a compressed page counts as kept.
    uint32_t keptAfter(size_t i) const {
        if (be_win_ && thrash_window_) [[unlikely]] {
            const uint32_t w = be_win_[i];
            if (w > static_cast<uint32_t>(kRcDecayColdTicks)) return w;
        }
        return static_cast<uint32_t>(kRcDecayColdTicks);
    }
    // compressPage, under the page's lock: the page takes its bucket's
    // window, and the bucket this compression's saving and codec time.
    // bidx: the bucket, kBeNoBucket, or SIZE_MAX for a zero page (no codec
    // run and no blob, nothing to measure: it takes the pooled window).
    void stampBreakEvenWindow(size_t page_idx, size_t bidx, size_t saved, uint32_t codec_us) {
        uint8_t w = 0;
        if (bidx < kBeSlots) {
            w = be_bucket_win_[bidx];
            be_n_[bidx].fetch_add(1, std::memory_order_relaxed);
            be_saved_kb_[bidx].fetch_add(static_cast<uint32_t>((saved + 512) >> 10),
                                         std::memory_order_relaxed);
            be_codec_us_[bidx].fetch_add(codec_us, std::memory_order_relaxed);
        }
        if (!w) w = static_cast<uint8_t>(be_global_win_.load(std::memory_order_relaxed));
        be_win_[page_idx] = w;
        if (w) be_stamped_.fetch_add(1, std::memory_order_relaxed);
    }
    // The coordinator, every kBeRecomputeTicks: each bucket's window from
    // what its recent compressions saved and cost. What a page's way back
    // costs is the handler's time for faults on compressed pages (pc_.ft_*:
    // from entry to return, lock wait and prefetch included; not a second
    // measurement) over the pages those faults restored, the prefetched
    // ones too. Per fault, as upstream has it, a scan that restores ten
    // pages a fault read as 118 us a page, and the window at the default
    // price was 67 ticks where the same pages faulting one by one give 16.
    void recomputeBreakEvenWindows() {
        const uint64_t fns = pc_.ft_ns[kFaultCompressed].load(std::memory_order_relaxed);
        const uint64_t fn = pc_.ft_count[kFaultCompressed].load(std::memory_order_relaxed) +
                            pc_.pf_pages.load(std::memory_order_relaxed);
        if (fn < be_restored_last_ || fns < be_fault_ns_last_) {
            // A fork child's counters start again (runStatsResetForFork).
            be_restored_last_ = fn;
            be_fault_ns_last_ = fns;
        } else if (fn > be_restored_last_ + 64) {
            const double us = static_cast<double>(fns - be_fault_ns_last_) / 1000.0 /
                              static_cast<double>(fn - be_restored_last_);
            be_fault_us_ = be_fault_us_ > 0 ? (3 * be_fault_us_ + us) / 4 : us;
            be_fault_ns_last_ = fns;
            be_restored_last_ = fn;
        }
        const double fault_us = be_fault_us_ > 0 ? be_fault_us_ : be_cfg_.fault_us_default;
        const uint32_t wmin = be_cfg_.wmin_ticks ? be_cfg_.wmin_ticks : thrash_window_;
        const uint32_t wmax = be_cfg_.wmax_ticks < wmin ? wmin : be_cfg_.wmax_ticks;
        const double tick_sec = kCompressIntervalMs / 1000.0;
        uint64_t wsum = 0, nsum = 0, kbsum = 0, cusum = 0;
        uint32_t nb = 0;
        for (size_t b = 0; b < kBeSlots; ++b) {
            const uint32_t n = be_n_[b].load(std::memory_order_relaxed);
            if (n == 0) continue;
            const uint32_t kb = be_saved_kb_[b].load(std::memory_order_relaxed);
            const uint32_t cu = be_codec_us_[b].load(std::memory_order_relaxed);
            const double saved = static_cast<double>(kb) * 1024.0 / n;
            const double cost = static_cast<double>(cu) / n + be_cfg_.fixed_us + fault_us;
            uint32_t w = retention::breakEvenTicks(cost, saved, be_cfg_.price, tick_sec, wmin, wmax);
            if (w > 255) w = 255;
            if (be_bucket_win_[b] != w) {
                be_bucket_win_[b] = static_cast<uint8_t>(w);
                be_updates_.fetch_add(1, std::memory_order_relaxed);
            }
            wsum += static_cast<uint64_t>(w) * n;
            nsum += n;
            kbsum += kb;
            cusum += cu;
            ++nb;
            // Halved, not cleared: a store here can lose a compression a
            // worker counts meanwhile, which costs the next window a sample.
            be_n_[b].store(n / 2, std::memory_order_relaxed);
            be_saved_kb_[b].store(kb / 2, std::memory_order_relaxed);
            be_codec_us_[b].store(cu / 2, std::memory_order_relaxed);
        }
        if (nsum) {
            be_win_mean_x16_.store(static_cast<uint32_t>(wsum * 16 / nsum), std::memory_order_relaxed);
            const double saved = static_cast<double>(kbsum) * 1024.0 / static_cast<double>(nsum);
            const double cost = static_cast<double>(cusum) / static_cast<double>(nsum) +
                                be_cfg_.fixed_us + fault_us;
            const uint32_t g = retention::breakEvenTicks(cost, saved, be_cfg_.price, tick_sec, wmin, wmax);
            be_global_win_.store(g > 255 ? 255 : g, std::memory_order_relaxed);
        }
        be_buckets_.store(nb, std::memory_order_relaxed);
    }

    // The (arena, bucket) stats index + 1 of each page, as compressPage found
    // it (0: none), for the bucket bias and the fault-time statistics
    // (bucketOfPage). compressPage resolves a page inside a large block
    // through spanOfPage's cache; the fault handler cannot afford that walk,
    // and the page map it used registers a large block's first page only --
    // so restores of every other page never reached the bias, and in
    // SMASH_LARGE_ONLY=1 it came only from first pages
    // (test_thrash_backoff_large_interior). Written under
    // the page lock while COMPRESSING; read while the page is compressed or
    // being restored, when it cannot change.
    Relaxed<uint16_t>* page_bucket_ = nullptr;

    // Per-page count of ratio-gate failures (compressPage attempts whose
    // output exceeded min_compress_ratio). Feeds the same exponential
    // effective-floor backoff as recompress_count_, but is reset ONLY by a
    // real access to the page — an idle incompressible page's contents
    // cannot change, so cold-streak decay must not re-arm eager retries.
    Relaxed<uint8_t>* compress_fail_count_ = nullptr;

    // Re-arm backoff under page-protection write tracking (Phase 3). A page
    // written within a tick of being armed is hot: its exponent rises and it
    // waits 2^exp ticks (rearm_wait_, counted down by Phase 3) before being
    // armed again; a page that stayed unwritten for a while lowers or clears
    // it. Without it every hot page cost two mprotect calls and a SIGSEGV per
    // tick, all under the mmap_lock: 8.2M write faults in 17 ticks on a
    // 128-core arm64 box, with 140 s ticks. Null when
    // SMASH_REARM_BACKOFF_MAX=0.
    Relaxed<uint8_t>* rearm_exp_ = nullptr;
    Relaxed<uint8_t>* rearm_wait_ = nullptr;
    uint8_t rearm_exp_max_ = 0;
    size_t restore_granule_ = 1;
    // Coarse watching (SMASH_WATCH_GROUP_PAGES, power of two <= 64; 1 =
    // off): an aligned group of pages is idle only when all of its pages
    // are — Phase 1 gives every uncompressed page of a group the group's
    // lowest cold count — so a group is armed, escalated, compressed and
    // released as one, and a write fault restores it whole. Per-page
    // watching changed protection on a scattered subset of pages every
    // tick: 64 MiB written in random page order split into ~9400 mappings
    // and took ~40800 protection calls (watch_group_test); a 128-core arm64
    // application had 481k mappings, 397k of them smash's.
    size_t watch_group_ = 1;
    // Compressed neighbours a fault restores on each side of the faulting
    // page (prefetchAfterFault, the fixed policy). SMASH_PREFETCH_WINDOW=N (0 = off, at most
    // kMaxPrefetchWindow); the default is kPrefetchWindow. Each one costs a
    // decompress and two syscalls on the faulting thread: 53 us per random
    // fault at 2 against 15 us at 0, measured.
    long prefetch_window_ = kPrefetchWindow;
    static constexpr long kMaxPrefetchWindow = 64;

    // ── What a fault restores besides its page (from upstream #149) ──────
    // SMASH_PREFETCH=fixed: the window above on each side of every fault,
    // within the faulting page's span. off: nothing. adaptive: only along
    // a sequence of faults that looks like a scan (the stream table
    // below), ahead of it, 2 pages, then 4, up to SMASH_PREFETCH_MAX; and
    // the fixed window for a fault outside any stream where the faults of
    // its bucket are usually followed by one next to them (pf_adj_).
    // SMASH_PREFETCH_WINDOW=0 switches every mode off. Under coarse
    // watching the unit restored is the watch group, whatever the mode.
    enum class PrefetchMode : uint8_t { kOff = 0, kFixed = 1, kAdaptive = 2 };
    PrefetchMode pf_mode_ = PrefetchMode::kAdaptive;
    int pf_max_ = kPrefetchMaxWindowDefault;
    // SMASH_PREFETCH_FAST_RECOMPRESS (default 1): a page that prefetch
    // restored and that no scan has seen accessed since goes back at the
    // cold floor, without its bucket's and its own back-offs. Prefetch was
    // a guess, not a sign that the page is in use.
    bool pf_fast_recompress_ = true;
    // SMASH_PREFETCH_SPAN_ONLY=1: a stream stops at its span's end. By
    // default it goes on through whatever arena pages follow: the faults
    // are the evidence of a scan, and a scan over small objects otherwise
    // stops every few pages.
    bool pf_cross_span_ = true;
    // SMASH_PREFETCH_STREAM_SEEN (default 1; this branch's): a page that a
    // stream restored ahead of itself and has since moved past was read:
    // the scan got to the stream's next fault through it. It counts as a
    // page that came back, for itself and for its bucket, as if it had
    // faulted (noteStreamPassed). Without that a prefetched page never
    // backs off where the tracker sees no reads: a heap scanned every 6 s
    // at a 2 s floor had 9 of 10 pages compressed again before every scan,
    // 467 000 compressions in 8 scans against 200 000 with no prefetch.
    bool pf_stream_seen_ = true;
    // Per page: restored by prefetch and not seen accessed since. Fresh
    // until the first Phase 1 scan after the restore, which reports the
    // restore's own write; armed from then on: an access a later scan
    // reports clears it (a prefetch that was used), compressPage clears it
    // (one that was not). Allocated when a mode that prefetches is chosen;
    // read by Phase 1 only once a mark has been set (pf_marked_).
    // kPfMarkEager beside either: the page was an eager fill page when it
    // was restored (eagerPage), which is asked then: the next scan that
    // sees the page resident makes it an ordinary one.
    static constexpr uint8_t kPfMarkArmed = 1, kPfMarkFresh = 2, kPfMarkState = 3, kPfMarkEager = 4,
                             kPfMarkLate = 8;
    Relaxed<uint8_t>* pf_mark_ = nullptr;
    std::atomic<bool> pf_marked_{false};
    // The stream table. An entry is the range of pages [lo, hi] its recent
    // faults covered (at most window + 2 wide), how many faults joined it
    // (depth) and which way it grows (trend, +-3). A fault within reach of
    // an entry (window + 2 pages past either end) joins it; any other
    // replaces the entry used longest ago and prefetches nothing. A range
    // and not a last page: allocators hand consecutive objects out locally
    // permuted (page order 1,0,3,2,...), which a strict direction never
    // confirms. Taken with an exchange and never waited for: a fault that
    // finds it busy prefetches nothing.
    struct PfStream {
        size_t lo = 0, hi = 0;
        uint32_t stamp = 0;      // 0 = empty
        int8_t trend = 0;        // > 0 forward, < 0 backward
        int8_t last_dir = 0;
        uint8_t depth = 0;
        uint8_t probe = 0;       // made by a probe fault, not yet credited
        uint32_t bucket = UINT32_MAX;   // of the fault that made it; UINT32_MAX: unknown
    };
    PfStream pf_streams_[kPrefetchStreams] = {};
    uint32_t pf_clock_ = 0;
    std::atomic<uint32_t> pf_busy_{0};
    // Speculation by bucket (SMASH_PREFETCH_SPECULATE=0 switches it off):
    // pf_adj_ is an average (1/16 per sample, 0..255) of "a probe fault was
    // followed by a fault next to it", taken on probe faults, which
    // prefetch nothing: every fault outside a stream while the bucket does
    // not speculate, one in 8 while it does, so that what speculation
    // restores does not hide the faults that would say it is not needed.
    bool pf_speculate_ = true;
    std::atomic<uint8_t>* pf_adj_ = nullptr;
    std::atomic<uint8_t>* pf_adj_n_ = nullptr;
    std::atomic<uint32_t> pf_probe_ctr_{1};
    static constexpr uint8_t kPfMinProbes = 16, kPfAdjOn = 102;   // 40 %
    // SMASH_LARGE_STATS=0: pages inside large blocks keep finding no span
    // (no bucket statistics), as before spanOfPage().
    bool large_stats_ = true;
    static constexpr size_t kMaxWatchGroup = 64;
    // Set by a group restore on each neighbour it made writable: the page
    // was unwatched for part of the interval Phase 1 is about to judge, so
    // Phase 1 neither counts it idle (it may have been written — counted
    // idle, hot neighbours were compressed while still being written: 3072
    // shadow/compressed faults in test_rearm_backoff with 16-page groups)
    // nor resets it (it may be cold — reset, one hot page would keep its
    // cold neighbours from ever being compressed). Cleared by Phase 1.
    Relaxed<uint8_t>* group_unwatched_ = nullptr;

    // 1 for a page a compressor thread read since the page's last scan and
    // left uncompressed, under a scanning tracker (noteOwnRead): the next
    // scan reports that read. Cleared by Phase 1. Written only under idle
    // and yt.
    Relaxed<uint8_t>* own_read_ = nullptr;

    // SMASH_THP_UNIT=1 (idle tracking): a transparent huge page is compressed
    // and restored as one unit of kUnitPages pages, so it stays a huge page.
    // Per page, the compressor protected, verified and dropped a cold huge
    // page in runs of up to 32 pages, and each run's mprotect or madvise over
    // part of the 2 MiB split the kernel's huge mapping; a fault then brought
    // back 4 KiB, and the data never sat on a huge TLB entry again. A unit is
    // all 512 pages of one cold folio (the idle scan saw them share a head:
    // kUnitHuge): Phase 2 compresses them together (compressUnit) or not at
    // all, every protection change and the drop cover the whole 2 MiB, and
    // any fault in the unit restores all of it (restoreUnit) through
    // /proc/self/mem while it is still PROT_NONE -- the first write allocates
    // a new huge page -- before one mprotect makes it accessible. A partial
    // restore is what must never happen: one 4 KiB written into a dropped
    // huge range makes the kernel allocate the whole 2 MiB (kUnitWhole marks
    // the units whose pages only come back together). The arena base is
    // 2 MiB-aligned (VmRegion), so a unit is page indices [u << 9, +512).
    static constexpr size_t kUnitShift = 9;
    static constexpr size_t kUnitPages = size_t{1} << kUnitShift;
    static constexpr size_t kUnitBytes = kUnitPages * kPageSize;
    static constexpr uint8_t kUnitHuge = 1;    // last idle scan: one folio
    static constexpr uint8_t kUnitWhole = 2;   // compressed as one; restored as one
    bool cfg_thp_unit_ = false;                // SMASH_THP_UNIT=1 asked for it
    bool unit_mode_ = false;                   // and it works here (decideUnitMode)
    bool unit_decided_ = false;
    std::atomic<uint8_t>* unit_flags_ = nullptr;
    size_t num_units_ = 0;
    bool unitWhole(size_t i) const {
        return unit_flags_ && (i >> kUnitShift) < num_units_ &&
               (unit_flags_[i >> kUnitShift].load(std::memory_order_acquire) & kUnitWhole);
    }

    static int rearmBackoffMaxFromEnv() {
        const char* v = std::getenv("SMASH_REARM_BACKOFF_MAX");
        if (!v || !*v) return 6;
        const int n = std::atoi(v);
        return n < 0 ? 0 : (n > 7 ? 7 : n);
    }

    // Diagnostic (fault handler): how many other pages of the faulting page's
    // aligned 16-page group are already ACTIVE. Unlocked reads; a hint.
    void noteFaultLocality(size_t i) {
        const size_t contig = vm_->contigPages();
        if (i >= contig) return;
        const size_t base = i & ~size_t{15};
        const size_t end = base + 16 < contig ? base + 16 : contig;
        uint64_t n = 0;
        for (size_t q = base; q < end; ++q)
            if (q != i && states_->get(q) == PageState::ACTIVE) ++n;
        if (n) pc_.f_nbr_active.fetch_add(n, std::memory_order_relaxed);
    }

    // Group restore (SMASH_RESTORE_GRANULE_PAGES): make page i's aligned
    // group writable, one mprotect per contiguous stretch of pages that are
    // ACTIVE or ACTIVE_MONITORING — both backed, so PROT_RW is safe on them.
    // Compressed, compressing, shadow and empty pages break the stretch and
    // are never touched. Neighbours are taken with tryLock only (the caller
    // holds page i; a blocking lock could deadlock against a compressor
    // locking upward) and held until their protection has changed. A
    // neighbour moved from ACTIVE_MONITORING to ACTIVE is re-armed by the
    // next Phase 3 like any written page; it does not inherit i's backoff,
    // or one hot page would keep its cold neighbours from ever being
    // watched. False (caller restores page i alone) when page i's stretch
    // could not be made writable.
    bool restoreGroup(size_t i) {
        const size_t contig = vm_->contigPages();
        if (i >= contig) return false;
        const size_t g = restore_granule_;           // power of two, <= 512
        const size_t base = i & ~(g - 1);
        const size_t end = base + g < contig ? base + g : contig;
        // Bits by offset from base: neighbours locked here, and pages whose
        // stretch was made writable. 128 bytes, not 4 KiB, on the faulting
        // thread's stack.
        uint64_t held[8] = {}, done[8] = {};
        auto set = [](uint64_t* b, size_t k) { b[k >> 6] |= uint64_t{1} << (k & 63); };
        auto has = [](const uint64_t* b, size_t k) { return (b[k >> 6] >> (k & 63)) & 1; };
        size_t run = ~size_t{0};
        auto flush = [&](size_t a, size_t b) {       // pages [a, b)
            void* addr = vm_->pageAddress(a);
            if (!addr || !vm::protectPages(addr, (b - a) * kPageSize, true, true)) return;
            for (size_t q = a; q < b; ++q) set(done, q - base);
        };
        for (size_t q = base; q < end; ++q) {
            bool take = q == i;
            if (!take && locks_->tryLock(q)) {
                const PageState st = states_->get(q);
                if (st == PageState::ACTIVE || st == PageState::ACTIVE_MONITORING) {
                    take = true;
                    set(held, q - base);
                } else {
                    locks_->unlock(q);
                }
            }
            if (take) {
                if (run == ~size_t{0}) run = q;
            } else if (run != ~size_t{0}) {
                flush(run, q);
                run = ~size_t{0};
            }
        }
        if (run != ~size_t{0}) flush(run, end);
        uint64_t restored = 0;
        for (size_t q = base; q < end; ++q) {
            if (!has(held, q - base)) continue;
            // Only a page whose stretch was made writable changes state.
            if (has(done, q - base) && states_->get(q) == PageState::ACTIVE_MONITORING) {
                // ACTIVE last: see releaseCompressedPages.
                group_unwatched_[q] = 1;
                states_->set(q, PageState::ACTIVE);
                ++restored;
            }
            locks_->unlock(q);
        }
        if (restored) pc_.f_group_restored.fetch_add(restored, std::memory_order_relaxed);
        return has(done, i - base);
    }

    // A write fault on a watched page (fault handler, page lock held). The
    // page's cold count is still what Phase 1 last saw: the ticks it stayed
    // unwritten since it was armed.
    void noteMonitorWrite(size_t i) {
        const uint8_t cc = cold_count_[i];
        uint8_t e = rearm_exp_[i];
        if (cc <= 1) {
            if (e < rearm_exp_max_) ++e;
            pc_.f_monitor_hot.fetch_add(1, std::memory_order_relaxed);
        } else if (cc >= 8) {
            e = 0;
        } else if (e) {
            --e;
        }
        rearm_exp_[i] = e;
        rearm_wait_[i] = e ? static_cast<uint8_t>(1u << e) : 0;
    }

    // ── Soft-dirty ROI per-page state (SMASH_SOFTDIRTY_ROI) ─────────────────
    // write_clean_streak_: consecutive ticks a page's soft-dirty (write) bit
    // stayed UNSET. Distinct from cold_count_ (which also resets on reads under
    // the PROT_READ fallback); this is write-specific evidence the page's data
    // is stable, so its compressed blob would survive. Drives the per-page
    // "streak relief" that lets a long-write-clean page override a thrashy
    // bucket's re-dirty prior. Saturating uint8_t.
    Relaxed<uint8_t>* write_clean_streak_ = nullptr;

    // Deferred-reclaim mode: tick at which Phase A completed for each page.
    // Non-zero only for pages in COMPRESSED_SHADOW state.
    Relaxed<uint32_t>* shadow_tick_ = nullptr;

    // Deferred-madvise queue (SMASH_DEFER_MADVISE=1). Allocated alongside
    // the other per-page arrays. deferred_pending_[i]=true means page i is
    // COMPRESSED+PROT_NONE+still-backed and waiting for the sweeper to drop
    // backing pages once the TTL expires. deferred_queue_tick_[i] is the
    // tick at which compressPage queued the page; the sweeper compares
    // tick_counter_ - deferred_queue_tick_[i] against kDeferredMadviseTicks.
    // Ordering invariant: state must transition to COMPRESSED BEFORE the
    // pending bit is set; any state transition out of COMPRESSED clears
    // the bit FIRST so the sweeper never madvise's a non-COMPRESSED page.
    std::atomic<bool>* deferred_pending_ = nullptr;
    // Pages with deferred_pending_ set: the sweep walks nothing when it is 0,
    // where it used to read every page's bit up to the high-water mark each
    // tick -- and in the default deferred-reclaim mode nothing ever sets one.
    std::atomic<uint64_t> deferred_pending_n_{0};
    uint32_t* deferred_queue_tick_ = nullptr;

    uint32_t tick_counter_ = 0;
    // Idle time is counted in nominal ticks of kCompressIntervalMs, not in
    // ticks: a tick that took 700 s advances cold counts, shadow ages and
    // re-arm waits by 700 (tick_inc_, at least 1, cold counts saturating at
    // 255). Every stage counted ticks — cold after 10, one read-watch tick,
    // two in shadow — so on a 128-core arm64 application with 100-724 s
    // ticks compression "kicked in after at least 30 minutes"
    // (slow_tick_test). nominal_clock_ is the running total.
    uint32_t tick_inc_ = 1;
    uint32_t nominal_clock_ = 0;
    // SMASH_ADAPTIVE_COLD=1 (opt-in, from upstream #100): the cold floor
    // shrinks as the uncompressed heap grows past a reference size, since
    // the memory a fixed wait keeps resident scales with the heap:
    //   floor = clamp(base * ref / resident, kAdaptiveMinTicks, base)
    // with ref = SMASH_ADAPTIVE_COLD_REF_MB (default 64) and `resident` the
    // ACTIVE and watched pages Phase 1 counted the tick before. As
    // compression shrinks the resident set the wait lengthens again, so a
    // hot working set of the reference size is left alone. One value per
    // tick (cold_floor_now_), read by every phase: Phase 1 stops a count at
    // the floor Phase 2 escalates at.
    static constexpr uint32_t kAdaptiveMinTicks = 2;
    size_t adaptive_ref_pages_ = 0;            // 0 = off
    std::atomic<size_t> p1_resident_acc_{0};   // this tick's count so far
    size_t resident_pages_last_ = 0;
    uint32_t cold_floor_now_ = 0;
    uint32_t effectiveColdFloor(uint32_t base) const {
        const size_t ref_pages = adaptive_ref_pages_;
        if (ref_pages == 0 || base <= kAdaptiveMinTicks) return base;
        const size_t res = resident_pages_last_;
        if (res <= ref_pages) return base;
        const uint64_t f = static_cast<uint64_t>(base) * ref_pages / res;
        return f < kAdaptiveMinTicks ? kAdaptiveMinTicks : static_cast<uint32_t>(f);
    }
    // The cold floor in force: the configured one unless SMASH_ADAPTIVE_COLD
    // lowered it for this tick.
    uint32_t coldFloor() const {
        return (adaptive_ref_pages_ || cfg_slo_on_) ? cold_floor_now_
                                                    : ROIConfig::instance().cold_ticks_floor;
    }
    // SMASH_WRITE_TRACK=idle: nominal ticks of the last ticks (a ring), and
    // their sum over the scan period: what a slice scanned this tick credits.
    uint32_t idle_inc_ring_[64] = {};
    uint32_t idle_scan_elapsed_ = 1;
    // Store regions draining this tick (markDrainingRegions); phase 1 moves
    // blobs only while it is non-zero.
    size_t draining_regions_ = 0;
    std::chrono::steady_clock::time_point last_tick_start_{};
    uint32_t test_next_tick_ms_ = 0;   // pretendNextTickAfterMs (unit tests)
    int phase3_idle_ticks_ = 0;  // P2.1 selective Phase 3 skip

    // Page index of the C `environ` array within smash's contiguous arena, or
    // kNoEnvironPage if environ is not smash-managed. Refreshed each tick by
    // refreshEnvironExclusion(); phase2Range/phase3Range skip this page so a
    // fork+exec child's getenv() never hits a compressed (PROT_NONE) environ.
    static constexpr size_t kNoEnvironPage = ~size_t{0};
    size_t environ_page_idx_ = kNoEnvironPage;
    long vma_count_cached_ = 0;   // VMA-cap guard: refreshed every N ticks

    // The process's mapping (VMA) count, shared by every compressor thread:
    // the last /proc/self/maps count plus the runs smash has split since.
    // Reading /proc/self/maps costs time linear in the mappings and holds the
    // process's mmap_lock while the kernel formats it; the reclaim and sweep
    // paths used to read it at the start of every range and again every 256
    // pages. With 500k-1M mappings (a large application under page-protection
    // tracking had 503842) one read took 193-341 ms, compression of an idle
    // 1 GiB crawled at ~3 MiB/s (28% in 120 s instead of 100% in 16 s), and
    // on a 128-core box it stopped outright. Re-synced by syncVmaEstimate().
    std::atomic<long> vma_estimate_{0};
    std::atomic<uint64_t> vma_synced_ms_{0};
    std::atomic<uint32_t> vma_read_cost_ms_{0};
    std::atomic<bool> vma_syncing_{false};
    // vm.max_map_count as the fault handler reads it (0: no cap known yet, or
    // not Linux). Set by tick(): vmaMaxMapCount()'s first call does file I/O
    // under a static-init guard, which the signal handler must never run.
    std::atomic<long> vma_cap_{0};

    // Per-tick VMA budget for Phases 2 and 3 (upstream #94; see
    // chargeVmaBudget). Armed by the coordinator before dispatch(2), charged
    // by every worker before a protection change that can split a VMA.
    std::atomic<long> vma_budget_{0};
    std::atomic<bool> vma_budget_on_{false};
    std::atomic<uint64_t> vma_budget_skips_{0};      // pages/runs skipped for budget
    std::atomic<uint64_t> vma_cap_run_restores_{0};  // run / whole-VMA restores (restoreRange)

    // Where pages go in the pipeline, printed as the [smash pipeline] line of
    // the SIGUSR2 stats dump. Cumulative since start. Per-page counts are
    // summed per range and added once, so the hot loops pay no shared write.
    // Added when an application on a 128-core arm64 box kept 115 GiB watched
    // and compressed nothing under SMASH_SOFTDIRTY=0, and nothing said which
    // step the pages stopped at.
    struct PipelineCounters {
        std::atomic<uint64_t> ticks{0}, tick_ms_last{0}, tick_ms_max{0}, deferred_ticks{0};
        std::atomic<uint64_t> p1_accessed{0}, p1_idle{0};          // page-ticks
        std::atomic<uint64_t> p2_at_floor{0}, p2_escalated{0}, p2_eligible{0},
                              p2_hint_skip{0}, p2_routed{0};
        std::atomic<uint64_t> cp_attempts{0}, cp_stored{0}, cp_gate_fail{0};
        // Prefetch: faults that restored a neighbour and the pages they
        // restored; faults that joined a stream; faults given the window
        // by their bucket; prefetched pages a scan then saw accessed, and
        // those compressed again with no access seen.
        std::atomic<uint64_t> pf_faults{0}, pf_pages{0}, pf_stream_hits{0}, pf_speculative{0},
                              pf_touched{0}, pf_wasted{0};
        // Pages that came back (a fault, or a stream passing a prefetched
        // page; not a restore the allocator caused): those that count
        // against the page and its bucket, and those that had stayed
        // compressed for the window (thrash_window_) and do not.
        std::atomic<uint64_t> cb_soon{0}, cb_late{0};
        // Page bytes of the compressions that were stored, and the blob bytes
        // they produced (0 for a page stored as the all-zero mark): what
        // SMASH_REPORT and the metrics file print as the run's ratio.
        std::atomic<uint64_t> cp_in_bytes{0}, cp_out_bytes{0};
        // Compressions declined by the ROI model before any codec ran, and
        // pages it would have declined that went to the codec as a probe.
        // cp_roi_zero: pages the bucket's statistics declined that went on
        // because they read as all zero (no codec to run). cp_roi_look:
        // declined pages the gate read to find that out. cp_roi_stale:
        // pages that went on as zero and were written before the snapshot
        // (declined after all; also in cp_roi_skip).
        std::atomic<uint64_t> cp_roi_skip{0}, cp_roi_probe{0}, cp_roi_zero{0}, cp_roi_look{0},
                              cp_roi_stale{0};
        // Blobs the store refused (SMASH_BLOB_MAX_MIB, or a region it could
        // not map), and restores that had to wait for the kernel to find a
        // VMA (restorePageContents: mprotect/mmap ENOMEM at vm.max_map_count).
        std::atomic<uint64_t> cp_store_fail{0}, restore_retries{0};
        // Page bits the deferred-madvise sweep read (0 when nothing is pending).
        std::atomic<uint64_t> sweep_scan_pages{0};
        // Time inside the fault handler per fault kind (FaultKind), from
        // entry — so waiting for the page lock counts — to return: count,
        // total and worst in ns, and a log2 histogram in us (bucket 0:
        // < 2 us, bucket b: [2^b, 2^(b+1)) us, the last open-ended). The
        // kernel's signal delivery around the handler is not included.
        static constexpr int kFaultKinds = 4;
        static constexpr int kFaultBuckets = 16;
        std::atomic<uint64_t> ft_count[kFaultKinds]{}, ft_ns[kFaultKinds]{}, ft_max_ns[kFaultKinds]{};
        std::atomic<uint64_t> ft_hist[kFaultKinds][kFaultBuckets]{};
        std::atomic<uint64_t> rc_checked{0}, rc_released{0}, rc_changed{0}, rc_vma_stop{0};
        std::atomic<uint64_t> f_monitor{0}, f_shadow{0}, f_compressed{0}, f_active{0};
        // Restores whose decompression did not give a whole page: data loss
        // (noteDecompressed; SMASH_WATCHDOG_DECOMP_FAIL trips on it).
        std::atomic<uint64_t> f_decomp_fail{0};
        // Restores of compressed or shadow pages the allocator caused by
        // handing out a slot on them, not counted as thrash (see
        // PageStateTable::markAllocReopened). Included in f_compressed /
        // f_shadow.
        std::atomic<uint64_t> f_alloc_reopen{0};
        // Re-arm backoff: write faults on watched pages classified hot, and
        // page-ticks Phase 3 left a page unarmed while it waited.
        std::atomic<uint64_t> f_monitor_hot{0}, p3_backoff{0};
        // Write-fault locality: for each write fault on a watched page, the
        // other pages of its aligned 16-page group that were already ACTIVE
        // (written this tick, or waiting out a backoff), summed. Divided by
        // faults monitor=, it says whether restoring whole groups would save
        // faults. And the neighbours a group restore made writable.
        std::atomic<uint64_t> f_nbr_active{0}, f_group_restored{0};
        // SMASH_THP_UNIT: units compressed as one (Phase 2), reclaimed as one
        // (Phase B), restored as one (fault handler), and compressed then
        // rolled back (a page failed, or the unit's ratio did).
        std::atomic<uint64_t> unit_compressed{0}, unit_reclaimed{0}, unit_restored{0}, unit_rolled_back{0};
        // Wall time of each phase of the last tick (1 access scan, 2 select
        // and compress, 3 arm PROT_READ, 4 release shadows, 5 node groups
        // drain their queues), and the slowest so far.
        std::atomic<uint64_t> phase_ms[6]{};
        std::atomic<uint64_t> phase_ms_max[6]{};
        // Where each phase's thread time went, summed over every thread that
        // ran the phase, cumulative, in microseconds: user CPU, kernel CPU,
        // runnable but waiting for a CPU (schedstat), and the rest of the
        // wall time (blocked: a lock such as mmap_lock, a futex, I/O). Only
        // sampled with SMASH_STATS_SIGNAL=1. Added when every phase on a
        // 128-core box had a multi-second tick and nothing said whether the
        // threads were computing, in the kernel, starved or blocked.
        std::atomic<uint64_t> pt_wall_us[6]{}, pt_usr_us[6]{}, pt_sys_us[6]{},
                              pt_wait_us[6]{};
        // Coordinator wall time in each tick step outside the phases,
        // cumulative ms (TickStep indices), and all tick time outside phases.
        // Added when a 97 s tick had phases summing to ~22 s.
        std::atomic<uint64_t> step_ms[7]{};
        // Wall time inside the system calls of phases 2-4, cumulative us:
        // phase 2's page snapshots through /proc/self/mem (and their count),
        // its mprotect calls (escalation, shadow arming, snapshot fallback),
        // phase 3's arming, phase 4's release (madvise + mprotect) and
        // look-ahead arming. Says which calls the "blocked" time of
        // [smash phase time] waits in.
        // Direct snapshot copies (scanning trackers), and those the handler
        // had to make readable first.
        std::atomic<uint64_t> cp_direct{0}, cp_direct_faults{0};
        // NUMA routing: pages queued for their node's group, pages that found
        // the queue full (compressed by the routing worker into that node's
        // store: numa_queue_full_routed), and the queue-full events.
        std::atomic<uint64_t> numa_queued{0}, numa_queue_full{0}, numa_queue_full_routed{0};
        // Work shared across the ownership split (executePhase,
        // executeNodePhase): queued pages a thread outside the node's group
        // compressed into the node's store, slices of the shared range a
        // group thread took, node units (phases 1-4 of a node arena chunk) a
        // thread outside the group took.
        std::atomic<uint64_t> numa_queue_helped{0}, shared_slices_by_node{0}, node_units_helped{0};
        std::atomic<uint64_t> sc_memread_us{0}, sc_memread_n{0}, sc_p2_mprotect_us{0},
                              sc_p3_mprotect_us{0}, sc_p4_us{0};
        std::atomic<uint64_t> phases_ms_total{0}, tick_ms_total{0};
        // Phase 1 detail: minor page faults the compressor's threads took
        // inside phase1Range (cumulative), the slowest single range, and the
        // worker count of the last tick. Phase 1 makes no syscalls, so a slow
        // tick with many faults is waiting on the process's mmap_lock.
        std::atomic<uint64_t> p1_minflt{0}, p1_range_ms_max{0};
        std::atomic<uint64_t> workers_last{0};
        // The CPU-pressure cap last computed (0 = none).
        std::atomic<uint64_t> worker_cap{0};
        // CPU time the default workers spent in the last tick's phases: what
        // the next tick's worker count is sized by (adaptWorkerCount).
        std::atomic<uint64_t> busy_ms_last{0};
        std::atomic<uint64_t> p3_pages{0}, p3_calls{0};
        // mprotect calls made by phase 2: escalation to PROT_NONE and the
        // compression snapshot.
        std::atomic<uint64_t> p2_mprotect{0};
        // SMASH_WRITE_TRACK=idle: phase 1's page_idle scan (pagemap read,
        // bitmap read and re-mark), cumulative us, system calls, and pages
        // scanned; bitmap words read, and pages found idle in them that the
        // scan did not ask about (a word read makes the kernel check all 64
        // of its pages: walk the mappings of each one marked idle).
        std::atomic<uint64_t> sc_idle_us{0}, sc_idle_n{0}, idle_pages{0};
        std::atomic<uint64_t> idle_words{0}, idle_other{0}, idle_pagemap{0};
        // SMASH_WRITE_TRACK=yt: phase 1's youngtrace requests, cumulative us,
        // requests, pages they covered, and requests that failed or were cut.
        std::atomic<uint64_t> sc_yt_us{0}, sc_yt_n{0}, yt_pages{0}, yt_cut{0};
        // SMASH_YT_WHOLE=1: requests resumed after a cut; and the longest
        // single request's write() (the module's walk, which holds the
        // process's mmap_lock for reading throughout), in us.
        std::atomic<uint64_t> yt_resumed{0}, yt_req_max_us{0};
        // SMASH_YT_NODE_HINTS=1: pages whose node hint a yt report set.
        std::atomic<uint64_t> yt_node_hints{0};
        // Phase 2's move_pages node queries (flushNodeQueries): us, calls,
        // pages asked about.
        std::atomic<uint64_t> sc_nodeq_us{0}, sc_nodeq_n{0}, nodeq_pages{0};
        // Blob store compaction: blobs moved out of draining regions, and
        // their bytes.
        std::atomic<uint64_t> blob_moved{0}, blob_moved_bytes{0};
    };
    PipelineCounters pc_;
    enum FaultKind { kFaultCompressed, kFaultShadow, kFaultMonitor, kFaultActive };
    static uint64_t monoNs() {   // async-signal-safe
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<uint64_t>(ts.tv_sec) * 1000000000u + static_cast<uint64_t>(ts.tv_nsec);
    }
    // Records one fault's handler time into pc_.ft_* when it goes out of
    // scope, for the kind set on it (none: not a smash fault, nothing kept).
    struct FaultTimer {
        PipelineCounters& pc; uint64_t t0; int kind = -1;
        // SMASH_WATCHDOG_P99_US: the same duration, into a histogram fine
        // enough to hold a limit against (ft_hist's buckets double).
        safety::LatencyHist* lat = nullptr;
        explicit FaultTimer(PipelineCounters& c) : pc(c), t0(monoNs()) {}
        ~FaultTimer() {
            if (kind < 0) return;
            const uint64_t ns = monoNs() - t0;
            if (lat) [[unlikely]] lat->record(ns);
            pc.ft_count[kind].fetch_add(1, std::memory_order_relaxed);
            pc.ft_ns[kind].fetch_add(ns, std::memory_order_relaxed);
            uint64_t m = pc.ft_max_ns[kind].load(std::memory_order_relaxed);
            while (ns > m && !pc.ft_max_ns[kind].compare_exchange_weak(m, ns, std::memory_order_relaxed)) {}
            const uint64_t us = ns / 1000;
            int b = 0;
            while (b < PipelineCounters::kFaultBuckets - 1 && (us >> (b + 1)) != 0) ++b;
            pc.ft_hist[kind][b].fetch_add(1, std::memory_order_relaxed);
        }
        FaultTimer(const FaultTimer&) = delete;
        FaultTimer& operator=(const FaultTimer&) = delete;
    };
    // Adds the wall time of its scope, in us, to one PipelineCounters::sc_*.
    struct SyscallTimer {
        std::atomic<uint64_t>& acc; std::chrono::steady_clock::time_point t0;
        explicit SyscallTimer(std::atomic<uint64_t>& a) : acc(a), t0(std::chrono::steady_clock::now()) {}
        ~SyscallTimer() {
            pcAdd(acc, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - t0).count()));
        }
    };
    enum TickStep { kStepEfficiency, kStepVmaSync, kStepBitmap, kStepNodeChunks,
                    kStepAdapt, kStepDict, kStepSweep, kNumTickSteps };
    // Times one tick step (coordinator wall clock) into pc_.step_ms.
    struct StepTimer {
        PipelineCounters& pc; int step; std::chrono::steady_clock::time_point t0;
        StepTimer(PipelineCounters& c, int s) : pc(c), step(s), t0(std::chrono::steady_clock::now()) {}
        ~StepTimer() {
            pcAdd(pc.step_ms[step], static_cast<uint64_t>(std::chrono::duration_cast<
                std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()));
        }
    };

    // One thread's clocks, for PipelineCounters' per-phase time split.
    struct ThreadClocks {
        uint64_t wall_us = 0, usr_us = 0, sys_us = 0, wait_us = 0;
        static ThreadClocks now() {
            ThreadClocks c;
            c.wall_us = static_cast<uint64_t>(std::chrono::duration_cast<
                std::chrono::microseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
#ifdef __linux__
            struct rusage ru{};
            if (getrusage(RUSAGE_THREAD, &ru) == 0) {
                c.usr_us = static_cast<uint64_t>(ru.ru_utime.tv_sec) * 1000000u +
                           static_cast<uint64_t>(ru.ru_utime.tv_usec);
                c.sys_us = static_cast<uint64_t>(ru.ru_stime.tv_sec) * 1000000u +
                           static_cast<uint64_t>(ru.ru_stime.tv_usec);
            }
            // "run_ns wait_ns timeslices": the second field is time spent
            // runnable on a run queue.
            const int fd = ::open("/proc/thread-self/schedstat", O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                char b[96];
                const ssize_t r = ::read(fd, b, sizeof(b) - 1);
                ::close(fd);
                if (r > 0) {
                    b[r] = '\0';
                    const char* q = b;
                    while (*q && *q != ' ') ++q;
                    if (*q == ' ') c.wait_us = std::strtoull(q + 1, nullptr, 10) / 1000u;
                }
            }
#endif
            return c;
        }
    };
    // Adds the calling thread's time in one phase to PipelineCounters.
    struct PhaseClocks {
        PipelineCounters* pc; int phase; ThreadClocks t0;
        PhaseClocks(PipelineCounters& c, int p)
            : pc(statsSignalEnabled() && p >= 1 && p <= 5 ? &c : nullptr), phase(p) {
            if (pc) t0 = ThreadClocks::now();
        }
        ~PhaseClocks() {
            if (!pc) return;
            const ThreadClocks t1 = ThreadClocks::now();
            auto d = [](uint64_t a, uint64_t b) { return a > b ? a - b : 0; };
            pcAdd(pc->pt_wall_us[phase], d(t1.wall_us, t0.wall_us));
            pcAdd(pc->pt_usr_us[phase], d(t1.usr_us, t0.usr_us));
            pcAdd(pc->pt_sys_us[phase], d(t1.sys_us, t0.sys_us));
            pcAdd(pc->pt_wait_us[phase], d(t1.wait_us, t0.wait_us));
        }
        PhaseClocks(const PhaseClocks&) = delete;
        PhaseClocks& operator=(const PhaseClocks&) = delete;
    };
    static void pcAdd(std::atomic<uint64_t>& c, uint64_t n) {
        if (n) c.fetch_add(n, std::memory_order_relaxed);
    }
    // SMASH_PRESSURE_LOG (upstream #95): CPU and wall time of one phase on
    // this thread. Helpers' CPU is summed separately: the coordinator's is
    // already in its whole-tick figure (pressure_.coord_cpu_ns).
    struct PressurePhaseTimer {
        bool on, helper;
        uint64_t cpu0 = 0, wall0 = 0;
        explicit PressurePhaseTimer(bool is_helper) : on(pstats::enabled()), helper(is_helper) {
            if (on) [[unlikely]] { cpu0 = pstats::threadCpuNs(); wall0 = pstats::monoNs(); }
        }
        ~PressurePhaseTimer() {
            if (!on) [[likely]] return;
            const uint64_t cpu = pstats::threadCpuNs() - cpu0;
            pstats::g.phase_cpu_ns.fetch_add(cpu, std::memory_order_relaxed);
            pstats::g.phase_wall_ns.fetch_add(pstats::monoNs() - wall0, std::memory_order_relaxed);
            if (helper) pstats::g.helper_cpu_ns.fetch_add(cpu, std::memory_order_relaxed);
        }
        PressurePhaseTimer(const PressurePhaseTimer&) = delete;
        PressurePhaseTimer& operator=(const PressurePhaseTimer&) = delete;
    };

    // ── Time-budget machinery (SMASH_TIME_BUDGET_PCT) ────────────────────
    // start_steady_time_ is captured at start() and used to compute the
    // available compress budget as elapsed × pct/100. budget_recompute_period_
    // controls how often recomputeMarginalEfficiency runs (every N ticks);
    // 8 keeps the work cheap (~144 buckets sorted) while still tracking
    // workload phase changes.
    std::chrono::steady_clock::time_point start_steady_time_{};
    static constexpr int kBudgetRecomputeEveryTicks = 8;

    // Soft-dirty access tracking (Linux). When SMASH_SOFTDIRTY=1 we replace
    // Phase 3's mprotect(PROT_READ)-based write detection with kernel-side
    // soft-dirty bit tracking via /proc/self/clear_refs + /proc/self/pagemap.
    // Wins:
    //   - No VMA fragmentation (mprotect creates one VMA boundary per
    //     transitioning page; soft-dirty has no VMA cost).
    //   - No SIGSEGV-per-write overhead (kernel just sets a PTE bit).
    //   - One syscall per tick to clear vs N mprotect calls.
    // Cost: ~8 bytes per page in pagemap read at tick start, all-process
    // soft-dirty wipe at tick end (kernel does it lazily by zapping PTEs).
    [[maybe_unused]] int clear_refs_fd_ = -1;
    // Set by the probe's clear, for the first read after it (readSoftDirty).
    [[maybe_unused]] bool sd_seed_present_ = false;
    [[maybe_unused]] int pagemap_fd_ = -1;

    // Which kernel mechanism tells phase 1 that a page was written; chosen
    // once per process by selectWriteTracker().
    //   kSoftDirty  clear_refs + pagemap bit 55 (x86 and most distros)
    //   kUffd       async userfaultfd write-protect + PAGEMAP_SCAN (Linux 6.7+;
    //               the replacement where soft-dirty does not exist — arm64)
    //   kNone       the files open but neither works: no write signal, only
    //               Phase B's content check (what arm64 got before, minus the
    //               per-tick clear_refs/pagemap work that did nothing)
    //   kProtRead   Phase 3 mprotect(PROT_READ) monitoring (SMASH_SOFTDIRTY=0,
    //               or /proc unavailable — both as before)
    //   kIdle       SMASH_WRITE_TRACK=idle: the page_idle bitmap, reads and
    //               writes alike, nothing protected (needs CAP_SYS_ADMIN)
    //   kYt         SMASH_WRITE_TRACK=yt: the same, read from the ACCESSED
    //               bits by the youngtrace module's page-table walk
    enum class WriteTracker : int8_t { kUnprobed = -1, kSoftDirty, kUffd, kNone, kProtRead, kIdle, kYt };
    WriteTracker write_tracker_ = WriteTracker::kUnprobed;
    // The userfaultfd behind kUffd. Static so the remapPages() hook — a plain
    // function pointer running in fault paths — can reach it.
    static inline std::atomic<int> s_uffd_fd_{-1};

    // Idle-page read tracking (Linux, opt-in, privileged). The only fault-free
    // way to learn whether a page was READ since last tick is the PTE Accessed
    // (young) bit, exposed by the kernel's idle-page-tracking sysfs interface
    // (/sys/kernel/mm/page_idle/bitmap). Today read detection costs an
    // mprotect(PROT_NONE) to arm + a SIGSEGV per read (escalateToDeepMonitoring).
    // The idle bitmap removes both: mark a candidate page "idle" this tick, and
    // next tick test the bit — still idle ⇒ not read ⇒ read-cold (compressible);
    // cleared ⇒ was read ⇒ reset cold_count, no fault paid.
    //
    // HARD CONSTRAINT: the bitmap is PFN-indexed and root-only; /proc/self/pagemap
    // redacts the PFN to 0 for unprivileged processes. So this works ONLY when
    // smash runs with CAP_SYS_ADMIN on a CONFIG_IDLE_PAGE_TRACKING=y kernel.
    // ensureIdleReadFds() probes both conditions; on failure idle_read_ok_ stays
    // false and we fall back to the existing PROT_NONE read-arm, byte-identical.
    [[maybe_unused]] int page_idle_fd_ = -1;     // /sys/kernel/mm/page_idle/bitmap
    [[maybe_unused]] int kpageflags_fd_ = -1;    // /proc/kpageflags, SMASH_WRITE_TRACK=idle
    [[maybe_unused]] int idle_read_ok_ = -1;     // -1 unprobed, 0 unavailable, 1 active

    // Per page: 1 iff escalateToDeepMonitoring() armed it through the idle
    // bitmap AND read the bit back set. Only then does phase1 trust the idle
    // bit as the read signal; every other page uses the PROT_READ/PROT_NONE
    // fault path. Two reasons the global idle_read_ok_ is not enough:
    //  - The kernel silently ignores an idle mark on a page that is not on the
    //    LRU yet, and freshly written anonymous pages sit in a per-CPU
    //    LRU-add batch until something drains it. Such a page reads back
    //    "not idle" = "read" on every tick and never goes cold. Measured as
    //    root: 0/8 fresh pages take the mark, 8/8 after 256 MiB of other
    //    faults; test_prefetch, test_compression and test_syscall_efault all
    //    failed as root for this reason and passed as a normal user.
    //  - A page never armed, or whose read was already counted, has a
    //    meaningless idle bit, and treating it as "read" every tick would keep
    //    it hot until it left monitoring.
    // Allocated only when the probe succeeds, so unprivileged runs pay nothing.
    uint8_t* idle_armed_ = nullptr;

    // /proc/self/mem fd (Linux). Used to populate a page's physical backing
    // *while it is still PROT_NONE*, before flipping it readable — closing the
    // decompress-restore TOCTOU window where a concurrent app thread could read
    // a page that is already PROT_RW but does not yet hold the decompressed
    // data. A pwrite() through this fd uses the kernel's FOLL_FORCE access
    // path, which bypasses the PTE protection bits (the VMA still carries
    // VM_MAYWRITE because our reservation is PROT_RW), so the store lands even
    // though direct user stores to the page would fault. Opened lazily on
    // first restore; reset across fork() like the soft-dirty fds.
    [[maybe_unused]] int self_mem_fd_ = -1;
    // One byte that reads 1 in the process that set it and 0 in a fork
    // child (a page under MADV_WIPEONFORK), until the child has taken the
    // descriptor above for its own. The child's atfork handler closes the
    // parent's, but a child can fault before that handler runs: glibc's
    // fork resets the lock of every stdio stream first, and a FILE is a
    // small object of the heap's. The restore then wrote the page into the
    // PARENT (the descriptor is the parent's address space) and made the
    // child's own page accessible with nothing in it: the child read zeros,
    // and fork() died there on the stream's null lock pointer. A child made
    // by a raw clone, which runs no atfork handler at all, restored every
    // page that way. Null where the kernel has no MADV_WIPEONFORK (before
    // 4.14): there the pid is compared, a system call per restore.
    [[maybe_unused]] volatile uint8_t* fork_canary_ = nullptr;
    [[maybe_unused]] int mem_fd_pid_ = 0;
    // A restore writes with lseek and write, never pwrite64, and through a
    // descriptor opened before the program's own code ran (from upstream
    // #176). A process under a system call filter has what its filter
    // allows and is killed for the rest, and no call that every filter
    // allows tells a process that it is under one: Firefox's RDD and
    // utility policies allow read, write and lseek and kill on pwrite64,
    // none of its policies allows the mremap(MREMAP_FIXED) that a restore
    // falls back to when /proc/self/mem cannot be opened (vm::swapInPage),
    // and a fork child that is sandboxed as soon as fork() returns is
    // refused that open (test_seccomp_socket_restore*). So the
    // descriptors are opened in init() and again in the fork child's
    // handler, inside fork(): self_mem_fd_ and these.
    //
    // A seek and a write share the descriptor's offset, so each descriptor
    // is one thread's for the two calls. The word names its holder (the
    // page locks' token, 0 free), this branch's: a signal handler that
    // faults inside a restore on its own thread must not wait for the
    // descriptor that thread holds (lockSelfMem). Upstream's are spinlocks.
    static constexpr int kSelfMemFds = 4;
    [[maybe_unused]] int self_mem_more_[kSelfMemFds - 1] = {-1, -1, -1};
    [[maybe_unused]] std::atomic<uint32_t> self_mem_lock_[kSelfMemFds] = {};
    // Where each descriptor's offset stands, the holder's to read and write
    // (-1 not known): a restore of the page after the last one written
    // needs no seek, and a run of faults that prefetch follows is that.
    [[maybe_unused]] long self_mem_off_[kSelfMemFds] = {-1, -1, -1, -1};
    [[maybe_unused]] std::atomic<uint32_t> self_mem_wait_{0};   // threads waiting for any of them
    [[maybe_unused]] std::atomic<uint32_t> self_mem_gen_{0};    // the word they park on

    // Per-(arena, size_class) recompression outcomes, for the bucket bias
    // (see noteBucketOutcome): compressed pages that came back and that
    // stayed. Single shared table (not per-worker) so the fault handler can
    // update it without first finding the right worker. Relaxed atomics; a
    // lost update is acceptable. Indexed by `arena * kTotalBucketsPerArena +
    // bucket`, where bucket is in [0, kNumClasses) for slab pages or
    // [kNumClasses, kTotalBucketsPerArena) for large-alloc page-count buckets.
    std::atomic<uint16_t>* bucket_back_ = nullptr;
    std::atomic<uint16_t>* bucket_kept_ = nullptr;
    static constexpr size_t kBucketTableLen = kNumArenas * kTotalBucketsPerArena;
    // SMASH_RETENTION=breakeven: the buckets, and one slot for pages with
    // no (arena, bucket).
    static constexpr size_t kBeNoBucket = kBucketTableLen;
    static constexpr size_t kBeSlots = kBucketTableLen + 1;
    // What the coordinator's budget recompute publishes per bucket, for all
    // workers (from upstream #153): the bucket's efficiency (bytes saved per
    // microsecond x256; persisted as a warm-start hint) and the decision
    // (SizeClassStats::BudgetHint) Phase 2 looks at before it claims a page.
    // Written by the coordinator, read by every worker.
    struct BucketPub {
        Relaxed<uint16_t> efficiency_x256;
        Relaxed<uint8_t> budget_decision_hint;   // 0 == kBudgetExplore
    };
    BucketPub* bucket_pub_ = nullptr;
    static_assert(kBucketTableLen < 65535, "page_bucket_ holds a stats index + 1 in 16 bits");

    // Cohort measurement (kMeasureCohorts).  Points to SmashHeap's CohortPage
    // array — opaque here to avoid circular include.  Layout matches
    // SmashHeap::CohortPage: {uint32_t first_tid, uint32_t first_ra,
    //                          uint8_t mixed_tid, uint8_t mixed_ra}.
    struct CohortPage {
        uint32_t first_tid;
        uint32_t first_ra;
        uint8_t  mixed_tid;
        uint8_t  mixed_ra;
    };
    CohortPage* cohort_pages_ = nullptr;
    size_t cohort_pages_len_ = 0;

    // ── Chunk bitmap for fast scanning ────────────────────────────────────
    // One bit per page in kChunkSize-page chunks. Rebuilt at tick start.
    // All three phases iterate only set bits via ctzll + mask clear.
    const std::atomic<uint64_t>* live_chunks_ = nullptr;   // PageStateTable::liveWords()
    size_t num_chunks_ = 0;

    // ── Fault handler slots ───────────────────────────────────────────────
    // Each slot has its own buffer and ZSTD DCtx to eliminate data races
    // between concurrent faulting threads and prefetch decompression.
    //
    // The context is built in place at the slot's first use (slotDCtx; from
    // upstream #153), not at init: ZSTD_createDCtx writes fields all over
    // the 95 KB context, and the 128 of them were 3.1 MiB resident in every
    // process, the largest item of smash's metadata, where a process uses
    // as many slots as it has threads faulting at once. dctx_mem is asked
    // for at init and left untouched; ZSTD_initStaticDCtx allocates nothing
    // and takes no lock, so the fault handler may run it. Only the slot's
    // holder touches dctx, and the next holder sees it through the used
    // flag's release and acquire.
    //
    // A slot has a cache line to itself: two threads whose own slots are
    // neighbours would otherwise write one line at every restore.
    struct alignas(64) FaultSlot {
        void* buf = nullptr;
        ZSTD_DCtx* dctx = nullptr;
        void* dctx_mem = nullptr;
        std::atomic<bool> used{false};
    };
    static constexpr int kFaultSlotCount = 128;  // Enough for many concurrent faults + prefetch
    FaultSlot fault_slots_[kFaultSlotCount]{};

    // Every acquisition used to start its scan at slot 0: concurrent faults
    // all hammered the first slots' `used` lines and walked past each
    // other's. Then it started at a rotating offset, which spread the
    // faults over the slots and, in time, one thread's faults over all 128
    // of them: every context and every buffer of a slot that has been used
    // once stays resident. The scan starts at the calling thread's own slot
    // now (a hash of its descriptor's address), so a thread comes back to
    // the slot it used last, and a process has as many slots in use as it
    // has threads that restore pages.
    static unsigned homeFaultSlot() {
        static_assert(kFaultSlotCount == 128, "the shift below takes 7 bits");
        return static_cast<unsigned>((reinterpret_cast<uintptr_t>(pthread_self()) * 0x9E3779B97F4A7C15ull) >> 57);
    }
    int acquireFaultSlot() {
        const unsigned start = homeFaultSlot();
        for (int k = 0; k < kFaultSlotCount; ++k) {
            const int i = static_cast<int>((start + static_cast<unsigned>(k)) % kFaultSlotCount);
            bool expected = false;
            if (fault_slots_[i].used.compare_exchange_strong(
                    expected, true, std::memory_order_acquire))
                return i;
        }
        return -1;
    }

    // The context of a slot the caller holds, built at the first use.
    ZSTD_DCtx* slotDCtx(int slot) {
        FaultSlot& fs = fault_slots_[slot];
        if (!fs.dctx && fs.dctx_mem) [[unlikely]]
            fs.dctx = ZSTD_initStaticDCtx(fs.dctx_mem, ZSTD_estimateDCtxSize());
        return fs.dctx;
    }

    void releaseFaultSlot(int slot) {
        fault_slots_[slot].used.store(false, std::memory_order_release);
    }

    // Charge `n` potential new VMAs against this tick's Phase 2/3 budget
    // (upstream #94). False once the budget is spent: the caller must then
    // skip the protection change. A single-page mprotect in the middle of a
    // VMA splits it in three (+2), so callers charge 2 per page or per
    // contiguous run. The tick-start guard stops Phases 2 and 3 only when the
    // count is ALREADY near the cap; within one tick they had no bound (Phase
    // B and the sweep carry their own), and on a hot/cold interleaved heap a
    // run of single-page protection changes adds two VMAs per page.
    bool chargeVmaBudget(long n) {
        if (!vma_budget_on_.load(std::memory_order_relaxed)) return true;
        if (vma_budget_.fetch_sub(n, std::memory_order_relaxed) >= n) return true;
        vma_budget_skips_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    // ── Per-bucket sliding window stats ───────────────────────────────────
    // A bucket is (arena_id, size_class) per worker.  Each bucket tracks
    // observed compression ratio AND observed compression time per profile
    // (fast/deep), so the ROI model can compute cost/benefit from data the
    // workload has actually produced rather than from synthetic calibration
    // of zeros/random pages that may not resemble real allocator output.
    struct SizeClassStats {
        static constexpr int kWindow = 64;
        static constexpr int kTiers = 2;   // 0 = fast tier, 1 = deep tier
        // Ratio sliding window (0-255, mapping to 0-100% bytes saved).
        uint8_t ratios[kWindow]{};
        uint8_t head = 0, count = 0;
        uint16_t sum = 0;
        // Observed compression time EMA per tier, in microseconds × 16
        // (fixed-point to retain sub-microsecond precision without floats).
        uint32_t cost_ema_x16[kTiers]{};
        uint8_t  cost_count[kTiers]{};

        // UCB1-Tuned (Auer/Cesa-Bianchi/Fischer 2002) per-arm state for
        // tier selection.  Reward is bytes-saved-per-microsecond, clamped
        // to [0, kUcbRewardMaxBytesPerUs] and normalized to [0,1].  Mean
        // and M2 (sum of squared deviations) are updated via Welford.
        uint32_t arm_pulls[kTiers]{};
        double   arm_mean[kTiers]{};
        double   arm_m2[kTiers]{};
        // Per-bucket selection counter.  Used by SMASH_UCB_FORCE_DEEP_EVERY
        // to cycle deep-tier pulls without synchronizing the forcing across
        // buckets (which would create a tick-aligned CPU spike).
        uint32_t selections = 0;

        // ── Soft-dirty ROI: per-bucket re-dirty rate (×256 fixed point) ──────
        // EMA of "a page compressed in this bucket was WRITTEN again shortly
        // after" (soft-dirty set on a recently-decompressed page). High value ⇒
        // compressing this bucket's pages tends to be wasted (blob invalidated
        // by a write), so ROI benefit should be discounted. Observations come
        // from recordRedirty(true on a write-redirty event, false on a clean
        // survival). α = 1/8 (slower than cost EMA: re-dirty is the rarer, more
        // load-bearing signal and we want it stable). count gates trust.
        uint16_t redirty_ema_x256 = 0;
        uint8_t  redirty_count = 0;

        // Pages of this bucket the ROI gate has declined since the last one
        // it let through as a probe (kRoiProbeEvery, compressPage).
        uint8_t  declined_run = 0;
        static_assert(kRoiProbeEvery >= 1 && kRoiProbeEvery <= 255, "declined_run is one byte");
        // The ratio window starts again: what a stored probe does to a
        // window that said nothing in this bucket is worth compressing.
        void restartRatios() { head = 0; count = 0; sum = 0; }

        void recordRedirty(bool rewritten) {
            uint16_t sample = rewritten ? 256 : 0;
            if (redirty_count == 0) {
                redirty_ema_x256 = sample;
            } else {
                redirty_ema_x256 = static_cast<uint16_t>(
                    redirty_ema_x256 +
                    (static_cast<int32_t>(sample) - static_cast<int32_t>(redirty_ema_x256)) / 8);
            }
            if (redirty_count < 64) redirty_count++;
        }

        // Survival discount (×256) for computeROI: (256 - P_redirty). Returns
        // 256 (no discount) until enough samples accumulate, so a cold bucket
        // isn't penalized on noise. `streak_relief` (0..256) nudges the discount
        // back toward 1.0 for an individual page with a long write-clean streak
        // (per-page evidence overriding the bucket prior — the "both" design).
        uint32_t redirtyDiscountX256(uint32_t streak_relief_x256) const {
            if (redirty_count < 8) return 256;          // prior: trust nothing yet
            uint32_t p = redirty_ema_x256;              // P_redirty ×256
            if (streak_relief_x256 > 0) {               // relieve by per-page streak
                p = (p > streak_relief_x256) ? (p - streak_relief_x256) : 0;
            }
            return (p >= 256) ? 0 : (256 - p);          // survival = 1 - P_redirty
        }

        void record(size_t comp_size, size_t orig_size) {
            uint8_t r = 0;
            if (orig_size > 0 && comp_size < orig_size)
                r = static_cast<uint8_t>(255 * (orig_size - comp_size) / orig_size);
            if (count == kWindow) {
                sum -= ratios[head];
            } else {
                count++;
            }
            ratios[head] = r;
            sum += r;
            head = static_cast<uint8_t>((head + 1) % kWindow);
        }

        // Record compression time observed for a page compressed with the
        // given tier (0 = fast, 1 = deep).  EMA with α = 1/4.
        void recordCost(int tier, uint32_t elapsed_us) {
            if (tier < 0 || tier >= kTiers) return;
            uint32_t sample_x16 = elapsed_us * 16;
            if (cost_count[tier] == 0)
                cost_ema_x16[tier] = sample_x16;
            else
                cost_ema_x16[tier] += (static_cast<int32_t>(sample_x16) -
                    static_cast<int32_t>(cost_ema_x16[tier])) / 4;
            if (cost_count[tier] < 64) cost_count[tier]++;
        }

        // Observed compression microseconds for the given tier.  Returns 0
        // when fewer than 8 samples exist; callers should fall back to the
        // profile's calibrated throughput in that case.
        uint32_t observedCostUs(int tier) const {
            if (tier < 0 || tier >= kTiers) return 0;
            return cost_count[tier] >= 8
                ? (cost_ema_x16[tier] + 8) / 16 : 0;
        }

        // UCB reward update.  reward must be in [0,1].  Uses Welford so the
        // posterior mean and variance stay numerically stable as pulls grow.
        void recordReward(int tier, double reward) {
            if (tier < 0 || tier >= kTiers) return;
            if (reward < 0.0) reward = 0.0;
            if (reward > 1.0) reward = 1.0;
            uint32_t n = ++arm_pulls[tier];
            double delta  = reward - arm_mean[tier];
            arm_mean[tier] += delta / static_cast<double>(n);
            double delta2 = reward - arm_mean[tier];
            arm_m2[tier] += delta * delta2;
        }

        // ── Profile persistence (P3) ─────────────────────────────────────
        // Compact 16-byte serialized form, suitable for SMASH_PROFILE_FILE.
        // Decision hint: 0 = unknown, 1 = always-skip, 2 = fast-only,
        //                3 = deep-default. Set by load() based on observed
        // history; checked in phase2Range to short-circuit pages from
        // historically-uncompressible buckets.
        struct Persist {
            uint8_t  count;
            uint8_t  decision_hint;
            uint16_t sum;                 // ratio EMA proxy
            uint16_t cost_ema_x16_t0;     // saturated to u16
            uint16_t cost_ema_x16_t1;
            uint8_t  cost_count_t0;
            uint8_t  cost_count_t1;
            // Repurposed first 2 of 6 pad bytes for the budget machinery.
            // Older v1 files set these to zero, which deserialize() treats
            // as "no efficiency carried over" — safe.
            uint16_t efficiency_x256;
            // v6: thrash rate and best tier for profile-driven optimization
            uint8_t  thrash_rate;         // 0-255: recompress events / compress events
            uint8_t  best_tier;           // 0=LZ4, 1=zstd, 255=unknown
            uint8_t  stable_cold;         // 1=pages stay cold, can skip observation
            uint8_t  pad;
        };
        static_assert(sizeof(Persist) == 16, "Persist record must be 16 bytes");

        void serialize(Persist* out) const {
            out->count = count;
            // Decision hint heuristic:
            //  - if mean ratio is very low (<5%): always-skip
            //  - if deep-tier cost ≥ 4× fast-tier cost AND ratio modest: fast-only
            //  - else: unknown
            uint8_t hint = 0;
            if (count >= 8) {
                uint16_t mean_x256 = (count > 0) ? (sum * 256u / count) : 0;
                if (mean_x256 < 13) {  // <5% saved on average
                    hint = 1;
                } else if (cost_count[0] >= 4 && cost_count[1] >= 4 &&
                           cost_ema_x16[1] >= 4 * cost_ema_x16[0] &&
                           mean_x256 < 64) {  // <25% savings + deep is 4×
                    hint = 2;
                }
            }
            out->decision_hint = hint;
            out->sum = sum;
            out->cost_ema_x16_t0 = cost_ema_x16[0] > 65535u ? 65535u
                : static_cast<uint16_t>(cost_ema_x16[0]);
            out->cost_ema_x16_t1 = cost_ema_x16[1] > 65535u ? 65535u
                : static_cast<uint16_t>(cost_ema_x16[1]);
            out->cost_count_t0 = cost_count[0];
            out->cost_count_t1 = cost_count[1];
            out->efficiency_x256 = 0;   // saveProfileFile fills it in from bucket_pub_

            // v6: thrash rate and tier selection
            setThrash(out, compress_count.load(std::memory_order_relaxed),
                      decompress_count.load(std::memory_order_relaxed));
            // best_tier: pick tier with more pulls (has been explored more)
            // If one tier dominates (>2x pulls), use it; else unknown
            if (arm_pulls[0] > 2 * arm_pulls[1] + 4) {
                out->best_tier = 0;  // LZ4
            } else if (arm_pulls[1] > 2 * arm_pulls[0] + 4) {
                out->best_tier = 1;  // zstd
            } else {
                out->best_tier = 255;  // unknown
            }
            out->pad = 0;
        }

        // thrash_rate: fraction of compressions that got decompressed
        // (0-255); stable_cold: thrash rate < 10% means pages stay cold.
        static void setThrash(Persist* out, uint64_t cc, uint64_t dc) {
            out->thrash_rate = (cc > 0) ? static_cast<uint8_t>(
                std::min<uint64_t>(255, dc * 255 / cc)) : 0;
            out->stable_cold = (cc >= 8 && out->thrash_rate < 26) ? 1 : 0;
        }

        void deserialize(const Persist& in) {
            // Apply with halved count so old data fades fast if workload
            // changed; new observations dominate after ~kWindow/2 records.
            count = in.count > kWindow ? kWindow : (in.count / 2);
            // Reconstruct ratios as a single-bucket histogram using the mean
            // — we don't preserve the per-sample distribution. Sufficient for
            // ROI which only consults sum/count.
            sum = (count > 0) ? (in.sum * count / std::max<uint8_t>(in.count, 1)) : 0;
            head = 0;
            uint8_t mean_r = (count > 0) ? static_cast<uint8_t>(sum / count) : 0;
            for (int i = 0; i < count; ++i) ratios[i] = mean_r;
            cost_ema_x16[0] = in.cost_ema_x16_t0;
            cost_ema_x16[1] = in.cost_ema_x16_t1;
            cost_count[0] = in.cost_count_t0 / 2;
            cost_count[1] = in.cost_count_t1 / 2;
            // (in.efficiency_x256 goes to the shared bucket_pub_ table:
            // loadProfileFile.)
            // v6: load stable_cold and best_tier for profile-driven optimization
            profile_stable_cold = in.stable_cold;
            setBestTier(in.best_tier);
            // v6+: load thrash_rate so phase2 can back off buckets that
            // churned badly last run (compress→fault→decompress is wasted
            // CPU; deferring those buckets cuts wall time AND reduces churn).
            profile_thrash_rate = in.thrash_rate;
        }

        // Decision hint cached on the live struct after deserialize, so
        // phase2Range can short-circuit without re-running the heuristic.
        uint8_t persist_hint = 0;

        // ── Time-budget machinery (SMASH_TIME_BUDGET_PCT) ────────────────
        // Cumulative bytes saved (orig − compressed) across the bucket, and
        // cumulative microseconds spent compressing+decompressing. Updated
        // from compressPage success path (compress thread) and from the
        // fault decompress path (application thread); std::atomic so the
        // cross-thread updates are well-defined. Relaxed ordering — these
        // are advisory counters consumed by the periodic recompute.
        std::atomic<uint64_t> bytes_saved_total{0};
        std::atomic<uint64_t> time_cost_total_us{0};
        // Runtime budget decision: 0=EXPLORE (force-compress while count<8),
        // 1=COMPRESS, 2=SKIP. Distinct from `persist_hint` (legacy persisted
        // always-skip flag) so the two checks compose without aliasing.
        // The decision and the efficiency it comes from are one value per
        // bucket for all workers: CompressorThread::bucket_pub_.
        enum BudgetHint : uint8_t {
            kBudgetExplore  = 0,
            kBudgetCompress = 1,
            kBudgetSkip     = 2,
        };

        // v6 profile: thrash tracking for profile-driven cold detection
        std::atomic<uint32_t> compress_count{0};   // successful compressions
        std::atomic<uint32_t> decompress_count{0}; // fault-triggered decompressions
        // Loaded from profile: if stable_cold=1, skip cold observation period
        uint8_t profile_stable_cold = 0;
        // The profile's best tier plus one; 0 = unknown. Biased so that a
        // bucket nobody has written is all zero bytes, like every other
        // field here: a worker's buckets are demand-zero memory that is
        // never constructed (CompressWorker::sc_stats). bestTier() gives
        // 255 = unknown, 0 = LZ4, 1 = zstd.
        uint8_t profile_best_tier_p1 = 0;
        uint8_t bestTier() const {
            return profile_best_tier_p1 ? static_cast<uint8_t>(profile_best_tier_p1 - 1) : 255;
        }
        void setBestTier(uint8_t tier) {
            profile_best_tier_p1 = tier == 255 ? 0 : static_cast<uint8_t>(tier + 1);
        }
        // Loaded from profile: prior-run thrash rate (0-255 = decompress/compress).
        // High values mark buckets where compression was wasted churn; phase2
        // multiplies the cold floor for these so they must stay quiescent much
        // longer before becoming eligible again. 0 when unknown/cold-start.
        uint8_t profile_thrash_rate = 0;
    };

    // ── Per-arena UCB arm aggregate ───────────────────────────────────────
    // Aggregates (pulls, mean, m2) across all size classes within an arena
    // for each tier.  Used as a warm-start prior when a per-bucket arm
    // hasn't accumulated min_pulls yet — the arena aggregate is a
    // meaningfully better estimate than the uniform prior because arena
    // routing already groups call-sites with similar allocation patterns.
    struct ArenaArmStats {
        static constexpr int kTiers = SizeClassStats::kTiers;
        uint32_t pulls[kTiers]{};
        double   mean[kTiers]{};
        double   m2[kTiers]{};
        void recordReward(int tier, double reward) {
            if (tier < 0 || tier >= kTiers) return;
            if (reward < 0.0) reward = 0.0;
            if (reward > 1.0) reward = 1.0;
            uint32_t n = ++pulls[tier];
            double delta  = reward - mean[tier];
            mean[tier] += delta / static_cast<double>(n);
            double delta2 = reward - mean[tier];
            m2[tier] += delta * delta2;
        }
    };

    // ── Per-worker compression state ──────────────────────────────────────
    // Each worker has its own LZ4 state, ZSTD CCtx, and scratch buffers
    // so Phase 2 (compression) is embarrassingly parallel.
    // Recently resolved large blocks, for spanOfPage() on compressor threads.
    struct SpanCache {
        struct Entry { Span* span = nullptr; size_t base = 0; size_t pages = 0; };
        Entry e[4];
        uint8_t next = 0;
    };

    static constexpr size_t kResChunk = 512;
    struct CompressWorker {
        SpanCache span_cache;
        void* lz4_state = nullptr;
        ZSTD_CCtx* zstd_cctx = nullptr;
        void* page_buf = nullptr;
        void* compress_buf = nullptr;
        void* compress_buf2 = nullptr;  // second buffer for dict try-both experiment
        // Where this worker's blobs go and which node it runs on. A default
        // worker leaves both unset: the shared store, no node affinity.
        CompressStore* store = nullptr;
        int node = -1;
        // Set around one compressPage call for a page whose own node's queue
        // was full: the blob goes to that node's store (route_store,
        // route_node) instead of this worker's. Blob placement must never
        // depend on queue capacity.
        CompressStore* route_store = nullptr;
        int route_node = -1;
        // routeByNode's verdict for the page it just declined to queue: the
        // node whose store the caller should compress it into (-1: none).
        int last_route_node = -1;
        // ROI stats indexed by (arena_id, bucket).  Arena routing produces
        // structurally-homogeneous pages; aggregating stats across arenas
        // would wash out that homogeneity, so each arena gets its own
        // sliding window per bucket.  Bucket is the slab size_class for
        // small allocs or kNumClasses + log2(page_count) for large allocs;
        // index via statsIndex(arena, bucket).
        //
        // kStatsBuckets of them (7680, 1.2 MiB), in memory of
        // their own that starts as untouched zero pages and is never
        // constructed or cleared: all zero bytes is a bucket's initial state
        // (test_compression's testBucketStatsZeroDefault), and a process
        // touches the few buckets it has pages in. As a member array each
        // worker's table was written twice when the worker was made (the
        // value-initialization, then a copy of worker 0's, none of which
        // compared equal to zero while profile_best_tier started at 255):
        // 30 MB of memset and 2700 page faults at every process start on a
        // 4-node host with 16 workers, and 8.6 MiB of RSS in a process that
        // never compresses a page.
        static constexpr size_t kStatsBuckets =
            static_cast<size_t>(kNumArenas) * kTotalBucketsPerArena;
        SizeClassStats* sc_stats = nullptr;
        // Per-arena UCB aggregate used as warm-start prior under
        // SMASH_UCB_WARMSTART=1.  Indexed by arena_id.
        ArenaArmStats arena_arm[kNumArenas]{};
        size_t range_start = 0, range_end = 0;

        // Pending PROT_NONE batch. compressPage finishes per-page work
        // and stores compressed blob, but defers the
        // (decommit + mprotect(PROT_NONE)) to a chunked flush at the
        // end of phase2Range to slash VMA fragmentation. Pending pages
        // are in state COMPRESSED but still PROT_READ with original
        // contents (writes fault → handleFault → decompress; reads
        // return correct stale data which is fine because content
        // matches the compressed blob).
        static constexpr size_t kPendingProtCap = 256;
        size_t pending_pn_pages[kPendingProtCap];
        size_t pending_pn_count = 0;
        // Deferred mode: pages snapshotted through /proc/self/mem into
        // COMPRESSED_SHADOW with their protection untouched (PROT_NONE from
        // escalation), to be made PROT_READ in batches (flushShadowReadable).
        size_t pending_ro_pages[kPendingProtCap];
        size_t pending_ro_count = 0;

        // compressUnit in progress: compressPage leaves each page's
        // protection alone and its ratio to the unit, and adds its blob's
        // size here.
        bool unit_mode = false;
        size_t unit_bytes = 0;
        // The unit's pages stored as zero pages, a bit each: a unit whose
        // ratio fails backs off the others only (compressUnit).
        uint64_t unit_zero[kUnitPages / 64] = {};

        // Eligible pages whose node is not known yet. One move_pages call at
        // the end of the range resolves the whole batch (see flushNodeQueries).
        static constexpr size_t kPendingNodeCap = 512;
        size_t pending_node_pages[kPendingNodeCap];
        size_t pending_node_count = 0;

        // SMASH_CGROUP: which pages of one kResChunk-page window of the
        // arena are in memory (pageResident), as of tick res_tick.
        size_t res_base = 0;
        uint32_t res_tick = 0;
        unsigned char res_vec[kResChunk] = {};

        // Pages routed to another node's queue, staged per node and handed
        // over kCompressBatch at a time as one aligned reservation
        // (flushRouteStage). The queue is drained in batches of that size,
        // and a batch must be one adjacent run or every page costs its own
        // mprotect: with a slot taken per page, ten routers interleaved one
        // queue page by page (3.4 pages per call, 128 before they shared the
        // phase). Allocated on first use for numa_node_limit_ nodes.
        uint32_t* route_stage = nullptr;         // [node][kCompressBatch]
        uint16_t* route_stage_count = nullptr;   // [node]

        // Compress using worker's own contexts, shared engine's dictionaries
        size_t compress(const void* src, void* dst, size_t src_size,
                       size_t dst_capacity, CompressAlgo algo,
                       uint8_t size_class, int zstd_level,
                       CompressEngine* shared_engine) {
            switch (algo) {
            case CompressAlgo::LZ4: {
                int result = LZ4_compress_fast_extState(
                    lz4_state,
                    static_cast<const char*>(src),
                    static_cast<char*>(dst),
                    static_cast<int>(src_size),
                    static_cast<int>(dst_capacity),
                    1);
                return (result > 0) ? static_cast<size_t>(result) : 0;
            }
            case CompressAlgo::ZSTD: {
                size_t result = ZSTD_compressCCtx(
                    zstd_cctx,
                    dst, dst_capacity,
                    src, src_size,
                    zstd_level);
                return ZSTD_isError(result) ? 0 : result;
            }
            case CompressAlgo::ZSTD_DICT: {
                ZSTD_CDict* cdict = shared_engine->getCDict(size_class);
                if (cdict) {
                    size_t result = ZSTD_compress_usingCDict(
                        zstd_cctx,
                        dst, dst_capacity,
                        src, src_size,
                        cdict);
                    return ZSTD_isError(result) ? 0 : result;
                }
                // Fallback to zstd deep level without dict
                size_t result = ZSTD_compressCCtx(
                    zstd_cctx,
                    dst, dst_capacity,
                    src, src_size,
                    kZstdDeepLevel);
                return ZSTD_isError(result) ? 0 : result;
            }
            default:
                return 0;
            }
        }
    };

    // The default workers' state, allocated when a worker is first needed
    // (ensureWorkerState): a CompressWorker is a few KiB plus its bucket
    // stats, and the pool is sized for a 128-core host. worker(id) is only valid
    // for an allocated worker.
    CompressWorker* workers_[kMaxCompressorWorkers] = {};
    CompressWorker& worker(int id) { return *workers_[id]; }
    const CompressWorker& worker(int id) const { return *workers_[id]; }
    template<typename Fn>
    void forEachDefaultWorker(Fn&& fn) {
        for (int w = 0; w < kMaxCompressorWorkers; ++w)
            if (workers_[w]) fn(*workers_[w]);
    }
    size_t max_comp_size_ = 0;
    ZSTD_customMem zstd_custom_mem_{};

    static void initWorkerState(CompressWorker& worker, size_t max_comp,
                                ZSTD_customMem custom_mem) {
        worker.page_buf = BootstrapAlloc::instance().allocate(kPageSize, kPageSize);
        worker.compress_buf = BootstrapAlloc::instance().allocate(max_comp, 16, "worker_bufs");
        worker.compress_buf2 = BootstrapAlloc::instance().allocate(max_comp, 16, "worker_bufs");
        worker.lz4_state = BootstrapAlloc::instance().allocate(
            static_cast<size_t>(LZ4_sizeofState()), 16);
        worker.zstd_cctx = ZSTD_createCCtx_advanced(custom_mem);
    }

    // Start a new worker's bucket stats from `src`'s (worker 0's: a persisted
    // profile and what the ticks so far learned), as a node group's workers
    // do. Only buckets that hold something, so untouched ones stay untouched,
    // and never the totals: they are summed over every worker (the saved
    // profile's thrash rate, the budget's efficiency, the stats dump), so a
    // copy would count each of the source's compressions once more per
    // worker allocated after it (63 became 1953 over 31 workers).
    static void seedBucketStats(CompressWorker& dst, const CompressWorker& src) {
        constexpr size_t kBuckets = CompressWorker::kStatsBuckets;
        unsigned char zero[sizeof(SizeClassStats)] = {};
        for (size_t b = 0; b < kBuckets; ++b) {
            const SizeClassStats& s = src.sc_stats[b];
            if (__builtin_memcmp(&s, zero, sizeof(zero)) == 0) continue;
            SizeClassStats& d = dst.sc_stats[b];
            __builtin_memcpy(static_cast<void*>(&d), &s, sizeof(zero));
            d.compress_count.store(0, std::memory_order_relaxed);
            d.decompress_count.store(0, std::memory_order_relaxed);
            d.bytes_saved_total.store(0, std::memory_order_relaxed);
            d.time_cost_total_us.store(0, std::memory_order_relaxed);
        }
    }

    void ensureWorkerState(int worker_id) {
        if (!workers_[worker_id]) {
            void* m = BootstrapAlloc::instance().allocate(sizeof(CompressWorker),
                                                          alignof(CompressWorker));
            if (!m) return;
            auto* cw = new (m) CompressWorker();
            // Its own zero mapping, not touched here (bootstrapArray).
            cw->sc_stats = bootstrapArray<SizeClassStats>(CompressWorker::kStatsBuckets, "sc_stats");
            if (!cw->sc_stats) return;
            if (worker_id != 0 && workers_[0]) seedBucketStats(*cw, *workers_[0]);
            workers_[worker_id] = cw;
        }
        auto& w = *workers_[worker_id];
        if (w.page_buf) return;
        initWorkerState(w, max_comp_size_, zstd_custom_mem_);
    }

    // ── Dictionary training (coordinator thread) ──────────────────────────
    struct DictTrainState {
        char* sample_data = nullptr;
        size_t* sample_sizes = nullptr;
        std::atomic<uint16_t> num_samples{0};
        bool trained = false;
        bool allocated = false;
        Spinlock alloc_lock;
    };
    DictTrainState dict_train_[kNumClasses]{};

    // ── Dict experiment counters (try-both) ───────────────────────────────
    std::atomic<uint64_t> dict_win_count_{0};   // dict smaller than plain zstd
    std::atomic<uint64_t> dict_loss_count_{0};   // dict larger than plain zstd
    std::atomic<uint64_t> dict_tie_count_{0};    // equal size
    std::atomic<int64_t>  dict_total_delta_{0};  // sum of (plain_size - dict_size), positive = dict wins

    // ── External page profile tracking ────────────────────────────────────
    // Tracks whether ANY external page thrashed (recompress_count > 0) during
    // this process. Set on first external page decompression. When profile is
    // saved, this flag is persisted. On load, if the flag is set, we skip ALL
    // external pages for compression (they were hot in the prior run).
    std::atomic<bool> external_pages_hot_{false};
    bool external_pages_hot_from_profile_{false};

    // ── Thread management ─────────────────────────────────────────────────
    pthread_t coord_thread_{};
    static constexpr int kMaxHelpers = kMaxCompressorWorkers > 1 ? kMaxCompressorWorkers - 1 : 1;
    pthread_t helper_threads_[kMaxHelpers]{};
    std::atomic<bool> running_{false};
    // 1 while start() is between its first line and its last: stop() on
    // another thread waits on this word (see stop()).
    std::atomic<uint32_t> starting_{0};
    // What the coordinator sleeps on between ticks; stop() changes it.
    std::atomic<uint32_t> coord_wake_{0};
    // Latched by start() and never cleared (a fork child keeps it): until it
    // is set no compressor thread exists, so no per-page array but the state
    // bytes has ever been written, and releaseCompressedPages can skip its
    // walk. SMASH_NO_COMPRESSOR=1 never sets it.
    std::atomic<bool> ever_started_{false};

    // releaseCompressedPages accounting: pages given back through the
    // per-page walk and through the bulk path. Sharded by CPU — one cache
    // line written by every large free on every core was once 49 % of all
    // time (performance.md).
    static constexpr unsigned kReleaseShards = 256;
    struct alignas(64) ReleaseCounters {
        std::atomic<uint64_t> walked{0};
        std::atomic<uint64_t> bulk{0};
    };
    ReleaseCounters release_counters_[kReleaseShards];

    // Fork coordination. paused_ is set by the atfork prepare handler;
    // in_tick_ is set while the coordinator is mid-tick (holding page
    // locks etc.). prepare waits for in_tick_=0 before letting fork()
    // proceed, so the child never inherits a half-done tick.
    std::atomic<bool> paused_{false};
    std::atomic<bool> fork_mid_tick_{false};   // pauseForFork gave up with a tick in flight
    std::atomic<bool> in_tick_{false};

    // fork() against a page transition an application thread is in the
    // middle of (from upstream #165, util/fork_gate.h). A restore makes its
    // page accessible, releases the blob and stores ACTIVE, under the page
    // lock. A fork that lands between those steps gives the child an
    // accessible page still marked COMPRESSED, with its blob or with none:
    // the child's stores to it do not fault, and the next restore of the
    // page in the child (a prefetch, a wait pin, a hint, the kill switch)
    // puts the old contents, or zeros, over them
    // (tests/fork_restore_race_test.cpp: one or the other in every scenario
    // with a restorer parked there). Upstream's window was as long as the
    // fork, since its blob release takes a store lock the prepare holds;
    // this branch's release takes one only when it empties a region, so
    // here it is the instructions between the two, and the fork's length
    // for that one release.
    //
    // The prepare closes the gate before it takes any lock and waits for the
    // sections inside; new ones wait outside, holding nothing. Inside:
    // handleFault (and the prefetch it drives), hintRestore (hot hints, the
    // wait pin's settle, held ranges, the application's mprotect and
    // friends), detachExternalRange. A thread of smash's never waits at it
    // (g_smash_thread): the prepare waits for the tick, and a tick whose
    // thread waited for the fork would be a deadlock for as long as that
    // wait lasts. What the coordinator restores by itself and can leave for
    // later, it leaves when the gate is closed (makeInert, the scan of
    // blocked threads).
    //
    // Unlike upstream, the wait for a tick in flight keeps its bound (2 s,
    // pauseForFork): past it a compressor thread's own transition can still
    // cross the fork, as before. Upstream waits without one.
    ForkGate fork_gate_;
    int enterForkGate() { return fork_gate_.enter([] { return g_smash_thread; }); }
    struct Try {};
    struct ForkGateScope {
        CompressorThread* t;
        int slot;
        explicit ForkGateScope(CompressorThread* c) : t(c), slot(c->enterForkGate()) {}
        ForkGateScope(CompressorThread* c, Try) : t(c), slot(c->fork_gate_.tryEnter()) {}
        bool ok() const { return slot >= 0; }
        ~ForkGateScope() { if (slot >= 0) t->fork_gate_.leave(slot); }
        ForkGateScope(const ForkGateScope&) = delete;
        ForkGateScope& operator=(const ForkGateScope&) = delete;
    };

public:
    // SmashHeap::lock() (fork prepare), before any lock is taken; and
    // SmashHeap::unlock(), parent and child.
    void closeForkGate() {
#ifdef SMASH_TEST_HOOKS
        fork_gate_.close(&test_fork_.gate_draining);
#else
        fork_gate_.close();
#endif
    }
    void openForkGate() { fork_gate_.open(); }
#ifdef SMASH_TEST_HOOKS
    // tests/fork_restore_race_test.cpp (util/test_hooks.h).
    SmashTestHooks test_fork_;
    void testForkHoldNow() { testForkHold(test_fork_); }
#endif
    // Pause the coordinator (called from a pthread_atfork prepare handler in
    // the parent before fork()). Wait briefly for any in-flight tick to
    // finish. We cap the wait so a stuck tick can never deadlock fork().
    void pauseForFork() {
        // seq_cst store + seq_cst load: the Dekker pairing with coordEntry's
        // in_tick_-then-paused_ sequence (see the comment there). Plain
        // release/acquire does NOT forbid the store-load reordering this
        // handshake relies on.
        // Called more than once for a fork when another library has fork
        // handlers (quiesceForFork, then lock()): a call that finds the ticks
        // paused and the bound already spent does not spend it again.
        const bool again = paused_.exchange(true, std::memory_order_seq_cst);
        if (again && fork_mid_tick_.load(std::memory_order_relaxed)) {
            fork_mid_tick_.store(in_tick_.load(std::memory_order_seq_cst), std::memory_order_relaxed);
            return;
        }
        // A tick in flight stops at its next chunk (forEachLivePage and the
        // reclaim loop read paused_), so this is normally milliseconds. Past
        // the bound fork() goes ahead with the tick in flight (fork_mid_tick_,
        // a diagnostic); the child re-initialises every held page lock either
        // way (SmashHeap::forkChild), since a fault handler holds one too.
        // It used to give up after 50 ms, with no trace and nothing reset.
        fork_mid_tick_.store(false, std::memory_order_relaxed);
        for (int i = 0; i < 2000 && in_tick_.load(std::memory_order_seq_cst); ++i)
            usleep(1000);
        fork_mid_tick_.store(in_tick_.load(std::memory_order_seq_cst), std::memory_order_relaxed);
    }
    bool forkMidTick() const { return fork_mid_tick_.load(std::memory_order_relaxed); }
    // Set while a fork() waits for the tick: work the tick calls out to (the
    // slab purge) stops at its next batch.
    const std::atomic<bool>& forkPauseFlag() const { return paused_; }
    size_t resetPageLocksForFork(size_t committed) { return locks_->resetForFork(committed); }
    // Diagnostic / test hook: hold one page's lock on this thread for `ms`,
    // as a thread inside the fault handler does for microseconds.
    void debugHoldPageLock(size_t page_idx, unsigned ms) {
        locks_->lock(page_idx);
        usleep(ms * 1000u);
        locks_->unlock(page_idx);
    }

    // Every blob store's shard locks, for fork() (util/fork_locks.h).
    void forkLocks(ForkLockSet& s) {
        if (store_) store_->forkLocks(s);
#if defined(__linux__)
        for (NodeGroup* g : node_groups_)
            if (g && g->store) g->store->forkLocks(s);
#endif
    }

    // Resume after fork() in the parent.
    // The descriptors this compressor keeps open, made known to the
    // wrappers of close, close_range, closefrom, dup2 and dup3
    // (util/fd_guard.h): a program that closes every descriptor, or puts
    // one of its own on a number of these, must not leave smash writing
    // restored pages, "4" or log lines into a file of the program's. For
    // the process's one heap only (SmashHeap calls it): the variables have
    // to outlive every close() the process makes. A descriptor kept in a
    // new member is added here.
    void guardDescriptors() {
#ifdef __linux__   // the wrappers that ask are Linux's
        fdguard::ownerIs(static_cast<int>(syscall(SYS_getpid)));
        fdguard::track(&self_mem_fd_);
        for (int& fd : self_mem_more_) fdguard::track(&fd);
        fdguard::track(&pagemap_fd_);
        fdguard::track(&clear_refs_fd_);
        fdguard::track(&page_idle_fd_);
        fdguard::track(&kpageflags_fd_);
        fdguard::track(&idled_fd_);
        fdguard::track(&spill_fd_);
        fdguard::track(&pressure_.fd);
#ifdef SMASH_RETENTION_TRACE
        fdguard::track(&rtrace::g.fd);
#endif
        fdguard::track(&metrics_claim_.lock_fd);
        fdguard::track(&obs_claim_.lock_fd);
        for (YtSlot& s : yt_slots_) fdguard::track(&s.fd);
        static_assert(sizeof(std::atomic<int>) == sizeof(int));
        fdguard::track(reinterpret_cast<int*>(&s_uffd_fd_));
#endif
    }
    void resumeAfterFork() {
        paused_.store(false, std::memory_order_release);
    }

    // Reset thread-management bookkeeping in a fork()'d child. The actual
    // pthreads themselves are already gone — Linux fork() only clones the
    // calling thread — but the parent's pthread_t handles are still in our
    // arrays and `running_`/`helpers_created_` still claim threads exist.
    // Without this, the singleton's startCompression() CAS fails (because
    // compression_started_ is true) and the child runs with no compressor.
    void resetForFork() {
#ifdef SMASH_RETENTION_TRACE
        // The trace is the parent's: the child shares the descriptor's
        // offset and has its own copy of the buffer.
        rtrace::g.on = false;
#endif
        hold_gen_ = (hold_gen_ + 1) & 0xff;   // the parent's waiters are not here (pinWaitPage)
#ifdef __linux__
        scan_pin_n_ = 0;                      // nor what the parent's scan held
        // The stream table may have been in a fault handler's hands at the
        // clone: nothing here will let it go.
        for (auto& st : pf_streams_) st = PfStream{};
        pf_busy_.store(0, std::memory_order_relaxed);
        scan_skip_ = 0;
        scan_ns_total_ = scans_ = scan_threads_ = 0;
#endif
        running_.store(false, std::memory_order_release);
        // A start() on another thread at the fork does not exist here.
        starting_.store(0, std::memory_order_release);
        paused_.store(false, std::memory_order_release);
        in_tick_.store(false, std::memory_order_release);
        fork_gate_.resetInChild();   // a parent thread's slot is nobody's here
        coord_thread_ = pthread_t{};
        for (int i = 0; i < kMaxHelpers; ++i) {
            helper_threads_[i] = pthread_t{};
            helper_go_[i].store(0, std::memory_order_relaxed);
        }
        helpers_created_ = 0;
        active_workers_ = kCompressorWorkers;
        helpers_pending_.store(0, std::memory_order_relaxed);
        helpers_exit_.store(false, std::memory_order_release);
        current_phase_ = 0;
        // The child's SMASH_REPORT and metrics describe the child only.
        runStatsResetForFork();
        pressureAfterFork();
#if defined(__linux__)
        // Node group threads are gone too. Their memory and stores, holding
        // the blobs of compressed node pages, carry over, and start() creates
        // new threads on the same stacks.
        for (uint32_t n = 0; n < numa_node_limit_; ++n) {
            if (NodeGroup* g = node_groups_[n]) {
                g->threads_running = 0;
                for (int w = 0; w < g->num_workers; ++w) g->workers[w].thread = pthread_t{};
            }
        }
        numa_threads_running_ = 0;
        numa_tick_active_ = false;
        numa_exit_.store(false, std::memory_order_relaxed);
        numa_work_gen_.store(0, std::memory_order_relaxed);
        numa_pending_.store(0, std::memory_order_relaxed);
#endif
        // /proc/self/{clear_refs,pagemap} fds inherited from the parent
        // refer to the parent's pid-namespace entries — the kernel
        // resolves /proc/self at open(2) time, not on every read. After
        // fork(), our fds still point at the parent's PTE table. Close
        // them so ensureSoftDirtyFds() re-opens the child's correctly
        // on the first tick post-fork.
        // /proc/self/mem is the same story: the open fd resolves to the
        // parent's address space. Close it so restorePageContents() re-opens
        // the child's on first use. (Writing through a stale parent-mem fd
        // would corrupt the parent or fail — must reset.)
#ifdef __linux__
        fdguard::closeOwn(clear_refs_fd_);
        fdguard::closeOwn(pagemap_fd_);
        closeSelfMemFdsForFork();
        if (fork_canary_) *fork_canary_ = 1;
        mem_fd_pid_ = static_cast<int>(syscall(SYS_getpid));
        // The child's own, now: this is inside fork(), and the child's code
        // may put it under a filter that refuses the open before its first
        // restore (self_mem_more_).
        openSelfMemFds();
        // page_idle bitmap fd is process-global (not /proc/self), but re-probe
        // in the child since PFNs and privilege may differ; reset the cache.
        fdguard::closeOwn(page_idle_fd_);
        fdguard::closeOwn(kpageflags_fd_);
        // What the parent's probe found decides whether the child makes one.
        const bool parent_probed = idled_tried_;
        const bool parent_tracked = idled_ || idle_read_ok_ == 1;
        idle_read_ok_ = -1;
        // The smash-idled socket is the parent's connection, registered for
        // the parent's pid: drop this copy.
        fdguard::closeOwn(idled_fd_);
        idled_ = false;
        idled_armn_ = 0;
        pthread_mutex_init(&idled_mu_, nullptr);
        // The child's own probe, now or never: this is inside fork(), and
        // once the child's code runs it may be under a filter that kills on
        // socket() (idledProbeEarly). Upstream makes it in every child; here
        // only where the parent had read tracking (its bitmap, or the
        // daemon, which knows the parent's pid and not this one) or had not
        // probed yet. A parent that found neither has children that find
        // neither, and their fork pays nothing: a daemon started later is
        // not noticed by the parent either.
        idled_tried_ = parent_probed && !parent_tracked;
        idledProbeEarly();
#ifdef __linux__
        // (Only the process's compressor is ever reset for a fork.)
        if (fdguard::any()) fdguard::ownerIs(static_cast<int>(syscall(SYS_getpid)));
#endif
        fdguard::refresh();
        // The youngtrace descriptors' open files are shared with the parent,
        // and each holds one scan's output: the child opens its own.
        ytCloseAll();
        // The child inherits the userfaultfd but not the registration (no
        // UFFD_FEATURE_EVENT_FORK), so it must choose and register afresh.
        if (int ufd = s_uffd_fd_.exchange(-1); ufd >= 0) close(ufd);
        vm::g_after_remap_track_hook = nullptr;
        write_tracker_ = WriteTracker::kUnprobed;
        // Spill file: the child inherited the parent's MAP_SHARED mapping of the
        // (unlinked) parent spill file plus the in-memory SpillStore offsets/
        // free-list, which are process-local. Continuing to use them would
        // corrupt both processes' bump cursors, and the parent may hole-punch a
        // region out from under the child. So before dropping the inherited
        // mapping, copy every kTierSpilled blob's bytes back into the child's
        // COW-private anonymous CompressStore and re-tag it kTierDeep — a plain
        // byte copy (no decompress needed; comp_size/algo are preserved). Then
        // unmap and reset so the child lazily creates its OWN spill later.
        // Guarded by spilled_count_ so the common (no-spill) fork pays nothing.
        if (spill_.ready() && spilled_count_.load(std::memory_order_relaxed) > 0
            && store_ && compressed_) {
            size_t committed = vm_ ? vm_->committedPages() : 0;
            for (size_t i = 0; i < committed; ++i) {
                if (!page_tier_ || page_tier_[i] != kTierSpilled) continue;
                void* src = compressed_[i].data;
                size_t csz = compressed_[i].compressedSize();
                if (src && spill_.contains(src)) {
                    size_t new_alloc = 0;
                    // The child re-homes every spilled blob into its own
                    // anonymous shared store.
                    void* dst = store_->store(src, csz, &new_alloc, i);
                    if (dst && blob_node_) blob_node_[i] = 0;
                    if (dst) {
                        compressed_[i].set(dst, csz, new_alloc,
                                           compressed_[i].algorithm());
                        page_tier_[i] = kTierDeep;
                    }
                    // If the anonymous store also fails (OOM), leave it tagged
                    // kTierSpilled pointing at the soon-to-be-unmapped blob; an
                    // access would fault — but this is an extreme OOM edge and
                    // far rarer than the wild-store it replaces.
                }
            }
        }
        spilled_count_.store(0, std::memory_order_relaxed);
        if (spill_map_) { munmap(spill_map_, spill_map_size_); spill_map_ = nullptr; }
        fdguard::closeOwn(spill_fd_);
        spill_map_size_ = 0;
        spill_meta_ = nullptr;
        spill_.reset();                // forget inherited parent spill, !ready
        spill_init_done_ = false;      // allow the child to re-init lazily
#endif
    }
private:

    // Work dispatch. Each helper parks on its own word in helper_go_ (a
    // futex): dispatch() bumps and wakes the words of the active helpers
    // only, so an inactive helper sleeps through every tick. The coordinator
    // parks on helpers_pending_, which each active helper decrements when its
    // range is done. helpers_exit_ ends the helpers (releaseHelpers()), never
    // running_: stop() sets running_ while a tick may still dispatch.
    std::atomic<uint32_t> helper_go_[kMaxHelpers]{};
    std::atomic<uint32_t> helpers_pending_{0};
    std::atomic<bool> helpers_exit_{false};
#ifdef SMASH_TEST_HOOKS
public:
    // Fault injection for tests/compressor_shutdown_test.cpp (the idea is
    // upstream #143's). Only in a test binary that defines SMASH_TEST_HOOKS;
    // libsmash never has them. Members, not statics: a second compressor in
    // the process has its own.
    //   test_hold_helpers_         a woken helper gets to its work only once
    //                              stop() has cleared running_
    //   test_fail_helper_create_   start() creates no helper ("EAGAIN")
    //   test_hold_stop_            a stop() waits before it claims running_
    std::atomic<bool> test_hold_helpers_{false};
    std::atomic<bool> test_fail_helper_create_{false};
    std::atomic<bool> test_fail_coord_create_{false};  // nor a coordinator
    std::atomic<bool> test_hold_stop_{false};
    std::atomic<uint32_t> test_stop_waiting_{0};   // stop() calls at the hold
    std::atomic<uint32_t> test_coord_sleeps_{0};   // steps of the coordinator's sleep begun
    std::atomic<uint32_t> test_stop_joins_{0};     // stop() calls that went on to join
    std::atomic<uint64_t> test_dispatch_waits_{0}; // dispatches that woke a helper
    std::atomic<uint64_t> test_ticks_{0};          // ticks completed
    // Restore atomicity (from upstream #156; tests/restore_race_test.cpp,
    // which preloads libsmash_testhooks). SMASH_TEST_RESTORE_GAP_US=N, read
    // in the constructor's settings: restorePageContents sleeps N us between
    // its two steps, the contents and the protection, whichever order a path
    // takes them in. With the contents first the sleep changes nothing; with
    // the protection first it is the window another thread stores into.
    // test_restore_gaps_ counts the restores that slept.
    uint32_t cfg_test_restore_gap_us_ = 0;
    std::atomic<uint64_t> test_restore_gaps_{0};
    void testRestoreGap() {
        const uint32_t gap = cfg_test_restore_gap_us_;
        if (!gap) return;
        test_restore_gaps_.fetch_add(1, std::memory_order_relaxed);
#ifdef __linux__
        // Raw: this runs in the fault handler.
        struct timespec ts{static_cast<time_t>(gap / 1000000u), static_cast<long>(gap % 1000000u) * 1000L};
        syscall(SYS_nanosleep, &ts, nullptr);
#else
        usleep(gap);
#endif
    }
    // Restore order (from upstream #167; tests/restore_order_test.cpp).
    // testReopened(page) stands wherever a restore, or the undo of a
    // compression attempt, has just made `page` accessible: it hands the
    // page to the test's callback (smash_test_set_gap_callback) and sleeps
    // the gap, so a store from another thread lands exactly there. Whatever
    // the code does next must leave that store alone. The switches force
    // the paths that otherwise need a host at its VMA cap or without
    // /proc/self/mem:
    //   SMASH_TEST_NO_SELF_MEM=1             writeViaMem fails
    //   SMASH_TEST_FAIL_RESTORE_MPROTECT=N   the next N mprotects after a
    //                                        restore's write "fail"
    //   SMASH_TEST_FAIL_PROTNONE=1           compressPage's own PROT_NONE
    //                                        (and its remap) "fail"
    //   SMASH_TEST_FAIL_STORE=1              the blob store "is full"
    //   SMASH_TEST_FAIL_RESIDENT_MPROTECT=N  the next N mprotects of
    //                                        makeResidentPageWritable "fail"
    std::atomic<void (*)(void*)> test_reopen_cb_{nullptr};
    std::atomic<uint64_t> test_reopens_{0};
    bool cfg_test_no_self_mem_ = false;
    bool cfg_test_fail_protnone_ = false;
    bool cfg_test_fail_store_ = false;
    std::atomic<int64_t> test_fail_restore_mprotect_{0};
    std::atomic<int64_t> test_fail_resident_{0};
    void testReopened(void* base, size_t n = 1) {
        const uint32_t gap = cfg_test_restore_gap_us_;
        if (!gap) return;
        test_reopens_.fetch_add(1, std::memory_order_relaxed);
        if (auto cb = test_reopen_cb_.load(std::memory_order_acquire))
            for (size_t k = 0; k < n; ++k) cb(static_cast<char*>(base) + k * kPageSize);
#ifdef __linux__
        struct timespec ts{static_cast<time_t>(gap / 1000000u), static_cast<long>(gap % 1000000u) * 1000L};
        syscall(SYS_nanosleep, &ts, nullptr);
#else
        usleep(gap);
#endif
    }
    // One of a counted number of forced failures.
    static bool testTake(std::atomic<int64_t>& left) {
        int64_t v = left.load(std::memory_order_relaxed);
        while (v > 0)
            if (left.compare_exchange_weak(v, v - 1, std::memory_order_relaxed)) return true;
        return false;
    }
    bool testNoSelfMem() const { return cfg_test_no_self_mem_; }
    bool testFailProtNone() const { return cfg_test_fail_protnone_; }
    bool testFailStore() const { return cfg_test_fail_store_; }
    bool testFailRestoreMprotect() { return testTake(test_fail_restore_mprotect_); }
    bool testFailResidentMprotect(void* page) {
        if (!testTake(test_fail_resident_)) return false;
        test_reopens_.fetch_add(1, std::memory_order_relaxed);
        if (auto cb = test_reopen_cb_.load(std::memory_order_acquire)) cb(page);
        return true;
    }
private:
#else
    static void testReopened(void*, size_t = 1) {}
    static constexpr bool testNoSelfMem() { return false; }
    static constexpr bool testFailProtNone() { return false; }
    static constexpr bool testFailStore() { return false; }
    static constexpr bool testFailRestoreMprotect() { return false; }
    static constexpr bool testFailResidentMprotect(void*) { return false; }
#endif
    // The non-deferred compressPage gives a page back uncompressed (its
    // bucket's verdict, the ratio gate, a store that is full, a PROT_NONE
    // the kernel refused). The page has been PROT_READ since the snapshot
    // and was never dropped, so it holds its newest bytes and a store made
    // since waits in the fault handler for the lock held here: only the
    // write permission goes back. This used to copy the snapshot back as
    // well (from upstream #167), over whatever another thread stored between
    // the mprotect and the copy, and over a slot that was handed out after
    // zeroFreeSlots read the span's bitmap (the snapshot has it zeroed).
    // And where the mprotect was refused it mapped a fresh page first. If
    // it is refused now the page stays PROT_READ: a store faults and the
    // handler's ACTIVE case makes the page writable.
    void handBackSnapshotPage(void* page_addr) {
        vm::protectPages(page_addr, kPageSize, true, true);
        testReopened(page_addr);
    }
    // The same when the page was already recorded as compressed: its blob
    // goes too (it was left in the store, with compressed_ pointing at it).
    void handBackStoredPage(size_t page_idx, void* page_addr) {
        handBackSnapshotPage(page_addr);
        releaseBlob(page_idx);
        compressed_[page_idx] = {};
        if (page_tier_) page_tier_[page_idx] = kTierNone;
    }
    int current_phase_ = 0;  // 1=access, 2=compress, 3=monitor

    // ── Adaptive worker scaling ────────────────────────────────────────
    //
    // The next tick runs with twice as many default workers as there is
    // work for:
    //
    //   N = ⌈2 x load⌉
    //
    // where the load is the CPU time the default workers spent inside this
    // tick's phases (tick_busy_ns_, added up by executePhase) divided by the
    // wall time since the previous tick started, smoothed: up at once, down
    // a quarter of the way per tick. Twice, so that a tick takes no longer
    // than the sleep between two (worker_scaling.h, which also says why the
    // measure is CPU time per unit of time and no longer a ratio of page
    // counts). Every phase counts, not compression alone: a heap with
    // nothing left to compress still has to be scanned.
    // Workers are pre-allocated up to kMaxCompressorWorkers; helper threads
    // exist from start() and park when not needed.
    int active_workers_{kCompressorWorkers};  // current active count (runtime)
    int helpers_created_ = 0;  // how many helper threads have been pthread_create'd

    // Per-worker counters for the current tick (reset each tick)
    std::atomic<uint32_t> worker_pages_eligible_[kMaxCompressorWorkers]{};
    std::atomic<uint32_t> worker_pages_compressed_[kMaxCompressorWorkers]{};
    // Lifetime totals per worker (balance diagnostics: smash_worker_balance_info).
    uint64_t worker_total_compressed_[kMaxCompressorWorkers]{};
    // Dynamic slices: each phase's range [0, slice_end_) is handed out in
    // slices of slice_pages_ to whichever worker asks next (executePhase),
    // instead of a static per-worker partition. With the partition, a heap
    // whose live pages sat in one worker's eighth had that worker carry the
    // phase while seven idled at the barrier. A slice is a multiple of the
    // chunk and of kMaxWatchGroup (coarse watching needs a group inside one
    // call), at least kSliceMinPages, and about 1/16 of a worker's share so
    // the imbalance is bounded at a slice.
    static constexpr size_t kSliceMinPages = 4096;   // 16 MiB
    // A yt run's node past its first member is verified by sampling one page
    // per kYtSampleStride with move_pages, at most kYtSampleMax per call
    // (ytMarkItem).
    static constexpr uint64_t kYtSampleStride = 64;  // 256 KiB
    static constexpr size_t kYtSampleMax = 256;
    std::atomic<size_t> slice_cursor_{0};
    size_t slice_pages_ = kSliceMinPages;
    size_t slice_end_ = 0;
    // SMASH_TICK_PAGE_BUDGET: pages one tick may compress (0: no limit); the
    // tick's count, the most any tick compressed, and the eligible pages the
    // budget turned away (they stay cold and are offered next tick).
    uint64_t cfg_tick_page_budget_ = 0;
    // SMASH_LOCKED_RELEASE=1: releaseCompressedPages takes every page's lock,
    // as it did (for measuring, and should the lock-free path be suspected).
    bool lockfree_release_ = true;
    // SMASH_TEST_CLAIM_DELAY_US=N (tests): compressPage sleeps N microseconds
    // holding the lock of a page it has found ACTIVE and not yet claimed.
    unsigned test_claim_delay_us_ = 0;
    std::atomic<uint64_t> tick_reserved_{0};     // budget slots taken this tick
    std::atomic<uint64_t> tick_compressed_{0};   // pages stored this tick
    std::atomic<uint64_t> tick_compressed_max_{0};
    std::atomic<uint64_t> budget_turned_away_{0};

    // ── Shadow cap (from upstream #104) ───────────────────────────────────
    // Deferred reclaim keeps a compressed page's frame next to its blob until
    // Phase B has seen it unwritten for getDeferredReclaimDelay() ticks, so
    // every blob byte of a COMPRESSED_SHADOW page is memory the process did
    // not hold before. When a whole heap goes cold at once, all of it is in
    // that state together: RSS rose 17-24 % above the end-of-fill level
    // before it fell. The blob bytes in shadow are therefore capped at
    // 1/SMASH_SHADOW_CAP_DIV of the committed heap (default 8, 0 = no cap),
    // and never below kMinShadowCap, so that a small heap is not slowed.
    //
    // Phase B counts what it leaves in shadow while it walks (no scan of its
    // own: upstream rescans the committed range each tick while shadow pages
    // exist); the coordinator then sets the tick's budget, and every page
    // that becomes a shadow takes its blob's bytes off it. A page that finds
    // the budget spent stays as it is, cold streak intact, like one the tick
    // budget turns away.
    static constexpr int64_t kMinShadowCap = int64_t{4} << 20;
    int cfg_shadow_cap_div_ = 8;
    std::atomic<bool> shadow_cap_on_{false};      // this tick
    std::atomic<int64_t> shadow_budget_{0};       // blob bytes that may still go to shadow this tick
    std::atomic<int64_t> shadow_out_{0};          // blob bytes Phase B left in shadow (summed by its threads)
    std::atomic<int64_t> shadow_out_max_{0};      // the most Phase B ever left
    std::atomic<int64_t> shadow_cap_last_{0};     // the last tick's cap in bytes
    std::atomic<uint64_t> shadow_turned_away_{0};

    bool shadowCapSpent() const {
        return (shadow_cap_on_.load(std::memory_order_relaxed) &&
                shadow_budget_.load(std::memory_order_relaxed) <= 0) ||
               guardSpent();
    }
    // n pages found shadowCapSpent(): counted for whichever budget was spent.
    void noteShadowTurnedAway(uint64_t n) {
        if (shadow_cap_on_.load(std::memory_order_relaxed) &&
            shadow_budget_.load(std::memory_order_relaxed) <= 0)
            shadow_turned_away_.fetch_add(n, std::memory_order_relaxed);
        if (guardSpent()) guard_turned_away_.fetch_add(n, std::memory_order_relaxed);
    }

    // ── Peak guard (SMASH_PEAK_GUARD=1, opt-in; from upstream #125) ───────
    // A cold wave must not lift RSS above the process's own high-water mark.
    // The shadow cap bounds the blobs in shadow at an eighth of the heap, and
    // when the wave comes at the end of a fill that eighth is all above the
    // peak. With the guard a tick may put into shadow only as many blob
    // bytes as lie between RSS and the high-water mark, and never fewer than
    // kMinShadowCap. Reclaimed frames widen the room, so the wave grows from
    // tick to tick instead of arriving at once. Deferred reclaim only (in
    // the other mode a page's frame goes when its blob comes), and not in
    // observe mode, where RSS says nothing of what a run would hold.
    bool cfg_peak_guard_ = false;
    std::atomic<bool> guard_on_{false};           // this tick
    std::atomic<int64_t> guard_budget_{0};        // blob bytes that may still go to shadow this tick
    std::atomic<int64_t> guard_budget_last_{0};   // what the last tick started with
    std::atomic<uint64_t> guard_turned_away_{0};
    bool guardSpent() const {
        return guard_on_.load(std::memory_order_relaxed) &&
               guard_budget_.load(std::memory_order_relaxed) <= 0;
    }
    // The process's high-water mark of resident memory in KiB, 0 if unknown.
    static uint64_t hwmKb() {
#if defined(__linux__)
        const int fd = static_cast<int>(::syscall(SYS_openat, AT_FDCWD, "/proc/self/status",
                                                  O_RDONLY | O_CLOEXEC));
        if (fd < 0) return 0;
        char buf[2048];   // VmHWM is in the first kilobyte
        const ssize_t n = ::syscall(SYS_read, fd, buf, sizeof(buf) - 1);
        ::syscall(SYS_close, fd);
        if (n <= 0) return 0;
        buf[n] = '\0';
        const char* p = std::strstr(buf, "VmHWM:");
        if (!p) return 0;
        p += 6;
        while (*p == ' ' || *p == '\t') ++p;
        uint64_t kb = 0;
        for (; *p >= '0' && *p <= '9'; ++p) kb = kb * 10 + static_cast<uint64_t>(*p - '0');
        return kb;
#elif defined(__APPLE__)
        mach_task_basic_info_data_t info;
        mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
        if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                      reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS)
            return 0;
        return info.resident_size_max / 1024;
#else
        return 0;
#endif
    }
    // Coordinator, after Phase B, with the shadow budget.
    void armPeakGuard(bool ran) {
        guard_on_.store(false, std::memory_order_relaxed);
        if (!ran || !cfg_peak_guard_ || obs_stage_) return;
        const uint64_t hwm = hwmKb(), rss = residentKb();
        if (!hwm || !rss) return;   // unknown: no guard, rather than a guess
        int64_t room = hwm > rss ? static_cast<int64_t>((hwm - rss) * 1024) : 0;
        if (room < kMinShadowCap) room = kMinShadowCap;
        guard_budget_last_.store(room, std::memory_order_relaxed);
        guard_budget_.store(room, std::memory_order_relaxed);
        guard_on_.store(true, std::memory_order_relaxed);
    }

    // ── Eager fill (SMASH_EAGER_FILL=1, opt-in; from upstream #125) ───────
    // A bulk load writes each page once and moves on, and none of it is
    // cold until the cold timeout after its last write: the process peaks
    // at the whole fill, uncompressed. While the committed heap grows fast
    // (updateGrowth), a page that a scan reports written for the first time
    // is a fill page (fill_mark_). A fill page that then goes one whole tick
    // unwritten has its idle count raised to the cold floor, once, and from
    // there it is any cold page: the read check, every back-off and both
    // gates apply, and the ROI gate sees a page at its floor.
    //
    // Written, not seen: a block is allocated before it is filled, and its
    // pages are live from the allocation on. Marked when first seen (as
    // upstream marks them), all 192 MiB of a block filled over 8 s were
    // raised in the first tick and compressed unwritten, and every write
    // after that was a fault on a compressed page: 37 thousand of them, and
    // three times the fill's system time (test_peak_fill_ahead).
    //
    // Upstream compresses a fill page at a floor of 1, through a flag it
    // carries from Phase 2 into compressPage. Here the page takes the way a
    // cold hint takes (hint_cold_), so it also goes through the read check:
    // a fill page that is read all the time is not compressed.
    //
    // A page compressed after the raise is an eager one until it has stayed
    // compressed for kRcDecayColdTicks (it then counts as kept for its
    // bucket, like any page) or is seen resident again. The latter is a
    // page that came back: counted, and its fault does not count against
    // its bucket, whose verdict is about pages that waited out the floor.
    // Once more than a quarter of the eager compressions have come back (of
    // at least kEagerSelfCheckMin), the raise stops for the rest of the
    // process. Upstream counts a fault back at any later time, so a load
    // that is served from for hours afterwards switches eager fill off and
    // its pages never count for their bucket.
    enum : uint8_t { kFillUnseen = 0, kFillSeen = 1, kFillPage = 2, kFillRaised = 3, kFillEagerDone = 4 };
    bool cfg_eager_fill_ = false;
    uint32_t cfg_eager_tail_ticks_ = 1;      // SMASH_EAGER_FILL_TAIL: ticks it stays on after growth stops
    uint8_t* fill_mark_ = nullptr;           // per page; null unless SMASH_EAGER_FILL=1
    std::atomic<bool> growth_active_{false}; // the coordinator's, read by the phases
    std::atomic<bool> eager_on_{false};
    uint32_t growth_quiet_ticks_ = 0;
    size_t growth_prev_committed_ = 0;
    std::atomic<uint64_t> eager_raised_{0};      // counts raised to the floor
    std::atomic<uint64_t> eager_compressed_{0};  // of those, compressed
    std::atomic<uint64_t> eager_refaulted_{0};   // of those, seen resident again
    static constexpr size_t kGrowthMinPages = (size_t{4} << 20) / kPageSize;   // 4 MiB a tick
    static constexpr uint64_t kEagerSelfCheckMin = 256;

    // Coordinator, before Phase 1: is the heap in a fill?
    void updateGrowth(size_t committed) {
        const size_t prev = growth_prev_committed_;
        growth_prev_committed_ = committed;
        const size_t need = std::max(kGrowthMinPages, prev / 64);
        const bool growing = committed > prev && committed - prev >= need;
        growth_active_.store(growing, std::memory_order_relaxed);
        growth_quiet_ticks_ = growing ? 0 : growth_quiet_ticks_ + 1;
        const uint64_t done = eager_compressed_.load(std::memory_order_relaxed);
        const uint64_t back = eager_refaulted_.load(std::memory_order_relaxed);
        const bool thrashing = done >= kEagerSelfCheckMin && back * 4 > done;
        eager_on_.store(!thrashing && growth_quiet_ticks_ <= cfg_eager_tail_ticks_,
                        std::memory_order_relaxed);
    }

    // Phase 1, a resident page (fill_mark_ is set), before this scan's
    // report is taken. eager_to: what a raise sets the count to.
    void fillTrack(size_t i, bool growing, bool eager, uint8_t eager_to) {
        const uint8_t m = __atomic_load_n(&fill_mark_[i], __ATOMIC_RELAXED);
        uint8_t to = m;
        if (m == kFillEagerDone) {
            // Resident again after an eager compression: faulted back, or
            // written while its frame was still there. Not written once.
            eager_refaulted_.fetch_add(1, std::memory_order_relaxed);
            to = kFillSeen;
        } else if (m == kFillPage && !growing && !eager) {
            to = kFillSeen;   // the fill is over: the page waits like any other
        } else if (m == kFillRaised && cold_count_[i] < eager_to) {
            // Its count has been started again since the raise (an access, a
            // compression that failed): whatever compresses it later is not
            // the raise. A raised page whose count stands stays one after
            // the fill is over, until it is compressed: made an ordinary
            // page then, the last second of every fill came back against
            // its bucket.
            to = kFillSeen;
        }
        if (to != m) __atomic_store_n(&fill_mark_[i], to, __ATOMIC_RELAXED);
    }
    bool eagerPage(size_t i) const {
        return fill_mark_ && __atomic_load_n(&fill_mark_[i], __ATOMIC_RELAXED) == kFillEagerDone;
    }
    // Coordinator, after Phase B (ran: Phase B ran this tick in deferred mode).
    void armShadowBudget(bool ran, size_t committed) {
        shadow_cap_on_.store(false, std::memory_order_relaxed);
        if (!ran || cfg_shadow_cap_div_ <= 0) return;
        // Observe mode: no page is in shadow, and the blobs of the pages that
        // would be are what a run's cap counts.
        const int64_t out = obs_stage_ ? obs_.shadow_blob.load(std::memory_order_relaxed)
                                       : shadow_out_.load(std::memory_order_relaxed);
        if (out > shadow_out_max_.load(std::memory_order_relaxed))
            shadow_out_max_.store(out, std::memory_order_relaxed);
        int64_t cap = static_cast<int64_t>(committed * kPageSize) / cfg_shadow_cap_div_;
        if (cap < kMinShadowCap) cap = kMinShadowCap;
        shadow_cap_last_.store(cap, std::memory_order_relaxed);
        shadow_budget_.store(cap - out, std::memory_order_relaxed);
        shadow_cap_on_.store(true, std::memory_order_relaxed);
    }
public:
    // Test hook (smash_peak_info): eager fill and the peak guard.
    struct PeakInfo {
        bool growing = false, eager_on = false, guard_on = false;
        uint64_t raised = 0, compressed = 0, back = 0, guard_turned_away = 0;
        int64_t guard_budget = 0;
    };
    PeakInfo peakInfo() const {
        PeakInfo p;
        p.growing = growth_active_.load(std::memory_order_relaxed);
        p.eager_on = eager_on_.load(std::memory_order_relaxed);
        p.guard_on = guard_on_.load(std::memory_order_relaxed);
        p.raised = eager_raised_.load(std::memory_order_relaxed);
        p.compressed = eager_compressed_.load(std::memory_order_relaxed);
        p.back = eager_refaulted_.load(std::memory_order_relaxed);
        p.guard_turned_away = guard_turned_away_.load(std::memory_order_relaxed);
        p.guard_budget = guard_budget_last_.load(std::memory_order_relaxed);
        return p;
    }
private:

    // CPU time the default workers have spent in this tick's phases so far
    // (reset at the start of a tick), when this tick and the one before it
    // started, and the count they lead to.
    std::atomic<uint64_t> tick_busy_ns_{0};
    uint64_t tick_start_ns_ = 0, tick_period_ns_ = 0;
    WorkerScaler worker_scaler_;

    // ── Helper methods ────────────────────────────────────────────────────

    // Soft-dirty ROI gate active? (env-driven, via ROIConfig). Cached read.
    static bool cfgSoftdirtyRoi() {
        return ROIConfig::instance().softdirty_roi;
    }

    uint8_t lookupSizeClass(size_t page_idx) {
        if (!page_map_) return 0;
        void* addr = vm_->pageAddress(page_idx);
        Span* span = page_map_->get(reinterpret_cast<uintptr_t>(addr));
        if (!span) return 0;
        return span->size_class;
    }

    // Read both arena_id and the bucket index in a single page-map lookup.
    // For slab spans, bucket == span->size_class. For large-alloc spans,
    // bucket == largeSizeClass(span->page_count) — slots in the
    // [kNumClasses, kTotalBucketsPerArena) range. Returns false on unmapped
    // pages. Naming kept as `sc` so existing callers compile unchanged; the
    // value is "bucket" semantically, not raw size_class.
    //
    // `cache` (compressor threads only) also resolves a page INSIDE a large
    // block, which the page map does not know: a large block registers only
    // its first page (O(1) malloc/free). Without it every such page found no
    // span, so in SMASH_LARGE_ONLY=1 the whole heap had no bucket statistics
    // — no ratio samples, no per-bucket hints, and the ROI gate always took
    // the optimistic no-data branch (large_bucket_stats_test). The fault
    // handler passes none and stays O(1). Never use this for dictionary
    // choice at decompression: lookupSizeClass() must keep its old answer.
    bool lookupSpanInfo(size_t page_idx, uint8_t& arena_id, uint8_t& sc,
                        SpanCache* cache = nullptr) {
        arena_id = 0; sc = 0;
        if (!page_map_) return false;
        Span* span = spanOfPage(page_idx, cache);
        if (!span) return false;
        arena_id = span->arena_id;
        if (span->is_large) {
            sc = largeSizeClass(span->page_count);
        } else {
            sc = span->size_class;
        }
        return true;
    }

    // The span owning contiguous page `page_idx`. The page map knows a slab
    // span's every page but only a large block's first; with a cache, a page
    // the map does not know is resolved through the cache, or by walking
    // back to the nearest registered page and checking that its large block
    // covers this one (once per block per worker, then cached).
    // SMASH_LARGE_STATS=0 turns the resolution off.
    Span* spanOfPage(size_t page_idx, SpanCache* cache) {
        auto at = [&](size_t p) {
            return page_map_->get(reinterpret_cast<uintptr_t>(vm_->pageAddress(p)));
        };
        Span* s = at(page_idx);
        if (s || !cache || !large_stats_ || page_idx >= vm_->contigPages()) return s;
        for (const auto& e : cache->e)
            if (e.span && page_idx >= e.base && page_idx < e.base + e.pages && at(e.base) == e.span)
                return e.span;
        constexpr size_t kMaxWalk = size_t{1} << 20;   // 4 GiB of 4 KiB pages
        for (size_t p = page_idx, n = 0; p-- > 0 && n < kMaxWalk; ++n) {
            Span* c = at(p);
            if (!c) continue;
            if (!c->is_large || p + c->page_count <= page_idx) return nullptr;
            auto& slot = cache->e[cache->next++ % 4];
            slot.span = c;
            slot.base = p;
            slot.pages = c->page_count;
            return c;
        }
        return nullptr;
    }

    // Index into the per-(arena, bucket) ROI stats array. `sc` is the
    // unified bucket index in [0, kTotalBucketsPerArena).
    // Note: arena_id is now ASLR-resilient (computed via stableCallsiteHash
    // in SmashHeap::callsiteArena), so profile data keyed by (arena_id, sc)
    // is stable across runs.
    static inline size_t statsIndex(uint8_t arena_id, uint8_t sc) {
        return static_cast<size_t>(arena_id) * kTotalBucketsPerArena +
               static_cast<size_t>(sc);
    }

    // Soft-dirty ROI: fold one re-dirty observation for `page_idx` into its
    // (arena,bucket) EMA. `rewritten` = a write hit the page after we
    // decompressed it (blob would have been invalidated) vs a read-only touch
    // (blob would have survived). Routed to worker 0's stats — the canonical
    // sink, same convention as decompress_count attribution.
    void recordRedirtyForPage(size_t page_idx, bool rewritten) {
        uint8_t arena_id, sc;
        if (!lookupSpanInfo(page_idx, arena_id, sc)) return;
        if (sc >= kTotalBucketsPerArena) return;
        size_t bidx = statsIndex(arena_id, sc);
        if (bidx < kBucketTableLen)
            worker(0).sc_stats[bidx].recordRedirty(rewritten);
    }

    // Whether two nearby pages belong to the same allocation. A slab span
    // registers every page in the page map, but a large block only its
    // FIRST (O(1) malloc/free): a page inside one looks up as nothing. So
    // when both are registered they must be the same span; otherwise they
    // are in the same large block exactly when no span starts in between
    // — (lo, hi] has no registered page. Looking both up and requiring a
    // match made the fault prefetch skip every neighbour inside a large
    // block: reading a compressed 2 MiB block took 512 faults
    // (prefetch_large_test). Meant for the few pages of a prefetch window.
    bool sameSpan(size_t page_a, size_t page_b) {
        if (!page_map_) return false;
        auto at = [&](size_t p) {
            return page_map_->get(reinterpret_cast<uintptr_t>(vm_->pageAddress(p)));
        };
        Span* sa = at(page_a);
        Span* sb = at(page_b);
        if (sa && sb) return sa == sb;
        const size_t lo = std::min(page_a, page_b), hi = std::max(page_a, page_b);
        for (size_t p = lo + 1; p <= hi; ++p)
            if (at(p)) return false;
        // Pages past the contiguous arena are indexed by registration
        // order, not address: no ordering to reason from.
        return hi < vm_->contigPages();
    }

    // Non-temporal zero: avoids cache pollution when zeroing cold page data.
    // All object slots are 16-byte aligned with sizes that are multiples of 16.
    static void ntZeroMemory(void* dst, size_t size) {
#if defined(__clang__)
        auto* p = static_cast<uint64_t*>(dst);
        size_t n = size / 8;  // always even since size % 16 == 0
        for (size_t i = 0; i < n; i += 2) {
            __builtin_nontemporal_store(static_cast<uint64_t>(0), &p[i]);
            __builtin_nontemporal_store(static_cast<uint64_t>(0), &p[i + 1]);
        }
#elif defined(__x86_64__) || defined(_M_X64)
        auto* p = static_cast<uint64_t*>(dst);
        size_t n = size / 8;
        for (size_t i = 0; i < n; i += 2) {
            _mm_stream_si64(reinterpret_cast<long long*>(&p[i]), 0);
            _mm_stream_si64(reinterpret_cast<long long*>(&p[i + 1]), 0);
        }
        _mm_sfence();
#else
        std::memset(dst, 0, size);
#endif
    }

    // Zero freed slots in the scratch buffer before compression.
    // All freed slots are zeroed here (deferred from free() to avoid critical-path overhead).
    // True iff the (page-aligned) snapshot buffer is entirely zero.
    // Non-zero pages exit at the first non-zero 64-byte group.
    static bool pageIsAllZero(const void* buf) {
        auto* p = static_cast<const uint64_t*>(buf);
        constexpr size_t kWords = kPageSize / sizeof(uint64_t);
        for (size_t i = 0; i < kWords; i += 8) {
            uint64_t acc = p[i] | p[i + 1] | p[i + 2] | p[i + 3] |
                           p[i + 4] | p[i + 5] | p[i + 6] | p[i + 7];
            if (acc != 0) return false;
        }
        return true;
    }

    void zeroFreeSlots(void* page_buf, size_t page_idx) {
        if (!page_map_) return;
        void* page_addr = vm_->pageAddress(page_idx);
        if (!page_addr) return;  // External page untracked
        Span* span = page_map_->get(reinterpret_cast<uintptr_t>(page_addr));
        if (!span || span->is_large || span->object_size == 0) return;

        uintptr_t span_base = reinterpret_cast<uintptr_t>(span->base);
        uintptr_t page_start = reinterpret_cast<uintptr_t>(page_addr);
        size_t obj_size = span->object_size;

        size_t page_off = page_start - span_base;
        size_t page_end_off = page_off + kPageSize;

        // First slot that could overlap this page
        size_t first_slot = page_off / obj_size;

        for (size_t slot = first_slot; slot < span->object_count; ++slot) {
            size_t slot_start = slot * obj_size;
            if (slot_start >= page_end_off) break;
            size_t slot_end = slot_start + obj_size;

            // Check if free (bitmap bit 1 = free)
            if (!(__atomic_load_n(&span->bitmap[slot / 64], __ATOMIC_RELAXED) & (1ULL << (slot % 64)))) continue;

            // Overlap with this page
            size_t zero_start = (slot_start > page_off) ? slot_start : page_off;
            size_t zero_end = (slot_end < page_end_off) ? slot_end : page_end_off;
            if (zero_start >= zero_end) continue;

            size_t buf_offset = zero_start - page_off;
            ntZeroMemory(static_cast<char*>(page_buf) + buf_offset, zero_end - zero_start);
        }
    }

    // Would a snapshot of this page be all zero once zeroFreeSlots() has run
    // on it? True when every byte outside a free slot is zero. `bytes` is
    // the page itself or a copy of it, or null: then nothing is read, and
    // the answer is true only for a page that holds nothing but free slots.
    // The bitmap is read without the slab lock, as zeroFreeSlots() reads it.
    bool zeroOutsideFreeSlots(const void* bytes, size_t page_idx) const {
        if (bytes && pageIsAllZero(bytes)) return true;
        if (!page_map_) return false;
        const auto page_start = reinterpret_cast<uintptr_t>(vm_->pageAddress(page_idx));
        if (!page_start) return false;
        Span* span = page_map_->get(page_start);
        if (!span || span->is_large || span->object_size == 0) return false;
        const size_t obj_size = span->object_size;
        const size_t page_off = page_start - reinterpret_cast<uintptr_t>(span->base);
        const auto* p = static_cast<const unsigned char*>(bytes);
        for (size_t off = 0; off < kPageSize;) {
            const size_t slot = (page_off + off) / obj_size;
            size_t seg_end = kPageSize;
            bool is_free = false;
            if (slot < span->object_count) {
                const size_t slot_end = (slot + 1) * obj_size - page_off;
                if (slot_end < seg_end) seg_end = slot_end;
                const uint64_t w = __atomic_load_n(&span->bitmap[slot / 64], __ATOMIC_ACQUIRE);
                is_free = (w >> (slot % 64)) & 1;
            }
            if (!is_free) {
                if (!p) return false;
                for (size_t k = off; k < seg_end; ++k)
                    if (p[k]) return false;
            }
            off = seg_end;
        }
        return true;
    }

    // Does anything tell phase 1 that an ACTIVE page was written? Not
    // necessarily every write: soft-dirty loses one that lands between a
    // tick's read of the bits and its clear of them, and PROT_READ
    // monitoring one to a page that is waiting to be armed.
    bool writesReported() const {
        if (write_tracker_ == WriteTracker::kNone) return false;
        return !(write_tracker_ == WriteTracker::kProtRead && cfg_no_monitor_);
    }

    // The ROI gate's look at a page its bucket's statistics have declined
    // (compressPage, page lock held): would its snapshot be all zero? Only
    // a hint. The page may be written again before the snapshot, and the
    // snapshot is what decides.
    //
    // A page that holds nothing but free slots is answered from the span's
    // bitmap. Any other page has to be read, and reading it is not free of
    // consequences: it brings a swapped page back, sets the accessed bit
    // the kernel ages pages by (and the idle and yt trackers read), and
    // can take a NUMA hinting fault (reading every declined page of 2 GiB
    // of random bytes, 2.1M reads: 2.3 s of system time in one of six runs
    // and 0.13-0.32 s in the others, against 0.10-0.13 s without). So a
    // page is read once for each time it may have changed: `seen` says it
    // was declined or failed since its last reported access, which is when
    // its back-off count was last cleared, and every way that count leaves
    // 0 has read the page and found it not zero. Unread, it is still not
    // zero. `looked` is set when the page was read.
    //
    // The read stops at the first byte that is not zero. An ACTIVE page is
    // PROT_RW; one that an earlier reclaim left PROT_NONE is announced like
    // a direct snapshot read, and the handler makes it PROT_RW. A watched
    // page the caller made readable is PROT_READ. A watched page that it
    // did not is PROT_READ or, once escalated, PROT_NONE: that one is read
    // through /proc/self/mem, which leaves its protection alone, and where
    // that is not available it is announced too.
    bool readsAsZero(size_t page_idx, PageState st, bool readable, bool seen,
                     CompressWorker& worker, bool& looked) {
        void* page_addr = vm_->pageAddress(page_idx);
        if (!page_addr) return false;
        if (seen) return zeroOutsideFreeSlots(nullptr, page_idx);
        looked = true;
        pc_.cp_roi_look.fetch_add(1, std::memory_order_relaxed);
        if (st == PageState::ACTIVE_MONITORING && !readable &&
            readPageViaMem(page_addr, worker.page_buf))
            return zeroOutsideFreeSlots(worker.page_buf, page_idx);
        t_snapshot_page_plus1 = page_idx + 1;
        const bool zero = zeroOutsideFreeSlots(page_addr, page_idx);
        t_snapshot_page_plus1 = 0;
        return zero;
    }

    // A scanning tracker (idle, yt) takes any read of a page for the
    // application's: the gate's look at a declined page, and the snapshot
    // of a page whose compression then fails or whose unit is rolled back.
    // At the page's next scan the mark is gone and phase 1 counts an
    // access, which clears the back-off count: the count the failed attempt
    // has just raised, and the one that tells the gate it has read the page
    // (readsAsZero). So a failed compression was tried again one cold floor
    // later, every time, where the other trackers back it off to
    // kMaxEffectiveFloorTicks, and the gate read a declined page again each
    // time a probe had sent it to the codec (issue #52).
    //
    // Every read that leaves the page ACTIVE is recorded here, and phase 1
    // lets the page keep its back-off count through the scan that reports
    // the read. The cold count is cleared as for any access: whether the
    // application touched the page as well cannot be told, and a page must
    // never look idle through an access. What is lost is a change of
    // content made between the read and that scan: the count stays, so a
    // failed compression waits out its back-off before the codec sees the
    // new bytes, and a page the gate declined keeps its verdict until it is
    // accessed again or a probe reaches it.
    //
    // A large folio has one accessed bit for all of its pages (the idle
    // bitmap answers through the folio's head, yt reports a huge page as
    // one item), so a read of one page is reported for every page of it.
    // The scan carries the record to each of them (idleScan, ytMarkItem):
    // recorded for the one page only, a look or a probe took the back-off
    // count of the other 511, which were then read again one floor later,
    // and so on for ever (four units of random bytes under SMASH_THP_UNIT:
    // 51 attempts in 60 s, 45 with the record kept per page).
    //
    // Not after a snapshot that failed its verify: that page was written.
    void noteOwnRead(size_t page_idx) {
        if (own_read_ && scanTracker()) own_read_[page_idx] = 1;
        // Observe mode's count of its own reads, for the referenced bits
        // (obsReferencedTick): every read there leaves the page as it was.
        if (observe_) [[unlikely]] obs_.own_reads.fetch_add(1, std::memory_order_relaxed);
    }

    // Phase B's check that a COMPRESSED_SHADOW page is unchanged since its
    // snapshot: the live page against its decompressed blob. The blob came
    // from a snapshot whose free slots zeroFreeSlots() zeroed, while the live
    // page still holds the freed objects' bytes there, so a plain memcmp
    // failed for every page with a dirty free slot: in full mode such a page
    // was compressed, thrown back to ACTIVE with its cold count reset, and
    // compressed again, forever (measured: 1280 of 1370 compressions
    // discarded, 0 of 256 one-live-object pages ever reclaimed). Slots free
    // now are skipped -- their bytes are garbage either way, and the restore
    // gives them the blob's zeros. A slot allocated since the snapshot is
    // compared, so a write to it still discards the page.
    //
    // The bitmap is read without the slab lock, after the page was armed
    // PROT_READ, as zeroFreeSlots() reads it when the snapshot is taken.
    bool shadowMatchesBlob(const void* live, const void* blob) const {
        if (__builtin_memcmp(live, blob, kPageSize) == 0) return true;
        if (!page_map_) return false;
        const auto page_start = reinterpret_cast<uintptr_t>(live);
        Span* span = page_map_->get(page_start);
        if (!span || span->is_large || span->object_size == 0) return false;
        const size_t obj_size = span->object_size;
        const size_t page_off = page_start - reinterpret_cast<uintptr_t>(span->base);
        const auto* l = static_cast<const unsigned char*>(live);
        const auto* b = static_cast<const unsigned char*>(blob);
        for (size_t off = 0; off < kPageSize;) {
            const size_t slot = (page_off + off) / obj_size;
            size_t seg_end = kPageSize;
            bool free_now = false;
            if (slot < span->object_count) {
                const size_t slot_end = (slot + 1) * obj_size - page_off;
                if (slot_end < seg_end) seg_end = slot_end;
                const uint64_t w = __atomic_load_n(&span->bitmap[slot / 64], __ATOMIC_ACQUIRE);
                free_now = (w >> (slot % 64)) & 1;
            }
            if (!free_now && __builtin_memcmp(l + off, b + off, seg_end - off) != 0) return false;
            off = seg_end;
        }
        return true;
    }

    // ── Chunk bitmap management ───────────────────────────────────────────


    // Iterate live pages in [start, end) and call fn(page_idx)
    template<typename Fn>
    void forEachLivePage(size_t start, size_t end, Fn&& fn) {
#ifdef SMASH_ABLATION_NO_CHUNK_BITMAP
        // Linear scan fallback (ablation: measure chunk bitmap contribution)
        for (size_t i = start; i < end; ++i) {
            if (states_->get(i) != PageState::EMPTY && !ownedByRunningNodeGroup(i))
                fn(i);
        }
#else
        size_t start_chunk = start / kChunkSize;
        size_t end_chunk = (end + kChunkSize - 1) / kChunkSize;
        for (size_t c = start_chunk; c < end_chunk; ++c) {
            // A fork is waiting for this tick, or the kill switch is being
            // turned off: stop at the chunk boundary.
            if (tickAbortRequested()) [[unlikely]] return;
            uint64_t mask = live_chunks_[c].load(std::memory_order_relaxed);
            if (mask == 0) continue;
            size_t base = c * kChunkSize;
            if (ownedByRunningNodeGroup(base)) continue;
            while (mask) {
                int bit = __builtin_ctzll(mask);
                size_t idx = base + bit;
                if (idx >= start && idx < end)
                    fn(idx);
                mask &= mask - 1;  // clear lowest set bit
            }
        }
#endif
    }

    // ── Phase implementations ─────────────────────────────────────────────

    // Phase 1: Process access bits and update cold counts
    __attribute__((cold)) void phase1Range(size_t start, size_t end) {
        const bool sd_roi = write_clean_streak_ != nullptr;  // gate on
        uint64_t n_accessed = 0, n_idle = 0;
#ifdef __linux__
        struct rusage ru0{};
        getrusage(RUSAGE_THREAD, &ru0);
#endif
        const auto range_t0 = std::chrono::steady_clock::now();
        const uint32_t cold_floor = coldFloor();
        size_t n_resident = 0;   // SMASH_ADAPTIVE_COLD's measure
        // SMASH_WRITE_TRACK=idle|yt: the scan supplies accessed_ for the
        // slices due this tick; the others are left for their own tick.
        const bool idle_track = scanTracker();
#ifdef __linux__
        if (write_tracker_ == WriteTracker::kIdle) idleScan(start, end);
        else if (write_tracker_ == WriteTracker::kYt) ytScan(start, end);
#endif
        // Coarse watching: each group's uncompressed pages end the scan with
        // the group's lowest cold count (see watch_group_). Watching is what
        // groups save; the idle tracker watches nothing.
        const size_t wg = idle_track ? 1 : watch_group_;
        const bool mig = mig_on_.load(std::memory_order_relaxed);
        const bool hints = hint_on_.load(std::memory_order_relaxed);
        const bool pf_marks = pf_mark_ && pf_marked_.load(std::memory_order_relaxed);
        // A hinted page is put one tick short of the floor, so the count
        // reaches it in this scan like any page's that has waited (Phase 2
        // escalates a watched page only when the count equals the floor).
        const uint8_t hint_to = static_cast<uint8_t>(
            cold_floor > 255 ? 254 : cold_floor > 1 ? cold_floor - 1 : 0);
        const bool placement_tags = g_tag_density || g_refault_probation;
        // SMASH_EAGER_FILL: see fill_mark_.
        uint8_t* const fill = fill_mark_;
        const bool fill_growing = growth_active_.load(std::memory_order_relaxed);
        const bool fill_eager = eager_on_.load(std::memory_order_relaxed);
        const uint8_t eager_to = static_cast<uint8_t>(cold_floor > 254 ? 254 : cold_floor);
        uint64_t n_raised = 0;
        // An allocation's hold (settleAllocPage): a tick of it is used up
        // here. The page's cold wait goes on meanwhile (upstream starts it
        // again at every tick of a hold, and a page a block was handed out
        // on is compressed three ticks later for it: fresh pages at a 3 s
        // floor after 7 s, not 5, test_thrash_backoff's control). The hold
        // alone keeps the page; a write to the block starts the wait.
        const bool alloc_holds = cfg_alloc_settle_ && hold_on_.load(std::memory_order_relaxed);
        size_t grp = ~size_t{0};
        size_t gbuf[kMaxWatchGroup];
        size_t gn = 0;
        auto finishGroup = [&] {
            if (gn > 1) {
                uint8_t m = 255;
                for (size_t k = 0; k < gn; ++k) m = std::min(m, cold_count_[gbuf[k]].load());
                for (size_t k = 0; k < gn; ++k) cold_count_[gbuf[k]] = m;
            }
            gn = 0;
        };
        forEachLivePage(start, end, [&](size_t i) {
            if (wg > 1 && i / wg != grp) {
                finishGroup();
                grp = i / wg;
            }
            PageState st = states_->get(i);
            if (alloc_holds) allocHoldTick(i);
            if (mig) [[unlikely]] {
                uint8_t rm = restore_mark_[i];
                if (rm) restore_mark_[i] = --rm;
                migBitPut(i, rm != 0 || st == PageState::COMPRESSED || st == PageState::COMPRESSING ||
                                 st == PageState::COMPRESSED_SHADOW);
            }
            if (st == PageState::ACTIVE || st == PageState::ACTIVE_MONITORING) {
                ++n_resident;
                if (settle_ticks_[i]) settle_ticks_[i] = 0;
                if (fill) [[unlikely]] fillTrack(i, fill_growing, fill_eager, eager_to);
                if (idle_track && !idleSliceDue(i)) {
                    if (placement_tags) [[unlikely]] publishPlacementTag(i);
                    return;
                }
                // A compressor thread read this page since its last scan,
                // so this scan found its mark gone whatever the application
                // did (noteOwnRead): an access, but not one that makes the
                // last attempt's verdict stale.
                const bool own_read = idle_track && own_read_ && own_read_[i];
                if (own_read) own_read_[i] = 0;
                // Raw WRITE signal (soft-dirty) BEFORE the idle-read augmentation
                // below folds reads in. The soft-dirty ROI machinery needs the
                // write-only bit to track data stability independent of reads.
                const bool written = accessed_[i].load(std::memory_order_relaxed);

                if (sd_roi) {
                    // Per-page write-clean streak: consecutive ticks unwritten.
                    // (Re-dirty classification happens at fault time via the
                    // hardware write-bit, not here — see the decompress path.)
                    if (written) write_clean_streak_[i] = 0;
                    else if (write_clean_streak_[i] < 255) write_clean_streak_[i]++;
                }

                bool accessed = written;
#ifdef __linux__
                // Read detection via idle-page tracking: a page armed idle (in
                // escalateToDeepMonitoring) whose idle bit was CLEARED has been
                // read since — count that as an access, fault-free. soft-dirty
                // (accessed_) only covers writes; this adds the read signal.
                // Only for pages whose arm was verified (see idle_armed_); the
                // flag is consumed by the first read it reports, since the bit
                // stays clear until the page is armed again.
                if (!accessed && idle_armed_ && idle_armed_[i] &&
                    (st == PageState::ACTIVE_MONITORING || (read_armed_ && read_armed_[i]))) {
                    if (idled_) {
                        // The daemon's answer, asked for before this phase.
                        if (i < idled_npages_ && idle_hit_[i]) {
                            accessed = true;
                            idle_armed_[i] = 0;
                        }
                    } else if (idle_read_ok_ == 1) {
                        uint64_t pfn = idlePfnForPage(i);
                        if (pfn && !isPageIdle(pfn)) {           // read since armed
                            accessed = true;
                            idle_armed_[i] = 0;
                        }
                    } else {
                        // Armed through a daemon that is gone: nothing can
                        // answer for the arm. The page is armed afresh
                        // (PROT_NONE now) at its next turn.
                        idle_armed_[i] = 0;
                        if (read_armed_) read_armed_[i] = 0;
                    }
                }
#endif
                // smash_hint_cold since the last scan. What this scan reports
                // of the page is taken to be from before the hint: nothing
                // tells an access before it from one after, and the usual
                // caller has just written what it hints. So the access does
                // not start the cold wait again and is no fault back for a
                // read check; what it says of the contents (the verdict of a
                // failed compression is stale) stands. Dropped instead, the
                // hint did nothing for a block hinted in the tick it was
                // filled in (upstream #124: 0 of 2048 pages compressed).
                bool hinted = false;
                if (hints) [[unlikely]] {
                    const uint8_t hm = __atomic_load_n(&hint_cold_[i], __ATOMIC_RELAXED);
                    // (A hot mark has done its work: the page is marked
                    // accessed, and no claim is under way during Phase 1.)
                    if (hm) __atomic_store_n(&hint_cold_[i], uint8_t{0}, __ATOMIC_RELAXED);
                    if (hm == kHintCold) {
                        hinted = true;
                        if (accessed) {
                            if (!own_read) compress_fail_count_[i] = 0;
                            accessed_[i].store(false, std::memory_order_relaxed);
                            if (group_unwatched_) group_unwatched_[i] = 0;
                            if (read_armed_ && read_armed_[i]) read_armed_[i] = 0;
                            accessed = false;
                        }
                        if (cold_count_[i] < hint_to) cold_count_[i] = hint_to;
                    }
                }
                // Observe mode: the page's stage hears of the access. Under a
                // scanning tracker a scan that reports the compressor's own
                // read says nothing about the application, and no scan tells
                // a write from a read.
                if (obs_stage_) [[unlikely]]
                    obsPhase1(i, accessed && !own_read, written && !idle_track && !hinted);
                // A page prefetch restored: the first scan after the restore
                // reports the restore's own write and only arms the mark; an
                // access a later scan reports is a prefetch that was used.
                if (pf_marks) {
                    const uint8_t pfm = pf_mark_[i];
                    if ((pfm & kPfMarkState) == kPfMarkFresh) {
                        pf_mark_[i] = static_cast<uint8_t>((pfm & ~kPfMarkState) | kPfMarkArmed);
                    } else if ((pfm & kPfMarkState) == kPfMarkArmed && accessed && !own_read) {
                        pf_mark_[i] = 0;
                        pc_.pf_touched.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                if (accessed) {
                    ++n_accessed;
#ifdef SMASH_RETENTION_TRACE
                    rtrace::onAccess(i, static_cast<uint8_t>(cold_count_[i]));
#endif
                    // Refault probation lasts the restore window: an access
                    // seen here is usually the burst that faulted the page
                    // in, and a count of 0 would let that burst's own frees
                    // refill the page's holes with hot objects.
                    cold_count_[i] = (g_refault_probation && restore_mark_[i])
                        ? refaultColdStart() : 0;
                    // Eager fill: the first scan to report the page written
                    // decides whether it is a fill page (see fill_mark_).
                    if (fill && __atomic_load_n(&fill[i], __ATOMIC_RELAXED) == kFillUnseen) [[unlikely]]
                        __atomic_store_n(&fill[i], uint8_t{fill_growing ? kFillPage : kFillSeen},
                                         __ATOMIC_RELAXED);
                    // Access can change contents — the incompressibility
                    // verdict behind the ratio-gate backoff is stale.
                    if (!own_read) compress_fail_count_[i] = 0;
                    accessed_[i].store(false, std::memory_order_relaxed);
                    if (group_unwatched_) group_unwatched_[i] = 0;
                    if (read_armed_ && read_armed_[i]) {
                        // Read (or written) while armed: this is the fault
                        // back that compressing the page would have caused,
                        // without the decompression. It backs off like one,
                        // so the page is armed again only when it has stayed
                        // unwritten twice as long (phase2Floors). Upstream
                        // arms it at every return to the floor.
                        read_armed_[i] = 0;
                        if (recompress_count_[i] < 255) recompress_count_[i]++;
                    }
                } else if (group_unwatched_ && group_unwatched_[i]) {
                    // Made writable by a neighbour's group restore since the
                    // last scan: its cold count stays as it is (see
                    // group_unwatched_).
                    group_unwatched_[i] = 0;
                } else if (st == PageState::ACTIVE && rearm_wait_ && rearm_wait_[i]) {
                    // Waiting out its re-arm backoff: unwatched, so its
                    // writes are invisible. Never count it idle: once armed
                    // again, its cold count must say how long it then stayed
                    // unwritten (noteMonitorWrite reads it to tell a hot
                    // page; counted through the wait, every page looked cold
                    // and lost its backoff: 0.53 faults per hot page per tick
                    // instead of 0.16), and an idle-looking page is a
                    // compression candidate nobody is watching.
                    cold_count_[i] = 0;
                } else {
                    ++n_idle;
                    const uint8_t prev = cold_count_[i];
                    // The idle tracker sees reads too, so a page needs no
                    // stop at the floor for a read check.
                    cold_count_[i] = idle_track ? advanceColdBy(prev, idle_scan_elapsed_, 0)
                                                : advanceCold(prev, cold_floor);
                    // Eager fill: a fill page that has gone a tick unwritten
                    // is at the floor now, once (see fill_mark_).
                    if (fill && fill_eager && cold_count_[i] < eager_to &&
                        __atomic_load_n(&fill[i], __ATOMIC_RELAXED) == kFillPage) [[unlikely]] {
                        cold_count_[i] = eager_to;
                        __atomic_store_n(&fill[i], uint8_t{kFillRaised}, __ATOMIC_RELAXED);
                        ++n_raised;
                    }
                    // No decay here: an idle ACTIVE page is serving the wait
                    // the back-off imposed, and decaying during it cut every
                    // wait to kRcDecayColdTicks (see decayRecompressCount).
                    if (cold_count_[i] == 255) recompress_count_[i] = 0;
                }
                if (wg > 1 && gn < kMaxWatchGroup) gbuf[gn++] = i;
            } else if (st == PageState::COMPRESSED) {
                // Keep counting for compressed pages so zstd upgrade can trigger
                const uint8_t prev = cold_count_[i];
                cold_count_[i] = advanceCold(prev, 0);
                const uint32_t settled = settle_ticks_[i];
                // kRcDecayColdTicks, or the page's break-even window
                // (SMASH_RETENTION): inside it the page has not yet paid
                // for its compression, and earns no back-off back.
                const uint32_t keep = keptAfter(i);
                if (keep == static_cast<uint32_t>(kRcDecayColdTicks) || settled >= keep)
                    decayRecompressCount(i, prev);
                if (settled < 255) {
                    const uint32_t s = settled + tick_inc_;
                    settle_ticks_[i] = static_cast<uint8_t>(s > 255 ? 255 : s);
                    if (settled < keep && s >= keep) {
                        const size_t bidx = bucketOfPage(i);
                        if (bidx < kBucketTableLen) noteBucketOutcome(bidx, false);
                        // An eager page that has stayed is a cold page like
                        // any other from here: it has just counted as one
                        // for its bucket, and a fault back later is not the
                        // raise's doing (see fill_mark_).
                        if (fill && __atomic_load_n(&fill[i], __ATOMIC_RELAXED) == kFillEagerDone) [[unlikely]]
                            __atomic_store_n(&fill[i], uint8_t{kFillSeen}, __ATOMIC_RELAXED);
                    }
                }
                if (draining_regions_) moveBlobOutOfDraining(i);
            } else if (st == PageState::COMPRESSED_SHADOW) {
                if (draining_regions_) moveBlobOutOfDraining(i);
            }
            // A hint for a page that is compressed already is spent.
            if (hints && st != PageState::ACTIVE && st != PageState::ACTIVE_MONITORING) [[unlikely]]
                if (__atomic_load_n(&hint_cold_[i], __ATOMIC_RELAXED))
                    __atomic_store_n(&hint_cold_[i], uint8_t{0}, __ATOMIC_RELAXED);
            if (placement_tags) [[unlikely]] publishPlacementTag(i);
        });
        finishGroup();
        if (n_raised) eager_raised_.fetch_add(n_raised, std::memory_order_relaxed);
        pcAdd(pc_.p1_accessed, n_accessed);
        pcAdd(pc_.p1_idle, n_idle);
        if (adaptive_ref_pages_ || observe_) p1_resident_acc_.fetch_add(n_resident, std::memory_order_relaxed);
#ifdef __linux__
        struct rusage ru1{};
        getrusage(RUSAGE_THREAD, &ru1);
        if (ru1.ru_minflt > ru0.ru_minflt)
            pcAdd(pc_.p1_minflt, static_cast<uint64_t>(ru1.ru_minflt - ru0.ru_minflt));
#endif
        const auto range_ms = static_cast<uint64_t>(std::chrono::duration_cast<
            std::chrono::milliseconds>(std::chrono::steady_clock::now() - range_t0).count());
        if (range_ms > pc_.p1_range_ms_max.load(std::memory_order_relaxed))
            pc_.p1_range_ms_max.store(range_ms, std::memory_order_relaxed);
    }

    // Slowly decay the per-page recompression count once a page settles into
    // a long cold streak. We trigger one decrement every kRcDecayColdTicks
    // ticks of inactivity (edge-detect on cold_count_), and a hard reset
    // when cold_count_ saturates — by that point the page has been quiet
    // for ~255 ticks and any prior thrash history is stale.
    //
    // Called for COMPRESSED pages only: a page settles cold by staying
    // compressed. It also ran for idle ACTIVE pages, i.e. during the wait
    // the back-off itself imposes, so the count dropped while the page
    // waited: with the floor of 2 the waits were 4, 8, 8, 8... ticks instead
    // of 4, 8, 16, 32 (the count never got past 2), and with the default
    // floor of 10 a page faulted back once waited no longer than a page
    // never compressed (test_compression's testRecompressBackoff).
    // cold_count_ advanced by this tick's nominal ticks, saturating at 255.
    // A count below `floor` stops AT it: Phase 2 escalates a watched page to
    // PROT_NONE only when its count equals the floor, so a jump past it
    // would compress the page without the tick that watches for reads.
    inline uint8_t advanceCold(uint8_t cc, uint32_t floor) const {
        return advanceColdBy(cc, tick_inc_, floor);
    }
    inline uint8_t advanceColdBy(uint8_t cc, uint32_t inc, uint32_t floor) const {
        uint32_t n = static_cast<uint32_t>(cc) + inc;
        if (n > 255) n = 255;
        if (cc < floor && n > floor) n = floor;
        return static_cast<uint8_t>(n);
    }

    // One outcome for bucket `bidx`: a compressed page came back (a restore
    // the allocator did not cause) or stayed (compressed for
    // kRcDecayColdTicks, counted once per compression). Phase 2 gives the
    // bucket's pages bias 1 while more came back than stayed (bucketBias);
    // both counts are halved once they sum to kBucketBiasWindow.
    //
    // Two designs before this one: an EMA of restore counts fed by restores
    // only, every sample >= 1, so one restore kept the bias for the rest of
    // the process (test_thrash_backoff, "later"); then the same EMA with a 0
    // for each page that stayed, where a page restored once feeds exactly
    // the threshold, so a single 0 turned the bias off and, in integer
    // steps, it never came back -- one untouched first page per block
    // cancelled the restores of the other 63
    // (test_thrash_backoff_large_interior).
    inline void noteBucketOutcome(size_t bidx, bool came_back) {
        const uint16_t b = bucket_back_[bidx].load(std::memory_order_relaxed);
        const uint16_t k = bucket_kept_[bidx].load(std::memory_order_relaxed);
        if (b + k >= kBucketBiasWindow) {
            bucket_back_[bidx].store(static_cast<uint16_t>(b / 2), std::memory_order_relaxed);
            bucket_kept_[bidx].store(static_cast<uint16_t>(k / 2), std::memory_order_relaxed);
        }
        (came_back ? bucket_back_ : bucket_kept_)[bidx].fetch_add(1, std::memory_order_relaxed);
    }

    bool bucketBias(size_t bidx) const {
        return bucket_back_[bidx].load(std::memory_order_relaxed) >
               bucket_kept_[bidx].load(std::memory_order_relaxed);
    }

    // The bucket of a compressed page, or kBucketTableLen: the
    // one compressPage recorded for it (page_bucket_), so every page of a
    // large block counts, not just its first.
    size_t bucketOfPage(size_t page_idx) const {
        const uint16_t b = page_bucket_[page_idx];
        return b ? static_cast<size_t>(b - 1) : kBucketTableLen;
    }

    // One recompress_count_ decrement per multiple of kRcDecayColdTicks the
    // cold count crossed on its way from `prev` (a count now advances by
    // several per tick), and a reset once it saturates.
    // The cold count a page starts again with after a fault restores it (see
    // g_refault_probation): 0, or the cooling threshold under TAP.
    static uint8_t refaultColdStart() {
        if (!g_refault_probation) [[likely]] return 0;
        const int t = getCoolingCloseTicks();
        return static_cast<uint8_t>(t > 0 && t < 255 ? t : 0);
    }

    // SMASH_AGE_ORDER 3, 4: publish in the page's tag whether a free on it
    // keeps the hole (VmRegion::kPageTagCold), for the lean free. Phase 1,
    // once per page per tick, after the page's cold count is up to date.
    void publishPlacementTag(size_t i) {
        if (g_tag_density) {
            // Density: a dense page of an aged span. Approximate (the bitmap
            // is read without the slab lock; a stale bit costs one cached or
            // one direct free).
            bool keep = false;
            if (page_map_) {
                if (void* pa = vm_->pageAddress(i)) {
                    Span* sp = page_map_->get(reinterpret_cast<uintptr_t>(pa));
                    if (sp && !sp->is_large && !sp->is_mid && sp->object_size && sp->bitmap &&
                        sp->aged) {
                        const size_t po = reinterpret_cast<uintptr_t>(pa) -
                                          reinterpret_cast<uintptr_t>(sp->base);
                        keep = sp->pageLiveBytes(po) >= g_placement.dense_bytes;
                    }
                }
            }
            vm_->markPageCold(i, keep);
        } else {
            // TAP: the page's temperature.
            const PageState s2 = states_->get(i);
            const int close = getCoolingCloseTicks();
            const bool cold = s2 == PageState::COMPRESSED || s2 == PageState::COMPRESSING ||
                              s2 == PageState::COMPRESSED_SHADOW ||
                              (close > 0 && cold_count_[i] >= static_cast<uint8_t>(close));
            vm_->markPageCold(i, cold);
        }
    }

    inline void decayRecompressCount(size_t i, uint8_t prev) {
        const uint8_t cc = cold_count_[i];
        if (cc == 255) {
            recompress_count_[i] = 0;
            return;
        }
        if (cc < kRcDecayColdTicks || cc <= prev) return;
        const unsigned crossed = cc / kRcDecayColdTicks - prev / kRcDecayColdTicks;
        uint8_t rc = recompress_count_[i];
        rc = rc > crossed ? static_cast<uint8_t>(rc - crossed) : 0;
        recompress_count_[i] = rc;
    }

    // Phase 2's floors for page i (cold_count_ at or past `floor`): the
    // profile-adjusted one, where a watched page is escalated, and the
    // effective one with every back-off applied, which compression needs.
    // 0 = go, 1 = a bucket hint says never to try (counted), 2 = skip.
    int phase2Floors(size_t i, CompressWorker& worker, uint32_t floor, bool backoff_enabled,
                     uint32_t& profile_floor, uint32_t& eff_floor) {
        // A page prefetch restored and no scan has seen accessed since
        // (SMASH_PREFETCH_FAST_RECOMPRESS): it came back on a guess, so it
        // waits the plain floor, not its bucket's thrash floor and not a
        // back-off (from upstream #149). The hints that say never to try
        // still hold.
        const bool pf_quick = pf_fast_recompress_ && pf_mark_ && pf_mark_[i] != 0;
        // P3: persisted profile fast-path skip. If a prior run marked
        // this (arena, size_class) bucket as ALWAYS_SKIP (mean ratio
        // < 5%), don't even attempt compression — saves the per-page
        // lock acquisition + state CAS + ROI evaluation.
        //
        // SMASH_TIME_BUDGET_PCT: same short-circuit, driven by the
        // marginal-efficiency recompute. budget_decision_hint == SKIP
        // means this bucket fell below the budget cutoff. The check is
        // a single byte load before the per-page lock acquisition, so
        // rejected buckets cost ~zero.
        if (page_map_) {
            void* page_addr_p = vm_->pageAddress(i);
            (void)page_addr_p;
            Span* sp_p = spanOfPage(i, &worker.span_cache);
            if (sp_p) {
                // Unified bucket: slab span uses size_class, large span
                // uses log2(page_count) slot above kNumClasses. Drops the
                // legacy is_large gate so large allocs are budget-managed
                // — load-bearing for SMASH_LARGE_ONLY workloads where
                // every compressed page is large.
                uint8_t sc_p = sp_p->is_large
                    ? largeSizeClass(sp_p->page_count)
                    : sp_p->size_class;
                if (sc_p < kTotalBucketsPerArena) {
                    size_t bidx_p = statsIndex(sp_p->arena_id, sc_p);
                    if (bidx_p < kBucketTableLen) {
                        auto& bs = worker.sc_stats[bidx_p];
                        if (bucket_pub_[bidx_p].budget_decision_hint == SizeClassStats::kBudgetSkip) {
                            return 1;
                        }
                        if (bs.persist_hint == 1) {
                            return 1;
                        }
                    }
                }
            }
        } else {
            // External page (no Span). Check profile first: if a prior run
            // recorded that external pages were hot, skip ALL external pages.
            const size_t contig_pages = vm_->contigPages();
            if (i >= contig_pages) {
                // Profile-driven skip: external pages were hot in prior run.
                if (external_pages_hot_from_profile_) return 2;
                // Once burned, twice shy: if page thrashed THIS run, skip it.
                if (recompress_count_[i] > 0) return 2;
            }
        }

        // v6 profile: adjust the cold floor per the prior run's behavior
        // for this (arena, size_class) bucket:
        //   - stable_cold (thrash < 10% last run): pages stay cold, so we
        //     don't need to re-prove it — compress sooner (floor / 4).
        //   - high thrash (compress→fault→decompress churn last run):
        //     compressing these was wasted CPU that the app immediately
        //     undid. Defer aggressively so they must stay quiescent much
        //     longer before becoming eligible. The multiplier scales with
        //     the recorded thrash rate (0-255): ≥50% thrash → 8× floor,
        //     ≥25% → 4×, ≥12% → 2×. Gated by SMASH_PROFILE_THRASH_BACKOFF
        //     (default ON; =0 restores the prior behavior for A/B testing).
        // stable_cold and high-thrash are mutually exclusive by
        // construction (stable_cold requires thrash < 26/255 ≈ 10%).
        profile_floor = floor;
        if (page_map_ && !pf_quick) {
            void* page_addr_pf = vm_->pageAddress(i);
            (void)page_addr_pf;
            Span* sp_pf = spanOfPage(i, &worker.span_cache);
            if (sp_pf) {
                uint8_t sc_pf = sp_pf->is_large
                    ? largeSizeClass(sp_pf->page_count)
                    : sp_pf->size_class;
                if (sc_pf < kTotalBucketsPerArena) {
                    size_t bidx_pf = statsIndex(sp_pf->arena_id, sc_pf);
                    if (bidx_pf < kBucketTableLen) {
                        const auto& pf = worker.sc_stats[bidx_pf];
                        if (pf.profile_stable_cold) {
                            profile_floor = std::max(1u, floor / 4);
                        } else if (profileThrashBackoffEnabled()) {
                            uint8_t tr = pf.profile_thrash_rate;
                            uint32_t mult = 1;
                            if (tr >= 128) mult = 8;       // ≥50% thrash
                            else if (tr >= 64) mult = 4;   // ≥25%
                            else if (tr >= 31) mult = 2;   // ≥12%
                            if (mult > 1) {
                                uint64_t wf = static_cast<uint64_t>(floor) * mult;
                                profile_floor = wf > kMaxEffectiveFloorTicks
                                    ? kMaxEffectiveFloorTicks
                                    : static_cast<uint32_t>(wf);
                            }
                        }
                    }
                }
            }
        }

        // Recompression-thrash gate. Pages that have been faulted back
        // from COMPRESSED before, or that live in a (arena, size_class)
        // bucket whose pages are doing the same, must stay idle longer
        // before becoming eligible again. Effective floor doubles per
        // accumulated recompress event, capped at kMaxBackoffShift.
        //
        // Looked up via the span so we also pick up the new-page bias
        // from the per-bucket outcomes — fresh pages from a known-thrashy
        // call site inherit the wait without needing their own history.
        eff_floor = profile_floor;
        if (backoff_enabled && !pf_quick) {
            uint8_t rc = recompress_count_[i];
            uint8_t bucket_bias = 0;
            if (page_map_) {
                Span* sp = spanOfPage(i, &worker.span_cache);
                if (sp) {
                    uint8_t sc_b = sp->is_large
                        ? largeSizeClass(sp->page_count)
                        : sp->size_class;
                    if (sc_b < kTotalBucketsPerArena) {
                        size_t bidx = statsIndex(sp->arena_id, sc_b);
                        if (bidx < kBucketTableLen) {
                            // Bucket bias: while most of this (arena,
                            // bucket)'s compressed pages come back, its
                            // pages -- fresh ones too -- get a longer cold
                            // window without needing to thrash themselves
                            // first (see noteBucketOutcome).
                            if (bucketBias(bidx)) bucket_bias = 1;
                        }
                    }
                }
            }
            // Ratio-gate failures back off through the same shift: each
            // failed attempt doubles the idle streak required before the
            // next try (see compressPage's gate-failure path, which also
            // resets cold_count_ so the streak restarts from zero).
            uint32_t fails = compress_fail_count_
                ? compress_fail_count_[i] : 0;
            uint32_t shift32 = static_cast<uint32_t>(rc) + bucket_bias + fails;
            if (shift32 > kMaxBackoffShift) shift32 = kMaxBackoffShift;
            uint64_t wide_floor = static_cast<uint64_t>(profile_floor) << shift32;
            if (wide_floor > kMaxEffectiveFloorTicks)
                wide_floor = kMaxEffectiveFloorTicks;
            eff_floor = static_cast<uint32_t>(wide_floor);
        }

        return 0;
    }

    // Phase 2, SMASH_THP_UNIT: the unit starting at page b, if each of its 512
    // pages is ACTIVE and eligible on its own floors (a back-off on one page
    // holds the unit back). True when the unit was eligible, whatever came of
    // it.
    bool tryCompressUnit(size_t b, CompressWorker& worker, uint32_t floor, bool backoff_enabled,
                         uint64_t& n_hint_skip, std::atomic<uint32_t>& pages_compressed) {
        if (b + kUnitPages > vm_->contigPages()) return false;
        for (size_t q = b; q < b + kUnitPages; ++q) {
            if (q == environ_page_idx_ || states_->get(q) != PageState::ACTIVE || cold_count_[q] < floor)
                return false;
            if (hold_on_.load(std::memory_order_relaxed) && held(q))
                return false;   // a held page: the unit stays as it is (compressPage refuses it too)
            uint32_t pf = floor, ef = floor;
            if (const int skip = phase2Floors(q, worker, floor, backoff_enabled, pf, ef)) {
                if (skip == 1) ++n_hint_skip;
                return false;
            }
            if (cold_count_[q] <= pf || cold_count_[q] < ef) return false;
        }
        if (compressUnit(b, worker)) pages_compressed.fetch_add(kUnitPages, std::memory_order_relaxed);
        return true;
    }

    // The node whose store takes a unit's blobs: its binding, else its first
    // page's hint, else one move_pages query for that page. -1: this worker's.
    int unitNode([[maybe_unused]] size_t b) {
#if defined(__linux__)
        if (numa_threads_running_ == 0 || !page_node_) return -1;
        if (const int bound = vm_->nodeOfPage(b); bound >= 0) return bound;
        int node = static_cast<int>(page_node_[b]) - 1;
        if (node < 0) {
            void* addr = vm_->pageAddress(b);
            int status = -1;
            if (addr && syscall(SYS_move_pages, 0, 1, &addr, nullptr, &status, 0) == 0 && status >= 0 &&
                static_cast<uint32_t>(status) < vm::kMaxNumaNodes) {
                node = status;
                page_node_[b] = static_cast<uint8_t>(node + 1);
            }
        }
        return node;
#else
        return -1;
#endif
    }

    // Compress the 512 pages of the unit at b into COMPRESSED_SHADOW, all or
    // none, then make the unit PROT_READ with one mprotect (the shadow
    // window; part of the 2 MiB would split the huge mapping). The ratio
    // gate is the unit's: a page that does not compress still has its blob
    // stored, as long as the unit as a whole saves what one page must. A
    // page that fails otherwise (locked, written, refused by the store or the
    // tick budget) rolls the unit back; the unit's pages were never
    // protected, so it stays one huge page.
    bool compressUnit(size_t b, CompressWorker& worker) {
        armAllocSettle();
        if (cfg_tick_page_budget_ &&
            tick_reserved_.load(std::memory_order_relaxed) + kUnitPages > cfg_tick_page_budget_) {
            budget_turned_away_.fetch_add(kUnitPages, std::memory_order_relaxed);
            return false;
        }
        // The shadow cap is asked once for the unit: a unit that starts is
        // finished (its pages skip the check), or it would be rolled back.
        if (shadowCapSpent()) {
            shadow_turned_away_.fetch_add(kUnitPages, std::memory_order_relaxed);
            return false;
        }
        const int node = unitNode(b);
        CompressStore* dst = node >= 0 ? nodeStoreFor(node) : nullptr;
        if (dst && dst != worker.store) {
            worker.route_store = dst;
            worker.route_node = node;
        }
        worker.unit_mode = true;
        worker.unit_bytes = 0;
        for (uint64_t& w : worker.unit_zero) w = 0;
        size_t done = 0;
        while (done < kUnitPages && compressPage(b + done, worker, false)) ++done;
        worker.unit_mode = false;
        worker.route_store = nullptr;
        worker.route_node = -1;
        const auto limit = static_cast<size_t>(static_cast<double>(kUnitBytes) *
                                               ROIConfig::instance().min_compress_ratio);
        if (done < kUnitPages || worker.unit_bytes > limit) {
            rollbackUnit(b, done);
            if (done == kUnitPages) {
                // The unit's ratio failed: every page backs off, the way one
                // page's failed gate does. A zero page keeps its count, which
                // must only leave 0 for a page that was read and found not
                // zero (readsAsZero); the unit waits on the other pages.
                for (size_t q = b; q < b + kUnitPages; ++q) {
                    const bool was_zero = (worker.unit_zero[(q - b) >> 6] >> ((q - b) & 63)) & 1;
                    if (!was_zero && compress_fail_count_ && compress_fail_count_[q] < 255)
                        compress_fail_count_[q]++;
                    cold_count_[q] = 0;
                }
            }
            pc_.unit_rolled_back.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        std::atomic<uint8_t>& fl = unit_flags_[b >> kUnitShift];
        fl.fetch_or(kUnitWhole, std::memory_order_seq_cst);
        // A free can release the pages between the last compressPage and the
        // mark (releaseCompressedPages clears marks after its pages): then
        // the unit is gone, and so must the mark be.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        for (size_t q = b; q < b + kUnitPages; ++q) {
            if (states_->get(q) != PageState::COMPRESSED_SHADOW) {
                fl.fetch_and(static_cast<uint8_t>(~kUnitWhole), std::memory_order_seq_cst);
                return false;
            }
        }
        if (void* addr = vm_->pageAddress(b)) {
            pc_.p2_mprotect.fetch_add(1, std::memory_order_relaxed);
            SyscallTimer t(pc_.sc_p2_mprotect_us);
            vm::protectPages(addr, kUnitBytes, true, false);   // PROT_READ
        }
        pc_.unit_compressed.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    // The first n pages of a unit compressUnit gave up on: back to ACTIVE,
    // blobs released. Never protected, so nothing else to undo. Each was
    // read for its snapshot, which the unit's next scan will report
    // (noteOwnRead): without the record, a unit whose ratio failed lost its
    // back-off at that scan and all 512 pages went to the codec again one
    // cold floor later, for as long as the unit stayed cold.
    void rollbackUnit(size_t b, size_t n) {
        for (size_t q = b; q < b + n; ++q) {
            locks_->lock(q);
            if (states_->get(q) == PageState::COMPRESSED_SHADOW) {
                releaseBlob(q);
                compressed_[q] = {};
                if (shadow_tick_) shadow_tick_[q] = 0;
                if (page_tier_) page_tier_[q] = kTierNone;
                noteOwnRead(q);
                states_->set(q, PageState::ACTIVE);
            }
            locks_->unlock(q);
        }
    }

    // Phase 2: Compress cold pages
    //
    // Two-level monitoring: Phase 3 sets pages to PROT_READ, which detects
    // writes but not reads.  A read-hot page (e.g., YCSB Workload B: 95%
    // reads) would appear cold and get compressed, only to be immediately
    // decompressed on the next read — wasteful churn.
    //
    // To avoid this, when a page first reaches the cold threshold we
    // escalate it from PROT_READ to PROT_NONE (deep monitoring) instead
    // of compressing.  Under PROT_NONE any access (read or write) triggers
    // the fault handler, which sets accessed_[]=true.  If the page
    // survives one full tick at PROT_NONE without any access, it is truly
    // cold and Phase 2 compresses it on the next tick.
    __attribute__((cold)) void phase2Range(CompressWorker& worker,
                                           std::atomic<uint32_t>& pages_eligible,
                                           std::atomic<uint32_t>& pages_compressed,
                                           size_t start, size_t end) {
        const ROIConfig& cfg = ROIConfig::instance();
        uint32_t floor = coldFloor();
        bool backoff_enabled = cfg.recompress_backoff;
        uint64_t n_at_floor = 0, n_escalated = 0, n_eligible = 0, n_hint_skip = 0, n_routed = 0;
        const bool cg_skip = cg_skip_nonresident_.load(std::memory_order_relaxed);
        uint64_t n_cg_skipped = 0;
        const bool holds = hold_on_.load(std::memory_order_relaxed);
#ifdef __linux__
        // Escalations are batched (escalateBatch) unless the idle-bit path is
        // in use (root: no mprotect to batch).
        const bool batch_escalations = !haveIdleBit();
#else
        const bool batch_escalations = false;
#endif
        constexpr size_t kEscalateBatch = 256;
        size_t esc[kEscalateBatch];
        size_t n_esc = 0;
        // Read check: ACTIVE pages to arm PROT_NONE (armReadBatch).
        const bool read_check = read_check_now_;
        size_t rarm[kReadArmBatch];
        size_t n_rarm = 0;
        // Compression candidates, compressed in batches so each batch's
        // snapshots need no system call (makeReadableForSnapshot).
        size_t cmp[kCompressBatch];
        int cmp_node[kCompressBatch];   // the node whose store takes the blob (-1: this worker's)
        size_t n_cmp = 0;
        const bool deferred_mode = isDeferredReclaimMode() || observe_;
        // The end (exclusive) of the run of pages this range has charged to
        // the VMA budget for compression; ~0 = no run (from upstream #100).
        // The range is walked in ascending order, so page i == run end means
        // page i-1 is getting the same protection change and the kernel
        // merges the two: no new VMA, no charge. Charged 2 per page, a
        // contiguous cold wave of watched pages spent the budget on
        // accounting: at the default vm.max_map_count that is 28 K pages
        // (110 MiB) a tick, however few VMAs the wave made. A page that
        // fails to compress ends the run (it keeps another protection).
        size_t charge_run_end = ~size_t{0};
        auto flushCompress = [&] {
            if (n_cmp == 0) return;
            if (shadowCapSpent()) {   // before the batch is made readable for nothing
                noteShadowTurnedAway(n_cmp);
                n_cmp = 0;
                charge_run_end = ~size_t{0};
                return;
            }
            bool readable[kCompressBatch] = {};
            if (deferred_mode) makeReadableForSnapshot(cmp, n_cmp, readable);
            for (size_t k = 0; k < n_cmp; ++k) {
                if (!compressPageTo(cmp[k], worker, readable[k], cmp_node[k])) {
                    charge_run_end = ~size_t{0};
                    continue;
                }
                pages_compressed.fetch_add(1, std::memory_order_relaxed);
                // Periodic flush so the pending list doesn't get too long
                // and so the cap is never hit inside a hot inner loop.
                if (worker.pending_pn_count >= CompressWorker::kPendingProtCap / 2 ||
                    worker.pending_ro_count >= CompressWorker::kPendingProtCap / 2) {
                    flushPhase2PendingProt(worker);
                }
            }
            n_cmp = 0;
        };

        // No CPU-pressure multiplier and no per-tick compression budget.
        // The right signal for "don't compress this page yet" isn't
        // CPU saturation — it's "the program is still allocating into
        // this page." Span::allocate() resets cold_count_ for the page
        // it just handed out a chunk on, so a page being filled simply
        // never reaches the floor. Recompression-thrash is handled
        // independently by the per-page rc backoff below.
        forEachLivePage(start, end, [&](size_t i) {
            if (cold_count_[i] < floor) return;
            // Never compress the page(s) backing the C `environ` array. A
            // fork+exec child (Python subprocess.Popen / hlo2penguin) runs
            // getenv() in the child, which walks `environ` — but a raw fork()
            // bypasses pthread_atfork (so smash's child handler never runs) and
            // the child has no fault handler, so if the compressor had put the
            // environ page in COMPRESSED (PROT_NONE) state the child SIGSEGVs
            // in getenv (diagnosed 2026-07-18 from a full-mode core: environ
            // read as a zero/absent page). Excluding this single hot page is
            // negligible for compression and keeps every fork child's getenv
            // valid. environ moves when setenv/putenv reallocs it, so the index
            // is refreshed each tick in refreshEnvironExclusion().
            if (i == environ_page_idx_) return;
            PageState st = states_->get(i);

            // Tiered recompression: COMPRESSED pages at the LZ4 tier
            // (initial fast tier) that have stayed cold long enough get
            // upgraded to zstd-9 for a better ratio.  cold_count_ keeps
            // incrementing for COMPRESSED pages in phase1Range, so this
            // threshold is reliable.
            if constexpr (kTieredRecompression) {
                // Deep (zstd-9) upgrade of an already-compressed fast blob.
                // Gated off by default (kDeepTierEnabled): measured to win
                // 0/111810 upgrades on real heap pages (z9/z1 ~1.0), so it is
                // pure wasted CPU. The spill trigger below is independent and
                // still runs.
                if (kDeepTierEnabled &&
                    st == PageState::COMPRESSED &&
                    cold_count_[i] >= cfg.very_cold_ticks &&
                    page_tier_ && page_tier_[i] == kTierFast) {
                    tier_upgrade_attempts_.fetch_add(1,
                        std::memory_order_relaxed);
                    // Pick ZSTD_DICT if a dict is trained for this size
                    // class, else plain ZSTD at deep level.
                    uint8_t sc = lookupSizeClass(i);
                    CompressAlgo target = CompressAlgo::ZSTD;
                    if (engine_ && sc < kNumClasses &&
                        engine_->hasDictionary(sc)) {
                        target = CompressAlgo::ZSTD_DICT;
                    }
                    if (recompressPage(i, worker, target,
                                       kZstdDeepLevel)) {
                        tier_upgrade_success_.fetch_add(1,
                            std::memory_order_relaxed);
                    }
                    // Regardless of upgrade outcome, this slot was visited
                    // — no further work this tick for this page.
                }
                // File-backed spill (SMASH_SPILL): once a page is very-cold and
                // its tier is resolved (deep, or fast-tried-and-kept), relocate
                // its blob from anonymous RAM into the spill file so the kernel
                // can evict it as clean page cache. Decoupled from the zstd-9
                // upgrade on purpose: the upgrade's 80%-savings gate rejects the
                // large majority of pages (measured: 0/131072 upgrades succeed
                // on a realistic cold set), so gating spill on a successful
                // upgrade would almost never fire. Age + terminal-tier is the
                // right trigger.
                // Terminal tiers: deep-enabled builds spill kTierDeep/
                // kTierFastTried; single-tier (deep disabled) builds never
                // leave kTierFast, so accept it as terminal there.
                if (cfg_spill_ && st == PageState::COMPRESSED &&
                    cold_count_[i] >= cfg.very_cold_ticks && page_tier_ &&
                    (page_tier_[i] == kTierDeep || page_tier_[i] == kTierFastTried ||
                     (!kDeepTierEnabled && page_tier_[i] == kTierFast))) {
                    maybeSpillPage(i);
                }
                if (st == PageState::COMPRESSED || st == PageState::COMPRESSING)
                    return;
            } else if (st != PageState::ACTIVE && st != PageState::ACTIVE_MONITORING) {
                return;
            }
            if (st != PageState::ACTIVE && st != PageState::ACTIVE_MONITORING)
                return;
            // Held by a call of the application's (holdRange): not armed,
            // not watched, not compressed.
            if (holds && held(i)) [[unlikely]] return;
            // Observe mode: compressed already, as far as a run goes; it
            // would be COMPRESSED until an access, so no second snapshot.
            if (obs_stage_ && obs_stage_[i].load(std::memory_order_relaxed) != kObsNone) return;
            ++n_at_floor;

            // SMASH_THP_UNIT: a page of one cold folio is compressed with the
            // other 511 at the unit's first page, or not at all.
            if (unit_mode_ && (i >> kUnitShift) < num_units_ &&
                (unit_flags_[i >> kUnitShift].load(std::memory_order_relaxed) & kUnitHuge)) {
                if ((i & (kUnitPages - 1)) == 0 &&
                    tryCompressUnit(i, worker, floor, backoff_enabled, n_hint_skip, pages_compressed)) {
                    pages_eligible.fetch_add(kUnitPages, std::memory_order_relaxed);
                    n_eligible += kUnitPages;
                }
                return;
            }

            uint32_t profile_floor = floor, eff_floor = floor;
            if (const int skip = phase2Floors(i, worker, floor, backoff_enabled, profile_floor, eff_floor)) {
                if (skip == 1) ++n_hint_skip;
                return;
            }

            if (read_check && st == PageState::ACTIVE && cold_count_[i] >= profile_floor &&
                cold_count_[i] + read_check_ticks_ >= eff_floor && !read_armed_[i]) {
                // The tracker saw no write for the floor; watch for reads
                // before compressing (see read_check_), read_check_ticks_
                // before the page's back-off lets it be compressed. >= and
                // not ==: an arm the VMA budget refused is tried again next
                // tick.
                if (!armReadIdle(i)) {
                    rarm[n_rarm++] = i;
                    if (n_rarm == kReadArmBatch) { armReadBatch(rarm, n_rarm); n_rarm = 0; }
                }
                ++n_escalated;
            } else if (cold_count_[i] == profile_floor && st == PageState::ACTIVE_MONITORING) {
                // Always escalate to deep monitoring at the BASE floor —
                // this just changes protection, not compression. It gives
                // the compressor more accurate access info for thrashy
                // pages (which we won't compress anyway until eff_floor).
                if (batch_escalations) {
                    esc[n_esc++] = i;
                    if (n_esc == kEscalateBatch) { escalateBatch(esc, n_esc); n_esc = 0; }
                } else {
                    escalateToDeepMonitoring(i);
                }
                ++n_escalated;
            } else if (cold_count_[i] > profile_floor && cold_count_[i] >= eff_floor &&
                       (!read_check || readCheckPassed(i) ||
                        (st == PageState::ACTIVE_MONITORING && !read_armed_[i]))) {
                // SMASH_CGROUP, near the container's limit: the kernel has
                // swapped this page out already. The snapshot would bring it
                // back in, charged to the cgroup and at the cost of another
                // page's eviction, for a blob about the size of the copy
                // zswap holds. It is left to the kernel; its count stands.
                if (cg_skip && !pageResident(i, worker)) {
                    ++n_cg_skipped;
                    return;
                }
                // Page is eligible for compression — count it
                pages_eligible.fetch_add(1, std::memory_order_relaxed);
                ++n_eligible;
                // Compressing it changes its protection: PROT_READ for the
                // snapshot in standard mode; PROT_RW in deferred mode, which
                // splits a VMA only if the page is not already RW (watched).
                // A deferred-mode ACTIVE page costs nothing, and neither
                // does a page that extends the run charged before it.
                // (Observe mode changes no protection: nothing to charge.)
                if (!observe_ && (st == PageState::ACTIVE_MONITORING || !deferred_mode)) {
                    if (charge_run_end != i && !chargeVmaBudget(2)) {
                        charge_run_end = ~size_t{0};
                        return;  // VMA budget spent this tick
                    }
                    charge_run_end = i + 1;
                } else {
                    charge_run_end = ~size_t{0};
                }
                if (read_check && read_armed_[i]) {
                    // The check is spent. The compressor's own read of the
                    // page must not be taken for the application's, and a
                    // page that stays uncompressed is armed afresh before
                    // its next attempt.
                    read_armed_[i] = 0;
#ifdef __linux__
                    if (idle_armed_) idle_armed_[i] = 0;
#endif
                }
                // Hand the page to its own node's group when that is not this
                // worker. routeByNode also defers pages whose node is still
                // unknown to the end-of-range batch below.
                worker.last_route_node = -1;
                const bool routed = routeByNode(worker, i, pages_compressed);
                if (routed) {
                    ++n_routed;
                } else {
                    cmp_node[n_cmp] = worker.last_route_node;
                    cmp[n_cmp++] = i;
                    if (n_cmp == kCompressBatch) flushCompress();
                }
            }
        });
        // End-of-range flush.
        escalateBatch(esc, n_esc);
        armReadBatch(rarm, n_rarm);
        flushCompress();
        flushNodeQueries(worker, pages_compressed);
        flushRouteStages(worker, pages_compressed);
        flushPhase2PendingProt(worker);
        pcAdd(pc_.p2_at_floor, n_at_floor);
        pcAdd(pc_.p2_escalated, n_escalated);
        pcAdd(pc_.p2_eligible, n_eligible);
        pcAdd(pc_.p2_hint_skip, n_hint_skip);
        pcAdd(pc_.p2_routed, n_routed);
        if (n_cg_skipped) cg_skipped_nonresident_.fetch_add(n_cg_skipped, std::memory_order_relaxed);
    }

    // Which worker should compress page `i`? True means this one must not:
    // either the page was queued for its own node's group, or its node is not
    // known yet and it was deferred to the end-of-range move_pages batch.
    bool routeByNode([[maybe_unused]] CompressWorker& worker, [[maybe_unused]] size_t i,
                     [[maybe_unused]] std::atomic<uint32_t>& pages_compressed) {
#if defined(__linux__)
        if (numa_threads_running_ == 0 || !page_node_) return false;
        // A malloc_numa page's node is its binding, full stop. page_node_ is
        // only a hint, and the fault handler sets it to the faulting CPU's
        // node — so one off-node read of a bound page used to send its next
        // compression to the reader's group and its blob to the reader's
        // store (test_numa_compressor's second round: 4095 of 4095 blobs off
        // the node, on every node).
        const int bound = vm_->nodeOfPage(i);
        const int node = bound >= 0 ? bound : static_cast<int>(page_node_[i]) - 1;
        if (node < 0) {
            // Rolling batch: resolve a full one right here and carry on
            // deferring, so a range longer than the batch still routes every
            // page. Letting it overflow instead sent everything past the first
            // kPendingNodeCap pages to this worker and the shared store —
            // measured as three of four blocks landing on one node.
            if (worker.pending_node_count >= CompressWorker::kPendingNodeCap)
                flushNodeQueries(worker, pages_compressed);
            worker.pending_node_pages[worker.pending_node_count++] = i;
            return true;
        }
        if (node == worker.node) return false;
        if (enqueueForNode(worker, node, i, pages_compressed)) return true;
        worker.last_route_node = node;   // no group: the caller's page, that node's store
        return false;
#else
        return false;
#endif
    }

#if defined(__linux__)
    // Resolve every deferred page's node with one move_pages call, then hand
    // each page to its node's group — or compress it here when that node has
    // no group or the query failed. One syscall per kPendingNodeCap eligible
    // pages, and only until each page's hint is learned.
    void flushNodeQueries(CompressWorker& worker, std::atomic<uint32_t>& pages_compressed) {
        const size_t n = worker.pending_node_count;
        worker.pending_node_count = 0;
        if (n == 0 || !vm_) return;
        void* addrs[CompressWorker::kPendingNodeCap];
        int status[CompressWorker::kPendingNodeCap];
        for (size_t k = 0; k < n; ++k) {
            addrs[k] = vm_->pageAddress(worker.pending_node_pages[k]);
            status[k] = -1;
        }
        const uint64_t q0 = monoNs();
        const bool queried =
            syscall(SYS_move_pages, 0, n, addrs, nullptr, status, 0) == 0;
        pcAdd(pc_.sc_nodeq_us, (monoNs() - q0) / 1000);
        pcAdd(pc_.sc_nodeq_n, 1);
        pcAdd(pc_.nodeq_pages, n);
        size_t local[CompressWorker::kPendingNodeCap];
        int local_node[CompressWorker::kPendingNodeCap];
        size_t n_local = 0;
        for (size_t k = 0; k < n; ++k) {
            const size_t page = worker.pending_node_pages[k];
            const int node = queried ? status[k] : -1;
            if (node >= 0 && static_cast<uint32_t>(node) < vm::kMaxNumaNodes && page_node_)
                page_node_[page] = static_cast<uint8_t>(node + 1);
            if (node < 0 || node == worker.node ||
                !enqueueForNode(worker, node, page, pages_compressed)) {
                // Its own node's store when that node has a group; this
                // worker's otherwise.
                local_node[n_local] = (node >= 0 && node != worker.node) ? node : -1;
                local[n_local++] = page;
            }
        }
        compressLocalBatch(worker, local, local_node, n_local, pages_compressed);
    }

    // The pages a routing worker compresses itself (node unknown, its own,
    // or that node's queue full — common while a large backlog drains) go
    // through the same readable batches as phase 2's: compressed one by one
    // they each took two /proc/self/mem reads, 8.4M of the 28.2M
    // compressions in one tick on a 128-core arm64 box. nodes[k] is the node
    // whose store takes the blob, -1 for this worker's own.
    void compressLocalBatch(CompressWorker& worker, const size_t* pages, const int* nodes,
                            size_t n, std::atomic<uint32_t>& pages_compressed) {
        const bool deferred_mode = isDeferredReclaimMode();
        for (size_t b = 0; b < n; b += kCompressBatch) {
            const size_t cnt = std::min(kCompressBatch, n - b);
            bool readable[kCompressBatch] = {};
            if (deferred_mode) makeReadableForSnapshot(&pages[b], cnt, readable);
            for (size_t k = 0; k < cnt; ++k) {
                if (compressPageTo(pages[b + k], worker, readable[k], nodes[b + k]))
                    pages_compressed.fetch_add(1, std::memory_order_relaxed);
                if (worker.pending_pn_count >= CompressWorker::kPendingProtCap / 2 ||
                    worker.pending_ro_count >= CompressWorker::kPendingProtCap / 2)
                    flushPhase2PendingProt(worker);
            }
        }
        flushPhase2PendingProt(worker);
    }

    // Hand a page to `node`'s group. It is staged on the worker and reaches
    // the queue with its neighbours (flushRouteStage); false only when the
    // node has no running group (or the stage cannot be allocated), and the
    // caller then compresses the page itself. A full queue is met at the
    // flush, which compresses the overflow into the node's store.
    bool enqueueForNode(CompressWorker& worker, int node, size_t page_idx,
                        std::atomic<uint32_t>& pages_compressed) {
        if (node < 0 || static_cast<uint32_t>(node) >= numa_node_limit_) return false;
        NodeGroup* g = node_groups_[node];
        if (!g || g->threads_running == 0 || !g->queue) return false;
        if (!worker.route_stage) {
            auto& ba = BootstrapAlloc::instance();
            worker.route_stage = static_cast<uint32_t*>(
                ba.allocate(numa_node_limit_ * kCompressBatch * sizeof(uint32_t), 16));
            worker.route_stage_count = static_cast<uint16_t*>(
                ba.allocateZeroed(numa_node_limit_ * sizeof(uint16_t), 16));
            if (!worker.route_stage || !worker.route_stage_count) {
                worker.route_stage = nullptr;
                worker.route_stage_count = nullptr;
                return false;
            }
        }
        uint16_t& n = worker.route_stage_count[node];
        worker.route_stage[static_cast<size_t>(node) * kCompressBatch + n] =
            static_cast<uint32_t>(page_idx);
        if (++n == kCompressBatch) flushRouteStage(worker, node, pages_compressed);
        return true;
    }

    // Move the worker's staged pages for `node` into its queue as one
    // reservation of kCompressBatch slots, the tail of a short one filled
    // with kQueueEmpty: every drain batch (drainQueueBatches) then starts at a
    // reservation and holds one worker's adjacent pages. The pages past the
    // queue's capacity are compressed here, into the node's store
    // (compressPageTo), never the shared one as before: a first cold wave
    // past 256 MiB per node per tick put most blobs off-node for good.
    void flushRouteStage(CompressWorker& worker, int node, std::atomic<uint32_t>& pages_compressed) {
        const size_t cnt = worker.route_stage_count[node];
        if (cnt == 0) return;
        worker.route_stage_count[node] = 0;
        const uint32_t* staged = worker.route_stage + static_cast<size_t>(node) * kCompressBatch;
        size_t fit = 0;
        NodeGroup* g = node_groups_[node];
        if (g && g->threads_running > 0 && g->queue) {
            const size_t reserve = kCompressBatch;
            const size_t slot = g->queue_count.fetch_add(reserve, std::memory_order_relaxed);
            if (slot + reserve > g->queue_capacity)
                g->queue_count.store(g->queue_capacity, std::memory_order_relaxed);
            if (slot < g->queue_capacity) {
                const size_t room = std::min(reserve, g->queue_capacity - slot);
                fit = std::min(cnt, room);
                for (size_t k = 0; k < fit; ++k) g->queue[slot + k] = staged[k];
                for (size_t k = fit; k < room; ++k) g->queue[slot + k] = NodeGroup::kQueueEmpty;
                pc_.numa_queued.fetch_add(fit, std::memory_order_relaxed);
                numa_queue_pending_.store(true, std::memory_order_release);
            }
        }
        if (fit == cnt) return;
        pc_.numa_queue_full.fetch_add(cnt - fit, std::memory_order_relaxed);
        size_t local[kCompressBatch];
        int local_node[kCompressBatch];
        size_t n_local = 0;
        for (size_t k = fit; k < cnt; ++k) {
            local_node[n_local] = node;
            local[n_local++] = staged[k];
        }
        compressLocalBatch(worker, local, local_node, n_local, pages_compressed);
    }

    // End of a phase-2 range: every staged page reaches its queue.
    void flushRouteStages(CompressWorker& worker, std::atomic<uint32_t>& pages_compressed) {
        if (!worker.route_stage) return;
        for (uint32_t n = 0; n < numa_node_limit_; ++n)
            if (worker.route_stage_count[n]) flushRouteStage(worker, static_cast<int>(n), pages_compressed);
    }
#else
    void flushNodeQueries(CompressWorker&, std::atomic<uint32_t>&) {}
    void flushRouteStages(CompressWorker&, std::atomic<uint32_t>&) {}
#endif

    // Apply (mprotect PROT_NONE + decommit) to a worker's accumulated
    // list of just-COMPRESSED pages. Each page is locked individually
    // (lock → check state → mprotect → decommit → unlock) to avoid
    // holding multiple per-page locks simultaneously during mprotect.
    //
    // Why single-page: holding locks across a batch of pages while
    // calling mprotect creates a deadlock with the fault handler.
    // mprotect issues a TLB shootdown IPI; if an app thread on another
    // core faults on a different page in the same batch, its fault
    // handler spins on that page's lock (held by us), while our mprotect
    // waits for the TLB shootdown ack from that core. Circular wait.
    //
    // The per-page approach is safe: lock ensures handleFault cannot
    // transition COMPRESSED → ACTIVE between our state check and the
    // mprotect+decommit. The cost is one mprotect syscall per page
    // instead of one per consecutive run — on Linux, mprotect on a
    // single page within a larger VMA is fast (no VMA split needed
    // when the page is already independently mapped via prior faults).
    // Make the pages compressPage left in COMPRESSED_SHADOW with their old
    // protection readable again, one mprotect(PROT_READ) per contiguous
    // stretch: shadow pages stay readable (reads during the shadow window
    // cost nothing, as when the snapshot used to make them PROT_RW) while a
    // write faults and the handler drops the blob. A page that changed state
    // in between (faulted back to ACTIVE, freed) is benign: PROT_READ on an
    // ACTIVE page is restored by the fault handler on the first write.
    void flushShadowReadable(CompressWorker& w) {
        const size_t n = w.pending_ro_count;
        if (n == 0) return;
        w.pending_ro_count = 0;
        size_t* pg = w.pending_ro_pages;
        for (size_t i = 1; i < n; ++i)   // insertion sort, n <= 256
            for (size_t j = i; j > 0 && pg[j] < pg[j - 1]; --j) {
                const size_t t = pg[j]; pg[j] = pg[j - 1]; pg[j - 1] = t;
            }
        size_t seg = 0;
        for (size_t k = 1; k <= n; ++k) {
            const bool breaks = k == n || pg[k] != pg[k - 1] + 1 ||
                reinterpret_cast<uintptr_t>(vm_->pageAddress(pg[k])) !=
                    reinterpret_cast<uintptr_t>(vm_->pageAddress(pg[k - 1])) + kPageSize;
            if (!breaks) continue;
            if (void* base = vm_->pageAddress(pg[seg])) {
                pc_.p2_mprotect.fetch_add(1, std::memory_order_relaxed);
                SyscallTimer t(pc_.sc_p2_mprotect_us);
                vm::protectPages(base, (k - seg) * kPageSize, true, false);  // PROT_READ
            }
            // Made with no page lock held, like the reclaim phase's
            // look-ahead: a page a waiter has pinned and taken out of
            // shadow since it was compressed is writable again
            // (pinWaitPage; the kernel may have to write its futex word).
            if (hold_on_.load(std::memory_order_relaxed)) {
                for (size_t q = seg; q < k; ++q) {
                    if (!keptWritable(pg[q])) continue;
                    locks_->lock(pg[q]);
                    if (states_->get(pg[q]) == PageState::ACTIVE)
                        if (void* aq = vm_->pageAddress(pg[q])) (void)makeResidentPageWritable(pg[q], aq);
                    locks_->unlock(pg[q]);
                }
            }
            seg = k;
        }
    }

    void flushPhase2PendingProt(CompressWorker& w) {
        flushShadowReadable(w);
        if (w.pending_pn_count == 0) return;

        for (size_t i = 0; i < w.pending_pn_count; ++i) {
            size_t page_idx = w.pending_pn_pages[i];
            locks_->lock(page_idx);

            if (states_->get(page_idx) != PageState::COMPRESSED) {
                locks_->unlock(page_idx);
                continue;
            }

            void* addr = vm_->pageAddress(page_idx);
            if (!addr || !vm_->contains(reinterpret_cast<uintptr_t>(addr))) {
                locks_->unlock(page_idx);
                continue;
            }

            // Set state to COMPRESSED. The page is still PROT_RW (or
            // PROT_READ from monitoring) — app accesses succeed without
            // faulting. The deferred-madvise sweeper will later (under
            // tryLock + state re-check) apply mprotect(PROT_NONE) and
            // madvise(DONTNEED). This avoids the deadlock where mprotect
            // under lock triggers a fault on an app thread that blocks in
            // handleFault on the same lock, AND the TOCTOU race where
            // unlocking then mprotecting hits a page that handleFault
            // already decompressed.
            deferMadvise(page_idx);
            locks_->unlock(page_idx);
        }
        w.pending_pn_count = 0;
    }

    // ── Read check before compression (SMASH_READ_CHECK, default on) ─────
    // From upstream #100, with a back-off added. A tracker
    // that sees only writes (soft-dirty, uffd-wp) leaves pages ACTIVE, so
    // the escalation at the floor, the one place a read is looked for
    // before compression, never runs for them: a page that is read all the
    // time and never written looks cold, is compressed, and faults back.
    // With the check, an ACTIVE page that reaches its floor is watched
    // first, through the idle bitmap where smash may use it (no fault) and
    // with PROT_NONE as ACTIVE_MONITORING otherwise, and is compressed only
    // once it has stayed unread for SMASH_READ_CHECK_TICKS (default 1).
    //
    //
    // Without the bitmap every arm is an mprotect and every read of an armed
    // page a fault. Upstream arms a page each time it comes back to the
    // floor; here a read of an armed page counts as the fault back that
    // compressing it would have caused (recompress_count_, Phase 1), so the
    // page is armed again only after twice the quiet time, like a page that
    // was compressed and restored. Measured, 64 MiB read flat out beside
    // 192 MiB going cold, 45 s, the reading thread (no check / upstream's
    // check as ported / with the back-off): batches of 4096 reads over 1 ms
    // 50 / 88 / 59, worst batch 246 / 27 / 26 ms, kernel time 340 / 441 /
    // 245 ms, page faults 126 K / 66 K / 66 K; compressor CPU 52 / 24 /
    // 24 ms/s. Upstream's own library: 127 batches and 578 ms with its
    // check, 291 and 1047 ms without.
    bool read_check_ = true;           // SMASH_READ_CHECK
    uint32_t read_check_ticks_ = 1;    // SMASH_READ_CHECK_TICKS
    bool read_check_now_ = false;      // this tick: on, and the tracker sees only writes
    Relaxed<uint8_t>* read_armed_ = nullptr;    // 1: armed and not read since
    uint8_t* arm_cc_ = nullptr;        // cold_count_ when armed
    static constexpr size_t kReadArmBatch = 256;
    bool readCheckPassed(size_t i) const {
        return read_armed_[i] &&
               (cold_count_[i] == 255 ||
                static_cast<uint32_t>(cold_count_[i]) >=
                    static_cast<uint32_t>(arm_cc_[i]) + read_check_ticks_);
    }
    // Arm page i through the idle bitmap. False when there is none or the
    // mark did not take (a page not on the LRU yet): the caller arms it
    // PROT_NONE instead.
    bool armReadIdle(size_t i) {
#ifdef __linux__
        if (idled_) {
            if (!idle_armed_ || i >= idled_npages_) return false;
            idledArm(i);
            idle_armed_[i] = 1;
            read_armed_[i] = 1;
            arm_cc_[i] = cold_count_[i];
            return true;
        }
        if (idle_read_ok_ != 1 || !idle_armed_) return false;
        const uint64_t pfn = idlePfnForPage(i);
        if (pfn) {
            markPageIdle(pfn);
            if (isPageIdle(pfn)) {
                idle_armed_[i] = 1;
                read_armed_[i] = 1;
                arm_cc_[i] = cold_count_[i];
                return true;
            }
        }
        idle_armed_[i] = 0;
#else
        (void)i;
#endif
        return false;
    }
    // Arm a batch of ACTIVE pages (ascending, from one phase-2 range)
    // PROT_NONE as ACTIVE_MONITORING: escalateBatch for pages that are not
    // watched yet. Every page is locked, each contiguous stretch gets one
    // mprotect and one charge to the VMA budget; a stretch the budget
    // refuses goes back to ACTIVE and is tried again next tick.
    void armReadBatch(const size_t* pages, size_t n) {
        if (n == 0 || observe_) return;   // observe mode never makes a page PROT_NONE
        armAllocSettle();
        for (size_t k = 0; k < n; ++k) locks_->lock(pages[k]);
        // The claims, one barrier, then the holds: a page that became held
        // since Phase 2 looked is given back (a waiter's pin: pinWaitPage
        // has the other half).
        bool ok[kReadArmBatch];
        for (size_t k = 0; k < n; ++k)
            ok[k] = vm_->pageAddress(pages[k]) != nullptr &&
                    states_->transition(pages[k], PageState::ACTIVE, PageState::ACTIVE_MONITORING);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (hold_on_.load(std::memory_order_relaxed)) {
            for (size_t k = 0; k < n; ++k) {
                if (!ok[k] || !held(pages[k])) continue;
                states_->transition(pages[k], PageState::ACTIVE_MONITORING, PageState::ACTIVE);
                ok[k] = false;
            }
        }
        size_t seg = 0;
        bool open = false;
        uintptr_t expect = 0;
        auto arm = [&](size_t a, size_t b) {   // pages[a..b), all ACTIVE_MONITORING now
            if (!chargeVmaBudget(2)) {
                for (size_t k = a; k < b; ++k)
                    states_->transition(pages[k], PageState::ACTIVE_MONITORING, PageState::ACTIVE);
                return;
            }
            pc_.p2_mprotect.fetch_add(1, std::memory_order_relaxed);
            SyscallTimer t(pc_.sc_p2_mprotect_us);
            vm::protectPages(vm_->pageAddress(pages[a]), (b - a) * kPageSize, false, false);  // PROT_NONE
            for (size_t k = a; k < b; ++k) {
                read_armed_[pages[k]] = 1;
                arm_cc_[pages[k]] = cold_count_[pages[k]];
            }
        };
        for (size_t k = 0; k < n; ++k) {
            const auto addr = reinterpret_cast<uintptr_t>(vm_->pageAddress(pages[k]));
            if (open && (!ok[k] || addr != expect || pages[k] != pages[k - 1] + 1)) {
                arm(seg, k);
                open = false;
            }
            if (!ok[k]) continue;
            if (!open) { seg = k; open = true; }
            expect = addr + kPageSize;
        }
        if (open) arm(seg, n);
        for (size_t k = 0; k < n; ++k) locks_->unlock(pages[k]);
    }

    // Escalate a PROT_READ-monitored page to PROT_NONE (deep monitoring).
    // Any access (read or write) will now trigger the fault handler.
    //
    // Race avoidance: another worker can be inside compressPage between
    // its protectPages(PROT_READ) and its memcpy of page_addr at the
    // moment we get here. If we mprotect PROT_NONE without holding the
    // per-page lock, the compressor thread that holds it SIGSEGVs on its
    // own memcpy. handleFault detects self-recursion via the reentrancy
    // guard and bails, the SIGSEGV chains to SIG_DFL, and the process
    // dies. So acquire the lock and re-verify state before mprotecting.
    void escalateToDeepMonitoring(size_t page_idx) {
#ifdef __linux__
        // Fault-free read detection: if idle-page tracking is usable, mark the
        // page idle instead of arming PROT_NONE. The next READ clears the idle
        // bit in the PTE (no fault); phase2's read-cold check tests it. This
        // avoids both the mprotect arm here and the per-read SIGSEGV. Only taken
        // when the privileged probe passed — otherwise falls through to the
        // legacy PROT_NONE path below, byte-identical to before.
        if (idled_ && idle_armed_ && page_idx < idled_npages_) {
            idledArm(page_idx);   // the daemon's answer is the read signal
            idle_armed_[page_idx] = 1;
            return;
        }
        if (idle_read_ok_ == 1 && idle_armed_) {
            uint64_t pfn = idlePfnForPage(page_idx);
            if (pfn) {
                markPageIdle(pfn);
                // Verify the mark took: the kernel ignores it for a page not
                // yet on the LRU, which then reads "not idle" forever.
                if (isPageIdle(pfn)) { idle_armed_[page_idx] = 1; return; }
            }
            // Mark ignored, or PFN vanished (swapped/migrated) → PROT_NONE arm.
            idle_armed_[page_idx] = 0;
        }
#endif
#if defined(__APPLE__)
        // macOS + deferred-reclaim: skip the PROT_NONE deep-monitoring arm.
        //
        // On macOS, mprotect(PROT_NONE) does NOT reclaim physical pages (only
        // MADV_FREE_REUSABLE does, and that requires PROT_RW) — but task_info's
        // resident_size DROPS anyway, a pure reporting artifact. In the default
        // deferred-reclaim path the very next tick compresses the page, which
        // flips it back to PROT_RW to snapshot it and then HOLDS it PROT_RW for
        // the whole COMPRESSED_SHADOW window before Phase B does the real
        // MADV_FREE_REUSABLE reclaim. Net effect on the RSS graph: a phantom
        // drop at the escalation tick, an immediate re-inflate at the compress
        // tick, then the true drop at Phase B — the "bounce" the user saw.
        //
        // The escalation's only purpose is pre-compression READ detection. In
        // deferred-reclaim mode that value is near-zero: the shadow page is kept
        // PROT_RW, so reads during shadow never fault, and Phase B classifies
        // survival by content-compare (writes), not reads. Dropping the arm here
        // removes the phantom flip and yields a monotonic RSS curve; a genuinely
        // read-hot page is still caught by the fault handler once Phase B has
        // reclaimed it. Non-deferred mode keeps the arm (it reclaims eagerly, so
        // there is no shadow re-inflate to avoid).
        if (isDeferredReclaimMode()) return;
#endif
        if (observe_) return;             // observe mode never makes a page PROT_NONE
        if (!chargeVmaBudget(2)) return;  // VMA budget spent: stay PROT_READ
        locks_->lock(page_idx);
        if (states_->get(page_idx) == PageState::ACTIVE_MONITORING &&
            !(hold_on_.load(std::memory_order_relaxed) && held(page_idx))) {   // see armReadBatch
            void* page_addr = vm_->pageAddress(page_idx);
            pc_.p2_mprotect.fetch_add(1, std::memory_order_relaxed);
            SyscallTimer t(pc_.sc_p2_mprotect_us);
            vm::protectPages(page_addr, kPageSize, false, false);  // PROT_NONE
        }
        locks_->unlock(page_idx);
    }

    // Phase 3: Set up access monitoring for remaining active pages.
    //
    // Chunked: scan the worker's range for maximal runs of contiguous
    // ACTIVE pages, batch the per-page lock acquisitions, do ONE mprotect
    // call for the whole run. This is the principal lever to keep VMA
    // count under /proc/sys/vm/max_map_count on long compiles — per-page
    // mprotect creates one VMA boundary per page, which on multi-GB
    // workloads (e.g. neuron-cc cut_batch-norm-training_33 with ~1M
    // pages compressed) blows past 65530 boundaries and starts failing
    // mprotect() with ENOMEM.
    //
    // Run cap (protectChunkPages(), default 256) bounds how many pages one
    // flush covers; flushPhase3Run arms each contiguous stretch of it with
    // a single mprotect.
    //
    // Syscalls touching a transiently PROT_READ page get EFAULT instead of
    // a SIGSEGV; the wrapper's retryWithDecompress loop catches that, walks
    // the buffer pages (which DOES go through the fault handler), and
    // retries. The bounded retry budget (8) outlasts a compressor tick.
    // Maximum pages per Phase 3 run (and so per mprotect call). Larger =
    // fewer TLB-shootdown IPIs and VMA splits. Runtime-tunable via
    // SMASH_PROTECT_CHUNK_PAGES, clamped to [1, kPendingProtCap]. (Until the
    // Phase 3 batching fix this knob was read nowhere: the run cap was a
    // fixed 16 and every page was protected on its own anyway.)
    static size_t protectChunkPages() {
        static const size_t v = []() -> size_t {
            const char* e = std::getenv("SMASH_PROTECT_CHUNK_PAGES");
            if (e) {
                long n = atol(e);
                if (n >= 1 && n <= static_cast<long>(CompressWorker::kPendingProtCap))
                    return static_cast<size_t>(n);
            }
            return kProtectChunkPagesDefault;
        }();
        return v;
    }
    // 256 (1 MiB): with the run now armed by one mprotect per contiguous
    // stretch (flushPhase3Run), a longer run costs no lock hold — each page is
    // checked and unlocked before the call — and saves syscalls. At 16 pages
    // per call, arming 30M pages was still ~1.9M TLB shootdowns per pass.
    static constexpr size_t kProtectChunkPagesDefault = 256;
    static constexpr size_t kProtectChunkPages = 16;  // legacy alias (escalate path)

    // Apply mprotect(PROT_READ) to pages that successfully CAS'd to
    // ACTIVE_MONITORING. Unlock before mprotect to avoid deadlock:
    // mprotect(PROT_READ) can trigger a write-fault on an app thread that
    // then blocks in handleFault on the same per-page lock.
    // Arm [run_start, run_end) PROT_READ. Each page is checked under its lock
    // (only pages still ACTIVE_MONITORING are armed), and every contiguous
    // stretch of checked pages gets ONE mprotect. It used to be one mprotect
    // per page even here: on a 128-core, 4-node arm64 box with 30M watched
    // pages and 500k mappings that was ~30M calls per pass, each a TLB
    // shootdown to every core, and compressor ticks took 68-142 s. A page
    // whose state changes between its check and the mprotect (freed and
    // reused) is left PROT_READ with its new state — the fault handler's
    // ACTIVE case restores it on the first write, as for any Phase 3 race.
    void flushPhase3Run(size_t run_start, size_t run_end, uint64_t* syscalls = nullptr) {
        if (run_end <= run_start) return;
        bool any_ok = false;
        // After phase3Range's claims of the run, before the look at the
        // counts below (pinWaitPage).
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const bool pins = hold_on_.load(std::memory_order_relaxed);
        auto armSegment = [&](size_t a, size_t b) {
            void* base = vm_->pageAddress(a);
            if (!base) return;
            // One contiguous stretch nets at most two new VMA boundaries.
            // Out of budget: undo the ACTIVE -> ACTIVE_MONITORING CAS below so
            // the pages stay plain RW.
            bool armed = false;
            if (chargeVmaBudget(2)) {
                if (syscalls) ++*syscalls;
                SyscallTimer t(pc_.sc_p3_mprotect_us);
                armed = vm::protectPages(base, (b - a) * kPageSize, true, false);
            }
            if (armed) {
                any_ok = true;
                // The pages' locks were not held across the mprotect: a
                // waiter's pin taken since the look below found the page
                // writable and left it so (pinWaitPage).
                if (pins) {
                    for (size_t k = a; k < b; ++k) {
                        if (!keptWritable(k)) continue;
                        locks_->lock(k);
                        if (void* pa = vm_->pageAddress(k); pa && makeResidentPageWritable(k, pa) &&
                            states_->get(k) == PageState::ACTIVE_MONITORING)
                            states_->set(k, PageState::ACTIVE);
                        locks_->unlock(k);
                    }
                }
                return;
            }
            // Budget spent, or mprotect failed (ENOMEM near vm.max_map_count):
            // revert state.
            for (size_t k = a; k < b; ++k) {
                locks_->lock(k);
                if (states_->get(k) == PageState::ACTIVE_MONITORING)
                    states_->set(k, PageState::ACTIVE);
                locks_->unlock(k);
            }
        };
        size_t seg = ~size_t{0};
        uintptr_t expect = 0;
        for (size_t k = run_start; k < run_end; ++k) {
            locks_->lock(k);
            bool ok = states_->get(k) == PageState::ACTIVE_MONITORING;
            if (ok && pins && keptWritable(k)) {
                // A thread waits on the page: it stays writable, the kernel
                // may write a futex word (a PI lock) as well as read it.
                states_->set(k, PageState::ACTIVE);
                ok = false;
            }
            locks_->unlock(k);
            const auto addr = reinterpret_cast<uintptr_t>(vm_->pageAddress(k));
            if (seg != ~size_t{0} && (!ok || addr == 0 || addr != expect)) {
                armSegment(seg, k);
                seg = ~size_t{0};
            }
            if (!ok || addr == 0) continue;
            if (seg == ~size_t{0}) seg = k;
            expect = addr + kPageSize;
        }
        if (seg != ~size_t{0}) armSegment(seg, run_end);
        if (any_ok) protReadBarrier();
    }

    void phase3Range(size_t start, size_t end) {
        // Use forEachLivePage to skip empty pages. For each live page,
        // CAS to ACTIVE_MONITORING; accumulate a run of consecutive
        // successes and flush via a single mprotect when the run breaks
        // (non-contiguous page index, CAS failure, or chunk size cap).
        armAllocSettle();
        size_t run_start = ~size_t{0};
        size_t run_end = 0;
        uint64_t n_pages = 0, n_calls = 0, n_backoff = 0;
        size_t hold_grp = ~size_t{0};
        bool hold = false;
        auto flushPhase3Run = [&](size_t a, size_t b) {
            n_pages += b - a;
            this->flushPhase3Run(a, b, &n_calls);
        };
        // Get contig_pages count to identify external pages
        const size_t contig_pages = vm_->contigPages();
        forEachLivePage(start, end, [&](size_t i) {
            // Skip external pages — they're tracked for compression but
            // monitoring them (PROT_READ) interferes with application use.
            // External pages have indices >= contig_pages.
            if (i >= contig_pages) return;

            // Never PROT_READ-arm the environ page (see refreshEnvironExclusion
            // / phase2Range): a fork child's getenv() must always find it
            // readable. Break the run so the flush before/after stays correct.
            if (i == environ_page_idx_) {
                if (run_end > run_start && run_start != ~size_t{0}) {
                    flushPhase3Run(run_start, run_end);
                }
                run_start = ~size_t{0};
                run_end = 0;
                return;
            }

            // Coarse watching: a group with a page waiting out its re-arm
            // backoff is not armed at all, so the backoff cannot split it.
            if (watch_group_ > 1 && rearm_wait_ && i / watch_group_ != hold_grp) {
                hold_grp = i / watch_group_;
                hold = false;
                const size_t g0 = hold_grp * watch_group_;
                const size_t g1 = std::min(g0 + watch_group_, contig_pages);
                for (size_t q = g0; q < g1 && !hold; ++q)
                    hold = rearm_wait_[q] && states_->get(q) == PageState::ACTIVE;
            }
            if (hold && !(rearm_wait_[i] && states_->get(i) == PageState::ACTIVE) &&
                states_->get(i) == PageState::ACTIVE) {
                ++n_backoff;
                if (run_end > run_start && run_start != ~size_t{0}) {
                    flushPhase3Run(run_start, run_end);
                }
                run_start = ~size_t{0};
                run_end = 0;
                return;
            }
            // A hot page waiting out its re-arm backoff stays PROT_RW.
            if (rearm_wait_ && rearm_wait_[i] &&
                states_->get(i) == PageState::ACTIVE) {
                rearm_wait_[i] = rearm_wait_[i] > tick_inc_
                    ? static_cast<uint8_t>(rearm_wait_[i] - tick_inc_) : 0;
                ++n_backoff;
                if (run_end > run_start && run_start != ~size_t{0}) {
                    flushPhase3Run(run_start, run_end);
                }
                run_start = ~size_t{0};
                run_end = 0;
                return;
            }
            if (states_->transition(i, PageState::ACTIVE,
                                       PageState::ACTIVE_MONITORING)) {
                // Fresh monitoring cycle: no idle arm until escalation sets one.
                if (idle_armed_) idle_armed_[i] = 0;
            } else {
                // Run breaks here — flush whatever we accumulated.
                if (run_end > run_start && run_start != ~size_t{0}) {
                    flushPhase3Run(run_start, run_end);
                }
                run_start = ~size_t{0};
                run_end = 0;
                return;
            }
            // CAS succeeded. Extend the run if contiguous and under cap.
            if (run_start == ~size_t{0}) {
                run_start = i;
                run_end = i + 1;
            } else if (i == run_end &&
                       (run_end - run_start) < protectChunkPages()) {
                run_end = i + 1;
            } else {
                // Discontinuity or cap reached. Flush previous run then
                // start fresh from i.
                flushPhase3Run(run_start, run_end);
                run_start = i;
                run_end = i + 1;
            }
        });
        if (run_end > run_start && run_start != ~size_t{0}) {
            flushPhase3Run(run_start, run_end);
        }
        pcAdd(pc_.p3_pages, n_pages);
        pcAdd(pc_.p3_calls, n_calls);
        pcAdd(pc_.p3_backoff, n_backoff);
    }

    // A copy of the page at `page_addr` into `dst` through /proc/self/mem,
    // which reads it whatever its protection. False (caller falls back to
    // mprotect + memcpy) when the fd is not open or the read is short.
    bool readPageViaMem([[maybe_unused]] const void* page_addr, [[maybe_unused]] void* dst) {
#ifdef __linux__
        if (self_mem_fd_ < 0 || cfg_test_no_mem_snapshot_) return false;
        pc_.sc_memread_n.fetch_add(1, std::memory_order_relaxed);
        SyscallTimer t(pc_.sc_memread_us);
        const auto off = static_cast<off_t>(reinterpret_cast<uintptr_t>(page_addr));
        size_t done = 0;
        while (done < kPageSize) {
            const ssize_t n = syscall(SYS_pread64, self_mem_fd_, static_cast<char*>(dst) + done,
                                      kPageSize - done, off + static_cast<off_t>(done));
            if (n <= 0) return false;
            done += static_cast<size_t>(n);
        }
        return true;
#else
        return false;
#endif
    }

    // Make a batch of compression candidates readable before compressPage
    // snapshots them (deferred mode). Each page is taken with tryLock and
    // kept only while ACTIVE_MONITORING — PROT_READ, or PROT_NONE after
    // escalation: not writable either way; every stretch of consecutive kept
    // pages gets ONE mprotect(PROT_READ), a loosening, safe under the locks;
    // then all are unlocked. readable[k] is set when page k's stretch was
    // made readable, and compressPage copies it directly instead of reading
    // it through /proc/self/mem — twice with FixAv (snapshot and verify):
    // 23.6M reads, 709 s of phase 2 on a 128-core arm64 box. A page written
    // in between is ACTIVE by the time compressPage locks it and takes the
    // old path. Pages end PROT_READ, as the shadow window wants them.
    static constexpr size_t kCompressBatch = 256;
    void makeReadableForSnapshot(const size_t* pages, size_t n, bool* readable) {
        if (observe_) {   // nothing is PROT_NONE, and no protection changes: read through /proc/self/mem
            for (size_t k = 0; k < n; ++k) readable[k] = false;
            return;
        }
        bool held[kCompressBatch];
        for (size_t k = 0; k < n; ++k) {
            readable[k] = false;
            held[k] = locks_->tryLock(pages[k]);
            if (held[k] && states_->get(pages[k]) != PageState::ACTIVE_MONITORING) {
                locks_->unlock(pages[k]);
                held[k] = false;
            }
        }
        size_t seg = 0;
        bool open = false;
        auto flush = [&](size_t a, size_t b) {   // pages[a..b)
            void* base = vm_->pageAddress(pages[a]);
            if (!base) return;
            pc_.p2_mprotect.fetch_add(1, std::memory_order_relaxed);
            bool ok;
            {
                SyscallTimer t(pc_.sc_p2_mprotect_us);
                ok = vm::protectPages(base, (b - a) * kPageSize, true, false);  // PROT_READ
            }
            if (ok)
                for (size_t k = a; k < b; ++k) readable[k] = true;
        };
        for (size_t k = 0; k < n; ++k) {
            const bool joins = open && held[k] && pages[k] == pages[k - 1] + 1 &&
                reinterpret_cast<uintptr_t>(vm_->pageAddress(pages[k])) ==
                    reinterpret_cast<uintptr_t>(vm_->pageAddress(pages[k - 1])) + kPageSize;
            if (open && !joins) {
                flush(seg, k);
                open = false;
            }
            if (held[k] && !open) {
                seg = k;
                open = true;
            }
        }
        if (open) flush(seg, n);
        for (size_t k = 0; k < n; ++k)
            if (held[k]) locks_->unlock(pages[k]);
    }

    // Escalate a batch of pages (ascending, from one phase-2 range) to
    // PROT_NONE: every page is locked and checked (only ACTIVE_MONITORING
    // pages are armed), each contiguous stretch of them gets ONE mprotect,
    // then all are unlocked — escalateToDeepMonitoring's per-page lock and
    // check, without its per-page call (half of phase 2's mprotects, each a
    // TLB shootdown to every core, on a 128-core box: 611 s of one tick).
    void escalateBatch(const size_t* pages, size_t n) {
        if (n == 0 || observe_) return;   // observe mode never makes a page PROT_NONE
        for (size_t k = 0; k < n; ++k) locks_->lock(pages[k]);
        const bool holds = hold_on_.load(std::memory_order_relaxed);   // see armReadBatch
        size_t seg = 0;
        bool open = false;
        uintptr_t expect = 0;
        auto arm = [&](size_t a, size_t b) {   // pages[a..b)
            void* base = vm_->pageAddress(pages[a]);
            if (!base) return;
            if (!chargeVmaBudget(2)) return;   // VMA budget spent: stay PROT_READ
            pc_.p2_mprotect.fetch_add(1, std::memory_order_relaxed);
            SyscallTimer t(pc_.sc_p2_mprotect_us);
            vm::protectPages(base, (b - a) * kPageSize, false, false);  // PROT_NONE
        };
        for (size_t k = 0; k < n; ++k) {
            const bool ok = states_->get(pages[k]) == PageState::ACTIVE_MONITORING &&
                            !(holds && held(pages[k]));
            const auto addr = reinterpret_cast<uintptr_t>(vm_->pageAddress(pages[k]));
            if (open && (!ok || addr == 0 || addr != expect || pages[k] != pages[k - 1] + 1)) {
                arm(seg, k);
                open = false;
            }
            if (!ok || addr == 0) continue;
            if (!open) { seg = k; open = true; }
            expect = addr + kPageSize;
        }
        if (open) arm(seg, n);
        for (size_t k = 0; k < n; ++k) locks_->unlock(pages[k]);
    }

    // ── Compress one page using worker's contexts ─────────────────────────

    __attribute__((cold)) bool compressPage(size_t page_idx, CompressWorker& worker,
                                            bool readable = false) {
        // Observe mode (SMASH_MODE=observe) takes the deferred path up to the
        // blob: tryLock, a snapshot that changes no protection, the codec and
        // the gates. The blob is then dropped and the page is as it was.
        const bool observe = observe_;
        const bool deferred = isDeferredReclaimMode() || observe;
        armAllocSettle();

        // Shadow cap: see shadow_budget_. Every path to here is a tick's.
        if (!worker.unit_mode && shadowCapSpent()) [[unlikely]] {
            noteShadowTurnedAway(1);
            return false;
        }

        if (deferred) {
            if (!locks_->tryLock(page_idx)) return false;
        } else {
            locks_->lock(page_idx);
        }

        pc_.cp_attempts.fetch_add(1, std::memory_order_relaxed);
        // Verify still eligible
        PageState st = states_->get(page_idx);
        if (st != PageState::ACTIVE && st != PageState::ACTIVE_MONITORING) {
            locks_->unlock(page_idx);
            return false;
        }
        // Observe mode: a page with a stage is compressed already as far as
        // a run goes (and with no stage array nothing can be recorded).
        if (observe && (!obs_stage_ || obs_stage_[page_idx].load(std::memory_order_relaxed) != kObsNone)) {
            locks_->unlock(page_idx);
            return false;
        }
        // The state a page that is not compressed goes back to. Observe mode
        // changes no protection, so a page Phase 3 watches (PROT_READ) stays
        // ACTIVE_MONITORING; a run restores PROT_RW or lets Phase 3 arm it
        // again, and says ACTIVE.
        const PageState back = observe ? st : PageState::ACTIVE;
        // SMASH_TEST_CLAIM_DELAY_US (tests): hold the lock on a page that is
        // still ACTIVE, which is when a release may take it (below).
        if (test_claim_delay_us_) [[unlikely]] usleep(test_claim_delay_us_);
        // SMASH_TICK_PAGE_BUDGET: a slot is reserved before the work (a
        // check-then-compress let concurrent workers overshoot by one each);
        // past the budget the page stays as it is, cold streak intact, and is
        // offered again next tick.
        if (cfg_tick_page_budget_ &&
            tick_reserved_.fetch_add(1, std::memory_order_relaxed) >= cfg_tick_page_budget_) {
            budget_turned_away_.fetch_add(1, std::memory_order_relaxed);
            locks_->unlock(page_idx);
            return false;
        }

        // Claim the page. A CAS, not the store it was: releaseCompressedPages()
        // takes a page that is still ACTIVE without this lock (ACTIVE ->
        // EMPTY), so leaving ACTIVE has to be atomic for one side to win. A
        // store here marked a page COMPRESSING that had just been freed, and
        // went on to compress it (upstream #102).
        if (!states_->transitionLogged(page_idx, st, PageState::COMPRESSING)) {
            if (cfg_tick_page_budget_) tick_reserved_.fetch_sub(1, std::memory_order_relaxed);
            locks_->unlock(page_idx);
            return false;
        }
        // smash_hint_hot since this tick chose the page (Phase 2 batches its
        // choices, and a node's queue holds them until phase 5): the page
        // stays as it is. The hinting thread stores its mark and then reads
        // the state, this one stores the state and then reads the mark, with
        // a full barrier between the two on each side: either this sees the
        // mark, or that thread sees COMPRESSING and waits for the lock held
        // here (hintRestore). Without the mark, one page in eight of a block
        // hinted hot during Phase 2 was compressed all the same.
        //
        // A hold (holdRange) is stored and read the same way, and stays.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if ((hint_on_.load(std::memory_order_relaxed) &&
             __atomic_load_n(&hint_cold_[page_idx], __ATOMIC_RELAXED) == kHintHot) ||
            (hold_on_.load(std::memory_order_relaxed) && held(page_idx))) [[unlikely]] {
            if (cfg_tick_page_budget_) tick_reserved_.fetch_sub(1, std::memory_order_relaxed);
            cold_count_[page_idx] = 0;
            states_->set(page_idx, back);
            locks_->unlock(page_idx);
            return false;
        }

        // ROI-based compression decision (replaces fixed shouldSkip + selectAlgorithm).
        // Stats are per (arena_id, size_class) so the ROI model sees the
        // per-origin compression ratio, consistent with the arena design.
        uint8_t arena_id = 0, sc = 0;
        bool have_span = lookupSpanInfo(page_idx, arena_id, sc, &worker.span_cache);
        size_t stats_idx = statsIndex(arena_id, sc);
        page_bucket_[page_idx] = (have_span && sc < kTotalBucketsPerArena && stats_idx < kBucketTableLen)
            ? static_cast<uint16_t>(stats_idx + 1) : 0;
        uint8_t stats_count = (have_span && sc < kTotalBucketsPerArena)
            ? worker.sc_stats[stats_idx].count : 0;
        uint16_t stats_sum = (have_span && sc < kTotalBucketsPerArena)
            ? worker.sc_stats[stats_idx].sum : 0;

        // Soft-dirty ROI: discount the compression benefit by the estimated
        // probability the blob survives un-rewritten. The bucket's learned
        // re-dirty EMA is the prior; a long per-page WRITE-clean streak relieves
        // it (this specific page has proven write-stable even if its bucket is
        // churny on average — the "both" per-page-evidence + per-bucket-prior
        // design). discount==256 (no effect) when the gate is off or the bucket
        // lacks data, so behavior is identical to before in those cases.
        uint32_t redirty_discount_x256 = 256;
        if (cfgSoftdirtyRoi() && have_span && sc < kTotalBucketsPerArena) {
            uint32_t streak_relief = 0;
            if (write_clean_streak_) {
                // Map streak (0..255 ticks) → relief (0..256). A page write-clean
                // for >= kWriteCleanFullRelief ticks gets full relief (discount
                // → 1.0): its own evidence dominates the bucket prior.
                uint8_t s = write_clean_streak_[page_idx];
                streak_relief = (s >= kWriteCleanFullRelief)
                    ? 256u
                    : (static_cast<uint32_t>(s) * 256u / kWriteCleanFullRelief);
            }
            redirty_discount_x256 =
                worker.sc_stats[stats_idx].redirtyDiscountX256(streak_relief);
        }

        bool roi_ok = CompressionROI::shouldCompress(cold_count_[page_idx], coldFloor(), stats_count, stats_sum,
                                                     redirty_discount_x256);
        // SMASH_THP_UNIT: the ratio that counts is the unit's, and the
        // window holds what the codec made of other units. A window that
        // declines a unit's first page declined the unit unseen, every time
        // it was offered, and only a probe let one through: one page in 64
        // that the gate declines, and a unit's attempt is one decline. Four
        // compressible units next to one of random bytes got through
        // because nothing backed off (issue #52): each was offered every
        // few seconds, so the 64th decline came soon. With the back-off
        // working it comes after minutes. So a unit's attempt starts the
        // window again: its own first pages are the sample (the gate passes
        // a bucket with fewer than 8), and the rest of the unit is judged
        // by them. A unit of random bytes costs 8 codec runs an attempt,
        // and the page the gate then declines backs the unit off.
        if (!roi_ok && worker.unit_mode && (page_idx & (kUnitPages - 1)) == 0 &&
            have_span && sc < kTotalBucketsPerArena && redirty_discount_x256 >= 256 &&
            cold_count_[page_idx] >= coldFloor()) {
            worker.sc_stats[stats_idx].restartRatios();
            stats_count = 0;
            stats_sum = 0;
            roi_ok = true;
        }
        // What the window holds is what the codec made of other pages. A
        // page that is all zero needs no codec and leaves no blob, and it is
        // never recorded in the window, so the window says nothing about it
        // and a probe that turns out to be zero does not restart it. Such
        // pages were declined with the rest of their bucket: after one block
        // of random bytes, 16384 zero pages from the same call site were
        // compressed at one in 64 per pass, and none at all where they
        // alternated with random ones, every probe landing on one of those
        // (issue #50). A declined page that reads as zero (readsAsZero)
        // goes on to the snapshot, which decides whether it is. It is not
        // counted towards the next probe: probes are for pages that can
        // tell the window something.
        //
        // Only the window's verdict is set aside. The floor stands, and so
        // does a re-dirty discount: that one says the bucket's pages are
        // written again soon, which is as true of a zero page.
        bool roi_zero = false;     // declined by the window, let through as a zero page
        bool reads_zero = false;   // read as zero, let through or not
        bool looked = false;       // the gate read the page
        if (!roi_ok) {
            const bool seen = compress_fail_count_ && compress_fail_count_[page_idx] != 0 &&
                              writesReported();
            reads_zero = readsAsZero(page_idx, st, readable, seen, worker, looked);
            if (reads_zero && redirty_discount_x256 >= 256 &&
                cold_count_[page_idx] >= coldFloor()) {
                roi_ok = roi_zero = true;
                pc_.cp_roi_zero.fetch_add(1, std::memory_order_relaxed);
            }
        }
        // A bucket the gate declines gets no new samples: the window only
        // changes after a codec run, and the gate is before the codec. So a
        // window of pages that saved nothing declined every later page of
        // the bucket for good, whatever it held: one 256 KiB block of random
        // bytes switched compression off for every later large block from
        // its call site's arena, on that worker (issue #22). Every
        // kRoiProbeEvery-th declined page goes to the codec anyway. If it is
        // stored, the window starts again from it (below), and the pages
        // after it are judged by what the bucket holds now.
        bool roi_probe = false;
        if (!roi_ok && have_span && sc < kTotalBucketsPerArena &&
            cold_count_[page_idx] >= coldFloor() &&
            ++worker.sc_stats[stats_idx].declined_run >= kRoiProbeEvery) {
            worker.sc_stats[stats_idx].declined_run = 0;
            roi_ok = roi_probe = true;
            pc_.cp_roi_probe.fetch_add(1, std::memory_order_relaxed);
        }
        if (!roi_ok) {
            // Declined by the bucket's statistics: back off exactly like a
            // ratio-gate failure below (restart the cold streak, double the
            // effective floor). Without it a declined page stays at the
            // floor and is offered again every tick — and set ACTIVE, so
            // Phase 3 re-arms it with an mprotect every tick too: random
            // data in a 128 MiB large block took 393040 attempts in 23 s
            // once large blocks had statistics, against 32768 without.
            //
            // Except a page that reads as zero and was held back all the
            // same (below the floor again, or a re-dirty discount): its
            // count stays, so that a count above 0 keeps meaning "read, and
            // not zero" (readsAsZero), and it is offered again one floor
            // later.
            if (!reads_zero && compress_fail_count_ && compress_fail_count_[page_idx] < 255)
                compress_fail_count_[page_idx]++;
            cold_count_[page_idx] = 0;
            if (looked) noteOwnRead(page_idx);
            states_->set(page_idx, back);
            locks_->unlock(page_idx);
            pc_.cp_roi_skip.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        // Tier selection: either ROI cost/benefit model or UCB1-Tuned bandit.
        const auto& cfg = ROIConfig::instance();
        const AlgoProfile* profile = nullptr;
        int chosen_tier = -1;

        // v6 profile: use persisted best_tier as warm-start hint when we
        // don't have enough data yet. Only applies when UCB is active.
        uint8_t profile_best_tier = 255;
        if (have_span && sc < kTotalBucketsPerArena) {
            profile_best_tier = worker.sc_stats[stats_idx].bestTier();
        }

        if (cfg.use_ucb && cfg.num_profiles > 1) {
            // Build per-arm view from this bucket's stats and the per-profile
            // min_cold_ticks gate.  UCB sees the action space directly; the
            // ROI model's calibrated cost estimates are unused.
            uint32_t pulls[4] = {0,0,0,0};
            double mean[4] = {0,0,0,0};
            double m2[4]   = {0,0,0,0};
            bool eligible[4] = {false,false,false,false};
            auto& s = worker.sc_stats[stats_idx];
            int n = cfg.num_profiles;
            if (n > SizeClassStats::kTiers) n = SizeClassStats::kTiers;
            for (int i = 0; i < n; ++i) {
                pulls[i] = s.arm_pulls[i];
                mean[i]  = s.arm_mean[i];
                m2[i]    = s.arm_m2[i];
                eligible[i] = (cold_count_[page_idx] >= cfg.profiles[i].min_cold_ticks);
            }

            // Force-deep override: every Nth selection in this bucket, if
            // the deep arm is eligible and exists, force-pick it to keep the
            // variance estimate of the deep tier live on heavy-tailed reward
            // distributions.  Cycling per-bucket avoids tick-aligned spikes.
            uint32_t sel_counter = ++s.selections;
            int deep_idx = (n > 1) ? 1 : -1;
            if (cfg.ucb_force_deep_every > 0 && deep_idx >= 0 &&
                eligible[deep_idx] &&
                (sel_counter % cfg.ucb_force_deep_every) == 0) {
                chosen_tier = deep_idx;
            } else if (cfg.ucb_warmstart && have_span) {
                // Warm-start: pass the per-arena aggregate as a prior so
                // under-explored bucket arms borrow strength from the arena
                // rather than starting from a uniform posterior.
                uint32_t pp[4] = {0,0,0,0};
                double   pm[4] = {0,0,0,0};
                double   pmm[4] = {0,0,0,0};
                const auto& a = worker.arena_arm[arena_id];
                int an = n < ArenaArmStats::kTiers ? n : ArenaArmStats::kTiers;
                for (int i = 0; i < an; ++i) {
                    pp[i] = a.pulls[i];
                    pm[i] = a.mean[i];
                    pmm[i] = a.m2[i];
                }
                chosen_tier = CompressionROI::selectTierUCB(
                    pulls, mean, m2, eligible, n,
                    cfg.ucb_min_pulls, cfg.ucb_variant,
                    pp, pm, pmm);
            } else {
                chosen_tier = CompressionROI::selectTierUCB(
                    pulls, mean, m2, eligible, n,
                    cfg.ucb_min_pulls, cfg.ucb_variant);
            }
            // v6 profile: if UCB chose nothing but we have a profiled best tier
            // from a prior run, use it as a warm-start (skip exploration phase).
            if (chosen_tier < 0 && profile_best_tier < static_cast<uint8_t>(n) &&
                eligible[profile_best_tier]) {
                chosen_tier = static_cast<int>(profile_best_tier);
            }
            if (chosen_tier >= 0) profile = &cfg.profiles[chosen_tier];
        } else {
            // Pass the bucket's observed per-tier compression costs into the
            // ROI model so it uses real workload data instead of synthetic
            // calibration when available.
            uint32_t observed_costs_us[2] = {0, 0};
            if (have_span && sc < kTotalBucketsPerArena) {
                observed_costs_us[0] = worker.sc_stats[stats_idx].observedCostUs(0);
                observed_costs_us[1] = worker.sc_stats[stats_idx].observedCostUs(1);
            }
            profile = CompressionROI::selectProfile(
                cold_count_[page_idx], stats_count, stats_sum,
                observed_costs_us);
            if (profile) {
                // Map back to a tier index (0=fast, 1=deep) so reward
                // attribution lines up with the UCB path even when UCB is off.
                chosen_tier = (profile == &cfg.profiles[0]) ? 0 : 1;
            }
        }
        if (!profile) {
            states_->set(page_idx, back);
            locks_->unlock(page_idx);
            return false;
        }
        CompressAlgo algo = profile->algo;
        int zstd_level = profile->zstd_level;
        bool is_fast_tier = (zstd_level != 0 && zstd_level != kZstdDeepLevel)
                          || (algo == CompressAlgo::LZ4);
        // Prefer dictionary for deep-tier zstd if trained. Dictionaries are
        // keyed by real slab size_class only — large-alloc buckets sit above
        // kNumClasses and bypass the dict path.
        if (algo == CompressAlgo::ZSTD && zstd_level == kZstdDeepLevel &&
            engine_ && sc < kNumClasses && engine_->hasDictionary(sc)) {
            algo = CompressAlgo::ZSTD_DICT;
        }

        void* page_addr = vm_->pageAddress(page_idx);
        bool snapshot_via_mem = false;
        bool scan_rw = false;   // a scanning tracker's ACTIVE page: PROT_RW, copied directly
        // External pages may have been untracked between state check and here
        if (!page_addr) {
            states_->set(page_idx, PageState::EMPTY);
            locks_->unlock(page_idx);
            return false;
        }

        if (deferred) {
            // Deferred mode: ensure the page is PROT_RW before the snapshot
            // read below. This mprotect is UNCONDITIONAL (was previously gated
            // on st==ACTIVE_MONITORING) because an ACTIVE page can also be
            // physically PROT_NONE here: escalateToDeepMonitoring arms
            // PROT_NONE for pre-compression read detection, and other
            // deferred-path producers can leave a still-backed page PROT_NONE
            // while its state reads ACTIVE. Reading such a page directly
            // SIGSEGVs the worker (handleFault's reentrancy guard re-raises it
            // fatally). The page is always still backed here (never madvise'd
            // away while ACTIVE), so restoring PROT_RW recovers the live
            // contents; a no-op mprotect on an already-RW page is cheap. This
            // also matches the non-deferred path, which does
            // unlock->mprotect(PROT_READ)->relock before its snapshot. We hold
            // the per-page lock; LOOSENING protection to PROT_RW cannot fault
            // an app thread, so there is no TLB-shootdown-vs-page-lock deadlock
            // (that hazard only applies to TIGHTENING protection).
            // Read the page through /proc/self/mem when possible: the kernel
            // reads it whatever its protection (PROT_READ from monitoring,
            // PROT_NONE from escalation), so no mprotect is needed and the
            // page keeps its protection through the shadow window — a write
            // then faults and the handler drops the blob (the
            // COMPRESSED_SHADOW case). One mprotect per compressed page was
            // half of phase 2's calls, each a TLB shootdown to every core:
            // 611 s of a tick on a 128-core box. Falls back to the mprotect.
            // A watched page the caller made readable (makeReadableForSnapshot)
            // is copied directly: it is not writable, so a write faults and
            // waits on the lock held here, and nothing can land during the
            // copy — no /proc/self/mem read and no verify.
            // Under a scanning tracker (idle, yt) nothing is protected before
            // compression: the page is ACTIVE and PROT_RW, and the pread
            // bought nothing a memcpy does not (neither stops a write; Phase
            // B's compare under PROT_READ catches one) at a mmap_lock and a
            // page pin per call, twice per page: memread=709400 ms in one
            // tick on a 128-core box. Copied directly, snapshot and verify.
            // The page is announced in t_snapshot_page_plus1 for the one
            // case it is not readable (an ACTIVE page an earlier reclaim
            // left PROT_NONE, untouched since): the read faults and the
            // handler makes it PROT_RW (handleFault).
            scan_rw = scanTracker() && st == PageState::ACTIVE;
            const bool direct = (readable && st == PageState::ACTIVE_MONITORING) || scan_rw;
            if (direct) {
                if (scan_rw) {
                    pc_.cp_direct.fetch_add(1, std::memory_order_relaxed);
                    t_snapshot_page_plus1 = page_idx + 1;
                }
                __builtin_memcpy(worker.page_buf, page_addr, kPageSize);
                t_snapshot_page_plus1 = 0;
            } else {
                snapshot_via_mem = readPageViaMem(page_addr, worker.page_buf);
            }
            if (!direct && !snapshot_via_mem && observe) {
                // No /proc/self/mem, and observe mode changes no protection:
                // the page is readable (nothing is ever PROT_NONE there), so
                // it is copied directly, announced like every direct copy.
                t_snapshot_page_plus1 = page_idx + 1;
                __builtin_memcpy(worker.page_buf, page_addr, kPageSize);
                t_snapshot_page_plus1 = 0;
            } else if (!direct && !snapshot_via_mem) {
                pc_.p2_mprotect.fetch_add(1, std::memory_order_relaxed);
                {
                    SyscallTimer t(pc_.sc_p2_mprotect_us);
                    vm::protectPages(page_addr, kPageSize, true, true);  // PROT_RW
                }
                __builtin_memcpy(worker.page_buf, page_addr, kPageSize);
            }
            // Snapshot verification for deferred mode. Without PROT_READ
            // protection during the snapshot, a concurrent write can land
            // between our memcpy and the eventual PROT_NONE — the blob
            // would be stale and decompress-on-fault would silently revert
            // the writer's update. Re-read and compare; abort on mismatch.
            if ((!direct || scan_rw) && fixavEnabled()) {
                alignas(64) uint8_t verify_buf[kPageSize];
                if (scan_rw) {
                    t_snapshot_page_plus1 = page_idx + 1;
                    __builtin_memcpy(verify_buf, page_addr, kPageSize);
                    t_snapshot_page_plus1 = 0;
                } else if (observe && !snapshot_via_mem) {
                    t_snapshot_page_plus1 = page_idx + 1;
                    __builtin_memcpy(verify_buf, page_addr, kPageSize);
                    t_snapshot_page_plus1 = 0;
                } else if (!readPageViaMem(page_addr, verify_buf)) {
                    // The page must be readable here; the fallback above made it so.
                    if (observe || !vm::protectPages(page_addr, kPageSize, true, true)) {
                        states_->set(page_idx, back);
                        locks_->unlock(page_idx);
                        return false;
                    }
                    __builtin_memcpy(verify_buf, page_addr, kPageSize);
                }
                if (__builtin_memcmp(verify_buf, worker.page_buf, kPageSize) != 0) {
                    snapshot_verify_fails_.fetch_add(1, std::memory_order_relaxed);
                    states_->set(page_idx, back);
                    locks_->unlock(page_idx);
                    return false;
                }
                snapshot_verify_passes_.fetch_add(1, std::memory_order_relaxed);
            }
#ifndef SMASH_ABLATION_NO_ZERO_DEFERRED
            zeroFreeSlots(worker.page_buf, page_idx);
#endif
        } else {
            // Standard mode. Make the page readable: it may be PROT_READ
            // (Phase 3 monitoring) or PROT_NONE (deep monitoring).
            // CRITICAL: unlock before mprotect to prevent deadlock.
            // mprotect issues a TLB-shootdown IPI; if an app thread on
            // another core faults (write to now-PROT_READ page), its fault
            // handler would block on this page's lock — while our mprotect
            // waits for the TLB shootdown ack from that core. Circular wait.
            // Re-check state after re-locking (page may have been freed).
            locks_->unlock(page_idx);
            if (test_snapshot_gap_) [[unlikely]] test_snapshot_gap_(test_snapshot_gap_arg_, page_idx);
            vm::protectPages(page_addr, kPageSize, true, false);  // PROT_READ
            locks_->lock(page_idx);
            if (states_->get(page_idx) != PageState::COMPRESSING) {
                // State changed while unlocked — abort
                vm::protectPages(page_addr, kPageSize, true, true);  // restore PROT_RW
                locks_->unlock(page_idx);
                return false;
            }
            // A waiter that pinned the page while the lock was down found
            // it COMPRESSING, and its settle waited for nothing: the lock
            // was free (pinSettle). The look at the hold after the claim was
            // before that, so here is another, or a page a thread is blocked
            // on in the kernel is compressed under it (from upstream #176's
            // model of its own pins, which found the same gap there; it
            // moves the mprotect under the lock instead).
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (hold_on_.load(std::memory_order_relaxed) && held(page_idx)) [[unlikely]] {
                vm::protectPages(page_addr, kPageSize, true, true);  // PROT_RW
                if (cfg_tick_page_budget_) tick_reserved_.fetch_sub(1, std::memory_order_relaxed);
                cold_count_[page_idx] = 0;
                states_->set(page_idx, back);
                locks_->unlock(page_idx);
                return false;
            }
            // Force any in-flight stores on remote cores to retire before
            // we snapshot. mprotect's IPI ack does NOT guarantee the
            // remote store buffers have drained; without this barrier,
            // a writer mid-store on another core can have its write
            // silently rolled back when the page is later
            // decompress-on-fault restored from this snapshot. Gated by
            // SMASH_PROT_READ_BARRIER to keep perf-default unchanged.
            // Under FixAv the barrier is correctness-mandatory; the
            // legacy env-gate becomes a no-op when SMASH_FIXAV is set.
            if (fixavEnabled()) membarrierSyncCore();
            else protReadBarrier();
            // Fast path: user-space memcpy. We hold the per-page lock
            // and just set PROT_READ; concurrent app accesses block in
            // handleFault on the same lock. Only fall back to
            // process_vm_readv (which converts faults to EFAULT instead
            // of SIGSEGV) if the SMASH_SAFE_MEMCPY=1 env knob is set,
            // for diagnostic / paranoid use. The previous default of
            // process_vm_readv added ~3 µs syscall overhead per page,
            // which on 28K pages = ~85 ms of pure syscall time per
            // tick — measurably worse wall time on
            // cut_reshape_8298.
            const bool safe_memcpy = cfg_safe_memcpy_;
#ifdef __linux__
            if (safe_memcpy) {
                struct iovec local_iov{worker.page_buf, kPageSize};
                struct iovec remote_iov{page_addr, kPageSize};
                ssize_t got = process_vm_readv(getpid(), &local_iov, 1,
                                               &remote_iov, 1, 0);
                if (got != static_cast<ssize_t>(kPageSize)) {
                    vm::protectPages(page_addr, kPageSize, true, true);
                    states_->set(page_idx, back);
                    locks_->unlock(page_idx);
                    return false;
                }
            } else {
                __builtin_memcpy(worker.page_buf, page_addr, kPageSize);
            }
#else
            __builtin_memcpy(worker.page_buf, page_addr, kPageSize);
#endif
            // SMASH_SNAPSHOT_VERIFY=1: defends against post-snapshot store
            // retirement. After mprotect(PROT_READ) + (optional) membarrier,
            // a writer's store that was issued under PROT_RW can still
            // retire AFTER our snapshot completes (the store was legal at
            // issue time, the wbuf is just draining late). When such a
            // store retires before mprotect(PROT_NONE) but after the
            // snapshot memcpy, our snapshot is stale: a later
            // decompress-on-fault will silently roll back the writer's
            // update. We re-read the page (still PROT_READ, lock still
            // held) and compare against the snapshot. If they differ, a
            // store retired in our window — abandon this attempt, restore
            // PROT_RW, reset state to ACTIVE; next tick can retry.
            const bool snapshot_verify = cfg_snapshot_verify_;
            // Snapshot-verify is correctness-mandatory under FixAv (it is the
            // sole defense against a writer's store retiring inside our
            // PROT_READ window). The legacy SMASH_SNAPSHOT_VERIFY env var
            // remains as an independent opt-in for non-FixAv runs.
            if (snapshot_verify || fixavEnabled()) {
                alignas(64) uint8_t verify_buf[kPageSize];
                __builtin_memcpy(verify_buf, page_addr, kPageSize);
                if (__builtin_memcmp(verify_buf, worker.page_buf, kPageSize) != 0) {
                    snapshot_verify_fails_.fetch_add(1, std::memory_order_relaxed);
                    vm::protectPages(page_addr, kPageSize, true, true);  // PROT_RW
                    states_->set(page_idx, back);
                    locks_->unlock(page_idx);
                    return false;
                }
                snapshot_verify_passes_.fetch_add(1, std::memory_order_relaxed);
            }
#ifndef SMASH_ABLATION_NO_ZERO_DEFERRED
            zeroFreeSlots(worker.page_buf, page_idx);
#endif
            // P2 chunked: defer both the decommit and the mprotect to
            // the batch flush at end of phase2Range. The page sits at
            // PROT_READ with original contents. App reads return correct
            // data (matches the compressed blob); app writes fault →
            // handleFault → state COMPRESSED → decompress + restore.
            // The end-of-phase batch chunked-mprotects (PROT_NONE) and
            // chunked-decommits runs of contiguous still-COMPRESSED
            // pages, reducing VMA boundaries by ~kProtectChunkPages×.

            if (states_->get(page_idx) != PageState::COMPRESSING) {
                locks_->unlock(page_idx);
                return false;
            }
        }

        // All-zero fast path. zeroFreeSlots() above zeroes every freed slot
        // in the snapshot, so a page whose live objects have all been freed
        // — plus any page the application itself zeroed — is entirely zero
        // here. Compressing it wastes CPU and a CompressStore slot (the
        // blob's live bytes also keep its 16 MiB region from ever draining
        // empty and being decommitted). Record a no-blob sentinel instead:
        // data=nullptr, comp_size=0, algo=NONE. Every decompress path
        // funnels through CompressEngine::decompress / decompressWithDCtx,
        // whose NONE case restores the page with memset(0). Detection is
        // one pass of 64-bit loads over the snapshot; non-zero pages exit
        // at the first non-zero word.
        const bool zero_page = pageIsAllZero(worker.page_buf);

        // A page its bucket's statistics declined, let through because it
        // read as zero (roi_zero), and written before the snapshot: the
        // bucket's verdict stands, and the page backs off as it would have
        // at the gate. No codec runs and nothing is recorded.
        if (roi_zero && !zero_page) {
            if (!deferred) handBackSnapshotPage(page_addr);
            if (compress_fail_count_ && compress_fail_count_[page_idx] < 255)
                compress_fail_count_[page_idx]++;
            cold_count_[page_idx] = 0;
            noteOwnRead(page_idx);
            states_->set(page_idx, back);
            locks_->unlock(page_idx);
            pc_.cp_roi_skip.fetch_add(1, std::memory_order_relaxed);
            pc_.cp_roi_stale.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        // Collect sample for dictionary training (page data in worker's buf)
        if (!zero_page) collectDictSample(page_idx, sc, worker.page_buf);

        size_t max_comp = CompressEngine::maxCompressedSizeAny(kPageSize);
        size_t comp_size = 0;
        auto comp_t0 = std::chrono::steady_clock::now();

        // Try-both experiment (opt-in): when dict is selected, also try plain
        // ZSTD and keep the smaller result. Doubles compression CPU for
        // very-cold pages, so only enable for experiments.
        if (zero_page) {
            // Zero page: skip the codec entirely; the sentinel recorded
            // below carries all the information.
        }
#ifdef SMASH_DICT_TRY_BOTH
        else if (algo == CompressAlgo::ZSTD_DICT && worker.compress_buf2) {
            size_t dict_size = worker.compress(worker.page_buf, worker.compress_buf,
                                               kPageSize, max_comp, CompressAlgo::ZSTD_DICT,
                                               sc, zstd_level, engine_);
            size_t plain_size = worker.compress(worker.page_buf, worker.compress_buf2,
                                                kPageSize, max_comp, CompressAlgo::ZSTD,
                                                sc, zstd_level, engine_);
            if (dict_size > 0 && plain_size > 0) {
                int64_t delta = static_cast<int64_t>(plain_size) - static_cast<int64_t>(dict_size);
                dict_total_delta_.fetch_add(delta, std::memory_order_relaxed);
                if (dict_size < plain_size) {
                    dict_win_count_.fetch_add(1, std::memory_order_relaxed);
                    comp_size = dict_size;
                } else if (dict_size > plain_size) {
                    dict_loss_count_.fetch_add(1, std::memory_order_relaxed);
                    algo = CompressAlgo::ZSTD;
                    comp_size = plain_size;
                    void* tmp = worker.compress_buf;
                    worker.compress_buf = worker.compress_buf2;
                    worker.compress_buf2 = tmp;
                } else {
                    dict_tie_count_.fetch_add(1, std::memory_order_relaxed);
                    comp_size = dict_size;
                }
            } else {
                comp_size = dict_size ? dict_size : plain_size;
                if (!dict_size && plain_size) {
                    algo = CompressAlgo::ZSTD;
                    void* tmp = worker.compress_buf;
                    worker.compress_buf = worker.compress_buf2;
                    worker.compress_buf2 = tmp;
                }
            }
        }
#endif
        else {
            comp_size = worker.compress(worker.page_buf, worker.compress_buf,
                                        kPageSize, max_comp, algo, sc,
                                        zstd_level, engine_);
        }

        double min_ratio = ROIConfig::instance().min_compress_ratio;

        // If fast tier failed the ratio gate, fall back to deep compression.
        // zstd-9 often compresses 30-50% better than zstd-1/LZ4 due to
        // better match finding and larger search window.
        // Gated off by default (kDeepTierEnabled): on real heap pages zstd-9
        // ~= zstd-1 (z9/z1 blob ratio ~1.0), so a page that fails the gate at
        // zstd-1 almost always fails it at zstd-9 too — the retry is wasted
        // CPU with no RSS gain (measured: ~32% of rocksdb pages escalate, 0
        // net RSS benefit). Single-tier leaves such pages uncompressed.
        if (!zero_page && kDeepTierEnabled && is_fast_tier &&
            (comp_size == 0 || comp_size > static_cast<size_t>(kPageSize * min_ratio))) {
            algo = CompressAlgo::ZSTD;
            zstd_level = kZstdDeepLevel;
            is_fast_tier = false;
            comp_size = worker.compress(worker.page_buf, worker.compress_buf,
                                        kPageSize, max_comp, algo, sc,
                                        zstd_level, engine_);
        }

        auto comp_t1 = std::chrono::steady_clock::now();
        uint32_t comp_elapsed_us = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                comp_t1 - comp_t0).count());

        // Under compressUnit the ratio that counts is the unit's: a page
        // past the gate keeps its blob, and the unit decides.
        if (!zero_page &&
            (comp_size == 0 || (!worker.unit_mode && comp_size > static_cast<size_t>(kPageSize * min_ratio)))) {
            // Not worth compressing; record poor ratio and cost for the
            // tier we actually ran, then restore the page.
            if (have_span && sc < kTotalBucketsPerArena) {
                worker.sc_stats[stats_idx].record(
                    comp_size ? comp_size : kPageSize, kPageSize);
                int tier = is_fast_tier ? 0 : 1;
                worker.sc_stats[stats_idx].recordCost(tier, comp_elapsed_us);
                // Time-budget: failed-compress cost still counts against
                // the budget (we did spend cycles). bytes_saved unchanged.
                worker.sc_stats[stats_idx].time_cost_total_us.fetch_add(
                    comp_elapsed_us, std::memory_order_relaxed);
                if (cfg.use_ucb && chosen_tier >= 0) {
                    worker.sc_stats[stats_idx].recordReward(chosen_tier, 0.0);
                    if (cfg.ucb_warmstart && arena_id < kNumArenas)
                        worker.arena_arm[arena_id].recordReward(chosen_tier, 0.0);
                }
            }
            if (!deferred) handBackSnapshotPage(page_addr);
            // Ratio-gate backoff. Without it, an idle incompressible page
            // stays at cold_count_ >= floor and is re-selected EVERY tick:
            // ~10 µs of mprotect + snapshot + codec + restore per tick,
            // forever. Consume the cold streak (restart from zero) and bump
            // the per-page fail count, which doubles the effective floor
            // for the next attempt (see phase2Range). The count resets only
            // on a real access — an idle page's contents cannot change, so
            // retries stay capped at one per kMaxEffectiveFloorTicks streak.
            // Under a scanning tracker the snapshot just taken is itself an
            // access to the next scan; noteOwnRead keeps the count through it.
            if (compress_fail_count_ && compress_fail_count_[page_idx] < 255)
                compress_fail_count_[page_idx]++;
            cold_count_[page_idx] = 0;
            noteOwnRead(page_idx);
            if (observe) {
                obs_.rejected.fetch_add(1, std::memory_order_relaxed);
                obs_.hist[0].fetch_add(1, std::memory_order_relaxed);
            }
            states_->set(page_idx, back);
            locks_->unlock(page_idx);
            pc_.cp_gate_fail.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        // Store compressed data (sharded by page_idx). Zero pages store
        // nothing — the sentinel recorded below carries all the information.
        size_t alloc_size = 0;
        void* stored = nullptr;
        if (!zero_page && observe) {
            alloc_size = obsBlobCost(comp_size);   // what store() would charge; no blob is kept
        } else if (!zero_page) {
            if (!testFailStore())
                stored = workerStore(worker)->store(worker.compress_buf, comp_size,
                                                    &alloc_size, page_idx);
            if (!stored) {
                if (!deferred) handBackSnapshotPage(page_addr);
                // The store refused the blob (SMASH_BLOB_MAX_MIB, or it could
                // not map a region). Back off exactly like a ratio-gate
                // failure: restart the cold streak and double the effective
                // floor. Left ACTIVE with its streak intact, the page was
                // re-selected, snapshotted and compressed again every tick,
                // for ever, with nothing printed.
                if (compress_fail_count_ && compress_fail_count_[page_idx] < 255)
                    compress_fail_count_[page_idx]++;
                cold_count_[page_idx] = 0;
                noteOwnRead(page_idx);
                states_->set(page_idx, back);
                locks_->unlock(page_idx);
                if (pc_.cp_store_fail.fetch_add(1, std::memory_order_relaxed) == 0) {
                    char wbuf[200];
                    const int wn = smash::safe_snprintf(wbuf, sizeof(wbuf),
                        "[smash WARN] the blob store refused a compressed page "
                        "(SMASH_BLOB_MAX_MIB=%zu MiB reached, or a region could not be "
                        "mapped); such pages stay uncompressed and are retried with back-off\n",
                        blobMaxBytes() >> 20);
                    if (wn > 0) (void)!::write(2, wbuf, static_cast<size_t>(wn));
                }
                return false;
            }
            noteBlobStore(page_idx, worker);
        }
        if (worker.unit_mode) {
            worker.unit_bytes += zero_page ? 0 : comp_size;
            if (zero_page)
                worker.unit_zero[(page_idx & (kUnitPages - 1)) >> 6] |= uint64_t{1} << (page_idx & 63);
        }

        // Record successful compression ratio and observed cost in the
        // per-(arena, bucket) bucket so future ROI decisions use real data.
        // Zero pages are excluded: they say nothing about the codec's
        // behavior on this bucket's live data and would skew the ROI model.
        if (!zero_page && have_span && sc < kTotalBucketsPerArena) {
            // A probe that is stored contradicts the window that declined
            // it: forget the window.
            if (roi_probe) worker.sc_stats[stats_idx].restartRatios();
            worker.sc_stats[stats_idx].record(comp_size, kPageSize);
            int tier = is_fast_tier ? 0 : 1;
            worker.sc_stats[stats_idx].recordCost(tier, comp_elapsed_us);
            // Time-budget: bytes saved this page = (kPageSize - comp_size).
            // Cost is the wall time we spent. Both are cumulative since
            // process start; recomputeMarginalEfficiency reads them and
            // computes per-bucket bytes/µs.
            size_t saved = (comp_size < kPageSize)
                ? (kPageSize - comp_size) : 0;
            worker.sc_stats[stats_idx].bytes_saved_total.fetch_add(
                saved, std::memory_order_relaxed);
            worker.sc_stats[stats_idx].time_cost_total_us.fetch_add(
                comp_elapsed_us, std::memory_order_relaxed);
            // UCB reward: bytes_saved / compress_us, attributed to the
            // originally chosen arm.  comp_elapsed_us covers the (possibly
            // tier-fallback) work that the choice actually triggered, which
            // is the cost the bandit should learn to avoid.
            if (cfg.use_ucb && chosen_tier >= 0) {
                double r = CompressionROI::ucbReward(
                    comp_size, kPageSize, comp_elapsed_us);
                worker.sc_stats[stats_idx].recordReward(chosen_tier, r);
                if (cfg.ucb_warmstart && arena_id < kNumArenas)
                    worker.arena_arm[arena_id].recordReward(chosen_tier, r);
            }
        }

        // Observe mode ends here: the bucket's statistics have their sample,
        // as after a run's compression, and the page gets a stage in place
        // of a blob. Nothing was stored, so the run's counters (cp_stored
        // and the bytes) stay as they are; the tick's count does not, it is
        // what the page budget and the worker scaling go by.
        if (be_win_) [[unlikely]]
            stampBreakEvenWindow(page_idx,
                                 zero_page ? SIZE_MAX
                                 : (have_span && sc < kTotalBucketsPerArena && stats_idx < kBucketTableLen)
                                       ? stats_idx : kBeNoBucket,
                                 comp_size < kPageSize ? kPageSize - comp_size : 0, comp_elapsed_us);
        if (observe) {
            obsRecord(page_idx, worker.page_buf, comp_size, alloc_size, zero_page);
            noteOwnRead(page_idx);
            tick_compressed_.fetch_add(1, std::memory_order_relaxed);
            states_->set(page_idx, back);
            locks_->unlock(page_idx);
            return true;
        }

        // Record compressed page info (with algo in top 2 bits). Zero pages
        // record the no-blob sentinel; decompress restores them via memset.
        if (zero_page) {
            compressed_[page_idx].set(nullptr, 0, 0, CompressAlgo::NONE);
            zero_pages_.fetch_add(1, std::memory_order_relaxed);
        } else {
            compressed_[page_idx].set(stored, comp_size, alloc_size, algo);
        }
        pc_.cp_stored.fetch_add(1, std::memory_order_relaxed);
#ifdef SMASH_RETENTION_TRACE
        rtrace::onCompress(page_idx, static_cast<uint8_t>(cold_count_[page_idx]),
                           have_span && sc < kTotalBucketsPerArena
                               ? static_cast<uint16_t>(arena_id * 128 + sc) : uint16_t{0xffff},
                           static_cast<uint32_t>(zero_page ? 0 : alloc_size),
                           worker.page_buf, kPageSize, comp_elapsed_us);
#endif
        if (pf_mark_ && pf_mark_[page_idx]) {   // prefetched, never seen accessed
            pf_mark_[page_idx] = 0;
            pc_.pf_wasted.fetch_add(1, std::memory_order_relaxed);
        }
        pc_.cp_in_bytes.fetch_add(kPageSize, std::memory_order_relaxed);
        pcAdd(pc_.cp_out_bytes, zero_page ? 0 : alloc_size);
        tick_compressed_.fetch_add(1, std::memory_order_relaxed);
        if (page_tier_) {
            page_tier_[page_idx] = is_fast_tier ? kTierFast : kTierDeep;
        }
        // v6 profile: track compression count for thrash rate calculation
        if (!zero_page && have_span && sc < kTotalBucketsPerArena) {
            worker.sc_stats[stats_idx].compress_count.fetch_add(1, std::memory_order_relaxed);
        }

        // SMASH_EAGER_FILL: compressed after its count was raised.
        if (fill_mark_ && __atomic_load_n(&fill_mark_[page_idx], __ATOMIC_RELAXED) == kFillRaised) [[unlikely]] {
            __atomic_store_n(&fill_mark_[page_idx], uint8_t{kFillEagerDone}, __ATOMIC_RELAXED);
            eager_compressed_.fetch_add(1, std::memory_order_relaxed);
        }

        if (deferred) {
            if (alloc_size && shadow_cap_on_.load(std::memory_order_relaxed))
                shadow_budget_.fetch_sub(static_cast<int64_t>(alloc_size), std::memory_order_relaxed);
            if (alloc_size && guard_on_.load(std::memory_order_relaxed))
                guard_budget_.fetch_sub(static_cast<int64_t>(alloc_size), std::memory_order_relaxed);
            shadow_tick_[page_idx] = nominal_clock_;
            states_->set(page_idx, PageState::COMPRESSED_SHADOW);
            // Still PROT_NONE (escalated): made readable in a batch by the
            // caller's flush. If the list is full the page just stays
            // PROT_NONE — a read then faults and drops the blob, which is safe.
            // A unit's pages are made PROT_READ together (compressUnit).
            if (!worker.unit_mode && (snapshot_via_mem || scan_rw) &&
                worker.pending_ro_count < CompressWorker::kPendingProtCap)
                worker.pending_ro_pages[worker.pending_ro_count++] = page_idx;
        } else {
            // P2 chunking: batch the mprotect(PROT_NONE) of just-compressed
            // pages over coalesced contiguous runs (up to kProtectChunkPages
            // per syscall) instead of one mprotect per page. Each mprotect on
            // a mapped page broadcasts a TLB-shootdown IPI to every core
            // running the process; perf showed ~11% of all cycles in
            // asm_sysvec_call_function / smp_call_function_many / flush_tlb
            // plus ~4% kernel mmap_lock contention from this per-page storm.
            // Batching cut neuron-cc full-mode wall time ~9% (640s→581s avg,
            // 2 runs each) at equal RSS. Now DEFAULT ON; the earlier
            // correctness concern (a decompress race on a mid-batch page) is
            // closed by restorePageContents()'s populate-before-readable fix.
            // SMASH_P2_CHUNK=0 reverts to per-page mprotect for comparison.
            if (p2ChunkEnabled()) {
                states_->set(page_idx, PageState::COMPRESSED);
                if (worker.pending_pn_count < CompressWorker::kPendingProtCap) {
                    worker.pending_pn_pages[worker.pending_pn_count++] = page_idx;
                } else if (vm::protectPages(page_addr, kPageSize, false, false)) {
                    // PROT_NONE first (from upstream #167): dropped while
                    // still readable, the page read zeros until the
                    // mprotect. Refused, a fresh PROT_NONE mapping has
                    // nothing left to drop; that refused too, the page stays
                    // readable beside its blob and a store faults into the
                    // COMPRESSED restore.
                    vm::decommitPages(page_addr, kPageSize);
                } else {
                    (void)vm::remapPages(page_addr, kPageSize, false, false);
                }
            } else if (fixavEnabled()) {
                // FixAv: PROT_NONE BEFORE madvise so readers/writers fault
                // before they can observe a DROPPED+RO page (kernel would
                // otherwise zero-fault, returning zeros for live data).
                // Membarrier drains in-flight stores; any store that
                // retires after mprotect(PROT_NONE) faults visibly and the
                // fault handler decompresses normally.
                if (testFailProtNone() || !vm::protectPages(page_addr, kPageSize, false, false)) {
                    if (testFailProtNone() || !vm::remapPages(page_addr, kPageSize, false, false)) {
                        handBackStoredPage(page_idx, page_addr);
                        states_->set(page_idx, PageState::ACTIVE);
                        locks_->unlock(page_idx);
                        return false;
                    }
                }
                states_->set(page_idx, PageState::COMPRESSED);
                membarrierSyncCore();
                vm::decommitPages(page_addr, kPageSize);
            } else if (deferMadviseEnabled()) {
                // Deferred-madvise: mprotect(PROT_NONE) to arm fault-driven
                // decompression, defer madvise(DONTNEED) to per-tick sweeper.
                //
                // Unlock BEFORE mprotect to avoid deadlock: if mprotect's
                // TLB shootdown IPI lands on a core whose thread faults on
                // this page (after waking from sleep), the fault handler
                // needs this lock. Sequence: set COMPRESSED → unlock →
                // mprotect. Between unlock and mprotect the page is
                // COMPRESSED+PROT_RW — app accesses succeed without faulting
                // (no SIGSEGV on RW pages). After mprotect, accesses fault
                // and the handler decompresses normally.
                states_->set(page_idx, PageState::COMPRESSED);
                deferMadvise(page_idx);
                locks_->unlock(page_idx);
                // Re-check: handleFault may have decompressed between unlock
                // and here. Skip mprotect if state changed to avoid infinite
                // SIGSEGV on an ACTIVE page.
                if (states_->get(page_idx) == PageState::COMPRESSED) {
                    if (!vm::protectPages(page_addr, kPageSize, false, false)) {
                        vm::remapPages(page_addr, kPageSize, false, false);
                    }
                }
                if (compressed_fn_ && page_map_) {
                    Span* sp = page_map_->get(reinterpret_cast<uintptr_t>(page_addr));
                    if (sp && !sp->is_large && sp->size_class < kNumClasses) {
                        compressed_fn_(page_idx, sp->arena_id, sp->size_class,
                                       compressed_ctx_);
                    }
                }
                return true;
            } else {
                // PROT_NONE before the drop, as above.
                if (testFailProtNone() || !vm::protectPages(page_addr, kPageSize, false, false)) {
                    if (testFailProtNone() || !vm::remapPages(page_addr, kPageSize, false, false)) {
                        handBackStoredPage(page_idx, page_addr);
                        states_->set(page_idx, PageState::ACTIVE);
                        locks_->unlock(page_idx);
                        return false;
                    }
                } else {
                    vm::decommitPages(page_addr, kPageSize);
                }
                states_->set(page_idx, PageState::COMPRESSED);
            }
        }
        locks_->unlock(page_idx);

        // A3 feedback: notify heap that a page from (span->arena_id, sc)
        // successfully compressed. The hook accumulates evidence that the
        // originating slab is cold-biased and eventually flips routing.
        if (compressed_fn_ && page_map_) {
            Span* sp = page_map_->get(reinterpret_cast<uintptr_t>(page_addr));
            if (sp && !sp->is_large && sp->size_class < kNumClasses) {
                compressed_fn_(page_idx, sp->arena_id, sp->size_class,
                               compressed_ctx_);
            }
        }
        return true;
    }

    // Tiered recompression: take a COMPRESSED page and replace its blob
    // with one produced by a (presumably stronger) algorithm.  Used for
    // LZ4 → zstd-9 upgrades once a page has stayed cold long enough that
    // the higher ratio of zstd-9 amortizes against its decomp cost.
    //
    // Locking contract matches compressPage: hold the per-page lock from
    // before state transitions through to after the CompressedPageInfo
    // publish.  Concurrent fault handlers either acquire the lock first
    // (and we abort because state is no longer COMPRESSED) or wait
    // (and see the freshly-published new blob).
    //
    // Returns true on a successful tier upgrade.
    bool recompressPage(size_t page_idx, CompressWorker& worker,
                        CompressAlgo target_algo, int target_zstd_level) {
        locks_->lock(page_idx);

        if (states_->get(page_idx) != PageState::COMPRESSED) {
            // Faulted in by app between phase2 decision and our lock.
            locks_->unlock(page_idx);
            return false;
        }

        // Snapshot current blob info while still under lock.
        CompressedPageInfo old_info = compressed_[page_idx];
        CompressAlgo old_algo = old_info.algorithm();
        size_t old_comp_size = old_info.compressedSize();
        size_t old_alloc_size = old_info.alloc_size;
        void* old_data = old_info.data;

        // Zero-page sentinel (no blob): nothing to recompress — it already
        // occupies zero store bytes. Mark deep so phase 2 stops selecting it.
        if (!old_data) {
            if (page_tier_) page_tier_[page_idx] = kTierDeep;
            locks_->unlock(page_idx);
            return false;
        }

        // No-op if already at target tier.
        if (old_algo == target_algo && target_algo != CompressAlgo::ZSTD_DICT) {
            // Already at deep tier — promote tier marker so phase 2
            // skips this page next tick.
            if (page_tier_) page_tier_[page_idx] = kTierDeep;
            locks_->unlock(page_idx);
            return false;
        }

        uint8_t sc = lookupSizeClass(page_idx);
        uint8_t arena_id = 0;
        bool have_span = lookupSpanInfo(page_idx, arena_id, sc, &worker.span_cache);
        size_t stats_idx = statsIndex(arena_id, sc);

        // We own the blob now; mark state COMPRESSING so concurrent
        // fault paths know the blob may be mid-flight (they wait on
        // the lock we still hold).
        states_->set(page_idx, PageState::COMPRESSING);

        // Acquire a fault slot to borrow a DCtx for decompression.  The
        // shared engine_->zstd_dctx_ isn't thread-safe across workers;
        // fault slots have per-slot DCtx that we can reuse here.
        int slot = -1;
        while ((slot = acquireFaultSlot()) < 0) {
#if defined(__x86_64__)
            __builtin_ia32_pause();
#elif defined(__aarch64__)
            asm volatile("yield");
#endif
        }

        size_t decomp_size = engine_->decompressWithDCtx(
            slotDCtx(slot),
            old_data, worker.page_buf,
            old_comp_size, kPageSize,
            old_algo, sc);
        releaseFaultSlot(slot);

        if (decomp_size != kPageSize) {
            // Bad blob? Should be unreachable given prior successful compress.
            states_->set(page_idx, PageState::COMPRESSED);
            locks_->unlock(page_idx);
            return false;
        }

        // Recompress with target algo.  Reuse compress_buf as output.
        auto t0 = std::chrono::steady_clock::now();
        size_t max_comp = CompressEngine::maxCompressedSizeAny(kPageSize);
        size_t new_comp_size = worker.compress(
            worker.page_buf, worker.compress_buf,
            kPageSize, max_comp,
            target_algo, sc, target_zstd_level, engine_);
        auto t1 = std::chrono::steady_clock::now();
        uint32_t elapsed_us = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());

        // Reject if compression failed or doesn't deliver meaningful savings
        // over the existing blob.  Threshold: new blob must be ≤ 80% of old.
        // For LZ4 → zstd-9 on real workloads, expected new/old ratio is
        // 0.5 (json) to 0.8 (kv), so the gate fires only on marginal cases.
        size_t savings_gate = (old_comp_size * 4) / 5;
        if (new_comp_size == 0 || new_comp_size > savings_gate) {
            states_->set(page_idx, PageState::COMPRESSED);
            // Mark this page as having tried the upgrade so phase 2
            // doesn't keep retrying every tick (dominant wall-time
            // consumer on neuron-cc cut_batch-norm-training_33: 250K
            // upgrade attempts/tick × ~50µs each = 12.5 s/tick burned
            // on retries that always fail).
            if (page_tier_) page_tier_[page_idx] = kTierFastTried;
            locks_->unlock(page_idx);
            if (have_span && sc < kTotalBucketsPerArena) {
                worker.sc_stats[stats_idx].recordCost(1, elapsed_us);
            }
            return false;
        }

        // File-backed spill (SMASH_SPILL): this is the very-cold (deep-tier)
        // recompression — the natural point to move the blob out of anonymous
        // RAM into the spill file so the kernel can evict it as clean page
        // cache. Try the spill store first; on any miss (feature off, file
        // exhausted, not yet ready) fall back to the anonymous CompressStore.
        size_t new_alloc_size = 0;
        void* new_data = nullptr;
        bool spilled = false;
        // A blob bound for a node store (a node worker's, or one this worker
        // is draining a node queue into: route_store) stays on its node, so
        // it never spills.
        if (cfg_spill_ && !worker.store && !worker.route_store && ensureSpillReady()) {
            new_data = spill_.store(worker.compress_buf, new_comp_size,
                                    &new_alloc_size, page_idx);
            spilled = (new_data != nullptr);
#ifdef __linux__
            // Optional accelerant: push the just-written blob page(s) out to the
            // file now (MADV_PAGEOUT) rather than waiting for memory pressure.
            // Page-align the range. Best-effort; ignore failure.
            if (spilled && cfg_spill_pageout_) {
                auto a = reinterpret_cast<uintptr_t>(new_data);
                uintptr_t start = a & ~(uintptr_t)(kPageSize - 1);
                size_t len = (a + new_comp_size) - start;
                len = (len + kPageSize - 1) & ~(size_t)(kPageSize - 1);
                (void)vm::rawMadvise(reinterpret_cast<void*>(start), len, MADV_PAGEOUT);
            }
#endif
        }
        if (!new_data) {
            new_data = workerStore(worker)->store(worker.compress_buf, new_comp_size,
                                                  &new_alloc_size, page_idx);
        }
        if (!new_data) {
            states_->set(page_idx, PageState::COMPRESSED);
            locks_->unlock(page_idx);
            return false;
        }

        // Publish new blob.  Fault handler holds the same lock so this
        // transition is invisible to it; once we release the lock, the
        // fault handler reads compressed_[page_idx] under its own lock
        // acquisition and sees the new blob.
        // Capture the old blob's store before repointing: the release below
        // must go to whichever store took it, not to this worker's.
        CompressStore* const old_store = storeOfBlob(page_idx);
        compressed_[page_idx].set(new_data, new_comp_size, new_alloc_size,
                                  target_algo);
        if (spilled) {
            if (blob_node_) blob_node_[page_idx] = 0;
        } else {
            noteBlobStore(page_idx, worker);
        }
        if (page_tier_) {
            if (spilled) {
                page_tier_[page_idx] = kTierSpilled;
                spilled_count_.fetch_add(1, std::memory_order_relaxed);
            } else {
                page_tier_[page_idx] = kTierDeep;
            }
        }

        states_->set(page_idx, PageState::COMPRESSED);
        locks_->unlock(page_idx);

        // Safe to release old blob now: lock was held while we overwrote
        // the per-page CompressedPageInfo, so no concurrent fault path
        // can still hold a reference to old_data.
        old_store->release(old_data, old_alloc_size, page_idx);

        // Stats: target-tier success record.  Tier index 1 = deep in the
        // current 2-tier scheme.
        if (have_span && sc < kTotalBucketsPerArena) {
            worker.sc_stats[stats_idx].record(new_comp_size, kPageSize);
            worker.sc_stats[stats_idx].recordCost(1, elapsed_us);
        }

        return true;
    }


    // ── Dictionary training ───────────────────────────────────────────────

    void collectDictSample(size_t /*page_idx*/, uint8_t sc, void* page_buf) {
        if (sc >= kNumClasses) return;
        const int target_samples = getDictTrainSamples();
        if (target_samples <= 0) return;  // dict training disabled
        auto& dt = dict_train_[sc];
        if (dt.trained) return;
        // hasDictionary already covers warm-loaded dicts — re-collecting
        // samples for those would be wasted work (engine already has a
        // CDict installed and trainDictionary would refuse).
        if (engine_->hasDictionary(sc)) { dt.trained = true; return; }
        if (trainedDictCount() >= kMaxDictClasses) return;

        // Lazy-allocate sample buffers (double-checked locking)
        if (!dt.allocated) {
            LockGuard guard(dt.alloc_lock);
            if (!dt.allocated) {
                size_t buf_size = static_cast<size_t>(target_samples) * kPageSize;
                dt.sample_data = static_cast<char*>(
                    BootstrapAlloc::instance().allocate(buf_size, kPageSize));
                dt.sample_sizes = bootstrapArray<size_t>(target_samples, "sample_sizes");
                if (!dt.sample_data || !dt.sample_sizes) {
                    dt.trained = true;  // Prevent retries
                    return;
                }
                dt.allocated = true;
            }
        }

        // Atomically claim a sample slot
        uint16_t slot = dt.num_samples.fetch_add(1, std::memory_order_acq_rel);
        if (slot >= static_cast<uint16_t>(target_samples)) return;  // already full

        size_t offset = static_cast<size_t>(slot) * kPageSize;
        __builtin_memcpy(dt.sample_data + offset, page_buf, kPageSize);
        dt.sample_sizes[slot] = kPageSize;
    }

    int trainedDictCount() const {
        int n = 0;
        for (int sc = 0; sc < kNumClasses; ++sc)
            if (engine_->hasDictionary(sc)) ++n;
        return n;
    }

    void trainDictionaries() {
        const int target_samples = getDictTrainSamples();
        if (target_samples <= 0) return;
        if (trainedDictCount() >= kMaxDictClasses) return;

        for (int sc = 0; sc < kNumClasses; ++sc) {
            auto& dt = dict_train_[sc];
            if (dt.trained) continue;
            uint16_t samples = dt.num_samples.load(std::memory_order_acquire);
            if (samples < static_cast<uint16_t>(target_samples)) continue;
            // Cap samples to target_samples to avoid passing bad count to ZDICT
            uint16_t actual_samples = std::min(samples, static_cast<uint16_t>(target_samples));
            dt.trained = engine_->trainDictionary(
                sc, dt.sample_data, dt.sample_sizes, actual_samples);
            if (!dt.trained) dt.trained = true;
            if (trainedDictCount() >= kMaxDictClasses) return;
        }
    }

    // ── Prefetch: what a fault restores besides its page ─────────────────
    // (The policy is from upstream #149; the restore is this branch's.)

    // The window after `depth` faults have joined a stream: 0, 2, 4, 8, ...
    // up to SMASH_PREFETCH_MAX.
    int adaptiveWindow(uint8_t depth) const {
        if (depth == 0) return 0;
        const int w = depth >= 7 ? 128 : (1 << depth);
        return w < pf_max_ ? w : pf_max_;
    }

    // Adaptive mode: the pages to restore behind (*back) and ahead of
    // (*fwd) a fault on page p, from the stream table. True when the fault
    // joined a stream. `bucket`, `probe`: the fault's bucket and whether
    // it is a probe (pf_adj_); a probe that starts a stream is counted as
    // a miss now and credited when a fault of its bucket joins the stream.
    // The first fault next to a lone one, from another bucket, makes a pair
    // and not yet a stream (from upstream #217): one lookup that reads two
    // objects of two call sites faults on two neighbouring spans, at a random
    // place each time (Redis: the hash entry, then the key), and each such
    // pair restored two pages nobody read. It joins, restores nothing, is no
    // evidence for speculation, and the next fault there makes the stream.
    // A scan across such spans starts one fault later. Runs in the
    // fault handler: no allocation, and the table is taken or left.
    bool prefetchWindow(size_t p, int* back, int* fwd, size_t bucket, bool probe,
                        size_t* passed_lo, size_t* passed_hi) {
        *back = *fwd = 0;
        *passed_lo = *passed_hi = 0;
        if (pf_busy_.exchange(1, std::memory_order_acquire) != 0) return false;
        const uint32_t now = ++pf_clock_ ? pf_clock_ : ++pf_clock_;   // 0 means empty
        int hit = -1, victim = 0;
        uint32_t oldest = UINT32_MAX;
        for (int k = 0; k < kPrefetchStreams; ++k) {
            const PfStream& st = pf_streams_[k];
            if (st.stamp == 0) {
                if (oldest) { victim = k; oldest = 0; }
                continue;
            }
            // Reach: what the stream's last fault can have restored, and
            // two more (a gap of pages that were not compressed).
            const size_t reach = static_cast<size_t>(adaptiveWindow(st.depth)) + 2;
            const size_t lo = st.lo > reach ? st.lo - reach : 0;
            if (p >= lo && p <= st.hi + reach && !(p == st.lo && p == st.hi)) {
                hit = k;
                break;
            }
            if (st.stamp < oldest) { victim = k; oldest = st.stamp; }
        }
        int fwd_n = 0, back_n = 0;
        if (hit >= 0) {
            PfStream& st = pf_streams_[hit];
            const bool same_bucket = bucket >= kBucketTableLen || st.bucket == UINT32_MAX || st.bucket == bucket;
            const bool pair = st.depth == 0 && !same_bucket;
            if (st.probe && same_bucket) {   // the probe fault was followed by one next to it
                st.probe = 0;
                if (pf_adj_ && st.bucket < kBucketTableLen) {
                    const int a = pf_adj_[st.bucket].load(std::memory_order_relaxed);
                    pf_adj_[st.bucket].store(static_cast<uint8_t>(a + 16 > 255 ? 255 : a + 16),
                                             std::memory_order_relaxed);
                }
            }
            if (st.depth < 30) ++st.depth;
            const size_t old_lo = st.lo, old_hi = st.hi;
            if (p > st.hi) { st.hi = p; st.last_dir = 1; if (st.trend < 3) ++st.trend; }
            else if (p < st.lo) { st.lo = p; st.last_dir = -1; if (st.trend > -3) --st.trend; }
            st.stamp = now;
            const int w = adaptiveWindow(st.depth);
            const int dir = st.trend > 0 ? 1 : st.trend < 0 ? -1 : st.last_dir;
            // What the stream has moved past: its range behind this fault.
            if (dir >= 0) { *passed_lo = old_lo; *passed_hi = p; }
            else { *passed_lo = p + 1; *passed_hi = old_hi + 1; }
            // The range stays local: at most w + 2 pages behind the front.
            const size_t width = static_cast<size_t>(w) + 2;
            if (dir >= 0) { if (st.hi - st.lo > width) st.lo = st.hi - width; }
            else if (st.hi - st.lo > width) st.hi = st.lo + width;
            // w pages ahead of the fault, and what is still compressed
            // behind it inside the range (pages a locally permuted scan
            // has not reached yet).
            const size_t behind = dir >= 0 ? p - st.lo : st.hi - p;
            const int holes = static_cast<int>(behind < static_cast<size_t>(w) ? behind : static_cast<size_t>(w));
            if (dir >= 0) { fwd_n = w; back_n = holes; }
            else { back_n = w; fwd_n = holes; }
            if (pair) { fwd_n = back_n = 0; hit = -1; }
        } else {
            const bool counted = probe && pf_adj_ && bucket < kBucketTableLen;
            pf_streams_[victim] = PfStream{p, p, now, 0, 0, 0, static_cast<uint8_t>(counted),
                                           bucket < kBucketTableLen ? static_cast<uint32_t>(bucket) : UINT32_MAX};
            if (counted) {
                const int a = pf_adj_[bucket].load(std::memory_order_relaxed);
                pf_adj_[bucket].store(static_cast<uint8_t>(a - a / 16), std::memory_order_relaxed);
                const uint8_t n = pf_adj_n_[bucket].load(std::memory_order_relaxed);
                if (n < 255) pf_adj_n_[bucket].store(static_cast<uint8_t>(n + 1), std::memory_order_relaxed);
            }
        }
        pf_busy_.store(0, std::memory_order_release);
        if (hit >= 0) pc_.pf_stream_hits.fetch_add(1, std::memory_order_relaxed);
        *fwd = fwd_n;
        *back = back_n;
        return hit >= 0;
    }

public:
    // The prefetch counters (the report's and the metrics file's line).
    struct PrefetchCounts { uint64_t faults, pages, stream_hits, speculative, touched, wasted; };
    PrefetchCounts prefetchCounts() const {
        auto v = [](const std::atomic<uint64_t>& a) { return a.load(std::memory_order_relaxed); };
        return {v(pc_.pf_faults), v(pc_.pf_pages), v(pc_.pf_stream_hits), v(pc_.pf_speculative),
                v(pc_.pf_touched), v(pc_.pf_wasted)};
    }
private:

    // Pages [lo, hi) lie behind a stream's newest fault. Those of them that
    // prefetch restored and that still carry its mark were read on the way
    // here (pf_stream_seen_): each counts as a page that came back.
    void noteStreamPassed(size_t lo, size_t hi) {
        uint64_t n = 0;
        for (size_t q = lo; q < hi; ++q) {
            const uint8_t m = pf_mark_[q];
            if (m == 0) continue;
            pf_mark_[q] = 0;
            ++n;
            // (It had stayed compressed for the window when it was
            // restored: thrash_window_.)
            if (m & kPfMarkLate) { pc_.cb_late.fetch_add(1, std::memory_order_relaxed); continue; }
            pc_.cb_soon.fetch_add(1, std::memory_order_relaxed);
            const uint8_t rc = recompress_count_[q];
            if (rc < 255) recompress_count_[q] = static_cast<uint8_t>(rc + 1);
            const size_t b = bucketOfPage(q);
            // (An eager fill page says nothing of its bucket: see the fault.)
            if (b < kBucketTableLen && !(m & kPfMarkEager)) noteBucketOutcome(b, true);
        }
        if (n) pc_.pf_touched.fetch_add(n, std::memory_order_relaxed);
    }

    const char* prefetchModeName() const {
        if (prefetch_window_ <= 0) return "off";
        switch (pf_mode_) {
        case PrefetchMode::kOff: return "off";
        case PrefetchMode::kFixed: return "fixed";
        case PrefetchMode::kAdaptive: return "adaptive";
        }
        return "?";
    }

    // SMASH_PREFETCH and its companions. In init(), before any fault.
    void initPrefetchPolicy(size_t max_pages) {
        pf_mode_ = PrefetchMode::kAdaptive;
        if (const char* e = std::getenv("SMASH_PREFETCH"); e && *e) {
            if (std::strcmp(e, "fixed") == 0) pf_mode_ = PrefetchMode::kFixed;
            else if (std::strcmp(e, "off") == 0 || std::strcmp(e, "0") == 0) pf_mode_ = PrefetchMode::kOff;
            else if (std::strcmp(e, "adaptive") == 0) pf_mode_ = PrefetchMode::kAdaptive;
            else {
                char b[160];
                const int n = smash::safe_snprintf(b, sizeof(b),
                    "[smash WARN] SMASH_PREFETCH=%.40s is not adaptive, fixed or off; using %s\n", e,
                    prefetchModeName());
                if (n > 0) (void)!::write(2, b, static_cast<size_t>(n) < sizeof(b) ? static_cast<size_t>(n) : sizeof(b) - 1);
            }
        }
        if (prefetch_window_ <= 0) pf_mode_ = PrefetchMode::kOff;
        pf_max_ = kPrefetchMaxWindowDefault;
        if (const char* e = std::getenv("SMASH_PREFETCH_MAX"); e && *e) {
            const int v = std::atoi(e);
            pf_max_ = v < 1 ? 1 : v > kPrefetchMaxWindowCap ? kPrefetchMaxWindowCap : v;
        }
        pf_fast_recompress_ = true;
        if (const char* e = std::getenv("SMASH_PREFETCH_FAST_RECOMPRESS"); e && *e) pf_fast_recompress_ = std::atoi(e) != 0;
        pf_cross_span_ = true;
        if (const char* e = std::getenv("SMASH_PREFETCH_SPAN_ONLY"); e && *e) pf_cross_span_ = std::atoi(e) == 0;
        pf_stream_seen_ = true;
        if (const char* e = std::getenv("SMASH_PREFETCH_STREAM_SEEN"); e && *e) pf_stream_seen_ = std::atoi(e) != 0;
        pf_speculate_ = true;
        if (const char* e = std::getenv("SMASH_PREFETCH_SPECULATE"); e && *e) pf_speculate_ = std::atoi(e) != 0;
        pf_probe_ctr_.store(1, std::memory_order_relaxed);
        if (pf_mode_ == PrefetchMode::kAdaptive && pf_speculate_ && !pf_adj_) {
            pf_adj_ = bootstrapArray<std::atomic<uint8_t>>(kBucketTableLen, "pf_adj");
            pf_adj_n_ = bootstrapArray<std::atomic<uint8_t>>(kBucketTableLen, "pf_adj_n");
            if (!pf_adj_ || !pf_adj_n_) pf_adj_ = pf_adj_n_ = nullptr;
        }
        for (auto& st : pf_streams_) st = PfStream{};
        pf_clock_ = 0;
        pf_busy_.store(0, std::memory_order_relaxed);
        if (pf_mode_ != PrefetchMode::kOff && !pf_mark_) pf_mark_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "pf_mark");
    }

    // After a fault has restored page_idx, whose bucket is `bucket`
    // (kBucketTableLen: unknown).
    void prefetchAfterFault(size_t page_idx, size_t bucket) {
        const size_t committed = vm_->committedPages();
        // Coarse watching restores the faulting page's whole group, so the
        // group comes back as one instead of one page inside it, even
        // across two blocks (only live compressed pages are restored). In
        // every mode: the group is the unit there, not a guess.
        if (watch_group_ > 1) {
            const size_t g0 = page_idx - page_idx % watch_group_;
            for (size_t adj = g0; adj < g0 + watch_group_ && adj < committed; ++adj)
                if (adj != page_idx) (void)prefetchPage(page_idx, adj, /*any=*/true, /*guess=*/false);
            return;
        }
        if (pf_mode_ == PrefetchMode::kOff || prefetch_window_ <= 0 || !page_map_) return;
        // A tracked external page has no neighbours by index.
        const size_t contig = vm_->contigPages();
        if (page_idx >= contig) return;
        int back = 0, fwd = 0;
        bool stream = false;
        if (pf_mode_ == PrefetchMode::kFixed) {
            back = fwd = static_cast<int>(prefetch_window_);
        } else {
            // Is this a bucket whose faults are usually followed by one
            // next to them? A probe fault restores nothing and keeps
            // measuring that.
            bool speculating = false, probe = false;
            if (pf_adj_ && bucket < kBucketTableLen) {
                speculating = pf_adj_n_[bucket].load(std::memory_order_relaxed) >= kPfMinProbes &&
                              pf_adj_[bucket].load(std::memory_order_relaxed) >= kPfAdjOn;
                probe = !speculating || (pf_probe_ctr_.fetch_add(1, std::memory_order_relaxed) & 7) == 0;
            }
            size_t passed_lo = 0, passed_hi = 0;
            stream = prefetchWindow(page_idx, &back, &fwd, bucket, probe, &passed_lo, &passed_hi);
            if (stream && pf_stream_seen_ && pf_mark_ && passed_lo < passed_hi)
                noteStreamPassed(passed_lo, passed_hi < contig ? passed_hi : contig);
            if (!stream && speculating && !probe) {
                back = fwd = static_cast<int>(prefetch_window_);
                pc_.pf_speculative.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (back == 0 && fwd == 0) return;
        // The fixed window and speculation stay inside the faulting page's
        // span (one allocation, related data). A stream follows the scan
        // through whatever arena pages come next, unless
        // SMASH_PREFETCH_SPAN_ONLY=1.
        const bool any = stream && pf_cross_span_;
        const size_t end = committed < contig ? committed : contig;
        uint64_t n = 0;
        // Nearest first, ahead and then behind.
        for (int k = 1; k <= fwd; ++k) {
            const size_t adj = page_idx + static_cast<size_t>(k);
            if (adj >= end) break;
            const int r = prefetchPage(page_idx, adj, any, true);
            if (r < 0) break;
            n += static_cast<uint64_t>(r);
        }
        for (int k = 1; k <= back; ++k) {
            if (static_cast<size_t>(k) > page_idx) break;
            const int r = prefetchPage(page_idx, page_idx - static_cast<size_t>(k), any, true);
            if (r < 0) break;
            n += static_cast<uint64_t>(r);
        }
        if (n) {
            pc_.pf_faults.fetch_add(1, std::memory_order_relaxed);
            pc_.pf_pages.fetch_add(n, std::memory_order_relaxed);
        }
    }

    // Restores page adj if it is COMPRESSED and, unless `any`, in the span
    // of page `from`. 1: restored; 0: not; -1: past the span (the caller
    // stops in that direction). `guess`: the page is marked as restored by
    // prefetch (not a watch group's page, which comes back as part of its
    // unit).
    int prefetchPage(size_t from, size_t adj, bool any, bool guess) {
        if (!any && !sameSpan(from, adj)) return -1;
        // A unit's pages come back together or not at all (restoreUnit).
        if (unitWhole(adj)) return 0;
        // Never waited for: the fault handler holds no lock here, but the
        // page's own fault may be on its way.
        if (!locks_->tryLock(adj)) return 0;
        int restored_n = 0;
        if (states_->get(adj) == PageState::COMPRESSED && compressed_[adj].data) {
            void* adj_addr = vm_->pageAddress(adj);
            CompressAlgo algo = compressed_[adj].algorithm();
            uint8_t sc = lookupSizeClass(adj);

            // No fault slot free: the page is restored when it is needed.
            int slot = acquireFaultSlot();
            if (slot < 0) {
                locks_->unlock(adj);
                return 0;
            }

            noteDecompressed(engine_->decompressWithDCtx(
                slotDCtx(slot),
                compressed_[adj].data, fault_slots_[slot].buf,
                compressed_[adj].compressedSize(), kPageSize,
                algo, sc));
            // Populate backing before the page becomes readable so a
            // concurrent app load never sees a readable-but-empty page.
            const bool restored = restorePageContents(adj_addr, fault_slots_[slot].buf);
            releaseFaultSlot(slot);
            if (!restored) {   // VMA cap: prefetch is optional, keep it compressed
                locks_->unlock(adj);
                return 0;
            }
#ifdef SMASH_TEST_HOOKS
            testNoteRestored(test_fork_, reinterpret_cast<uintptr_t>(adj_addr));
            testStall(test_fork_, kWherePrefetch, kPointRestored, reinterpret_cast<uintptr_t>(adj_addr));
#endif

            // Release compressed blob (sharded by page index)
            releaseBlob(adj);
            compressed_[adj] = {};
#ifdef SMASH_TEST_HOOKS
            testStall(test_fork_, kWherePrefetch, kPointReleased, reinterpret_cast<uintptr_t>(adj_addr));
#endif

            pstats::onExit(adj, pstats::kPrefetch);
            cold_count_[adj] = refaultColdStart();
            noteRestored(adj);
            if (pf_mark_ && guess) {
                pf_mark_[adj] = static_cast<uint8_t>(kPfMarkFresh | (eagerPage(adj) ? kPfMarkEager : 0) |
                                                     (cameBackSoon(adj) ? 0 : kPfMarkLate));
                if (!pf_marked_.load(std::memory_order_relaxed)) pf_marked_.store(true, std::memory_order_relaxed);
            }
            // ACTIVE last: see releaseCompressedPages.
            states_->set(adj, PageState::ACTIVE);
            restored_n = 1;
        }
        locks_->unlock(adj);
        return restored_n;
    }

    // ── stdio buffer warming ──────────────────────────────────────────────

    // macOS only: DYLD interposition cannot intercept intra-libSystem calls
    // (getc_unlocked, __srget). Those paths read from FILE._bf without going
    // through our wrapper, so EFAULT-retry can't help. Re-warm stdin/stdout/
    // stderr buffer pages each tick so the kernel never sees a protected page
    // for them. On Linux, LD_PRELOAD intercepts intra-libc calls, so the
    // EFAULT-retry path covers them; this is a no-op there.
    void warmStdioBuffers() {
#ifdef __APPLE__
        FILE* streams[] = { stdin, stdout, stderr };
        for (FILE* f : streams) {
            if (!f || !f->_bf._base || f->_bf._size <= 0) continue;
            smash::vm::warmPages(f->_bf._base, f->_bf._size, vm_);
            smash::vm::warmPages(f, sizeof(FILE), vm_);
        }
#endif
    }

    // Keep the page(s) backing the C `environ` array out of COMPRESSED state.
    // A fork+exec child (Python subprocess.Popen, hlo2penguin) calls getenv()
    // in the child after a raw fork() that bypassed pthread_atfork; if the
    // environ page is PROT_NONE (compressed) the child SIGSEGVs with no fault
    // handler to restore it. We (a) record environ's current page index so
    // phase2Range/phase3Range skip it, and (b) warm it now so if it is already
    // COMPRESSED it gets faulted back to ACTIVE before the next fork. `environ`
    // moves when setenv/putenv reallocs the array, so this is refreshed every
    // tick (one pointer read + one page-index compute — negligible).
    // environ + its NULL-terminated pointer array are page-sized at most for
    // any realistic environment; warmPages covers the array's span.
    void refreshEnvironExclusion() {
#if defined(__linux__)
        // Cheap per-tick bookkeeping ONLY: record which arena page currently
        // holds the `environ` array so phase2Range/phase3Range skip it (never
        // transition it to COMPRESSED/ACTIVE_MONITORING). No page is touched
        // here — exclusion alone keeps environ readable, which is all a fork
        // child's getenv() needs. `environ` moves when setenv/putenv reallocs
        // the array, hence the re-read each tick (one load + one compare).
        char** e = ::environ;  // <unistd.h> declares environ at global scope
        uintptr_t addr = reinterpret_cast<uintptr_t>(e);
        if (!e || !vm_ || !vm_->contains(addr)) {
            // environ not smash-managed (e.g. still on the initial stack /
            // glibc .bss) — smash never compresses it, nothing to exclude.
            environ_page_idx_ = kNoEnvironPage;
            return;
        }
        environ_page_idx_ = vm_->contigPageIndex(addr);
#endif
    }

    // ── Parallel dispatch ─────────────────────────────────────────────────

    void dispatch(int phase) {
        const auto phase_t0 = std::chrono::steady_clock::now();
        struct PhaseTimer {
            CompressorThread* self; int phase; std::chrono::steady_clock::time_point t0;
            ~PhaseTimer() {
                if (phase < 1 || phase > 5) return;
                const auto ms = static_cast<uint64_t>(std::chrono::duration_cast<
                    std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
                self->pc_.phase_ms[phase].store(ms, std::memory_order_relaxed);
                pcAdd(self->pc_.phases_ms_total, ms);
                if (ms > self->pc_.phase_ms_max[phase].load(std::memory_order_relaxed))
                    self->pc_.phase_ms_max[phase].store(ms, std::memory_order_relaxed);
                if (phase == 1)
                    self->pc_.workers_last.store(static_cast<uint64_t>(self->active_workers_),
                                                 std::memory_order_relaxed);
            }
        } phase_timer{this, phase, phase_t0};
        // Every compressor thread claims work from the same pools, in its own
        // order of preference (executePhase, executeNodePhase); the cursors
        // are reset before anyone is woken.
        slice_cursor_.store(0, std::memory_order_relaxed);
#if defined(__linux__)
        for (uint32_t n = 0; n < numa_node_limit_; ++n) {
            if (NodeGroup* g = node_groups_[n]) {
                g->unit_cursor.store(0, std::memory_order_relaxed);
                g->queue_cursor.store(0, std::memory_order_relaxed);
            }
        }
        // Phase 5 is the node queues alone: nothing to do when none was filled.
        if (phase == 5 && !nodePhaseNeeded(5)) return;
        const bool numa = nodePhaseNeeded(phase);
        if (numa) startNodePhase(phase);
#else
        if (phase == 5) return;
#endif
        // If helpers are not running (e.g., compressTick() called directly
        // in tests), fall back to single-threaded execution.
        int nw = active_workers_;
        bool helpers_active = running_.load(std::memory_order_relaxed) && nw > 1;
        if (helpers_active) {
            current_phase_ = phase;
            helpers_pending_.store(static_cast<uint32_t>(nw - 1), std::memory_order_relaxed);
            // Wake the active helpers only (ids below nw - 1); the others
            // stay parked. The release orders current_phase_, the ranges and
            // helpers_pending_ before a helper's acquire of its word.
            for (int i = 0; i < nw - 1; ++i) {
                helper_go_[i].fetch_add(1, std::memory_order_release);
                unpark(helper_go_[i], 1);
            }

            // Coordinator does worker 0's range
            executePhase(phase, 0);

#ifdef SMASH_TEST_HOOKS
            test_dispatch_waits_.fetch_add(1, std::memory_order_relaxed);
#endif
            // Sleep until the last active helper is done (it wakes us).
            for (uint32_t p; (p = helpers_pending_.load(std::memory_order_acquire)) != 0;)
                park(helpers_pending_, p);
        } else {
            // Single-threaded: execute all work on worker 0
            executePhase(phase, 0);
        }
#if defined(__linux__)
        if (numa) waitNodePhase();
#endif
    }

    // ── Work pools ────────────────────────────────────────────────────────
    // A phase's work is three kinds of pool, each claimed with an atomic
    // cursor by whichever compressor thread asks next: the shared range in
    // slices (slice_cursor_), each node group's arena chunks in units
    // (NodeGroup::unit_cursor; phases 1-4) and each group's queue of routed
    // pages in batches (NodeGroup::queue_cursor; phase 5). A default worker
    // takes the shared range first, then helps the groups, the node its CPU
    // is on first; a group thread takes its own node's pool first, then the
    // shared range, then the other groups'. Blob placement never depends on
    // who compresses: a queued page goes to its node's store wherever it is
    // compressed (drainQueueBatches), and a node arena page met on a unit by
    // another node's thread is routed to its node's queue (routeByNode).
    // Before this, whichever side owned the heap carried the phase while the
    // other idled at the barrier: an ordinary heap kept the default workers
    // alone in phases 1-4 and the group threads alone in phase 5.

    void runRange(int phase, CompressWorker& w, std::atomic<uint32_t>& eligible,
                  std::atomic<uint32_t>& compressed, size_t a, size_t b) {
        if (phase == 1) phase1Range(a, b);
        else if (phase == 2) phase2Range(w, eligible, compressed, a, b);
        else if (phase == 3) phase3Range(a, b);
        else if (phase == 4) reclaimShadowRange(a, b);
    }

    // The slices of the shared range left this phase, run as fn(a, b);
    // returns how many.
    template<typename Fn>
    size_t takeSharedSlices(Fn&& fn) {
        const size_t end = slice_end_;
        const size_t step = slice_pages_ ? slice_pages_ : kSliceMinPages;
        size_t n = 0;
        for (;;) {
            const size_t a = slice_cursor_.fetch_add(step, std::memory_order_relaxed);
            if (a >= end) break;
            fn(a, std::min(end, a + step));
            ++n;
        }
        return n;
    }

    void executePhase(int phase, int worker_id) {
        PhaseClocks clocks(pc_, phase);
        PressurePhaseTimer ptimer(worker_id != 0);
        // What this worker's share of the phase cost, for the worker count
        // (adaptWorkerCount). CPU time: a wait for a lock or for a CPU is
        // not work another worker could take.
        struct BusyTimer {
            std::atomic<uint64_t>& acc;
            const uint64_t c0 = pstats::threadCpuNs();
            ~BusyTimer() { acc.fetch_add(pstats::threadCpuNs() - c0, std::memory_order_relaxed); }
        } busy{tick_busy_ns_};
        rstats::CpuScope cpu_published;   // SMASH_REPORT's compressor CPU
        auto& w = worker(worker_id);
        auto& eligible = worker_pages_eligible_[worker_id];
        auto& compressed = worker_pages_compressed_[worker_id];
#if defined(__linux__)
        if (phase == 5) { helpNodeQueues(w, compressed); return; }
#else
        if (phase == 5) return;
#endif
        takeSharedSlices([&](size_t a, size_t b) { runRange(phase, w, eligible, compressed, a, b); });
#if defined(__linux__)
        helpNodeUnits(phase, w, eligible, compressed, -1);
#endif
    }

    // True when `page` belongs to a NUMA node arena whose compressor group
    // takes it this tick, so a thread working the shared range must leave it
    // alone: the group's chunks are a pool of their own (takeNodeUnits), and
    // the thread working one of their units (tl_on_node_unit_) sees false.
    bool ownedByRunningNodeGroup(size_t page) const {
#if defined(__linux__)
        if (!numa_tick_active_ || tl_on_node_unit_ || page >= vm_->contigPages()) return false;
        const int node = vm_->nodeOfPage(page);
        return node >= 0 && node_groups_[node] && node_groups_[node]->threads_running > 0;
#else
        (void)page;
        return false;
#endif
    }

    // The store a worker's blobs go to: its node's store, or the shared one.
    CompressStore* workerStore(const CompressWorker& worker) const {
        if (worker.route_store) return worker.route_store;
        return worker.store ? worker.store : store_;
    }

    // The store that actually holds page_idx's blob, as recorded when it was
    // stored. Lock-free, and called from the fault handler.
    CompressStore* storeOfBlob(size_t page_idx) const {
#if defined(__linux__)
        if (blob_node_) {
            const uint8_t v = blob_node_[page_idx];
            if (v && static_cast<uint32_t>(v - 1) < numa_node_limit_ &&
                node_groups_[v - 1])
                return node_groups_[v - 1]->store;
        }
#else
        (void)page_idx;
#endif
        return store_;
    }

    // A blob in a node store never spills: the spill file would take it off
    // its node.
    bool blobIsNodeLocal(size_t page_idx) const {
        return blob_node_ && blob_node_[page_idx] != 0;
    }

    // Record which store took the blob (0 = the shared store).
    void noteBlobStore(size_t page_idx, const CompressWorker& worker) {
        if (!blob_node_) return;
        if (worker.route_store && worker.route_node >= 0) {
            blob_node_[page_idx] = static_cast<uint8_t>(worker.route_node + 1);
            return;
        }
        blob_node_[page_idx] = (worker.store && worker.node >= 0)
            ? static_cast<uint8_t>(worker.node + 1) : 0;
    }
    // The store of `node`'s group, for a page that node's queue could not
    // take this tick; nullptr when the node has no running group.
    CompressStore* nodeStoreFor(int node) const {
#if defined(__linux__)
        if (node < 0 || static_cast<uint32_t>(node) >= numa_node_limit_) return nullptr;
        NodeGroup* g = node_groups_[node];
        return (g && g->threads_running > 0) ? g->store : nullptr;
#else
        (void)node;
        return nullptr;
#endif
    }
    // compressPage for a page routed to `node` whose queue was full: the blob
    // goes to that node's store. `node` < 0 is this worker's ordinary call.
    bool compressPageTo(size_t page_idx, CompressWorker& worker, bool readable, int node) {
        CompressStore* dst = node >= 0 ? nodeStoreFor(node) : nullptr;
        if (dst && dst != worker.store) {
            worker.route_store = dst;
            worker.route_node = node;
            pc_.numa_queue_full_routed.fetch_add(1, std::memory_order_relaxed);
        }
        const bool ok = compressPage(page_idx, worker, readable);
        worker.route_store = nullptr;
        worker.route_node = -1;
        return ok;
    }

    // The faulting thread is about to place this page: a restore allocates it
    // on this CPU's node, and a monitored write-fault means this thread owns
    // it. The cheapest node signal there is, and only a hint.
    void notePageNode(size_t page_idx) {
#if defined(__linux__)
        if (!page_node_ || numa_node_limit_ == 0) return;
        const int node = vm::nodeOfCurrentCpu();
        if (node >= 0) page_node_[page_idx] = static_cast<uint8_t>(node + 1);
#else
        (void)page_idx;
#endif
    }

    template<typename Fn>
    void forEachNodeCompressWorker(Fn&& fn) {
#if defined(__linux__)
        for (uint32_t n = 0; n < numa_node_limit_; ++n) {
            NodeGroup* g = node_groups_[n];
            if (!g) continue;
            for (int w = 0; w < g->num_workers; ++w) fn(*g->workers[w].worker);
        }
#else
        (void)fn;
#endif
    }

#if defined(__linux__)
    // ── NUMA node compressor groups ───────────────────────────────────────
    // Pages of a NUMA node arena (malloc_numa; see VmRegion) are compressed
    // by a group of threads dedicated to that node instead of the default
    // workers:
    //   - the threads are pinned to the node's CPUs;
    //   - their worker state, scratch buffers, codec contexts and stacks are
    //     memory bound to the node (vm::NodeBumpAlloc);
    //   - their blobs go to a CompressStore whose regions are bound to the
    //     node, and are never spilled to the file-backed store.
    // Each tick, assignNodeChunks() hands every node-arena chunk to a thread
    // of its node's group, and the default workers skip those chunks
    // (ownedByRunningNodeGroup). All four phases run on the group, so a
    // node's pages are tracked, compressed and reclaimed there. The
    // coordinator, the deferred-madvise sweep and fault-time decompression
    // stay shared: decompression runs on the faulting thread, and the page it
    // restores is placed on the node by the arena's binding.
    //
    // Groups exist only on hosts with at least two memory nodes. Their memory
    // and stores are created once, before the first tick, and never freed, so
    // a node page's blob always lives in the same store (storeFor). Threads
    // park on a futex between phases, so an idle group costs nothing.
    // SMASH_NUMA_COMPRESSOR=0 leaves node pages to the default workers and the
    // shared store; SMASH_NUMA_WORKERS=N sets the threads per node.
    static constexpr int kMaxNodeWorkers = 8;
    static constexpr size_t kNodeUnitsPerChunk = 8;   // 8 MiB units of a 64 MiB chunk
    static constexpr size_t kNodeWorkerStackBytes = 1024 * 1024;

    struct NodeGroup;
    struct NodeWorker {
        CompressorThread* self = nullptr;
        NodeGroup* group = nullptr;
        CompressWorker* worker = nullptr;  // node memory
        int index = 0;                     // which slice of each chunk it takes
        void* stack = nullptr;             // node memory, reused after fork
        pthread_t thread{};
        std::atomic<int> tid{0};
        std::atomic<uint32_t> eligible{0};    // per tick, for phase2Range
        std::atomic<uint32_t> compressed{0};
        std::atomic<uint64_t> pages_compressed{0};       // lifetime
        std::atomic<uint64_t> off_node_compressions{0};  // ran on a CPU outside the node
    };

    struct NodeGroup {
        explicit NodeGroup(uint32_t n) : node(n), mem(n) {}
        uint32_t node;
        vm::NodeBumpAlloc mem;
        CompressStore* store = nullptr;
        cpu_set_t cpus{};
        bool pinned = false;  // the node has CPUs this process may use
        int num_workers = 0;
        int threads_running = 0;
        uint32_t* chunks = nullptr;  // grid chunks this group works this tick
        size_t chunk_count = 0;
        // Pages other workers handed to this node this tick (routeByNode),
        // in reservations of kCompressBatch slots; the unused tail of a
        // reservation holds kQueueEmpty (flushRouteStage).
        static constexpr uint32_t kQueueEmpty = ~0u;
        uint32_t* queue = nullptr;
        size_t queue_capacity = 0;
        std::atomic<size_t> queue_count{0};
        // Work claiming within a phase, by any compressor thread (see
        // executePhase): the next unit of this tick's chunks (phases 1-4)
        // and the next queue entry (phase 5).
        std::atomic<size_t> unit_cursor{0};
        std::atomic<size_t> queue_cursor{0};
        size_t unit_pages = 0;        // pages per unit this tick
        size_t units_per_chunk = 1;
        // This node's pages compressed into its store by threads outside the
        // group (default workers, other groups' threads).
        std::atomic<uint64_t> helped_compressions{0};
        NodeWorker workers[kMaxNodeWorkers];
    };

    NodeGroup* node_groups_[vm::kMaxNumaNodes] = {};
    uint32_t numa_node_limit_ = 0;     // highest node id with a group, + 1
    bool numa_groups_created_ = false;
    bool numa_tick_active_ = false;    // some group has chunks this tick
    std::atomic<bool> numa_queue_pending_{false};  // some group has queued pages
    int numa_threads_running_ = 0;
    int numa_phase_ = 0;
    size_t numa_committed_ = 0;
    std::atomic<bool> numa_exit_{false};
    std::atomic<uint32_t> numa_work_gen_{0};  // futex word
    std::atomic<uint32_t> numa_pending_{0};   // futex word
    static inline thread_local bool tl_numa_worker_ = false;
    // Set while a thread works a unit of a node group's chunks, so that
    // ownedByRunningNodeGroup lets it at the pages (whoever's thread it is).
    static inline thread_local bool tl_on_node_unit_ = false;

    static bool numaCompressorEnabled() {
        static const bool on = [] {
            const char* v = std::getenv("SMASH_NUMA_COMPRESSOR");
            return !v || v[0] != '0';
        }();
        return on;
    }

    static int numaWorkersPerNode() {
        static const int n = [] {
            const char* v = std::getenv("SMASH_NUMA_WORKERS");
            int x = v ? std::atoi(v) : kCompressorWorkers;
            return x < 1 ? 1 : (x > kMaxNodeWorkers ? kMaxNodeWorkers : x);
        }();
        return n;
    }

    static void futexWait(std::atomic<uint32_t>& word, uint32_t expected) {
        futexRaw(&word, FUTEX_WAIT_PRIVATE, expected, nullptr);   // (not syscall(): see park.h)
    }

    static void futexWake(std::atomic<uint32_t>& word, int count) {
        futexRaw(&word, FUTEX_WAKE_PRIVATE, static_cast<uint32_t>(count), nullptr);
    }

    // Create a group for every memory node, once per process. Runs in start()
    // before the first tick, so no blob exists yet whose store could change.
    void createNodeGroups() {
        numa_groups_created_ = true;
        if (!numaCompressorEnabled() || !vm_ || vm_->isTrackingMode()) return;
        // Build the cpu -> node table now: notePageNode() reads it from the
        // fault handler, where the one-time init must not happen.
        vm::initCpuNodeTable();
        uint64_t nodes[vm::kMaxNumaNodes / 64];
        if (vm::memoryNodes(nodes) < 2) return;
        const size_t grid_chunks =
            (vm_->contigPages() + VmRegion::kNodeChunkPages - 1) / VmRegion::kNodeChunkPages;
        for (uint32_t n = 0; n < vm::kMaxNumaNodes; ++n) {
            if (!((nodes[n / 64] >> (n % 64)) & 1)) continue;
            NodeGroup* g = newNodeGroup(n, grid_chunks);
            if (!g) {
                char buf[128];
                int len = smash::safe_snprintf(buf, sizeof(buf),
                    "[smash WARN] NUMA node %u: cannot create its compressor group; "
                    "the default workers compress its pages\n", n);
                if (len > 0) (void)!write(2, buf, static_cast<size_t>(len));
                continue;
            }
            node_groups_[n] = g;
            numa_node_limit_ = n + 1;
        }
    }

    NodeGroup* newNodeGroup(uint32_t node, size_t grid_chunks) {
        const size_t bytes = (sizeof(NodeGroup) + kPageSize - 1) & ~(kPageSize - 1);
        void* m = vm::mapPages(bytes);
        if (!m) return nullptr;
        if (!vm::bindPagesToNode(m, bytes, node)) {
            vm::unmapPages(m, bytes);
            return nullptr;
        }
        auto* g = new (m) NodeGroup(node);
        g->pinned = vm::nodeCpus(node, &g->cpus);
        int want = numaWorkersPerNode();
        if (g->pinned && CPU_COUNT(&g->cpus) < want) want = CPU_COUNT(&g->cpus);

        constexpr size_t kNodeQueueCap = 64 * 1024;
        void* store_mem = g->mem.allocate(sizeof(CompressStore), alignof(CompressStore));
        void* chunks = g->mem.allocate(grid_chunks * sizeof(uint32_t), alignof(uint32_t));
        void* queue = g->mem.allocate(kNodeQueueCap * sizeof(uint32_t), alignof(uint32_t));
        if (!store_mem || !chunks || !queue) return nullptr;
        g->chunks = static_cast<uint32_t*>(chunks);
        g->queue = static_cast<uint32_t*>(queue);
        g->queue_capacity = kNodeQueueCap;
        g->store = new (store_mem) CompressStore();
        g->store->init(static_cast<int>(node));

        const ZSTD_customMem zstd_mem = {
            vm::NodeBumpAlloc::zstdAlloc, vm::NodeBumpAlloc::zstdFree, &g->mem};
        for (int w = 0; w < want; ++w) {
            NodeWorker& nw = g->workers[w];
            void* wm = g->mem.allocate(sizeof(CompressWorker), alignof(CompressWorker));
            if (!wm) break;
            CompressWorker* cw = new (wm) CompressWorker();
            // The bucket stats: node memory that no one has touched (a
            // NodeBumpAlloc region is a fresh mapping and never reused).
            cw->sc_stats = static_cast<SizeClassStats*>(g->mem.allocate(
                CompressWorker::kStatsBuckets * sizeof(SizeClassStats), alignof(SizeClassStats)));
            if (!cw->sc_stats) break;
            // Start from the default workers' bucket stats, which include any
            // persisted profile (seedBucketStats: knowledge, not totals).
            seedBucketStats(*cw, worker(0));
            cw->page_buf = g->mem.allocate(kPageSize, kPageSize);
            cw->compress_buf = g->mem.allocate(max_comp_size_, 16);
            cw->compress_buf2 = g->mem.allocate(max_comp_size_, 16);
            cw->lz4_state = g->mem.allocate(static_cast<size_t>(LZ4_sizeofState()), 16);
            cw->zstd_cctx = ZSTD_createCCtx_advanced(zstd_mem);
            if (!cw->page_buf || !cw->compress_buf || !cw->compress_buf2 ||
                !cw->lz4_state || !cw->zstd_cctx)
                break;
            nw.self = this;
            nw.group = g;
            cw->store = g->store;
            cw->node = static_cast<int>(node);
            nw.worker = cw;
            nw.index = w;
            g->num_workers = w + 1;
        }
        return g->num_workers > 0 ? g : nullptr;
    }

    // A worker thread's stack: node memory above a PROT_NONE guard page.
    // A node worker's stack: its own 1 MiB plus what glibc needs for the
    // application's static TLS, with a guard page below — all in RUNTIME
    // pages. kPageSize is a compile-time 4 KiB, which a 64 KiB-page kernel
    // rejects for the guard mprotect (see util/thread_stack.h).
    static size_t nodeStackBytes() { return smashThreadStackSize(kNodeWorkerStackBytes); }

    static void* allocNodeStack(uint32_t node) {
        const size_t guard = runtimePageSize();
        const size_t bytes = nodeStackBytes() + guard;
        void* m = vm::mapPages(bytes);
        if (!m) return nullptr;
        if (!vm::bindPagesToNode(m, bytes, node) ||
            mapSyscall(SYS_mprotect, m, guard, PROT_NONE) != 0) {
            vm::unmapPages(m, bytes);
            return nullptr;
        }
        return static_cast<char*>(m) + guard;
    }

    // Start every group's threads. Called from start(), and again after
    // fork() in a child, where the groups and their stacks carry over.
    void startNodeThreads() {
        if (!numa_groups_created_) createNodeGroups();
        numa_exit_.store(false, std::memory_order_release);
        for (uint32_t n = 0; n < numa_node_limit_; ++n) {
            NodeGroup* g = node_groups_[n];
            if (!g) continue;
            g->threads_running = 0;
            for (int w = 0; w < g->num_workers; ++w) {
                NodeWorker& nw = g->workers[w];
                if (!nw.stack) nw.stack = allocNodeStack(n);
                if (!nw.stack) break;
                pthread_attr_t attr;
                pthread_attr_init(&attr);
                pthread_attr_setstack(&attr, nw.stack, nodeStackBytes());
                if (g->pinned) pthread_attr_setaffinity_np(&attr, sizeof(g->cpus), &g->cpus);
                const int rc = startSmashThread(&nw.thread, &attr, nodeWorkerEntry, &nw);
                pthread_attr_destroy(&attr);
                if (rc != 0) break;
                ++g->threads_running;
                ++numa_threads_running_;
            }
        }
    }

    // Called from stop() after the coordinator is joined, so no phase is in
    // flight.
    void stopNodeThreads() {
        if (numa_threads_running_ == 0) return;
        numa_exit_.store(true, std::memory_order_release);
        numa_work_gen_.fetch_add(1, std::memory_order_release);
        futexWake(numa_work_gen_, 0x7fffffff);
        for (uint32_t n = 0; n < numa_node_limit_; ++n) {
            NodeGroup* g = node_groups_[n];
            if (!g) continue;
            for (int w = 0; w < g->threads_running; ++w)
                pthread_join(g->workers[w].thread, nullptr);
            g->threads_running = 0;
        }
        numa_threads_running_ = 0;
        numa_tick_active_ = false;
    }

    // List each node-arena chunk below `committed` for its node's group. Each
    // of the group's threads then takes its own equal slice of every listed
    // chunk, so a node whose pages fit in one chunk still uses all its
    // threads. Sets numa_tick_active_ if any group got work.
    void assignNodeChunks(size_t committed) {
        numa_tick_active_ = false;
        if (numa_threads_running_ == 0) return;
        const size_t chunk_pages = VmRegion::kNodeChunkPages;
        const size_t limit = std::min(committed, vm_->contigPages());
        numa_queue_pending_.store(false, std::memory_order_relaxed);
        for (uint32_t n = 0; n < numa_node_limit_; ++n) {
            if (NodeGroup* g = node_groups_[n]) {
                g->chunk_count = 0;
                g->queue_count.store(0, std::memory_order_relaxed);
            }
        }
        for (size_t c = 0; c * chunk_pages < limit; ++c) {
            const int node = vm_->nodeOfPage(c * chunk_pages);
            if (node < 0) continue;
            NodeGroup* g = node_groups_[node];
            if (!g || g->threads_running == 0) continue;
            g->chunks[g->chunk_count++] = static_cast<uint32_t>(c);
            numa_tick_active_ = true;
        }
        numa_committed_ = limit;
        // A chunk is handed out in units (an eighth of it, aligned like the
        // shared range's slices: chunk, watch group, scan slice) to whichever
        // thread asks next (takeNodeUnits).
        size_t align = std::max<size_t>(kChunkSize, kMaxWatchGroup);
        if (scanTracker()) align = std::max(align, size_t{1} << sliceShift());
        size_t unit = std::max(chunk_pages / kNodeUnitsPerChunk, align);
        unit = (unit + align - 1) & ~(align - 1);
        if (unit > chunk_pages) unit = chunk_pages;
        for (uint32_t n = 0; n < numa_node_limit_; ++n) {
            if (NodeGroup* g = node_groups_[n]) {
                g->unit_pages = unit;
                g->units_per_chunk = std::max<size_t>(1, chunk_pages / unit);
            }
        }
    }

    // Phase 5 runs whenever a page was queued. The group threads join phases
    // 1-4 when a group owns arena chunks this tick, or when the shared range
    // has more slices than the default workers can start at once: they take
    // the slices left after their own chunks (executeNodePhase).
    bool nodePhaseNeeded(int phase) const {
        if (numa_threads_running_ == 0) return false;
        if (phase == 5) return numa_queue_pending_.load(std::memory_order_acquire);
        if (numa_tick_active_) return true;
        const size_t step = slice_pages_ ? slice_pages_ : kSliceMinPages;
        return slice_end_ > step * static_cast<size_t>(std::max(1, active_workers_));
    }

    void startNodePhase(int phase) {
        numa_phase_ = phase;
        numa_pending_.store(static_cast<uint32_t>(numa_threads_running_), std::memory_order_release);
        numa_work_gen_.fetch_add(1, std::memory_order_release);
        futexWake(numa_work_gen_, 0x7fffffff);
    }

    void waitNodePhase() {
        for (uint32_t p; (p = numa_pending_.load(std::memory_order_acquire)) != 0;)
            futexWait(numa_pending_, p);
    }

    static bool onNodeCpu(const NodeGroup& g, int cpu) {
        return g.pinned && cpu >= 0 && cpu < CPU_SETSIZE && CPU_ISSET(cpu, &g.cpus);
    }

    struct NodeUnitScope {
        bool prev;
        explicit NodeUnitScope(bool on) : prev(tl_on_node_unit_) { tl_on_node_unit_ = on; }
        ~NodeUnitScope() { tl_on_node_unit_ = prev; }
    };

    // The units of `g`'s chunks left this phase, run as fn(a, b); how many.
    template<typename Fn>
    size_t takeNodeUnits(NodeGroup& g, Fn&& fn) {
        const size_t chunk_pages = VmRegion::kNodeChunkPages;
        const size_t total = g.chunk_count * g.units_per_chunk;
        size_t n = 0;
        NodeUnitScope on_unit(true);
        for (;;) {
            const size_t u = g.unit_cursor.fetch_add(1, std::memory_order_relaxed);
            if (u >= total) break;
            const size_t base = static_cast<size_t>(g.chunks[u / g.units_per_chunk]) * chunk_pages;
            const size_t a = base + (u % g.units_per_chunk) * g.unit_pages;
            const size_t b = std::min(a + g.unit_pages, numa_committed_);
            if (a >= b) continue;
            fn(a, b);
            ++n;
        }
        return n;
    }

    // Compress what is left of `g`'s queue on `worker`, a batch at a time.
    // The blobs go to g's store whoever's worker this is (route_store), so
    // placement never depends on who drains. Returns the pages compressed.
    // Batches, not one contiguous slice per thread as before. Each batch is
    // one worker's reservation (flushRouteStage): adjacent pages, so one
    // mprotect makes them readable and one leaves them COMPRESSED_SHADOW
    // readable (flushShadowReadable); the reservation's unused tail is
    // kQueueEmpty.
    uint32_t drainQueueBatches(NodeGroup& g, CompressWorker& worker) {
        if (!g.queue) return 0;
        size_t n = g.queue_count.load(std::memory_order_acquire);
        if (n > g.queue_capacity) n = g.queue_capacity;
        if (g.queue_cursor.load(std::memory_order_relaxed) >= n) return 0;
        const bool deferred_mode = isDeferredReclaimMode();
        if (g.store != worker.store) {
            worker.route_store = g.store;
            worker.route_node = static_cast<int>(g.node);
        }
        uint32_t done = 0;
        for (;;) {
            const size_t b = g.queue_cursor.fetch_add(kCompressBatch, std::memory_order_relaxed);
            if (b >= n) break;
            const size_t take = std::min(kCompressBatch, n - b);
            size_t pages[kCompressBatch];
            size_t cnt = 0;
            for (size_t k = 0; k < take; ++k) {
                const uint32_t v = g.queue[b + k];
                if (v != NodeGroup::kQueueEmpty) pages[cnt++] = v;
            }
            if (cnt == 0) continue;
            bool readable[kCompressBatch] = {};
            if (deferred_mode) makeReadableForSnapshot(pages, cnt, readable);
            for (size_t k = 0; k < cnt; ++k) {
                if (compressPage(pages[k], worker, readable[k])) ++done;
                if (worker.pending_pn_count >= CompressWorker::kPendingProtCap / 2 ||
                    worker.pending_ro_count >= CompressWorker::kPendingProtCap / 2)
                    flushPhase2PendingProt(worker);
            }
        }
        flushPhase2PendingProt(worker);
        worker.route_store = nullptr;
        worker.route_node = -1;
        return done;
    }

    // The group a default worker helps first: the node its CPU is on.
    int preferredHelpNode() const {
        const int node = vm::nodeOfCurrentCpu();
        return (node >= 0 && static_cast<uint32_t>(node) < numa_node_limit_) ? node : 0;
    }

    // Phase 5 on a thread outside the groups, or outside `skip`'s group: the
    // queues from `from` on. The pages count for the caller's tick counter
    // and the node's helped_compressions.
    void helpNodeQueues(CompressWorker& worker, std::atomic<uint32_t>& compressed,
                        int skip = -1, int from = -1) {
        if (numa_threads_running_ == 0 || numa_node_limit_ == 0) return;
        if (from < 0) from = preferredHelpNode();
        for (uint32_t k = 0; k < numa_node_limit_; ++k) {
            const uint32_t n = (static_cast<uint32_t>(from) + k) % numa_node_limit_;
            NodeGroup* g = node_groups_[n];
            if (!g || g->threads_running == 0 || static_cast<int>(n) == skip) continue;
            const uint32_t done = drainQueueBatches(*g, worker);
            if (done == 0) continue;
            compressed.fetch_add(done, std::memory_order_relaxed);
            g->helped_compressions.fetch_add(done, std::memory_order_relaxed);
            pcAdd(pc_.numa_queue_helped, done);
        }
    }

    // Phases 1-4 on a thread outside `skip`'s group: the units the groups
    // have left, from `from` on.
    void helpNodeUnits(int phase, CompressWorker& worker, std::atomic<uint32_t>& eligible,
                       std::atomic<uint32_t>& compressed, int skip, int from = -1) {
        if (!numa_tick_active_ || numa_node_limit_ == 0) return;
        if (from < 0) from = preferredHelpNode();
        for (uint32_t k = 0; k < numa_node_limit_; ++k) {
            const uint32_t n = (static_cast<uint32_t>(from) + k) % numa_node_limit_;
            NodeGroup* g = node_groups_[n];
            if (!g || g->threads_running == 0 || static_cast<int>(n) == skip) continue;
            const size_t units = takeNodeUnits(*g, [&](size_t a, size_t b) {
                runRange(phase, worker, eligible, compressed, a, b);
            });
            if (units) pcAdd(pc_.node_units_helped, units);
        }
    }

    void executeNodePhase(NodeWorker& nw, int phase) {
        PhaseClocks clocks(pc_, phase);
        PressurePhaseTimer ptimer(true);
        rstats::CpuScope cpu_published;
        NodeGroup& g = *nw.group;
        CompressWorker& worker = *nw.worker;
        const int node = static_cast<int>(g.node);
        const int cpu_before = sched_getcpu();
        const uint32_t before = nw.compressed.load(std::memory_order_relaxed);
        if (phase == 5) {
            // Its own queue first, then what is left of the others'.
            nw.compressed.fetch_add(drainQueueBatches(g, worker), std::memory_order_relaxed);
            helpNodeQueues(worker, nw.compressed, node, node + 1);
        } else {
            // Its own node's units, then the shared range (skipping every
            // group's chunks, as a default worker does), then the others'.
            takeNodeUnits(g, [&](size_t a, size_t b) {
                runRange(phase, worker, nw.eligible, nw.compressed, a, b);
            });
            const size_t shared = takeSharedSlices([&](size_t a, size_t b) {
                runRange(phase, worker, nw.eligible, nw.compressed, a, b);
            });
            if (shared) pcAdd(pc_.shared_slices_by_node, shared);
            helpNodeUnits(phase, worker, nw.eligible, nw.compressed, node, node + 1);
        }
        const uint32_t done = nw.compressed.load(std::memory_order_relaxed) - before;
        if (done == 0) return;
        nw.pages_compressed.fetch_add(done, std::memory_order_relaxed);
        if (!onNodeCpu(g, cpu_before) || !onNodeCpu(g, sched_getcpu()))
            nw.off_node_compressions.fetch_add(done, std::memory_order_relaxed);
    }

    __attribute__((cold)) static void* nodeWorkerEntry(void* arg) {
        enterSmashThread();   // before anything here can allocate
        tl_numa_worker_ = true;
        blockAsyncSignalsOnSelf();
        maybeIdleSched();
        exit_guard::ThreadRegistration exit_reg;  // not an application thread
        auto* nw = static_cast<NodeWorker*>(arg);
        CompressorThread* self = nw->self;
        nw->tid.store(static_cast<int>(syscall(SYS_gettid)), std::memory_order_release);
        uint32_t last = self->numa_work_gen_.load(std::memory_order_acquire);
        for (;;) {
            // Check the exit signal BEFORE parking, not only after a generation
            // change. stopNodeThreads() stores numa_exit_, bumps the generation
            // and wakes, in that order; a worker whose first instructions run
            // after all three have happened samples the already-bumped
            // generation into `last`, finds gen == last, and parks on a futex
            // that nothing will ever bump again — and the pthread_join in
            // stopNodeThreads() then waits on it forever. The window between
            // the load below and futexWait() is already safe (the value
            // changed, so FUTEX_WAIT returns EAGAIN); this is the thread-start-
            // after-stop ordering, which is not.
            //
            // Caught as a ~2% hang of short-lived programs: a gdb backtrace of
            // a hung run showed main in pthread_join under __cxa_finalize and a
            // node worker asleep in futexWait here. Only hosts with >= 2 memory
            // nodes create node groups, which is why CI never saw it.
            if (self->numa_exit_.load(std::memory_order_acquire)) break;
            const uint32_t gen = self->numa_work_gen_.load(std::memory_order_acquire);
            if (gen == last) {
                futexWait(self->numa_work_gen_, gen);
                continue;
            }
            last = gen;
            // Exit only on stopNodeThreads()'s signal, never on running_: a
            // tick already in progress still dispatches phases and waits for
            // every thread to finish them.
            if (self->numa_exit_.load(std::memory_order_acquire)) break;
            self->executeNodePhase(*nw, self->numa_phase_);
            if (self->numa_pending_.fetch_sub(1, std::memory_order_acq_rel) == 1)
                futexWake(self->numa_pending_, 1);
        }
        return nullptr;
    }

public:
    // Diagnostics behind smash_numa_compressor_info().
    struct NodeGroupStats {
        uint32_t workers = 0;  // running threads
        int32_t tids[kMaxNodeWorkers] = {};
        uint64_t pages_compressed = 0;
        uint64_t off_node_compressions = 0;
        uint64_t helped_compressions = 0;  // this node's queued pages compressed by other threads
        // Per worker: worker state, page buffer, compress buffer, zstd context.
        void* memory[kMaxNodeWorkers][4] = {};
    };

    bool nodeGroupStats(uint32_t node, NodeGroupStats* out) const {
        if (node >= numa_node_limit_ || !node_groups_[node]) return false;
        const NodeGroup& g = *node_groups_[node];
        *out = NodeGroupStats{};
        out->workers = static_cast<uint32_t>(g.threads_running);
        out->helped_compressions = g.helped_compressions.load(std::memory_order_relaxed);
        for (int w = 0; w < g.num_workers; ++w) {
            const NodeWorker& nw = g.workers[w];
            out->tids[w] = nw.tid.load(std::memory_order_acquire);
            out->pages_compressed += nw.pages_compressed.load(std::memory_order_relaxed);
            out->off_node_compressions += nw.off_node_compressions.load(std::memory_order_relaxed);
            out->memory[w][0] = nw.worker;
            out->memory[w][1] = nw.worker->page_buf;
            out->memory[w][2] = nw.worker->compress_buf;
            out->memory[w][3] = nw.worker->zstd_cctx;
        }
        return true;
    }
private:
#endif

public:
    // Diagnostics behind smash_compressed_blob_for(): the blob holding a
    // compressed page's data, or nullptr.
    void* compressedBlobFor(uintptr_t addr) {
        if (!vm_ || !locks_ || !states_ || !compressed_ || !vm_->inContigArena(addr))
            return nullptr;
        const size_t idx = vm_->contigPageIndex(addr);
        locks_->lock(idx);
        const PageState st = states_->get(idx);
        void* data = (st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW)
            ? compressed_[idx].data : nullptr;
        locks_->unlock(idx);
        return data;
    }
private:

    // Phase B, SMASH_THP_UNIT: check the unit at b against its blobs and drop
    // it with one madvise and one mprotect over the 2 MiB (flushReclaimRun's
    // two calls; over part of it they would split the huge mapping). Each
    // page is checked under its own lock with the whole unit PROT_READ, so a
    // write faults and the handler takes the unit back whole; the 512 locks,
    // taken with tryLock, are held together only for the drop. A unit one of
    // whose pages changed before it was protected goes back to ACTIVE whole.
    // A unit that is neither all shadow nor all compressed has lost a page to
    // something that does not know units; its mark goes and the per-page
    // paths take over. True when the unit was dropped.
    bool reclaimUnit(size_t b, int delay, uint64_t& n_checked, uint64_t& n_changed) {
        std::atomic<uint8_t>& fl = unit_flags_[b >> kUnitShift];
        if (states_->get(b) == PageState::COMPRESSED) return false;   // dropped already
        size_t shadow = 0, compressed = 0;
        bool young = false;
        for (size_t q = b; q < b + kUnitPages; ++q) {
            const PageState st = states_->get(q);
            if (st == PageState::COMPRESSED_SHADOW) {
                ++shadow;
                if (nominal_clock_ - shadow_tick_[q] < static_cast<uint32_t>(delay)) young = true;
            } else if (st == PageState::COMPRESSED) {
                ++compressed;
            }
        }
        if (shadow + compressed != kUnitPages) {
            fl.fetch_and(static_cast<uint8_t>(~kUnitWhole), std::memory_order_seq_cst);
            return false;
        }
        if (shadow != kUnitPages || young) return false;
        void* addr = vm_->pageAddress(b);
        if (!addr) return false;
        {
            // PROT_READ already, unless compressUnit's call failed.
            SyscallTimer t(pc_.sc_p4_us);
            vm::protectPages(addr, kUnitBytes, true, false);
        }
        const int slot = acquireFaultSlot();
        if (slot < 0) return false;
        size_t changed = ~size_t{0};
        for (size_t q = b; q < b + kUnitPages && changed == ~size_t{0}; ++q) {
            if (!locks_->tryLock(q)) { releaseFaultSlot(slot); return false; }
            if (states_->get(q) != PageState::COMPRESSED_SHADOW) {
                locks_->unlock(q);
                releaseFaultSlot(slot);
                return false;
            }
            ++n_checked;
            engine_->decompressWithDCtx(slotDCtx(slot), compressed_[q].data, fault_slots_[slot].buf,
                                        compressed_[q].compressedSize(), kPageSize, compressed_[q].algorithm(),
                                        lookupSizeClass(q));
            if (!shadowMatchesBlob(vm_->pageAddress(q), fault_slots_[slot].buf)) changed = q;
            locks_->unlock(q);
        }
        releaseFaultSlot(slot);
        size_t held = 0;
        while (held < kUnitPages && locks_->tryLock(b + held)) ++held;
        bool ok = held == kUnitPages;
        for (size_t q = b; ok && q < b + kUnitPages; ++q) ok = states_->get(q) == PageState::COMPRESSED_SHADOW;
        if (!ok) {
            for (size_t q = b; q < b + held; ++q) locks_->unlock(q);
            return false;
        }
        if (changed != ~size_t{0}) {
            ++n_changed;
            vm::protectPages(addr, kUnitBytes, true, true);   // PROT_RW, whole
            for (size_t q = b; q < b + kUnitPages; ++q) {
                releaseBlob(q);
                compressed_[q] = {};
                shadow_tick_[q] = 0;
                if (page_tier_) page_tier_[q] = kTierNone;
                pstats::onExit(q, pstats::kShadowDiscard);
                states_->set(q, PageState::ACTIVE);
            }
            cold_count_[changed] = 0;
            compress_fail_count_[changed] = 0;   // contents changed
            fl.fetch_and(static_cast<uint8_t>(~kUnitWhole), std::memory_order_seq_cst);
            for (size_t q = b; q < b + kUnitPages; ++q) locks_->unlock(q);
            return false;
        }
        bool pn;
        {
            SyscallTimer t(pc_.sc_p4_us);
            // PROT_NONE first and checked, as in reclaimShadowRange's
            // flush: a unit dropped while still readable reads zero.
            pn = vm::protectPages(addr, kUnitBytes, false, false);   // PROT_NONE
            if (pn) {
                if (fixavEnabled()) membarrierSyncCore();
                vm::decommitPages(addr, kUnitBytes);
            }
        }
        if (!pn) {
            // Refused (vm.max_map_count). The frames are the truth: the
            // unit is in use again, as when its contents had changed.
            (void)vm::protectPages(addr, kUnitBytes, true, true);   // PROT_RW, whole
            for (size_t q = b; q < b + kUnitPages; ++q) {
                releaseBlob(q);
                compressed_[q] = {};
                shadow_tick_[q] = 0;
                if (page_tier_) page_tier_[q] = kTierNone;
                cold_count_[q] = 0;
                pstats::onExit(q, pstats::kShadowDiscard);
                states_->set(q, PageState::ACTIVE);
            }
            fl.fetch_and(static_cast<uint8_t>(~kUnitWhole), std::memory_order_seq_cst);
            for (size_t q = b; q < b + kUnitPages; ++q) locks_->unlock(q);
            syncVmaEstimate(/*force=*/true);
            return false;
        }
        for (size_t q = b; q < b + kUnitPages; ++q) {
            shadow_tick_[q] = 0;
            states_->set(q, PageState::COMPRESSED);
            locks_->unlock(q);
        }
        noteVmas(1);
        pc_.unit_reclaimed.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    // ── Phase B: reclaim shadow pages ────────────────────────────────────
    // For pages in COMPRESSED_SHADOW, verify content hasn't changed since
    // Phase A, then reclaim physical memory (decommit + PROT_NONE).

    void reclaimShadowRange(size_t start, size_t end, int delay_override = -1) {
        if (!shadow_tick_) return;
        const int delay = delay_override >= 0 ? delay_override : getDeferredReclaimDelay();
        // Chunks [start / 64, ceil(end / 64)), and in them only pages of
        // [start, end): worker ranges are not chunk-aligned. Walking whole
        // chunks from start / 64 reclaimed the previous worker's pages of the
        // shared chunk concurrently with it, and the look-ahead below, which
        // arms a run PROT_READ without taking the pages' locks, could then
        // land after that worker had made them PROT_NONE and dropped them:
        // COMPRESSED pages that read zeros without a fault. Counting chunks
        // from end - start also missed the chunk holding the range's last
        // pages whenever start was mid-chunk (testReclaimRange).
        const size_t chunk_base = start / kChunkSize;
        const size_t num_chunks_range = (end + kChunkSize - 1) / kChunkSize - chunk_base;

        // Mid-loop VMA budget. This is the dominant VMA-creating path in the
        // default deferred-reclaim mode: each reclaimed shadow page gets its
        // own mprotect(PROT_NONE) (lines below), splitting ~1 VMA per page with
        // no coalescing. Phase B runs every tick and is gated only by the
        // COARSE tick-start defer_phases check — so within a single tick it can
        // reclaim thousands of pages and blow past vm.max_map_count before the
        // next tick's guard runs. That exhaustion made mprotect return ENOMEM;
        // the restore fallback then bailed (no crash) but left the page
        // unrestorable, so the faulting access re-faulted forever → LIVELOCK
        // (observed on 3M-row in-memory sqlite: stuck at 2M rows, VMAs pinned
        // at the 65531 cap). Bound VMA creation WITHIN the loop: read the live
        // count once, charge +1 per reclaim, and stop reclaiming new pages once
        // within cfg_vma_margin_ of the cap. Un-reclaimed pages stay
        // COMPRESSED_SHADOW (still accessible, no fault) and are reclaimed a
        // later tick once fault-driven decompression has merged VMAs back.
        long vma_now = vmaEstimate();
        const long vma_cap = vmaMaxMapCount() - cfg_vma_margin_;
        long reclaimed_since_resync = 0;
        uint64_t n_checked = 0, n_released = 0, n_changed = 0, n_vma_stop = 0;
        constexpr long kVmaResyncReclaims = 256;
        // Shadow cap: the blob bytes this walk leaves in shadow, as what it
        // met less what it took out. The size of a page it only looks at is
        // read without the page's lock (a number for a budget, never a
        // pointer). Once the VMA budget stops the reclaiming, the walk goes
        // on counting: those are the shadows that pile up.
        const bool counting = cfg_shadow_cap_div_ > 0;
        bool count_only = false;
        int64_t shadow_left = 0;

        // Coalesce the reclaim syscalls. Each reclaimed page used to cost its
        // own madvise + mprotect (and under FixAv its own membarrier, which
        // IPIs every core running a thread of the process). Measured on a
        // 2 GiB cold set: 422k madvise calls, every one of them 4096 bytes.
        // Pages are visited in ascending index order within a chunk and chunks
        // ascend, so reclaimable pages are usually adjacent; one syscall per
        // run instead of per page follows directly.
        //
        // The run cap is deliberately small. A page stays locked from the
        // moment it joins a run until the flush, so an application thread
        // faulting on it blocks for the rest of the run's verification work
        // (~10 us per page). 32 bounds that at a few hundred us while still
        // removing most of the syscalls; the deferred sweeper uses 512 because
        // it holds no page across decompression work.
        constexpr size_t kReclaimCoalesceMax = 32;
        // Window of pages already armed PROT_READ by a look-ahead, so the
        // per-page path below does not re-arm them one at a time.
        size_t armed_hi = 0;
        size_t last_unit = ~size_t{0};
        size_t rrun[kReclaimCoalesceMax];
        size_t rrun_n = 0;
        uintptr_t rrun_expect = 0;
        bool vma_refused = false;
        auto flushReclaimRun = [&]() {
            if (rrun_n == 0) return;
            void* rbase = vm_->pageAddress(rrun[0]);
            const size_t rbytes = rrun_n * kPageSize;
            if (rbase) {
                SyscallTimer t(pc_.sc_p4_us);
                // PROT_NONE first, and only what is PROT_NONE is dropped.
                // At vm.max_map_count the kernel refuses a change that
                // splits a mapping (ENOMEM), and a page dropped while it is
                // still readable reads zero with no fault: the result was
                // not looked at, and a page lost its contents
                // (test_vma_reclaim_cap; upstream #127 for its per-page
                // form). The order no longer depends on SMASH_FIXAV, which
                // adds the membarrier.
                if (!vm::protectPages(rbase, rbytes, false, false)) {
                    // Nothing was dropped and the frames are the truth: the
                    // copies go, the pages are in use again. PROT_READ back
                    // to read-write is a merge; should it fail, a write
                    // faults on an ACTIVE page, which the handler puts right.
                    (void)vm::protectPages(rbase, rbytes, true, true);
                    for (size_t k = 0; k < rrun_n; ++k) {
                        const size_t i = rrun[k];
                        shadow_left -= compressed_[i].alloc_size;
                        releaseBlob(i);
                        compressed_[i] = {};
                        shadow_tick_[i] = 0;
                        if (page_tier_) page_tier_[i] = kTierNone;
                        cold_count_[i] = 0;
                        pstats::onExit(i, pstats::kShadowDiscard);
                        states_->set(i, PageState::ACTIVE);   // last: see releaseCompressedPages
                        locks_->unlock(i);
                    }
                    ++n_vma_stop;
                    vma_refused = true;     // the walk below stops reclaiming
                    syncVmaEstimate(/*force=*/true);
                    rrun_n = 0;
                    rrun_expect = 0;
                    return;
                }
                if (fixavEnabled()) membarrierSyncCore();            // once per run
                dropInaccessible(rbase, rbytes);
            }
            for (size_t k = 0; k < rrun_n; ++k) {
                shadow_left -= compressed_[rrun[k]].alloc_size;
                shadow_tick_[rrun[k]] = 0;
                states_->set(rrun[k], PageState::COMPRESSED);
                locks_->unlock(rrun[k]);
            }
            n_released += rrun_n;
            ++vma_now;                       // one PROT_NONE split per run
            noteVmas(1);
            reclaimed_since_resync += static_cast<long>(rrun_n);
            if (reclaimed_since_resync >= kVmaResyncReclaims) {
                syncVmaEstimate();           // rate-limited, shared
                vma_now = vmaEstimate();
                reclaimed_since_resync = 0;
            }
            rrun_n = 0;
            rrun_expect = 0;
        };

        for (size_t c = 0; c < num_chunks_range; ++c) {
            if (tickAbortRequested()) [[unlikely]] { flushReclaimRun(); break; }
            if (!count_only && (vma_refused || (vma_cap > 0 && vma_now >= vma_cap))) {
                if (!vma_refused) ++n_vma_stop;
                flushReclaimRun();
                if (!counting) break;
                count_only = true;
            }
            size_t ci = chunk_base + c;
            if (ci >= num_chunks_) break;
            uint64_t mask = live_chunks_[ci].load(std::memory_order_relaxed);
            if (!mask) continue;
            size_t page_base = ci * kChunkSize;
            if (ownedByRunningNodeGroup(page_base)) continue;

            while (mask) {
                if (!count_only && (vma_refused || (vma_cap > 0 && vma_now >= vma_cap))) {
                    if (!vma_refused) ++n_vma_stop;
                    flushReclaimRun();
                    if (!counting) break;
                    count_only = true;
                }
                int bit = __builtin_ctzll(mask);
                mask &= mask - 1;
                size_t i = page_base + bit;
                if (i < start) continue;
                if (i >= end) break;

                // SMASH_THP_UNIT: a unit is reclaimed as one, at the first of
                // its pages the walk meets (its first page may be free, and
                // the mark stale: reclaimUnit then drops the mark).
                if (unitWhole(i)) {
                    if (!count_only && (i >> kUnitShift) != last_unit) {
                        last_unit = i >> kUnitShift;
                        flushReclaimRun();
                        if (reclaimUnit(last_unit << kUnitShift, delay, n_checked, n_changed)) {
                            n_released += kUnitPages;
                            ++vma_now;
                        }
                    }
                    if (counting && states_->get(i) == PageState::COMPRESSED_SHADOW)
                        shadow_left += compressed_[i].alloc_size;
                    continue;
                }

                if (states_->get(i) != PageState::COMPRESSED_SHADOW) continue;
                const int64_t shadow_sz = compressed_[i].alloc_size;
                shadow_left += shadow_sz;
                if (count_only) continue;
                uint32_t age = nominal_clock_ - shadow_tick_[i];
                if (age < static_cast<uint32_t>(delay)) continue;

                if (!locks_->tryLock(i)) continue;
                if (states_->get(i) != PageState::COMPRESSED_SHADOW) {
                    locks_->unlock(i);
                    continue;
                }
                // Held since it was compressed: whoever holds it is about
                // to take the copy away (hintRestore), so no frame is
                // dropped for it to bring back.
                if (hold_on_.load(std::memory_order_relaxed) && held(i)) [[unlikely]] {
                    locks_->unlock(i);
                    continue;
                }

                // Set PROT_READ to catch any concurrent writes during
                // verification. A write between now and PROT_NONE would
                // fault through the handler (COMPRESSED_SHADOW case),
                // which discards the blob and restores ACTIVE. This
                // closes the verify-to-reclaim race window.
                void* page_addr = vm_->pageAddress(i);
                if (!page_addr) {
                    shadow_left -= shadow_sz;
                    states_->set(i, PageState::EMPTY);
                    locks_->unlock(i);
                    continue;
                }
                // Arm PROT_READ for a contiguous run of eligible pages in one
                // call rather than one per page. Measured: this was the last
                // per-page mprotect in this path, 254,803 calls of 4096 bytes
                // over a 1 GiB cold set, once the reclaim tail was coalesced.
                //
                // The look-ahead does NOT take the other pages' locks. Arming
                // is a tightening of protection that the per-page code already
                // has to tolerate racing with: each page re-checks its state
                // under its own lock right below, and a write that lands first
                // simply faults, and the handler drops the blob, sets ACTIVE
                // and restores PROT_RW — after which this loop skips the page.
                // A page armed but not reached (the chunk ends, the VMA budget
                // trips) is left PROT_READ, which costs one spurious fault and
                // is self-healing for the same reason.
                if (i >= armed_hi) {
                    size_t n = 1;
                    size_t j = i + 1;
                    const size_t chunk_end = page_base + kChunkSize;
                    uintptr_t expect = reinterpret_cast<uintptr_t>(page_addr) + kPageSize;
                    while (n < kReclaimCoalesceMax && j < end && j < chunk_end) {
                        if (states_->get(j) != PageState::COMPRESSED_SHADOW) break;
                        if (nominal_clock_ - shadow_tick_[j] < static_cast<uint32_t>(delay)) break;
                        if (unitWhole(j)) break;
                        void* aj = vm_->pageAddress(j);
                        if (!aj || reinterpret_cast<uintptr_t>(aj) != expect) break;
                        expect = reinterpret_cast<uintptr_t>(aj) + kPageSize;
                        ++n;
                        ++j;
                    }
                    bool armed;
                    {
                        SyscallTimer t(pc_.sc_p4_us);
                        armed = vm::protectPages(page_addr, n * kPageSize, true, false);  // PROT_READ
                    }
                    if (!armed) {
                        // The kernel refused (vm.max_map_count). Unarmed,
                        // a write during the compare below would not be
                        // seen, and a page that is PROT_NONE could not be
                        // read for it at all. The page stays in shadow, as
                        // it is, and this pass reclaims nothing more.
                        ++n_vma_stop;
                        vma_refused = true;
                        syncVmaEstimate(/*force=*/true);
                        locks_->unlock(i);
                        continue;
                    }
                    armed_hi = i + n;
                    // The pages ahead were armed without their locks. One
                    // that a waiter has pinned and taken out of shadow in
                    // between is made writable again (pinWaitPage).
                    if (n > 1 && hold_on_.load(std::memory_order_relaxed)) {
                        for (size_t q = i + 1; q < i + n; ++q) {
                            if (!keptWritable(q)) continue;
                            locks_->lock(q);
                            if (states_->get(q) == PageState::ACTIVE)
                                if (void* aq = vm_->pageAddress(q)) (void)makeResidentPageWritable(q, aq);
                            locks_->unlock(q);
                        }
                    }
                }

                // If the state was changed by a concurrent fault handler
                // (write came in right as we set PROT_READ), abort.
                if (states_->get(i) != PageState::COMPRESSED_SHADOW) {
                    vm::protectPages(page_addr, kPageSize, true, true);
                    locks_->unlock(i);
                    continue;
                }

                // Verify page content matches the compressed blob.
                ++n_checked;
                int slot = acquireFaultSlot();
                if (slot < 0) {
                    vm::protectPages(page_addr, kPageSize, true, true);
                    locks_->unlock(i);
                    continue;
                }

                CompressAlgo algo = compressed_[i].algorithm();
                uint8_t sc = lookupSizeClass(i);
                engine_->decompressWithDCtx(
                    slotDCtx(slot),
                    compressed_[i].data, fault_slots_[slot].buf,
                    compressed_[i].compressedSize(), kPageSize,
                    algo, sc);

                bool content_matches = shadowMatchesBlob(page_addr, fault_slots_[slot].buf);
                releaseFaultSlot(slot);

                if (!content_matches) {
                    ++n_changed;
                    shadow_left -= compressed_[i].alloc_size;
                    // Page was modified before we set PROT_READ — discard
                    releaseBlob(i);
                    compressed_[i] = {};
                    shadow_tick_[i] = 0;
                    if (page_tier_) page_tier_[i] = kTierNone;
                    cold_count_[i] = 0;
                    compress_fail_count_[i] = 0;  // contents changed
                    vm::protectPages(page_addr, kPageSize, true, true);
                    pstats::onExit(i, pstats::kShadowDiscard);
                    states_->set(i, PageState::ACTIVE);
                    locks_->unlock(i);
                    continue;
                }

                // Content verified under PROT_READ — any write between
                // the memcmp and now would have faulted (handler discards
                // blob and sets ACTIVE). Safe to reclaim.
                // Join the coalescing run instead of issuing this page's
                // syscalls now. The lock stays held until the flush, which is
                // what lets one syscall cover the whole range; state and
                // shadow_tick are set there too, so a fault on any page of the
                // run still sees COMPRESSED_SHADOW and blocks on the lock,
                // exactly as it did when the work was per page.
                {
                    const uintptr_t uaddr = reinterpret_cast<uintptr_t>(page_addr);
                    if (rrun_n > 0 && uaddr != rrun_expect) flushReclaimRun();
                    rrun[rrun_n++] = i;
                    rrun_expect = uaddr + kPageSize;
                    if (rrun_n == kReclaimCoalesceMax) flushReclaimRun();
                }
                // The VMA charge and the resync now happen in
                // flushReclaimRun(): one PROT_NONE split per run, not per page.
            }
        }
        // Any partial run still holds its pages' locks: flush before returning.
        flushReclaimRun();
        if (counting && shadow_left > 0) shadow_out_.fetch_add(shadow_left, std::memory_order_relaxed);
        pcAdd(pc_.rc_checked, n_checked);
        pcAdd(pc_.rc_released, n_released);
        pcAdd(pc_.rc_changed, n_changed);
        pcAdd(pc_.rc_vma_stop, n_vma_stop);
    }

    // SMASH_P2_CHUNK (default on): phase 2 batches its mprotects (compressPage).
    static bool p2ChunkEnabled() {
        static const bool on = []{
            const char* v = std::getenv("SMASH_P2_CHUNK");
            return !v || v[0] != '0';
        }();
        return on;
    }

    // ── Soft-dirty access tracking (Linux only) ───────────────────────────
    //
    // Replaces Phase 3 mprotect-based write monitoring. Pros:
    //  - Kernel sets the soft-dirty PTE bit on every write at no fault cost.
    //  - No VMA fragmentation (mprotect creates one VMA boundary per page;
    //    soft-dirty has no VMA cost). Critical for big workloads that
    //    otherwise hit /proc/sys/vm/max_map_count = 65530.
    //  - One syscall per tick to clear, vs N mprotect calls.
    //
    // Cost:
    //  - Bulk /proc/self/pagemap read at tick start: 8 bytes per page in
    //    our region. For 1M pages that's an 8 MiB sequential read; the
    //    kernel can stream this from the page-table walk fast.
    //  - One write to /proc/self/clear_refs at tick end. The kernel
    //    soft-clears all anonymous PTEs in the process; not just ours.
    //    Side effect: a brief PTE-zap stall, similar in magnitude to the
    //    mprotect-storm we're replacing but bounded to a single syscall.
    //
    // Default ON on Linux. Disabled by `SMASH_SOFTDIRTY=0` for the
    // crossover cases (very sparse writes on small heaps where the
    // pagemap-read fixed cost dominates) or for sandboxes where
    // /proc/self/pagemap isn't openable. Microbenchmark
    // (bench/bench_softdirty_vs_protread.cpp): soft-dirty wins 2-11x
    // on workloads with >0.5% write density, and entirely avoids the
    // VMA-explosion hazard (vm.max_map_count=65530) that the per-page
    // mprotect-on-fault path produces.
    static bool isSoftDirtyEnabled() {
        static const int on = []{
            const char* v = std::getenv("SMASH_SOFTDIRTY");
            // Default: enabled on Linux, opt-out via SMASH_SOFTDIRTY=0.
#ifdef __linux__
            if (!v) return 1;
            return (v[0] == '0') ? 0 : 1;
#else
            (void)v;
            return 0;
#endif
        }();
        return on != 0;
    }

    // Open the soft-dirty fds lazily once. Returns false if the kernel
    // doesn't have soft-dirty support (e.g. not Linux, or pagemap denied).
    bool ensureSoftDirtyFds() {
#ifdef __linux__
        if (clear_refs_fd_ < 0) {
            clear_refs_fd_ = open("/proc/self/clear_refs", O_WRONLY | O_CLOEXEC);
            if (clear_refs_fd_ < 0) return false;
        }
        return ensurePagemapFd();
#else
        return false;
#endif
    }

    // /proc/self/pagemap alone: what the idle-bitmap paths need (PFNs).
    // Not clear_refs, which only soft-dirty writes: a process made
    // non-dumpable by a file capability (setcap) has root-owned /proc/self
    // files, and clear_refs then cannot be opened even when pagemap can.
    bool ensurePagemapFd() {
#ifdef __linux__
        if (pagemap_fd_ < 0) pagemap_fd_ = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
        return pagemap_fd_ >= 0;
#else
        return false;
#endif
    }

    // Does soft-dirty WORK? Opening /proc/self/{clear_refs,pagemap} proves
    // nothing: a kernel built without CONFIG_MEM_SOFT_DIRTY — every arm64
    // kernel — accepts the "4" clear as a no-op and reports bit 55 as 0
    // forever. smash then saw every page as never written, skipped Phase 3
    // (soft-dirty replaces it), and paid a whole-process page-table walk each
    // tick for nothing. So: write a scratch page, clear, the bit must read 0;
    // write again, it must read 1.
    // SMASH_WRITE_TRACK_SIMULATE_OLD_KERNEL=1 (tests): report soft-dirty and
    // async userfaultfd write-protect as missing, as on an arm64 kernel older
    // than 6.7, so auto-selection's fallback can be exercised on any host.
    static bool simulateOldKernel() {
        static const bool on = [] {
            const char* v = std::getenv("SMASH_WRITE_TRACK_SIMULATE_OLD_KERNEL");
            return v && v[0] == '1';
        }();
        return on;
    }

    bool softDirtyWorks() {
#ifdef __linux__
        if (simulateOldKernel()) return false;
        if (!ensureSoftDirtyFds()) return false;
        const size_t ps = runtimePageSize();
        void* m = reinterpret_cast<void*>(mapSyscall(SYS_mmap, nullptr, ps,
            PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        if (m == MAP_FAILED) return false;
        auto bit = [&]() -> int {
            uint64_t e = 0;
            const off_t off = static_cast<off_t>(reinterpret_cast<uintptr_t>(m) / ps * sizeof(e));
            if (pread(pagemap_fd_, &e, sizeof(e), off) != (ssize_t)sizeof(e)) return -1;
            return static_cast<int>((e >> 55) & 1);
        };
        volatile char* p = static_cast<volatile char*>(m);
        p[0] = 1;
        clearSoftDirty();
        sd_seed_present_ = true;   // the bits of everything written so far are gone
        const int after_clear = bit();
        p[0] = 2;
        const int after_write = bit();
        mapSyscall(SYS_munmap, m, ps);
        return after_clear == 0 && after_write == 1;
#else
        return false;
#endif
    }

#ifdef __linux__
    static bool uffdRegisterWp(int fd, void* addr, size_t len) {
        uffdio_register r{};
        r.range.start = reinterpret_cast<uintptr_t>(addr);
        r.range.len = len;
        r.mode = UFFDIO_REGISTER_MODE_WP;
        return syscall(SYS_ioctl, fd, UFFDIO_REGISTER, &r) == 0;
    }

    // vm::g_after_remap_track_hook: a MAP_FIXED remap dropped the range's
    // registration; restore it. Async-signal-safe (one ioctl).
    static void uffdReregisterAfterRemap(void* addr, size_t size) {
        const int fd = s_uffd_fd_.load(std::memory_order_acquire);
        if (fd >= 0) (void)uffdRegisterWp(fd, addr, size);
    }

    // One PAGEMAP_SCAN pass over [start, end): calls on_written(addr) for
    // every written page and, with rearm, write-protects them again in the
    // same call — the userfaultfd equivalent of reading pagemap bit 55 and
    // then writing "4" to clear_refs. Returns false if the ioctl fails.
    template <typename F>
    bool uffdScan(uintptr_t start, uintptr_t end, bool rearm, F&& on_written) {
        uffd::PageRegion regs[256];
        uffd::PmScanArg a{};
        a.size = sizeof(a);
        a.flags = rearm ? uffd::kScanWpMatching : 0;
        a.start = start;
        a.end = end;
        a.vec = reinterpret_cast<uintptr_t>(regs);
        a.vec_len = sizeof(regs) / sizeof(regs[0]);
        a.category_mask = uffd::kPageIsWritten;
        a.return_mask = uffd::kPageIsWritten;
        while (a.start < a.end) {
            const long n = syscall(SYS_ioctl, pagemap_fd_, uffd::kPagemapScan, &a);
            if (n < 0) return false;
            for (long k = 0; k < n; ++k)
                for (uintptr_t x = regs[k].start; x < regs[k].end; x += kPageSize)
                    on_written(x);
            if (a.walk_end <= a.start || a.walk_end >= a.end) break;
            a.start = a.walk_end;
        }
        return true;
    }

    // Set up async userfaultfd write-protect tracking over the whole arena.
    // Needs Linux 6.7 (UFFD_FEATURE_WP_ASYNC, PAGEMAP_SCAN). UFFD_USER_MODE_ONLY
    // is what an unprivileged process may open when
    // vm.unprivileged_userfaultfd=0 (the usual default); async write-protect
    // is resolved in the kernel either way, with no signal. A scratch page is
    // checked end to end before the arena is trusted to it.
    bool setupUffd() {
        if (simulateOldKernel()) return false;
        if (!vm_ || vm_->contigPages() == 0 || !ensureSoftDirtyFds()) return false;
        int fd = static_cast<int>(syscall(__NR_userfaultfd,
                                          O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY));
        if (fd < 0) fd = static_cast<int>(syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK));
        if (fd < 0) return false;
        uffdio_api api{};
        api.api = UFFD_API;
        api.features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED;
        if (syscall(SYS_ioctl, fd, UFFDIO_API, &api) != 0) { close(fd); return false; }

        const size_t ps = runtimePageSize();
        void* m = reinterpret_cast<void*>(mapSyscall(SYS_mmap, nullptr, ps,
            PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        bool ok = m != MAP_FAILED && uffdRegisterWp(fd, m, ps);
        if (ok) {
            const auto lo = reinterpret_cast<uintptr_t>(m), hi = lo + ps;
            int seen = 0;
            auto count = [&](uintptr_t) { ++seen; };
            ok = uffdScan(lo, hi, true, count);                    // arm
            seen = 0;
            ok = ok && uffdScan(lo, hi, false, count) && seen == 0;  // clean
            static_cast<volatile char*>(m)[0] = 1;
            ok = ok && uffdScan(lo, hi, false, count) && seen == 1;  // write seen
        }
        if (m != MAP_FAILED) mapSyscall(SYS_munmap, m, ps);
        if (!ok || !uffdRegisterWp(fd, vm_->base(), vm_->contigPages() * kPageSize)) {
            close(fd);
            return false;
        }
        s_uffd_fd_.store(fd, std::memory_order_release);
        vm::g_after_remap_track_hook = &uffdReregisterAfterRemap;
        return true;
    }
#endif

    // Read and re-arm the userfaultfd write bits for the arena pages in
    // [start, end) into accessed_. External pages are the application's own
    // mappings and are not registered, so they get no write signal here.
    void readUffdWritten(size_t start, size_t end) {
#ifdef __linux__
        if (!vm_ || pagemap_fd_ < 0) return;
        if (end > vm_->contigPages()) end = vm_->contigPages();
        if (start >= end) return;
        const auto base = reinterpret_cast<uintptr_t>(vm_->base());
        (void)uffdScan(base + start * kPageSize, base + end * kPageSize, true,
                       [&](uintptr_t x) {
                           accessed_[(x - base) / kPageSize].store(true, std::memory_order_relaxed);
                       });
#else
        (void)start; (void)end;
#endif
    }

    WriteTracker selectWriteTracker() {
#ifdef __linux__
        // SMASH_WRITE_TRACK=idle: the page_idle bitmap is the only access
        // signal, for reads and writes alike, and nothing is ever protected
        // to watch a page. Asked for explicitly, so it is checked before
        // SMASH_SOFTDIRTY=0, which it replaces; when it cannot work,
        // probeIdleTracker() says why and page protection takes over.
        if (const char* t = std::getenv("SMASH_WRITE_TRACK"); t && std::strcmp(t, "idle") == 0)
            return probeIdleTracker() ? WriteTracker::kIdle : WriteTracker::kProtRead;
        // SMASH_WRITE_TRACK=yt: the same, with the youngtrace module as the
        // source (probeYtTracker() says why when it cannot be used).
        if (const char* t = std::getenv("SMASH_WRITE_TRACK"); t && std::strcmp(t, "yt") == 0)
            return probeYtTracker() ? WriteTracker::kYt : WriteTracker::kProtRead;
        // SMASH_SOFTDIRTY=0, and /proc being unavailable, keep their old
        // meaning: Phase 3 PROT_READ monitoring.
        if (!isSoftDirtyEnabled() || !ensureSoftDirtyFds()) return WriteTracker::kProtRead;
        // SMASH_WRITE_TRACK=auto|softdirty|uffd|none (default auto: the first
        // of soft-dirty, userfaultfd that actually works).
        const char* v = std::getenv("SMASH_WRITE_TRACK");
        const bool any = !v || std::strcmp(v, "auto") == 0;
        if (v && std::strcmp(v, "none") == 0) return WriteTracker::kNone;
        if ((any || std::strcmp(v, "softdirty") == 0) && softDirtyWorks())
            return WriteTracker::kSoftDirty;
        if ((any || std::strcmp(v, "uffd") == 0) && setupUffd())
            return WriteTracker::kUffd;
        // No write signal at all, and nothing said so: on a 6.6 arm64 kernel
        // this left 103 of 144 GiB of an application's arena uncompressed
        // while every smash stat looked healthy. SMASH_WRITE_TRACK=none (an
        // explicit choice) stays quiet.
        static const char kWarn[] =
            "[smash WARN] no write tracking on this kernel: soft-dirty is not available "
            "(arm64 has none) and asynchronous userfaultfd write-protect needs Linux 6.7+. "
            "Hot and cold pages look alike, so cold memory is found only by compressing it "
            "and re-checking its contents, and much of the heap may stay uncompressed. "
            "SMASH_SOFTDIRTY=0 selects page-protection write tracking (more CPU, works "
            "everywhere); SMASH_WRITE_TRACK=none keeps this mode without the warning.\n";
        (void)!::write(2, kWarn, sizeof(kWarn) - 1);
        return WriteTracker::kNone;
#else
        return WriteTracker::kProtRead;
#endif
    }

    WriteTracker writeTracker() {
        if (write_tracker_ == WriteTracker::kUnprobed) {
            write_tracker_ = selectWriteTracker();
            // Observe mode with no write signal: every page would look cold
            // and none would ever fault back. A run finds its writes by the
            // faults on what it compressed; a dry run has to watch.
            if (observe_ && write_tracker_ == WriteTracker::kNone) {
                write_tracker_ = WriteTracker::kProtRead;
                static const char kMsg[] = "[smash observe] no write tracking without page protection here: "
                                           "pages are watched PROT_READ (a fault per first write)\n";
                (void)!::write(2, kMsg, sizeof(kMsg) - 1);
            }
        }
        return write_tracker_;
    }

    static const char* writeTrackerName(WriteTracker t) {
        switch (t) {
            case WriteTracker::kSoftDirty: return "softdirty";
            case WriteTracker::kUffd:      return "uffd";
            case WriteTracker::kNone:      return "none";
            case WriteTracker::kProtRead:  return "protread";
            case WriteTracker::kIdle:      return "idle";
            case WriteTracker::kYt:        return "yt";
            default:                       return "unprobed";
        }
    }

    // Probe for usable idle-page read tracking. Requires (1) the sysfs bitmap
    // openable O_RDWR (kernel built with CONFIG_IDLE_PAGE_TRACKING + root), and
    // (2) /proc/self/pagemap exposing a real PFN (non-zero) for a resident page
    // — redacted to 0 without CAP_SYS_ADMIN. Cached: idle_read_ok_ in {0,1}.
    // SMASH_IDLE_READ_TRACK: unset/AUTO ⇒ use iff probe passes; 0 ⇒ force off;
    // 1 ⇒ force on (still requires probe; warns to stderr if it can't).
    static int idleReadTrackMode() {
        static const int mode = []{
            const char* v = std::getenv("SMASH_IDLE_READ_TRACK");
            if (!v) return 0;                  // AUTO
            if (v[0] == '0') return -1;        // force off
            return 1;                          // force on
        }();
        return mode;
    }
#ifdef __linux__
    // ── smash-idled client (from upstream #100) ──────────────────────────
    // An unprivileged process cannot use the idle bitmap. A root daemon
    // (tools/smash_idled.cpp, include/smash/idled_protocol.h) serves it over
    // a socket: arms are queued as Phase 2 makes them and sent kArmQ at a
    // time (Phase 2 can run for over a second, and an arm sent late shortens
    // the window a read has to show up in), and the pages armed are asked
    // about in batches before Phase 1 (idle_hit_). Only the pages armed are
    // asked about, found from the live bitmap; upstream walks every
    // committed page's state each tick.
    //
    // The daemon cannot say that a mark did not take (a page not on the LRU
    // yet): it answers "accessed", the page counts as read once and is armed
    // again later. The local path falls back to PROT_NONE there.
    bool idled_ = false, idled_tried_ = false;
    int idled_fd_ = -1;
    pid_t idled_pid_ = 0;
    size_t idled_npages_ = 0;
    uint8_t* idle_hit_ = nullptr;      // 1 = accessed since armed, or unknown
    uint32_t* idled_buf_ = nullptr;
    uint8_t* idled_out_ = nullptr;
    std::atomic<uint64_t> idled_arms_sent_{0}, idled_queried_{0};
    static constexpr uint32_t kArmQ = 512;
    pthread_mutex_t idled_mu_ = PTHREAD_MUTEX_INITIALIZER;
    uint32_t idled_armq_[kArmQ];
    uint32_t idled_armn_ = 0;

    bool idledSend(uint32_t op, uint32_t n, uint32_t* buf) {
        using namespace smash::idled;
        Req q{kMagic, op, n, 0};
        struct iovec iov[2] = {{&q, sizeof(q)}, {buf, n * sizeof(uint32_t)}};
        struct msghdr mh{};
        mh.msg_iov = iov;
        mh.msg_iovlen = n ? 2 : 1;
        size_t want = sizeof(q) + n * sizeof(uint32_t);
        while (want) {  // sendmsg may be partial on a stream socket
            ssize_t r = sendmsg(idled_fd_, &mh, MSG_NOSIGNAL);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) return false;
            want -= static_cast<size_t>(r);
            size_t adv = static_cast<size_t>(r);
            while (adv && mh.msg_iovlen) {
                if (adv >= mh.msg_iov[0].iov_len) {
                    adv -= mh.msg_iov[0].iov_len;
                    ++mh.msg_iov;
                    --mh.msg_iovlen;
                } else {
                    mh.msg_iov[0].iov_base = static_cast<char*>(mh.msg_iov[0].iov_base) + adv;
                    mh.msg_iov[0].iov_len -= adv;
                    adv = 0;
                }
            }
        }
        return true;
    }
    bool idledRecv(void* p, size_t n) {
        auto* c = static_cast<char*>(p);
        while (n) {
            ssize_t r = recv(idled_fd_, c, n, 0);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) return false;
            c += r;
            n -= static_cast<size_t>(r);
        }
        return true;
    }
    // The daemon is gone or misbehaves: no read signal for the rest of the
    // process's life (what an unprivileged process has without a daemon);
    // never retried. Pages armed through it are disarmed by Phase 1.
    void idledDrop() {
        fdguard::closeOwn(idled_fd_);
        idled_ = false;
        if (debug_enabled_) {
            const char m[] = "[smash] smash-idled connection lost; read tracking through it is off\n";
            (void)!::write(2, m, sizeof(m) - 1);
        }
    }
    bool idledLive() {
        if (!idled_) return false;
        if (getpid() != idled_pid_) {  // a fork child the atfork handler did not see
            idled_fd_ = -1;
            idled_ = false;
            return false;
        }
        return true;
    }
    // The probe for read tracking, made where the process cannot yet have
    // put itself under a system call filter: in start() (the library's
    // constructor, before main) and, where it has to be made again, in the
    // fork child's handler (inside fork(), before the child's own code).
    // Never from a tick (from upstream #176): the daemon's half is socket()
    // and connect(), and a sandbox that kills on socket() killed the
    // process at the compressor's first tick (Firefox's utility process;
    // test_seccomp_socket_*). The files ensureIdleReadFds() opens are
    // opened here too, so that a root process finds its tracking before a
    // filter can deny the open.
    void idledProbeEarly() {
        if (idled_tried_) return;
        idled_tried_ = true;
        if (ensureIdleReadFds()) return;
        idledConnect();
    }
    void idledConnect() {
        using namespace smash::idled;
        idled_tried_ = true;
        if (kPageSize != 4096) return;        // the protocol's page index is 4 KiB
        if (idleReadTrackMode() == -1) return;
        const char* path = std::getenv("SMASH_IDLED_SOCK");
        if (!path || !*path) path = kDefaultSock;
        const size_t np = vm_->contigPages();
        if (np == 0 || np > kMaxPages) return;
        struct sockaddr_un sa{};
        sa.sun_family = AF_UNIX;
        if (std::strlen(path) >= sizeof(sa.sun_path)) return;
        std::strcpy(sa.sun_path, path);
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return;
        struct timeval tv{2, 0};  // a stuck daemon must not stall the tick for long
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0) { close(fd); return; }
        Req q{kMagic, kOpRegister, 0, 0};
        uint64_t a[2] = {reinterpret_cast<uintptr_t>(vm_->base()), np};
        Resp r{};
        if (send(fd, &q, sizeof(q), MSG_NOSIGNAL) != static_cast<ssize_t>(sizeof(q)) ||
            send(fd, a, sizeof(a), MSG_NOSIGNAL) != static_cast<ssize_t>(sizeof(a))) {
            close(fd);
            return;
        }
        idled_fd_ = fd;
        if (!idledRecv(&r, sizeof(r)) || r.status != 0) {
            fdguard::closeOwn(idled_fd_);
            if (r.status == -EPERM && debug_enabled_) {
                const char m[] = "[smash] smash-idled refused this process (not its launcher's descendant); no read tracking through it\n";
                (void)!::write(2, m, sizeof(m) - 1);
            }
            return;
        }
        if (!idle_hit_) idle_hit_ = bootstrapArray<uint8_t>(np, "idle_hit");
        if (!idled_buf_) idled_buf_ = bootstrapArray<uint32_t>(kMaxBatch, "idled_buf");
        if (!idled_out_) idled_out_ = bootstrapArray<uint8_t>(kMaxBatch, "idled_out");
        if (!idle_armed_) idle_armed_ = bootstrapArray<uint8_t>(vm_->totalPages(), "idle_armed");
        if (!idle_hit_ || !idled_buf_ || !idled_out_ || !idle_armed_) {
            fdguard::closeOwn(idled_fd_);
            return;
        }
        idled_npages_ = np;
        idled_pid_ = getpid();
        idled_ = true;
        if (debug_enabled_) {
            const char m[] = "[smash] read tracking through smash-idled\n";
            (void)!::write(2, m, sizeof(m) - 1);
        }
    }
    // Caller holds idled_mu_.
    void idledArmSendLocked() {
        const uint32_t n = idled_armn_;
        idled_armn_ = 0;
        if (!n || !idled_ || idled_fd_ < 0) return;
        smash::idled::Resp r{};
        if (!idledSend(smash::idled::kOpArm, n, idled_armq_) || !idledRecv(&r, sizeof(r))) {
            idledDrop();
            return;
        }
        idled_arms_sent_.fetch_add(n, std::memory_order_relaxed);
    }
    // Phase 2, any worker: queue an arm for page i (i < idled_npages_).
    void idledArm(size_t i) {
        pthread_mutex_lock(&idled_mu_);
        idled_armq_[idled_armn_++] = static_cast<uint32_t>(i);
        if (idled_armn_ == kArmQ) idledArmSendLocked();
        pthread_mutex_unlock(&idled_mu_);
    }
    // After Phase 2 (coordinator): send the arms still queued.
    void idledFlushArms() {
        if (!idledLive()) return;
        pthread_mutex_lock(&idled_mu_);
        idledArmSendLocked();
        pthread_mutex_unlock(&idled_mu_);
    }
    bool idledQueryBatch(uint32_t n) {
        smash::idled::Resp r{};
        if (!idledSend(smash::idled::kOpQuery, n, idled_buf_) || !idledRecv(&r, sizeof(r)) ||
            r.status != 0 || r.n != n || !idledRecv(idled_out_, n)) {
            idledDrop();
            return false;
        }
        // 1 = accessed or not eligible (hot); 0 = idle; 2 = not present,
        // which the local path counts as not accessed too.
        for (uint32_t k = 0; k < n; ++k) idle_hit_[idled_buf_[k]] = idled_out_[k] == 1;
        idled_queried_.fetch_add(n, std::memory_order_relaxed);
        return true;
    }
    // Before Phase 1 (coordinator): the answer for every armed page.
    void idledQuery(size_t committed) {
        if (!idledLive()) return;
        const size_t end = committed < idled_npages_ ? committed : idled_npages_;
        const auto* words = states_->liveWords();
        uint32_t n = 0;
        for (size_t w = 0; w < (end + 63) / 64 && idled_; ++w) {
            uint64_t bits = words[w].load(std::memory_order_relaxed);
            while (bits && idled_) {
                const size_t i = w * 64 + static_cast<size_t>(__builtin_ctzll(bits));
                bits &= bits - 1;
                if (i >= end || !idle_armed_[i]) continue;
                idle_hit_[i] = 1;   // unknown until answered
                idled_buf_[n++] = static_cast<uint32_t>(i);
                if (n == smash::idled::kMaxBatch) {
                    idledQueryBatch(n);
                    n = 0;
                }
            }
        }
        if (n && idled_) idledQueryBatch(n);
    }
    // A read signal other than faults is to be had: the local bitmap or the
    // daemon.
    bool haveIdleBit() const { return (idle_read_ok_ == 1 || idled_) && idle_armed_; }
#else
    void idledFlushArms() {}
    bool haveIdleBit() const { return false; }
#endif

    bool ensureIdleReadFds() {
#ifdef __linux__
        if (idle_read_ok_ >= 0) return idle_read_ok_ == 1;
        idle_read_ok_ = 0;  // assume unavailable until proven otherwise

        const int mode = idleReadTrackMode();
        if (mode == -1) return false;
        if (!ensurePagemapFd()) return false;  // need pagemap for PFNs

        // (2) Can we read a real PFN? Probe a page that is certainly present,
        // a stack byte just written: only then does a PFN of 0 mean the
        // kernel redacted it. The arena's page 0 (probed until upstream #100)
        // read as "redacted" whenever it had not been touched yet or had
        // already been dropped, and that switched read tracking off for the
        // life of the process, root or not.
        {
            volatile char probe = 1;
            probe = probe + 1;
            uint64_t off = (reinterpret_cast<uintptr_t>(&probe) / kPageSize) * sizeof(uint64_t);
            uint64_t e = 0;
            if (pread(pagemap_fd_, &e, sizeof(e), off) != (ssize_t)sizeof(e)) return false;
            const bool present = (e >> 63) & 1;
            const uint64_t pfn = e & ((1ULL << 55) - 1);
            if (present && pfn == 0) {
                if (mode == 1) {
                    const char m[] = "[smash] SMASH_IDLE_READ_TRACK=1 but PFN redacted (need CAP_SYS_ADMIN); falling back\n";
                    (void)!::write(2, m, sizeof(m) - 1);
                }
                return false;
            }
        }
        // (1) Open the idle bitmap O_RDWR (the tracker's probe may have).
        if (page_idle_fd_ < 0) page_idle_fd_ = open("/sys/kernel/mm/page_idle/bitmap", O_RDWR | O_CLOEXEC);
        if (page_idle_fd_ < 0) {
            if (mode == 1) {
                const char m[] = "[smash] SMASH_IDLE_READ_TRACK=1 but /sys/kernel/mm/page_idle/bitmap unavailable; falling back\n";
                (void)!::write(2, m, sizeof(m) - 1);
            }
            return false;
        }
        if (!idle_armed_ && vm_)
            idle_armed_ = bootstrapArray<uint8_t>(vm_->totalPages(), "idle_armed");
        if (!idle_armed_) {  // no per-page arm state → cannot use the bit safely
            fdguard::closeOwn(page_idle_fd_);
            return false;
        }
        // A page of a large folio answers through the folio's head frame
        // (idlePfnForPage). Only where the arena can hold one; where the
        // flags cannot be read such a page's mark does not take and it is
        // armed PROT_NONE, as every page of a huge page was before.
        if (kpageflags_fd_ < 0 && arenaMayHoldLargeFolios())
            kpageflags_fd_ = open("/proc/kpageflags", O_RDONLY | O_CLOEXEC);
        idle_read_ok_ = 1;
        return true;
#else
        return false;
#endif
    }

#ifdef __linux__
    // Read the PFN for a smash page index from pagemap (0 if absent/redacted).
    uint64_t pfnForPage(size_t page_idx) {
        if (pagemap_fd_ < 0 || !vm_) return 0;
        void* pa = vm_->pageAddress(page_idx);
        if (!pa) return 0;
        uint64_t off = (reinterpret_cast<uintptr_t>(pa) / kPageSize) * sizeof(uint64_t);
        uint64_t e = 0;
        if (pread(pagemap_fd_, &e, sizeof(e), off) != (ssize_t)sizeof(e)) return 0;
        if (!((e >> 63) & 1)) return 0;  // not present
        return e & ((1ULL << 55) - 1);
    }

    // The frame whose idle bit answers for a page in the read check: the
    // page's own, or the head of its large folio (from upstream #133). The
    // bitmap keeps one bit per folio, at the head: a mark on a tail is
    // ignored and a tail always reads "not idle". Here that was caught (the
    // mark is read back before it is trusted) and the page armed PROT_NONE
    // instead, 4 KiB of a huge page at a time; in observe mode, which
    // protects nothing, such a page had no read signal at all. Through the
    // head, one read anywhere in the folio is a read of every armed page in
    // it, which is how the kernel keeps it and how SMASH_WRITE_TRACK=idle
    // takes a large folio. Arming a second page of a folio sets the bit
    // again: a read between the first page's last check and that arm, less
    // than a tick, goes unseen for the first.
    uint64_t idlePfnForPage(size_t page_idx) {
        const uint64_t pfn = pfnForPage(page_idx);
        return pfn && kpageflags_fd_ >= 0 ? vm::folioHeadPfn(kpageflags_fd_, pfn) : pfn;
    }

    // Set the idle bit for a PFN (the bitmap is u64-per-64-PFN; bit = pfn%64).
    void markPageIdle(uint64_t pfn) {
        if (page_idle_fd_ < 0 || pfn == 0) return;
        uint64_t word_off = (pfn / 64) * sizeof(uint64_t);
        uint64_t word = 0;
        if (pread(page_idle_fd_, &word, sizeof(word), word_off) == (ssize_t)sizeof(word)) {
            word |= (1ULL << (pfn % 64));
        } else {
            word = (1ULL << (pfn % 64));
        }
        (void)!pwrite(page_idle_fd_, &word, sizeof(word), word_off);
    }

    // Test whether a PFN is still idle (true ⇒ NOT accessed since marked).
    bool isPageIdle(uint64_t pfn) {
        if (page_idle_fd_ < 0 || pfn == 0) return false;
        uint64_t word_off = (pfn / 64) * sizeof(uint64_t);
        uint64_t word = 0;
        if (pread(page_idle_fd_, &word, sizeof(word), word_off) != (ssize_t)sizeof(word))
            return false;
        return (word >> (pfn % 64)) & 1;
    }

    // ── SMASH_WRITE_TRACK=idle ────────────────────────────────────────────
    //
    // The page_idle bitmap as the whole access signal. Each scan reads, for
    // every resident ACTIVE page, whether the idle mark set at the previous
    // scan survived (the hardware accessed bit sets on a read or a write, and
    // the kernel clears the mark when it finds it), then marks the page again.
    // Nothing is mprotected to watch a page, so writes and reads cost the
    // application nothing until a page is compressed; a write that races
    // compression is caught the way it is with soft-dirty, by the snapshot
    // verify (FixAv). Needs real PFNs (CAP_SYS_ADMIN) and the bitmap
    // read-write.
    //
    // A page whose mark did not take (not on the LRU yet, the shared zero
    // page) reads "not idle" and counts as accessed: never compressed early,
    // at worst a scan late. A page of a large folio answers only through the
    // folio's head (the kernel's page_idle_get_folio returns nothing for a
    // tail), with every page table entry of the folio behind that one bit, so
    // every page of it is read and marked at the head (idleFolioHeads). The
    // arena keeps the host's THP setting; it used to be MADV_NOHUGEPAGE in this
    // mode, so an idle-tracked heap faulted 4 KiB at a time and ran on 4 KiB
    // TLB entries. On huge pages the scan is also 17x cheaper per page
    // (the x86 test VM, 1 GiB: 70 ns against 1.2 us): one bit answers for 512 pages.
    //
    // Cost, measured as root on an x86 VM (1 GiB of 4 KiB pages, bitmap words
    // coalesced into runs): pagemap 14 ns, mark 80 ns, read 81 ns per page;
    // in a running process, where a page's neighbours sit further apart in
    // physical memory, 380-440 ns. SMASH_IDLE_SCAN_TICKS=K (default 4) scans
    // each 16 MiB slice every K ticks, a 1/K share of the heap per tick, and
    // credits the K ticks' nominal time at once. Every scan also clears the
    // accessed bits, which the CPU then sets again on the next touch: K=1 cost
    // a 256 MiB read pass 9.7 ms instead of 5.4 (K=4), and 22.4 s of system
    // time instead of 13.6 over 150 s.
    static constexpr size_t kIdleSliceShift = 12;   // 4096 pages = 16 MiB
    static constexpr uint32_t kIdleScanMaxTicks = 64;
    static uint32_t idleScanTicks() {
        static const uint32_t k = [] {
            const char* v = std::getenv("SMASH_IDLE_SCAN_TICKS");
            const int x = v ? std::atoi(v) : 4;
            return static_cast<uint32_t>(x < 1 ? 1 : (x > static_cast<int>(kIdleScanMaxTicks)
                                                          ? static_cast<int>(kIdleScanMaxTicks) : x));
        }();
        return k;
    }
    // Trackers that scan an access bit (idle, yt) instead of protecting pages.
    bool scanTracker() const {
        return write_tracker_ == WriteTracker::kIdle || write_tracker_ == WriteTracker::kYt;
    }
    // yt's slices are as large as one request (yt_slice_shift_): every
    // request has a fixed cost in the module (~110 us at the default 8 MiB
    // before yt 992e189, most of it zeroing its whole output buffer; it
    // zeroes one word now), and at K > 1 the slices due in one tick are
    // never adjacent, so a slice is all one request covers. 64 MiB slices
    // made every request 64 MiB, a quarter of what the buffer holds: 16384
    // pages per request on the x86 VM, 26 ns per page at K=4 against 11 at
    // K=1, where due slices are adjacent.
    size_t sliceShift() const {
        return write_tracker_ == WriteTracker::kYt ? yt_slice_shift_ : kIdleSliceShift;
    }
    bool idleSliceDue(size_t page_idx) const {
        const uint32_t k = idleScanTicks();
        // SMASH_YT_WHOLE: the arena is one slice, scanned every K ticks.
        if (yt_whole_ && write_tracker_ == WriteTracker::kYt) return tick_counter_ % k == 0;
        return k == 1 || ((page_idx >> sliceShift()) + tick_counter_) % k == 0;
    }

    // One THP "enabled" file's choice ("always [madvise] never"): does it let
    // the arena have large folios? `madvised`: SMASH_THP=1 hinted the arena.
    // A per-size file's "inherit" means whatever the top-level file says.
    static bool thpEnabledAllows(const char* path, bool madvised, bool top) {
        const int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        char buf[64];
        const ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n <= 0) return false;
        buf[n] = '\0';
        const char* b = std::strchr(buf, '[');
        if (!b) return false;
        if (std::strncmp(b, "[always]", 8) == 0) return true;
        if (std::strncmp(b, "[madvise]", 9) == 0) return madvised;
        if (std::strncmp(b, "[inherit]", 9) == 0) return top;
        return false;
    }

    // Can this arena hold a folio of more than one page? Reading a large
    // folio's flags cost a scan of 4 KiB pages 45 % more (the x86 test VM: 0.85 to
    // 1.25 us per page), so a host that cannot have them does not pay it.
    // Asked once; a THP setting changed later only makes a page read accessed.
    static bool arenaMayHoldLargeFolios() {
        const char* hint = std::getenv("SMASH_THP");
        if (hint && hint[0] == '0') return false;   // the arena is MADV_NOHUGEPAGE
        const char* unit = std::getenv("SMASH_THP_UNIT");   // hints the arena too
        const bool madvised = (hint && hint[0] == '1') || (unit && unit[0] == '1');
        static constexpr const char* kTop = "/sys/kernel/mm/transparent_hugepage/enabled";
        const bool top = thpEnabledAllows(kTop, madvised, false);
        if (top) return true;
        // Per-size settings of multi-size THP (Linux 6.8 and later); 8 KiB..2 MiB.
        for (unsigned kb = 8; kb <= 2048; kb *= 2) {
            char path[96];
            smash::safe_snprintf(path, sizeof(path), "/sys/kernel/mm/transparent_hugepage/hugepages-%ukB/enabled", kb);
            if (thpEnabledAllows(path, madvised, top)) return true;
        }
        return false;
    }

    // SMASH_THP_UNIT=1 takes effect only where it can work; otherwise it says
    // why, once, and the compressor goes on page by page. Decided at the first
    // tick, once the tracker is known.
    void decideUnitMode() {
        unit_decided_ = true;
        if (!cfg_thp_unit_) return;
        const char* why = nullptr;
        if (observe_) why = "SMASH_MODE=observe projects page by page";
#ifdef __linux__
        size_t pmd = 0;
        if (const int fd = open("/sys/kernel/mm/transparent_hugepage/hpage_pmd_size", O_RDONLY | O_CLOEXEC);
            fd >= 0) {
            char b[32] = {};
            if (read(fd, b, sizeof(b) - 1) > 0) pmd = static_cast<size_t>(std::strtoull(b, nullptr, 10));
            close(fd);
        }
        if (why) {
        } else if (write_tracker_ != WriteTracker::kIdle)
            why = "it needs SMASH_WRITE_TRACK=idle (root and the page_idle bitmap)";
        else if (!isDeferredReclaimMode())
            why = "it needs deferred reclaim (SMASH_DEFERRED_RECLAIM, on by default)";
        else if (kpageflags_fd_ < 0)
            why = "the arena cannot have huge pages (SMASH_THP=0, or THP is off)";
        else if (pmd != kUnitBytes)
            why = "the kernel's huge page is not 2 MiB";
        else if (num_units_ == 0 || (reinterpret_cast<uintptr_t>(vm_->pageAddress(0)) & (kUnitBytes - 1)))
            why = "the arena is not 2 MiB-aligned";
#else
        why = "it needs Linux";
#endif
        if (!why) {
            unit_mode_ = true;
            return;
        }
        char buf[200];
        const int n = smash::safe_snprintf(buf, sizeof(buf), "[smash WARN] SMASH_THP_UNIT=1 ignored: %s\n", why);
        if (n > 0) (void)!::write(2, buf, static_cast<size_t>(n) < sizeof(buf) ? static_cast<size_t>(n)
                                                                                : sizeof(buf) - 1);
    }

    bool probeIdleTracker() {
        const char* why = nullptr;
        if (!ensurePagemapFd()) {
            why = "/proc/self/pagemap cannot be opened";
        } else {
            // A page of our own, written so it is resident: a PFN of 0 means
            // pagemap hides them (no CAP_SYS_ADMIN).
            uint64_t e = 0;
            void* scratch = ::mmap(nullptr, kPageSize, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (scratch != MAP_FAILED) {
                *static_cast<volatile char*>(scratch) = 1;
                const off_t off = static_cast<off_t>(reinterpret_cast<uintptr_t>(scratch) / kPageSize *
                                                     sizeof(uint64_t));
                if (pread(pagemap_fd_, &e, sizeof(e), off) != static_cast<ssize_t>(sizeof(e))) e = 0;
                ::munmap(scratch, kPageSize);
            }
            if ((e & ((1ULL << 55) - 1)) == 0) {
                why = "/proc/self/pagemap hides page frame numbers (needs CAP_SYS_ADMIN)";
            } else if (page_idle_fd_ < 0 &&
                       (page_idle_fd_ = open("/sys/kernel/mm/page_idle/bitmap", O_RDWR | O_CLOEXEC)) < 0) {
                why = "/sys/kernel/mm/page_idle/bitmap cannot be opened read-write (root-only by default; "
                      "needs CONFIG_IDLE_PAGE_TRACKING)";
            } else {
                // SMASH_KPAGEFLAGS: tests, to make this refusal happen as root.
                const char* kpf = std::getenv("SMASH_KPAGEFLAGS");
                fdguard::closeOwn(kpageflags_fd_);
                if (kpf || arenaMayHoldLargeFolios()) {
                    kpageflags_fd_ = open(kpf ? kpf : "/proc/kpageflags", O_RDONLY | O_CLOEXEC);
                    if (kpageflags_fd_ < 0) why = "/proc/kpageflags cannot be read";
                }
            }
        }
        if (!why) return true;
        char buf[400];
        const int n = smash::safe_snprintf(buf, sizeof(buf),
            "[smash WARN] SMASH_WRITE_TRACK=idle unavailable: %s; using page-protection "
            "tracking (protread)\n", why);
        if (n > 0) (void)!::write(2, buf, static_cast<size_t>(n) < sizeof(buf) ? static_cast<size_t>(n)
                                                                                : sizeof(buf) - 1);
        return false;
    }

    // The bitmap file this thread scans through. Each thread opens its own:
    // sysfs runs one read or write at a time per open file (kernfs
    // of->mutex), and on the 128-core arm64 box 8 workers sharing
    // page_idle_fd_ spent their scan spinning on it (mutex_spin_on_owner
    // under idleScan's pread/pwrite). Workers and node-group threads live
    // until exit, so the file is never closed. page_idle_fd_ if the open fails.
    int idleBitmapFd() const {
        static thread_local int fd = -1;
        if (fd < 0) {
            fd = open("/sys/kernel/mm/page_idle/bitmap", O_RDWR | O_CLOEXEC);
            fdguard::adoptNumber(fd);   // no variable that outlives the thread
        }
        return fd >= 0 ? fd : page_idle_fd_;
    }

    // Replace each page of a large folio by the folio's head. `ent` is sorted
    // by PFN and stays so: a folio is contiguous, so heads rise with their
    // pages. The flags come in one read per kWin PFNs, so a cold 2 MiB folio
    // costs a read and a heap of 4 KiB pages about as much as its pagemap
    // read did. A failed read leaves the PFNs alone, and a tail reads "not
    // idle": at worst a page is taken for accessed, never for idle.
    template <typename Ent> void idleFolioHeads(Ent* ent, size_t ne) {
        constexpr size_t kWin = 1024;
        constexpr uint64_t kHead = 1ULL << 15, kTail = 1ULL << 16;   // KPF_COMPOUND_*
        uint64_t flags[kWin];
        for (size_t r = 0; r < ne;) {
            const uint64_t lo = ent[r].pfn;
            size_t q = r + 1;
            while (q < ne && ent[q].pfn - lo < kWin) ++q;
            const uint64_t span = ent[q - 1].pfn - lo + 1;
            if (pread(kpageflags_fd_, flags, span * sizeof(uint64_t), static_cast<off_t>(lo * sizeof(uint64_t))) !=
                static_cast<ssize_t>(span * sizeof(uint64_t))) {
                r = q;
                continue;
            }
            uint64_t head = ~uint64_t{0};   // of the folio the walk is in
            if (flags[0] & kTail) {
                // The window opens inside a folio: its head is behind it, at
                // most a PMD's worth away.
                const uint64_t back = lo < kWin / 2 ? lo : kWin / 2;
                uint64_t before[kWin / 2];
                if (back && pread(kpageflags_fd_, before, back * sizeof(uint64_t),
                                  static_cast<off_t>((lo - back) * sizeof(uint64_t))) ==
                                static_cast<ssize_t>(back * sizeof(uint64_t))) {
                    for (uint64_t b = back; b-- > 0;) {
                        if (before[b] & kHead) { head = lo - back + b; break; }
                        if (!(before[b] & kTail)) break;
                    }
                }
            }
            size_t x = r;
            for (uint64_t p = lo; p < lo + span; ++p) {
                const uint64_t f = flags[p - lo];
                if (f & kHead) head = p;
                else if (!(f & kTail)) head = ~uint64_t{0};
                for (; x < q && ent[x].pfn == p; ++x)
                    if ((f & kTail) && head != ~uint64_t{0}) ent[x].pfn = head;
            }
            r = q;
        }
    }

    // Any page of [i, i + n) that is not EMPTY? The live bitmap has a bit per
    // page, kept on every state store.
    bool anyLivePages(size_t i, size_t n) const {
        const size_t last = (i + n - 1) >> kChunkBits;
        for (size_t c = i >> kChunkBits; c <= last && c < num_chunks_; ++c)
            if (live_chunks_[c].load(std::memory_order_relaxed)) return true;
        return false;
    }

    // Phase 1's scan of [start, end): sets accessed_ for every due, resident
    // ACTIVE page whose idle mark is gone, then marks them all idle again.
    // Batched: one pagemap read per kBatch pages, and one read and one write
    // per run of nearby bitmap words (PFNs of neighbouring pages are often
    // close). A failed bitmap read counts every page in the run as accessed.
    // Address space with nothing live costs no system call: freed pages stay
    // below the arena's high-water mark for good, and a scan of them cost the
    // pagemap read each.
    void idleScan(size_t start, size_t end) {
        constexpr size_t kBatch = 1024;
        constexpr uint64_t kRunMax = 256;    // words per bitmap read/write
        struct Ent { uint64_t pfn; uint32_t off; };
        uint64_t pm[kBatch];
        Ent ent[kBatch];
        uint64_t words[kRunMax];
        const uint64_t t0 = monoNs();
        const int bitmap_fd = idleBitmapFd();
        uint64_t calls = 0, pages = 0, nwords = 0, other = 0, pagemap_reads = 0;
        size_t i = start;
        while (i < end) {
            const size_t slice_end = std::min(end, ((i >> kIdleSliceShift) + 1) << kIdleSliceShift);
            if (!idleSliceDue(i)) { i = slice_end; continue; }
            const size_t n = std::min(kBatch, slice_end - i);
            if (!anyLivePages(i, n)) { i += n; continue; }
            void* base = vm_->pageAddress(i);
            const off_t off = static_cast<off_t>(reinterpret_cast<uintptr_t>(base) / kPageSize *
                                                 sizeof(uint64_t));
            ++calls;
            ++pagemap_reads;
            const ssize_t got = pread(pagemap_fd_, pm, n * sizeof(uint64_t), off);
            const size_t have = got > 0 ? static_cast<size_t>(got) / sizeof(uint64_t) : 0;
            size_t ne = 0;
            for (size_t k = 0; k < n; ++k) {
                const PageState st = states_->get(i + k);
                if (st != PageState::ACTIVE && st != PageState::ACTIVE_MONITORING) continue;
                if (k >= have) {                       // pagemap failed: assume accessed
                    accessed_[i + k].store(true, std::memory_order_relaxed);
                    continue;
                }
                const uint64_t e = pm[k];
                const uint64_t pfn = e & ((1ULL << 55) - 1);
                if (!((e >> 63) & 1) || pfn == 0) continue;   // not resident: nothing to see
                ent[ne++] = {pfn, static_cast<uint32_t>(k)};
            }
            pages += ne;
            std::sort(ent, ent + ne, [](const Ent& a, const Ent& b) { return a.pfn < b.pfn; });
            if (ne && kpageflags_fd_ >= 0) { ++calls; idleFolioHeads(ent, ne); }
            // One bit answers for every page of a large folio. If a
            // compressor thread read one of them since the last scan
            // (noteOwnRead), the bit's verdict is that read for all of
            // them: carry the record to each page that shares the bit.
            if (own_read_) {
                for (size_t x = 0; x < ne;) {
                    size_t y = x + 1;
                    bool own = own_read_[i + ent[x].off] != 0;
                    for (; y < ne && ent[y].pfn == ent[x].pfn; ++y) own |= own_read_[i + ent[y].off] != 0;
                    if (own && y - x > 1)
                        for (size_t k = x; k < y; ++k) own_read_[i + ent[k].off] = 1;
                    x = y;
                }
            }
            // SMASH_THP_UNIT: a unit is one folio when all of its pages are
            // resident, ACTIVE and share a head. Units of this batch only (a
            // batch is 1024 aligned pages, two units); a unit not scanned this
            // tick keeps its last verdict.
            if (unit_mode_ && kpageflags_fd_ >= 0) {
                uint64_t head_at[kBatch];
                std::memset(head_at, 0, n * sizeof(uint64_t));
                for (size_t x = 0; x < ne; ++x) head_at[ent[x].off] = ent[x].pfn;
                for (size_t ub = (i + kUnitPages - 1) & ~(kUnitPages - 1); ub + kUnitPages <= i + n;
                     ub += kUnitPages) {
                    const size_t u = ub >> kUnitShift;
                    if (u >= num_units_) break;
                    const uint64_t h = head_at[ub - i];
                    bool one = h != 0;
                    for (size_t k = ub - i + 1; one && k < ub - i + kUnitPages; ++k) one = head_at[k] == h;
                    if (one) unit_flags_[u].fetch_or(kUnitHuge, std::memory_order_relaxed);
                    else unit_flags_[u].fetch_and(static_cast<uint8_t>(~kUnitHuge), std::memory_order_relaxed);
                }
            }
            for (size_t r = 0; r < ne;) {
                // A run: entries whose words lie within kRunMax words of the
                // first, with at most one empty word between neighbours.
                const uint64_t w0 = ent[r].pfn / 64;
                size_t q = r + 1;
                while (q < ne) {
                    const uint64_t w = ent[q].pfn / 64, prev = ent[q - 1].pfn / 64;
                    if (w > prev + 2 || w - w0 >= kRunMax) break;
                    ++q;
                }
                const uint64_t nw = ent[q - 1].pfn / 64 - w0 + 1;
                const off_t woff = static_cast<off_t>(w0 * sizeof(uint64_t));
                ++calls;
                const bool read_ok = pread(bitmap_fd, words, nw * sizeof(uint64_t), woff) ==
                                     static_cast<ssize_t>(nw * sizeof(uint64_t));
                uint64_t idle_bits = 0;
                if (read_ok) {
                    nwords += nw;
                    for (uint64_t w = 0; w < nw; ++w) idle_bits += static_cast<uint64_t>(__builtin_popcountll(words[w]));
                }
                for (size_t x = r; x < q; ++x) {
                    const uint64_t w = ent[x].pfn / 64 - w0;
                    if (!read_ok || !((words[w] >> (ent[x].pfn % 64)) & 1))
                        accessed_[i + ent[x].off].store(true, std::memory_order_relaxed);
                    else if (x == r || ent[x].pfn != ent[x - 1].pfn)   // a folio's pages share a bit
                        --idle_bits;
                }
                other += idle_bits;
                // Mark: only our bits; a 0 bit leaves its page as it is.
                std::memset(words, 0, nw * sizeof(uint64_t));
                for (size_t x = r; x < q; ++x) words[ent[x].pfn / 64 - w0] |= 1ULL << (ent[x].pfn % 64);
                ++calls;
                (void)!pwrite(bitmap_fd, words, nw * sizeof(uint64_t), woff);
                r = q;
            }
            i += n;
        }
        pcAdd(pc_.sc_idle_us, (monoNs() - t0) / 1000);
        pcAdd(pc_.sc_idle_n, calls);
        pcAdd(pc_.idle_pages, pages);
        pcAdd(pc_.idle_words, nwords);
        pcAdd(pc_.idle_other, other);
        pcAdd(pc_.idle_pagemap, pagemap_reads);
    }

    // ── SMASH_WRITE_TRACK=yt ──────────────────────────────────────────────
    //
    // The youngtrace module (the `yt` tree) as the access source. A request
    // written to /dev/youngtrace/scanner walks this process's page tables over
    // [lo, hi) under mmap_read_lock, reports every present page whose ACCESSED
    // bit is set and clears it (mode=1). Like the idle tracker it sees reads
    // and writes alike and protects nothing, so the application takes no
    // fault until a page is compressed; a write that races compression is
    // caught by the snapshot verify (FixAv). Unlike the idle tracker it needs
    // no PFNs and no rmap walk: measured as root on an x86 VM, 8-28 ns per
    // 4 KiB page against the bitmap's 380-440, plus ~110 us per request, most
    // of it the module zeroing its whole output buffer (scan_buf_cap, 8 MiB
    // by default) after each scan (yt before 992e189). Hence requests as large
    // as the buffer can always hold (yt::kMaxBytesPerPage), and slices of one
    // request each.
    //
    // Needs the module loaded and the device openable: CAP_SYS_ADMIN (the
    // module checks it at open) and access to the root-only node.
    //
    // A transparent huge page is one item: all 512 of its pages read
    // accessed when any is touched, so a cold 4 KiB page inside a hot huge
    // page is never compressed. Conservative, never wrong; the arena is left
    // as the host's THP setting makes it.
    //
    // One mode=1 reader per process: the module keeps no state between
    // requests, but a second reader of this process (yt's own daemon
    // scanning it) clears the bits this tracker reads, and each would take
    // the other's scans for idle time.
    static constexpr int kYtSlots = 8;
    static constexpr size_t kYtBufBytes = 32 * 1024;
    // One open descriptor per concurrent phase-1 range: the module keeps the
    // last scan's output per descriptor, so two threads must never share
    // one. Each descriptor costs the module a scan_buf_cap buffer once it
    // has scanned, hence a fixed pool, opened by the probe and not changed
    // after it; a thread finding every slot busy waits for one.
    struct YtSlot {
        std::atomic<uint8_t> busy{0};
        int fd = -1;
        unsigned char* buf = nullptr;
        // SMASH_YT_MMAP=1: the descriptor's output buffer, mapped at its
        // first request (the module allocates it then, if no scan has).
        const unsigned char* map = nullptr;
        bool map_failed = false;
    };
    YtSlot yt_slots_[kYtSlots];
    size_t yt_req_pages_ = 0;        // pages per request: never cut by the module
    // log2 of the pages in a yt slice: the largest power of two a request can
    // cover, 15 (128 MiB) at the default 8 MiB buffer, whose 65535-page
    // requests miss 256 MiB by one page (8 bytes of output at worst).
    size_t yt_slice_shift_ = 14;
    std::atomic<bool> yt_warned_{false};
    // scan_buf_cap as read from the module (0 when it could not be read:
    // then nothing is mapped, since a mapping must be exactly the cap).
    size_t yt_cap_ = 0;
    // SMASH_YT_MMAP=1: read each scan from the mapped buffer instead of
    // pread()ing it through kYtBufBytes in pieces: no copy, no read calls.
    // Costs the process's RSS the mapped buffers (scan_buf_cap per slot in
    // use, 8 MiB by default): the module maps every page of one at mmap().
    bool yt_mmap_ = false;
    // SMASH_YT_NODE_HINTS=1 (needs the module's page_meta=Y): every young
    // item's node bits set page_node_, the hint Phase 2 routes a heap page to
    // its node's group by, so a page the scan has seen needs no move_pages
    // query. A run's node is its first page's (the module leaves node out of
    // the run key): exact for that page and for single items (a huge page is
    // one folio), and for the rest of a run only a guess, so it fills hints
    // that are still unknown and never overwrites one.
    bool yt_node_hints_ = false;
    // SMASH_YT_WHOLE=1: one request per scan over the whole committed arena,
    // made by the coordinator before Phase 1 (ytScanWhole), every K ticks, and
    // resumed where the module's cap cut it instead of being sized never to
    // be cut. Needs youngtrace c56f1b6 (#86) or later: an older module clears
    // bits it cannot report, and a resumed scan loses those accesses. Holds
    // the process's mmap_lock (read side) for each request's whole walk.
    bool yt_whole_ = false;

    static const char* ytDevice() {
        const char* d = std::getenv("SMASH_YT_DEVICE");
        return d && *d ? d : "/dev/youngtrace/scanner";
    }

    // ok: the scan was read whole and not cut. Otherwise `reached` is where
    // reporting stopped, and `cut` says the output was well-formed but cut at
    // the module's cap, to be resumed at `resume` (SMASH_YT_WHOLE).
    struct YtResult { bool ok; uint64_t reached; bool cut = false; uint64_t resume = 0; };

    // One scan of [lo, hi) through `slot`: on_young(addr, pages) for every
    // page reported accessed. ok=false when the request failed or the output
    // was cut or unreadable; `reached` is then where reporting stopped.
    template <class F>
    YtResult ytRequest(YtSlot& slot, uintptr_t lo, uintptr_t hi, F&& on_young) {
        char req[96];
        const int n = smash::safe_snprintf(req, sizeof(req), "pid=%d mode=1 lo=0x%lx hi=0x%lx",
                                           static_cast<int>(getpid()), static_cast<unsigned long>(lo),
                                           static_cast<unsigned long>(hi));
        if (n <= 0 || static_cast<size_t>(n) >= sizeof(req)) return {false, 0};
        const uint64_t w0 = monoNs();
        const ssize_t wrote = ::write(slot.fd, req, static_cast<size_t>(n));
        const uint64_t w_us = (monoNs() - w0) / 1000;
        if (w_us > pc_.yt_req_max_us.load(std::memory_order_relaxed))
            pc_.yt_req_max_us.store(w_us, std::memory_order_relaxed);
        if (wrote != n) return {false, 0};
        yt::StreamParser ps;
        if (yt_mmap_ && ytMap(slot)) {
            // The write was the scan: the mapping holds its result, ended by
            // a zero word (or by the cap): what follows that word may be an
            // earlier scan's, and is never read.
            ps.feed(slot.map, yt_cap_, on_young);
            return {ps.complete() && !ps.truncated(), ps.reached(), ps.complete() && ps.truncated(),
                    ps.resumePoint()};
        }
        size_t have = 0;
        off_t off = 0;
        for (;;) {
            const ssize_t got = ::pread(slot.fd, slot.buf + have, kYtBufBytes - have, off);
            if (got < 0 && errno == EINTR) continue;
            if (got < 0) return {false, ps.reached()};
            if (got == 0) break;
            off += got;
            have += static_cast<size_t>(got);
            const size_t used = ps.feed(slot.buf, have, on_young);
            if (ps.malformed()) return {false, ps.reached()};
            std::memmove(slot.buf, slot.buf + used, have - used);
            have -= used;
        }
        const bool whole = have == 0 && ps.complete();
        return {whole && !ps.truncated(), ps.reached(), whole && ps.truncated(), ps.resumePoint()};
    }

    YtSlot* ytAcquire() {
        for (;;) {
            bool any = false;
            for (YtSlot& s : yt_slots_) {
                if (s.fd < 0 || !s.buf) continue;
                any = true;
                uint8_t z = 0;
                if (s.busy.load(std::memory_order_relaxed) == 0 &&
                    s.busy.compare_exchange_strong(z, 1, std::memory_order_acquire))
                    return &s;
            }
            if (!any) return nullptr;
            sched_yield();
        }
    }
    void ytRelease(YtSlot* s) { s->busy.store(0, std::memory_order_release); }

    // Map `slot`'s output buffer once; false (and pread from then on) when
    // the module refuses, which it does for any length but scan_buf_cap.
    bool ytMap(YtSlot& slot) {
        if (slot.map) return true;
        if (slot.map_failed || yt_cap_ == 0) return false;
        void* m = ::mmap(nullptr, yt_cap_, PROT_READ, MAP_SHARED, slot.fd, 0);
        if (m == MAP_FAILED) {
            slot.map_failed = true;
            static std::atomic<bool> warned{false};
            if (!warned.exchange(true, std::memory_order_relaxed)) {
                static const char kWarn[] =
                    "[smash WARN] SMASH_YT_MMAP=1: mmap of the youngtrace buffer failed; reading "
                    "scans with pread instead\n";
                (void)!::write(2, kWarn, sizeof(kWarn) - 1);
            }
            return false;
        }
        slot.map = static_cast<const unsigned char*>(m);
        return true;
    }

    void ytCloseAll() {
        for (YtSlot& s : yt_slots_) {
            if (s.map) ::munmap(const_cast<unsigned char*>(s.map), yt_cap_);
            s.map = nullptr;
            fdguard::closeOwn(s.fd);
            s.busy.store(0, std::memory_order_relaxed);
        }
    }

    bool probeYtTracker() {
        char why[300];
        why[0] = 0;
        const char* dev = ytDevice();
        size_t cap = 64 * 1024;   // the module's minimum, if its parameter cannot be read
        int fd = vm_ && !vm_->isTrackingMode() ? open(dev, O_RDWR | O_CLOEXEC) : -1;
        if (!vm_ || vm_->isTrackingMode()) {
            smash::safe_snprintf(why, sizeof(why), "the arena is not one contiguous range in this mode");
        } else if (fd < 0) {
            const int e = errno;
            smash::safe_snprintf(why, sizeof(why), "%s cannot be opened: %s", dev,
                e == ENOENT ? "no such device (is the youngtrace module loaded?)"
                : e == EACCES ? "permission denied (the node is root-only; needs CAP_DAC_OVERRIDE or a udev rule)"
                : e == EPERM ? "the module requires CAP_SYS_ADMIN"
                : "open failed");
        } else {
            if (int cf = open("/sys/module/youngtrace/parameters/scan_buf_cap", O_RDONLY | O_CLOEXEC); cf >= 0) {
                char num[32] = {};
                if (read(cf, num, sizeof(num) - 1) > 0) {
                    const unsigned long long v = std::strtoull(num, nullptr, 10);
                    if (v >= 64 * 1024) cap = yt_cap_ = static_cast<size_t>(v);
                }
                close(cf);
            }
            if (const char* m = std::getenv("SMASH_YT_MMAP"); m && m[0] == '1') yt_mmap_ = true;
            if (const char* w = std::getenv("SMASH_YT_WHOLE"); w && w[0] == '1') yt_whole_ = true;
            if (const char* h = std::getenv("SMASH_YT_NODE_HINTS"); h && h[0] == '1') {
                char meta[8] = {};
                if (int mf = open("/sys/module/youngtrace/parameters/page_meta", O_RDONLY | O_CLOEXEC); mf >= 0) {
                    if (read(mf, meta, sizeof(meta) - 1) <= 0) meta[0] = 0;
                    close(mf);
                }
                yt_node_hints_ = meta[0] == 'Y';
                if (!yt_node_hints_) {
                    static const char kWarn[] =
                        "[smash WARN] SMASH_YT_NODE_HINTS=1 ignored: the youngtrace module reports no "
                        "page nodes (/sys/module/youngtrace/parameters/page_meta is not Y)\n";
                    (void)!::write(2, kWarn, sizeof(kWarn) - 1);
                }
            }
            yt_req_pages_ = std::min<size_t>((cap - yt::kStatusBytes) / yt::kMaxBytesPerPage,
                                             size_t{1} << 16);
            yt_slice_shift_ = 63 - static_cast<size_t>(__builtin_clzll(yt_req_pages_));
            // Tests: smaller requests, so their edges split huge pages (the
            // slices stay as the buffer makes them).
            if (const char* q = std::getenv("SMASH_YT_REQ_PAGES"); q && std::atoi(q) > 0)
                yt_req_pages_ = std::min(yt_req_pages_, static_cast<size_t>(std::atoi(q)));
            for (YtSlot& s : yt_slots_) {
                s.fd = -1;
                s.busy.store(0, std::memory_order_relaxed);
                if (!s.buf) s.buf = bootstrapArray<unsigned char>(kYtBufBytes, "yt_buf");
            }
            yt_slots_[0].fd = fd;
            for (int k = 1; k < kYtSlots; ++k) yt_slots_[k].fd = open(dev, O_RDWR | O_CLOEXEC);
            // Two pages of our own: written, then scanned twice. The first
            // scan must report them accessed and the second (nothing touched
            // in between) must not, or the device is not what this reads.
            void* scratch = ::mmap(nullptr, 2 * kPageSize, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (!yt_slots_[0].buf) {
                smash::safe_snprintf(why, sizeof(why), "no memory for the read buffers");
            } else if (scratch == MAP_FAILED) {
                smash::safe_snprintf(why, sizeof(why), "no scratch page for the self-test");
            } else {
                static_cast<volatile char*>(scratch)[0] = 1;
                static_cast<volatile char*>(scratch)[kPageSize] = 1;
                const auto lo = reinterpret_cast<uintptr_t>(scratch), hi = lo + 2 * kPageSize;
                uint64_t seen1 = 0, seen2 = 0;
                const YtResult r1 = ytRequest(yt_slots_[0], lo, hi,
                                              [&](uint64_t, uint64_t p, uint64_t) { seen1 += p; });
                const YtResult r2 = ytRequest(yt_slots_[0], lo, hi,
                                              [&](uint64_t, uint64_t p, uint64_t) { seen2 += p; });
                ::munmap(scratch, 2 * kPageSize);
                if (!r1.ok || !r2.ok)
                    smash::safe_snprintf(why, sizeof(why), "a scan request failed or returned output "
                                         "this smash cannot read (expects record magic YTV9)");
                else if (seen1 < 2 || seen2 != 0)
                    smash::safe_snprintf(why, sizeof(why), "the self-test saw %llu then %llu accessed "
                                         "pages, expected 2 then 0",
                                         static_cast<unsigned long long>(seen1),
                                         static_cast<unsigned long long>(seen2));
            }
            if (why[0]) ytCloseAll();   // closes fd too: slot 0 owns it
        }
        if (!why[0]) return true;
        char buf[420];
        const int n = smash::safe_snprintf(buf, sizeof(buf),
            "[smash WARN] SMASH_WRITE_TRACK=yt unavailable: %s; using page-protection "
            "tracking (protread)\n", why);
        if (n > 0) (void)!::write(2, buf, static_cast<size_t>(n) < sizeof(buf) ? static_cast<size_t>(n)
                                                                                : sizeof(buf) - 1);
        return false;
    }

    // Phase 1's scan of [start, end): sets accessed_ for every due ACTIVE
    // page the module reports accessed, one request per run of due slices
    // (split at yt_req_pages_). A failed or cut request counts every page it
    // did not report on as accessed: with youngtrace before c56f1b6 (#86) a
    // cut mode=1 request had cleared bits it could not report, so the next
    // scan could not tell either. A fixed module reports every bit it clears
    // and stops before what it cannot report, so there this is only
    // conservative, and the sizing keeps requests from being cut at all.
    void ytScan(size_t start, size_t end) {
        if (yt_whole_) return;   // ytScanWhole did the whole arena before Phase 1
        if (end > vm_->contigPages()) end = vm_->contigPages();
        if (start >= end) return;
        const uint64_t t0 = monoNs();
        uint64_t calls = 0, pages = 0, cut = 0, hinted = 0;
        const uintptr_t base = reinterpret_cast<uintptr_t>(vm_->pageAddress(0));
        YtSlot* slot = ytAcquire();
        size_t i = start;
        while (i < end) {
            auto next = [&](size_t x) { return std::min(end, ((x >> yt_slice_shift_) + 1) << yt_slice_shift_); };
            if (!idleSliceDue(i)) { i = next(i); continue; }
            size_t run_end = i;
            while (run_end < end && idleSliceDue(run_end)) run_end = next(run_end);
            for (size_t a = i; a < run_end;) {
                const size_t b = std::min(run_end, a + yt_req_pages_);
                const uintptr_t lo = base + a * kPageSize, hi = base + b * kPageSize;
                ++calls;
                pages += b - a;
                YtResult r{false, 0};
                if (slot) {
                    r = ytRequest(*slot, lo, hi, [&](uint64_t addr, uint64_t n, uint64_t w) {
                        hinted += ytMarkItem(addr, n, w);
                    });
                }
                if (!r.ok) {
                    ++cut;
                    ytMarkUnreported(r.reached > lo
                        ? a + std::min<size_t>((r.reached - lo) / kPageSize, b - a) : a, b);
                }
                a = b;
            }
            i = run_end;
        }
        if (slot) ytRelease(slot);
        pcAdd(pc_.sc_yt_us, (monoNs() - t0) / 1000);
        pcAdd(pc_.sc_yt_n, calls);
        pcAdd(pc_.yt_pages, pages);
        pcAdd(pc_.yt_cut, cut);
        pcAdd(pc_.yt_node_hints, hinted);
    }

    // SMASH_YT_WHOLE=1: the whole committed arena in one request, resumed
    // where the module's cap cut it, the way youngtrace's own scan_range()
    // resumes (yt::StreamParser::resumePoint()), until a request comes back
    // whole. Runs on the coordinator before Phase 1, on the ticks the arena is
    // due (idleSliceDue), so every Phase 1 range and node group finds its
    // marks in accessed_. A request that fails, or a cut that does not
    // advance, counts what it did not report on as accessed, as ytScan does.
    void ytScanWhole(size_t committed) {
        const size_t end = std::min(committed, vm_->contigPages());
        if (end == 0) return;
        const uint64_t t0 = monoNs();
        uint64_t calls = 0, cut = 0, resumed = 0, hinted = 0;
        const uintptr_t base = reinterpret_cast<uintptr_t>(vm_->pageAddress(0));
        const uintptr_t hi = base + end * kPageSize;
        YtSlot* slot = ytAcquire();
        for (uintptr_t lo = base; lo < hi;) {
            ++calls;
            YtResult r{false, 0};
            if (slot) {
                r = ytRequest(*slot, lo, hi, [&](uint64_t addr, uint64_t n, uint64_t w) {
                    hinted += ytMarkItem(addr, n, w);
                });
            }
            if (r.ok) break;
            if (r.cut && r.resume > lo) {
                ++resumed;
                lo = r.resume;
                continue;
            }
            ++cut;
            const uintptr_t from = r.reached > lo ? std::min<uintptr_t>(r.reached, hi) : lo;
            ytMarkUnreported((from - base) / kPageSize, end);
            break;
        }
        if (slot) ytRelease(slot);
        pcAdd(pc_.sc_yt_us, (monoNs() - t0) / 1000);
        pcAdd(pc_.sc_yt_n, calls);
        pcAdd(pc_.yt_pages, end);
        pcAdd(pc_.yt_cut, cut);
        pcAdd(pc_.yt_resumed, resumed);
        pcAdd(pc_.yt_node_hints, hinted);
    }

    bool ytMarkPage(size_t i) {
        const PageState st = states_->get(i);
        if (st != PageState::ACTIVE && st != PageState::ACTIVE_MONITORING) return false;
        accessed_[i].store(true, std::memory_order_relaxed);
        return true;
    }

    // One young item a request reported: marks every arena page it covers,
    // inside the request or not: a huge page straddling a request, slice or
    // worker-range edge has one accessed bit, which this request has just
    // cleared, so the request that covers its other part would read it idle.
    // A mark outside the range persists in accessed_ until that range's
    // Phase 1 reads it. With node hints, also sets page_node_; returns the
    // hints it set.
    uint64_t ytMarkItem(uint64_t addr, uint64_t n, uint64_t w) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(vm_->pageAddress(0));
        const uintptr_t arena_hi = base + vm_->contigPages() * kPageSize;
        if (addr >= arena_hi || n > (arena_hi - base) / kPageSize) return 0;
        const uint64_t s = addr < base ? base : addr;
        const uint64_t e = addr + n * kPageSize < arena_hi ? addr + n * kPageSize : arena_hi;
        // A huge page has one accessed bit for all of its pages. If a
        // compressor thread read one of them since the last scan
        // (noteOwnRead), this item is that read for all of them: carry the
        // record to each page of the huge page. A run is so many members
        // of one size, each with its own bit.
        const uint64_t bit_pages = (w & yt::kItemRun)
            ? uint64_t{1} << ((w & yt::kItemSizeMask) >> yt::kItemSizeShift) : n;
        if (own_read_ && bit_pages > 1) {
            for (uint64_t g = addr; g < addr + n * kPageSize; g += bit_pages * kPageSize) {
                const uint64_t gs = g < s ? s : g;
                const uint64_t ge = g + bit_pages * kPageSize < e ? g + bit_pages * kPageSize : e;
                bool own = false;
                for (uint64_t x = gs; x < ge && !own; x += kPageSize) own = own_read_[(x - base) / kPageSize] != 0;
                if (own)
                    for (uint64_t x = gs; x < ge; x += kPageSize) own_read_[(x - base) / kPageSize] = 1;
            }
        }
        const uint64_t node = (w >> yt::kItemNodeShift) & yt::kItemNodeMask;
        if (!yt_node_hints_ || !page_node_ || numa_node_limit_ == 0 || node >= numa_node_limit_) {
            for (uint64_t x = s; x < e; x += kPageSize) ytMarkPage((x - base) / kPageSize);
            return 0;
        }
        // The node is exact for a single item and for a run's first member:
        // the module keys a run by size and class, not node, and reports the
        // first page's. Past the first member it used to be a guess that
        // filled every unhinted page, and a hinted page is never queried:
        // two 16 MiB blocks first touched on different nodes, adjacent in
        // the arena, came back as one run, every page of the second was
        // hinted with the first's node, and 0 of its 4096 blobs landed on
        // its node (test_numa_compressor_yt_hints on the x86 test VM). The rest of
        // a run is checked instead: one move_pages of one page per
        // kYtSampleStride (and the run's last page), each sample exact, and
        // the pages between two samples take their node only when the two
        // agree; those between samples that do not stay unknown for Phase
        // 2's batch query, which asks about every page. Cost 1/64 of that
        // batch, resolution 64 pages: a node change and back inside 64
        // pages still mishints, and costs locality, never correctness.
        const uint64_t member_pages = (w & yt::kItemRun)
            ? uint64_t{1} << ((w & yt::kItemSizeMask) >> yt::kItemSizeShift) : n;
        const uint64_t exact_end = std::min(e, addr + member_pages * kPageSize);
        uint64_t hinted = 0;
        auto hint = [&](uint64_t from, uint64_t to, int nd, bool exact) {
            if (nd < 0 || static_cast<uint64_t>(nd) >= numa_node_limit_) return;
            const uint8_t h = static_cast<uint8_t>(nd + 1);
            for (uint64_t x = from; x < to; x += kPageSize) {
                const size_t i = (x - base) / kPageSize;
                if (!ytMarkPage(i) || page_node_[i] == h) continue;
                if (!exact && page_node_[i] != 0) continue;
                page_node_[i] = h;
                ++hinted;
            }
        };
        hint(s, exact_end, static_cast<int>(node), true);
        // The rest of the run: accessed in any case, hinted only as verified.
        // An item that starts below the arena (s > addr) has its first member,
        // and maybe more, outside it.
        const uint64_t rest = std::max(s, exact_end);
        for (uint64_t x = rest; x < e; x += kPageSize) ytMarkPage((x - base) / kPageSize);
        if (rest >= e) return hinted;
        const uint64_t stride = std::max<uint64_t>(member_pages, kYtSampleStride) * kPageSize;
        const uint64_t last = e - kPageSize;
        // The node of the page before `seg`: the first member's when it is
        // inside the arena, else unknown until the first sample.
        int prev_node = exact_end >= s ? static_cast<int>(node) : -1;
        for (uint64_t seg = rest; seg < e;) {
            void* addrs[kYtSampleMax];
            int status[kYtSampleMax];
            size_t cnt = 0;
            uint64_t pos = seg;
            do {
                pos = std::min(pos + stride, last);
                addrs[cnt] = reinterpret_cast<void*>(pos);
                status[cnt++] = -1;
            } while (cnt < kYtSampleMax && pos < last);
            const uint64_t q0 = monoNs();
            const bool queried = syscall(SYS_move_pages, 0, cnt, addrs, nullptr, status, 0) == 0;
            pcAdd(pc_.sc_nodeq_us, (monoNs() - q0) / 1000);
            pcAdd(pc_.sc_nodeq_n, 1);
            pcAdd(pc_.nodeq_pages, cnt);
            for (size_t k = 0; k < cnt; ++k) {
                const uint64_t at = reinterpret_cast<uint64_t>(addrs[k]);
                const int nd = queried ? status[k] : -1;
                if (nd >= 0 && nd == prev_node) hint(seg, at, nd, false);
                hint(at, at + kPageSize, nd, true);
                prev_node = nd;
                seg = at + kPageSize;
            }
        }
        return hinted;
    }

    // Pages [from, to) a request did not report on: accessed, since their
    // bits may already be cleared (see ytScan).
    void ytMarkUnreported(size_t from, size_t to) {
        for (size_t x = from; x < to; ++x) ytMarkPage(x);
        if (!yt_warned_.exchange(true, std::memory_order_relaxed)) {
            static const char kWarn[] =
                "[smash WARN] SMASH_WRITE_TRACK=yt: a youngtrace scan failed or was cut; "
                "the pages it did not report on count as accessed (yt_scan cut= counts them)\n";
            (void)!::write(2, kWarn, sizeof(kWarn) - 1);
        }
    }
#endif

    // ── Atomic page restore (decompress-on-fault correctness) ──────────────
    //
    // Restore `kPageSize` bytes of decompressed data from `src` into the page
    // at `page_addr`, which is currently PROT_NONE (its backing may also have
    // been dropped via madvise(DONTNEED)). The caller holds the page's
    // per-page lock.
    //
    // The hard correctness requirement: a concurrent application thread doing
    // an ordinary load on this page must NEVER observe the page in a readable
    // state that does not yet contain the decompressed bytes. Such a thread
    // does not go through handleFault (it's a hardware load, not our code) and
    // does not take the per-page lock, so the ONLY thing standing between it
    // and stale/zero data is the page protection. Therefore the data MUST be
    // in place before the page becomes readable.
    //
    // The previous implementation did `mprotect(PROT_RW)` THEN `memcpy`,
    // opening a window in which the page was readable but empty. Under
    // multithreaded workloads (e.g. walrus mod_parallel_pass) a remote thread
    // read that window and got zeros / stale bytes, silently corrupting the
    // compiler's data structures. This manifested as nondeterministic internal
    // errors ("overlapping memloc", BIR verification failures, DenseMap
    // assertions) — all downstream symptoms of one page coming back wrong.
    //
    // Linux fast path: write the bytes through /proc/self/mem while the page
    // is still PROT_NONE. The kernel's mem-file access uses FOLL_FORCE, which
    // honors VM_MAYWRITE (our reservation is mapped PROT_RW) rather than the
    // current PTE protection, so the store lands and faults in a fresh backing
    // page even though a direct user store would SIGSEGV. Concurrent readers
    // keep faulting on PROT_NONE and block in handleFault on the per-page lock
    // we hold. Only after the data is in place do we flip to PROT_RW.
    //
    // Fallback (non-Linux, or if /proc/self/mem is unavailable): commit then
    // memcpy. This restores the legacy behavior with its small race window —
    // acceptable because Linux is the production target and the fast path is
    // expected to succeed there.
    // Write one page's bytes through /proc/self/mem, whatever its protection
    // (the kernel's mem-file write uses FOLL_FORCE: VM_MAYWRITE is what
    // counts), faulting in a fresh backing page if it has none. False when
    // the file cannot be opened or the write fails.
    int selfMemFd(int i) const { return i == 0 ? self_mem_fd_ : self_mem_more_[i - 1]; }
    static int openSelfMem() {
        // (A raw openat: this can run in the fault handler, and open() is a
        // wrapper of libsmash's that resolves libc's by dlsym at its first call.)
#ifdef __linux__
        int fd = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/mem", O_RDWR | O_CLOEXEC));
        // Kept on a number well above those programs name. The wrappers
        // (util/fd_guard.h) see a dup2 onto one of these and move it, but
        // not the dup2 of a posix_spawn file action: that runs inside libc,
        // in a child that shares this address space until it execs, and a
        // fault there is restored through this variable's number in the
        // child's table. And the low numbers stay the program's, as they are
        // without the preload. Where the limit on descriptors is lower than
        // that, the number the kernel gave.
        static constexpr int kBases[] = {512, 64};
        for (const int base : kBases) {
            if (fd < 0 || fd >= base) break;
            const long high = syscall(SYS_fcntl, fd, F_DUPFD_CLOEXEC, base);
            if (high >= 0) {
                syscall(SYS_close, fd);
                fd = static_cast<int>(high);
            }
        }
        return fd;
#else
        return -1;
#endif
    }
    // Where no other thread of this process can be in a restore: init() and
    // a fork child that has one thread.
    void openSelfMemFds() {
        if (self_mem_fd_ < 0) self_mem_fd_ = openSelfMem();
        if (self_mem_fd_ < 0) return;
        for (int& fd : self_mem_more_)
            if (fd < 0) fd = openSelfMem();
        fdguard::refresh();   // closing these is refused from here on
    }
    // In a fork child: the descriptors are the parent's memory, and a lock
    // may have been a thread's that the child does not have.
    void closeSelfMemFdsForFork() {
#ifdef __linux__
        fdguard::closeOwn(self_mem_fd_);
        for (int& fd : self_mem_more_) fdguard::closeOwn(fd);
        for (auto& l : self_mem_lock_) l.store(0, std::memory_order_relaxed);
        for (long& o : self_mem_off_) o = -1;
        self_mem_wait_.store(0, std::memory_order_relaxed);
#endif
    }
    // One of the descriptors, this thread's until unlockSelfMem(). -1 when
    // this thread holds every one there is: it is in a signal handler that
    // faulted inside a restore of its own, and would wait for itself.
    int lockSelfMem() {
        const uint32_t me = pageLockToken();
        for (unsigned round = 0;; ++round) {
            bool others = false;
            for (unsigned t = 0; t < static_cast<unsigned>(kSelfMemFds); ++t) {
                // A thread starts at its own (ids are handed out in order).
                const int i = static_cast<int>((me + t) % static_cast<unsigned>(kSelfMemFds));
                if (selfMemFd(i) < 0) continue;
                uint32_t cur = self_mem_lock_[i].load(std::memory_order_relaxed);
                if (cur == 0 &&
                    self_mem_lock_[i].compare_exchange_strong(cur, me, std::memory_order_acquire,
                                                              std::memory_order_relaxed))
                    return i;
                if (cur != me) others = true;
            }
            if (!others) return -1;
            if (round < 256) { spinRelax(); continue; }
            // Held for two system calls each, which can wait for memory:
            // sleep until one is given back (a millisecond at most, should
            // the wake be lost).
            self_mem_wait_.fetch_add(1, std::memory_order_seq_cst);
            const uint32_t gen = self_mem_gen_.load(std::memory_order_seq_cst);
            bool free_now = false;
            for (int i = 0; i < kSelfMemFds; ++i)
                if (selfMemFd(i) >= 0 && self_mem_lock_[i].load(std::memory_order_seq_cst) == 0) free_now = true;
            if (!free_now) parkFor(self_mem_gen_, gen, 1);
            self_mem_wait_.fetch_sub(1, std::memory_order_seq_cst);
        }
    }
    void unlockSelfMem(int i) {
        self_mem_lock_[i].store(0, std::memory_order_seq_cst);
        if (self_mem_wait_.load(std::memory_order_seq_cst) != 0) [[unlikely]] {
            self_mem_gen_.fetch_add(1, std::memory_order_seq_cst);
            unpark(self_mem_gen_, 1);
        }
    }
    bool writeViaMem([[maybe_unused]] void* page_addr, [[maybe_unused]] const void* src) {
#ifdef __linux__
        if (testNoSelfMem()) return false;
        // A fork child that has not been through resetForFork (fork_canary_):
        // the descriptors are the parent's memory. The child has one thread.
        if (fork_canary_ ? *fork_canary_ == 0 : mem_fd_pid_ != static_cast<int>(syscall(SYS_getpid))) [[unlikely]] {
            closeSelfMemFdsForFork();
            if (fork_canary_) *fork_canary_ = 1;
            mem_fd_pid_ = static_cast<int>(syscall(SYS_getpid));
            openSelfMemFds();
        }
        // (Only where init() and the fork child's handler could not open it.)
        if (self_mem_fd_ < 0) self_mem_fd_ = openSelfMem();
        if (self_mem_fd_ < 0) return false;
        const int k = lockSelfMem();
        if (k < 0) return false;
        const int fd = selfMemFd(k);
        // Raw system calls: the fault handler cannot go through the PLT,
        // whose lazy resolution reads the dynamic linker's tables, and those
        // may be on a compressed page. lseek and write, not pwrite64: see
        // self_mem_more_. The write moves the offset, so one that comes up
        // short goes on from where it stopped.
        const long off = static_cast<long>(reinterpret_cast<uintptr_t>(page_addr));
        bool ok = self_mem_off_[k] == off || syscall(SYS_lseek, fd, off, SEEK_SET) == off;
        const char* p = static_cast<const char*>(src);
        size_t remaining = kPageSize;
        while (ok && remaining > 0) {
            const ssize_t w = syscall(SYS_write, fd, p, remaining);
            if (w <= 0) { ok = false; break; }
            p += w;
            remaining -= static_cast<size_t>(w);
        }
        // After a write that failed the offset is anybody's guess.
        self_mem_off_[k] = ok ? off + static_cast<long>(kPageSize) : -1;
        unlockSelfMem(k);
        return ok;
#else
        return false;
#endif
    }

    // Pages restored by vm::swapInPage (no /proc/self/mem to write through).
    // Each is a mapping of its own from then on: it was filled somewhere
    // else, and the kernel does not merge a moved, populated anonymous
    // mapping with its neighbours. 64 MiB restored page by page: 151 VMAs
    // through /proc/self/mem, 16 531 this way. So once there has been one,
    // a run that is dropped is replaced by a fresh PROT_NONE mapping, which
    // does merge (dropInaccessible): the mappings last only as long as the
    // pages stay in use. A process that keeps more restored pages in use
    // than vm.max_map_count has room for ends with its reclaim stopped by
    // the VMA guard.
    std::atomic<uint64_t> swap_restores_{0};
    // Drop the frames of a run that is PROT_NONE already.
    void dropInaccessible(void* base, size_t bytes) {
        if (swap_restores_.load(std::memory_order_relaxed) != 0 &&
            vm::remapPages(base, bytes, false, false, /*like_reserve=*/true)) [[unlikely]]
            return;
        vm::decommitPages(base, bytes);
    }

    // Returns false if the page could not be made accessible (VMA cap): the
    // caller must then leave the page COMPRESSED with its blob intact. The
    // fault handler then tries the whole-VMA restore below and, failing
    // that, retries the access (capStall).
    bool restorePageContents(void* page_addr, const void* src) {
        if (!page_addr || !vm_->contains(reinterpret_cast<uintptr_t>(page_addr))) {
            return true;   // not ours: nothing to restore
        }
#ifdef __linux__
        {
            // Populate backing while PROT_NONE.
            const bool ok = writeViaMem(page_addr, src);
            if (ok) {
#ifdef SMASH_TEST_HOOKS
                testRestoreGap();
#endif
                // Data is in place; now make it accessible.
                if (!testFailRestoreMprotect() &&
                    vm::protectPages(page_addr, kPageSize, true, true)) {
                    testReopened(page_addr);
                    return true;
                }
                // The mprotect was refused (ENOMEM at vm.max_map_count). The
                // page is still inaccessible with its bytes in place: say so,
                // and the caller restores the whole VMA, which needs no
                // split, or leaves the page compressed for the access to
                // fault again. This fell through to commit-then-copy (until
                // upstream #167): had that not been refused as well, it
                // would have opened the page before the copy, on a fresh
                // zero page where the commit failed and the remap did not.
                return false;
            }
            // /proc/self/mem could not be written (no /proc, no descriptor
            // to be had, a kernel told to refuse forced writes): the page is
            // built aside and moved over the target in one step.
            if (vm::swapInPage(page_addr, src, kPageSize)) {
                swap_restores_.fetch_add(1, std::memory_order_relaxed);
                testReopened(page_addr);
                return true;
            }
            static std::atomic<uint64_t> swap_warned{0};
            if (swap_warned.fetch_add(1, std::memory_order_relaxed) == 0) {
                static const char msg[] =
                    "[smash WARN] restorePageContents: neither /proc/self/mem nor mremap "
                    "could restore a page (vm.max_map_count?); it stays compressed, "
                    "trying a whole-VMA restore\n";
                (void)!::write(2, msg, sizeof(msg) - 1);
            }
            return false;
        }
#elif defined(__APPLE__)
        // macOS (upstream #156): same ordering as the Linux fast path. Write
        // the bytes through a temporary writable alias of the page while the
        // page itself stays PROT_NONE, then flip it. If the mprotect fails
        // (should not happen on macOS) the page stays inaccessible with its
        // contents already in place, and if the alias cannot be made nothing
        // was changed: failure either way, so the caller leaves the page
        // COMPRESSED and the access faults again. Never commit-then-copy
        // (upstream #167): it let any thread that was not itself faulting on
        // this page store into it between the mprotect and the copy, and
        // the copy overwrote that store (36 of 36 in
        // tests/restore_race_test.cpp with the window widened).
        if (vm::writeViaAlias(page_addr, src, kPageSize)) {
#ifdef SMASH_TEST_HOOKS
            testRestoreGap();
#endif
            if (!vm::protectPages(page_addr, kPageSize, true, true)) return false;
            testReopened(page_addr);
            return true;
        }
        {
            static std::atomic<uint64_t> alias_warned{0};
            if (alias_warned.fetch_add(1, std::memory_order_relaxed) == 0) {
                static const char msg[] =
                    "[smash WARN] restorePageContents: mach_vm_remap alias failed; "
                    "the page stays compressed and the access faults again\n";
                (void)!::write(2, msg, sizeof(msg) - 1);
            }
        }
        return false;
#else
        // Any other system: commit, then copy. Between the two the page is
        // accessible with its old backing, and a store another thread makes
        // there is overwritten by the copy. Linux and macOS never come here.
        if (!vm::commitPages(page_addr, kPageSize) &&
            !vm::remapPages(page_addr, kPageSize, true, true))
            return false;
        __builtin_memcpy(page_addr, src, kPageSize);
        return true;
#endif
    }

    // ── VMA cap: run and whole-VMA restores (upstream #94) ─────────────────
    //
    // At vm.max_map_count, making ONE page of a multi-page VMA accessible
    // needs a split (+1 or +2 VMAs), so mprotect fails with ENOMEM and the
    // faulting access can never complete: upstream measured a Python heap on
    // Graviton pinned at 65531 maps, re-faulting for ever; this branch waited
    // 2 s and aborted. Changing the protection of an ENTIRE VMA needs no split
    // and merges with RW neighbours, so it succeeds at the cap and lowers the
    // count.
    //
    // restoreWholeVma finds the VMA holding `page_idx` and restores all of
    // it: it populates every compressed page in it through /proc/self/mem
    // while it is still inaccessible, then flips the range to PROT_RW with
    // one mprotect. The range is clamped to kMaxVmaRunPages around the page
    // (a clamped range may still need a split; the mprotect then fails and
    // the restore aborts).
    //
    // Near the cap, restoreNearCap avoids the split before the cap is
    // reached. It restores the run of inaccessible pages from the faulting
    // page to the run's nearer end instead of the page alone: the restored
    // piece merges with the RW neighbour on that side, so the VMA count stays
    // flat (or drops by 2 if the whole run goes) instead of rising by 2.
    // Interpreter teardown walks large cold runs page by page from one end;
    // single-page restores there leave a trail of 1-3 page PROT_NONE
    // fragments, two VMAs per fault. The run is found from page states, not
    // /proc/self/maps, so it costs no syscall; a run end that is not a real
    // VMA boundary only makes the restore less effective, never incorrect.
    // The extra pages restored are bounded by nearCapVmaLimit(), which starts
    // small (a large restore throws away compression savings) and grows as
    // headroom shrinks. "Near" is the shared estimate (vmaEstimate(): the
    // last /proc/self/maps count plus the splits counted since, faults'
    // included) within cfg_vma_margin_ of the cap.
    //
    // Both: the caller holds page_idx's lock. `data` is page_idx's
    // decompressed contents, or nullptr if its backing is already correct.
    // Every other page in the range is tryLock'ed; a busy lock, a page
    // mid-compression, a free page or a page of a unit compressed whole
    // (restoreUnit's) aborts with nothing changed (the access re-faults and
    // retries). Neighbours are finalized (blob released, state ACTIVE) only
    // after the mprotect succeeds, so an abort at any point leaves every page
    // consistent with its state. The caller finalizes page_idx.
    //
    // Linux only. Signal-safe: raw syscalls, no allocation, no libc calls.
    static constexpr size_t kMaxVmaRunPages = size_t{1} << 16;  // 256 MiB of 4K pages
    // Extra pages restoreNearCap may restore, by headroom below the cap.
    static constexpr size_t kNearCapVmaPages = 64;      // headroom > margin/2
    static constexpr size_t kNearCapVmaPagesMid = 512;  // headroom > margin/4
    static constexpr size_t kNearCapVmaPagesMax = 4096; // closer than that

    bool nearVmaCap() const {
        const long cap = vma_cap_.load(std::memory_order_relaxed);
        return cap > 0 && vmaEstimate() + cfg_vma_margin_ >= cap;
    }

    size_t nearCapVmaLimit() const {
        const long headroom = vma_cap_.load(std::memory_order_relaxed) - vmaEstimate();
        if (headroom > cfg_vma_margin_ / 2) return kNearCapVmaPages;
        if (headroom > cfg_vma_margin_ / 4) return kNearCapVmaPagesMid;
        return kNearCapVmaPagesMax;
    }

    // Number of page_idx's neighbours that may share an inaccessible VMA with
    // it. Restoring page_idx alone splits that VMA: +2 if both neighbours are
    // in it, about +1 if one is, and 0 or fewer (a merge) if neither is.
    int inaccessibleNeighbors(size_t page_idx) const {
        auto maybeSameVma = [&](size_t j) {
            const PageState s = states_->get(j);
            return s == PageState::COMPRESSED || s == PageState::ACTIVE_MONITORING;
        };
        int n = 0;
        if (page_idx > 0 && maybeSameVma(page_idx - 1)) ++n;
        if (page_idx + 1 < vm_->committedPages() && maybeSameVma(page_idx + 1)) ++n;
        return n;
    }

    // Fault path: count the VMAs a single-page restore just created into the
    // shared estimate, so near-cap mode starts mid-tick. A burst of scattered
    // faults (interpreter teardown) can otherwise add the whole margin
    // between two /proc/self/maps reads.
    void noteFaultSplits(long n) {
        if (n > 0 && vma_cap_.load(std::memory_order_relaxed) > 0) noteVmas(n);
    }

#ifdef __linux__
    // Bounds [*lo, *hi) of the VMA containing `addr`, from /proc/self/maps.
    // Streams the file through a small buffer and parses only the
    // "start-end " prefix of each line, so long path names don't matter.
    static bool findVma(uintptr_t addr, uintptr_t* lo, uintptr_t* hi) {
        int fd = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/maps",
                                          O_RDONLY | O_CLOEXEC));
        if (fd < 0) return false;
        auto hexval = [](char ch) -> int {
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
            if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
            return -1;
        };
        char buf[4096];
        uintptr_t s = 0, e = 0;
        int field = 0;  // 0: start, 1: end, 2: rest of line
        bool found = false, done = false;
        ssize_t r;
        while (!done && (r = syscall(SYS_read, fd, buf, sizeof(buf))) > 0) {
            for (ssize_t k = 0; k < r; ++k) {
                const char ch = buf[k];
                if (field == 0) {
                    if (ch == '-') field = 1;
                    else if (hexval(ch) >= 0) s = s * 16 + static_cast<uintptr_t>(hexval(ch));
                } else if (field == 1) {
                    if (ch == ' ') {
                        if (addr >= s && addr < e) { found = true; done = true; break; }
                        if (s > addr) { done = true; break; }  // lines are sorted
                        field = 2;
                    } else if (hexval(ch) >= 0) {
                        e = e * 16 + static_cast<uintptr_t>(hexval(ch));
                    }
                } else if (ch == '\n') {
                    field = 0;
                    s = e = 0;
                }
            }
        }
        syscall(SYS_close, fd);
        if (found) { *lo = s; *hi = e; }
        return found;
    }
#endif

#ifdef __linux__
    // restoreWholeVma for a page of a tracked external mapping
    // (SMASH_TRACK_EXTERNAL; from upstream #127, on this branch's
    // restoreRange). External indices are not in address order, so the VMA
    // is walked by address and each page looked up. Without it a compressed
    // external page whose VMA could not be split never came back: here the
    // access stalled for 2 s and aborted (upstream: it spun; a fork child
    // that inherits a map near the cap has no compressor to back off).
    // Every page of the piece must be a tracked external page, so a region
    // of the owner's own that the kernel merged into the VMA keeps its
    // protection; of a VMA longer than kMaxVmaRunPages the piece toward its
    // nearer end is restored, which needs no split either.
    bool restoreWholeVmaExternal(size_t page_idx, const void* data) {
        const auto addr = reinterpret_cast<uintptr_t>(vm_->pageAddress(page_idx));
        if (!addr) return false;
        uintptr_t vlo = 0, vhi = 0;
        if (!findVma(addr, &vlo, &vhi)) return false;
        const uintptr_t span = kMaxVmaRunPages * kPageSize;
        if (vhi - vlo > span) {
            if (addr - vlo <= vhi - addr) vhi = addr + kPageSize;   // the piece from the VMA's start
            else vlo = addr;                                          // the piece to its end
            if (vhi - vlo > span) return false;
        }
        const size_t contig = vm_->contigPages();
        auto idxOf = [&](uintptr_t a) -> size_t {
            const size_t k = vm_->pageIndex(a);
            return k >= contig ? k : 0;
        };
        auto unlockOthers = [&](uintptr_t end) {
            for (uintptr_t a = vlo; a < end; a += kPageSize)
                if (a != addr) locks_->unlock(idxOf(a));
        };
        uintptr_t a = vlo;
        for (; a < vhi; a += kPageSize) {
            if (a == addr) continue;
            const size_t k = idxOf(a);
            if (!k || !locks_->tryLock(k)) break;
            const PageState sk = states_->get(k);
            if (sk == PageState::COMPRESSING || sk == PageState::EMPTY ||
                reinterpret_cast<uintptr_t>(vm_->pageAddress(k)) != a) {
                locks_->unlock(k);
                break;
            }
        }
        if (a < vhi) {
            unlockOthers(a);
            return false;
        }

        bool ok = !data || writeViaMem(reinterpret_cast<void*>(addr), data);
        int slot = -1;
        for (a = vlo; ok && a < vhi; a += kPageSize) {
            if (a == addr) continue;
            const size_t k = idxOf(a);
            if (states_->get(k) != PageState::COMPRESSED) continue;
            if (slot < 0 && (slot = acquireFaultSlot()) < 0) { ok = false; break; }
            noteDecompressed(engine_->decompressWithDCtx(
                slotDCtx(slot),
                compressed_[k].data, fault_slots_[slot].buf,
                compressed_[k].compressedSize(), kPageSize,
                compressed_[k].algorithm(), lookupSizeClass(k)));
            ok = writeViaMem(reinterpret_cast<void*>(a), fault_slots_[slot].buf);
        }
        if (slot >= 0) releaseFaultSlot(slot);
        if (ok) ok = vm::protectPages(reinterpret_cast<void*>(vlo), vhi - vlo, true, true);
        if (!ok) {
            unlockOthers(vhi);
            return false;
        }
        for (a = vlo; a < vhi; a += kPageSize) {
            if (a == addr) continue;
            const size_t k = idxOf(a);
            const PageState st = states_->get(k);
            if (st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW) {
                if (deferred_pending_ && deferred_pending_[k].exchange(false, std::memory_order_acq_rel))
                    deferred_pending_n_.fetch_sub(1, std::memory_order_relaxed);
                releaseBlob(k);
                compressed_[k] = {};
                if (shadow_tick_) shadow_tick_[k] = 0;
                if (page_tier_) page_tier_[k] = kTierNone;
                cold_count_[k] = refaultColdStart();
                noteRestored(k);
                states_->set(k, PageState::ACTIVE);   // last: see releaseCompressedPages
            } else if (st == PageState::ACTIVE_MONITORING) {
                if (group_unwatched_) group_unwatched_[k] = 1;
                states_->set(k, PageState::ACTIVE);
            }
            locks_->unlock(k);
        }
        if (vma_cap_run_restores_.fetch_add(1, std::memory_order_relaxed) == 0) {
            char buf[192];
            int n = smash::safe_snprintf(buf, sizeof(buf),
                "[smash WARN] near vm.max_map_count: restored the whole VMA of %zu "
                "pages around %p (an external mapping) instead of splitting it\n",
                static_cast<size_t>((vhi - vlo) / kPageSize), reinterpret_cast<void*>(addr));
            if (n > static_cast<int>(sizeof(buf)) - 1) n = static_cast<int>(sizeof(buf)) - 1;
            if (n > 0) (void)!::write(2, buf, (size_t)n);
        }
        return true;
    }
#endif

    // The VMA is usually exactly the run of inaccessible pages around the
    // fault (COMPRESSED or watched, bounded by RW pages), which the page
    // states give for free; that run goes first. /proc/self/maps is read
    // only when that mprotect needed a split (some page beyond the run shares
    // the mapping): at the 1 048 576-map cap of current Ubuntu and of CI the
    // read costs ~0.3 s of CPU (test_vma_exhaust: 295 ms for one restore,
    // where upstream measured at a 65 530 cap).
    bool restoreWholeVma([[maybe_unused]] size_t page_idx, [[maybe_unused]] const void* data) {
#ifdef __linux__
        const size_t contig = vm_->contigPages();
        if (page_idx >= contig)   // an external page (none in tracking mode: contig is 0 and so is every index)
            return contig ? restoreWholeVmaExternal(page_idx, data) : false;
        {
            size_t end = vm_->committedPages();
            if (end > contig) end = contig;
            if (end > states_->numPages()) end = states_->numPages();
            if (page_idx >= end) return false;
            auto inaccessible = [&](size_t j) {
                const PageState sj = states_->get(j);
                return sj == PageState::COMPRESSED || sj == PageState::ACTIVE_MONITORING;
            };
            size_t l = page_idx, r = page_idx + 1;
            while (l > 0 && page_idx - l < kMaxVmaRunPages / 2 && inaccessible(l - 1)) --l;
            while (r < end && r - page_idx - 1 < kMaxVmaRunPages / 2 && inaccessible(r)) ++r;
            bool split = false;
            if (restoreRange(page_idx, data, l, r, /*whole_vma=*/true, &split)) return true;
            if (!split) return false;   // a page was busy: retry the access, not the scan
        }
        const uintptr_t base = reinterpret_cast<uintptr_t>(vm_->base());
        uintptr_t vlo = 0, vhi = 0;
        if (!findVma(base + page_idx * kPageSize, &vlo, &vhi)) return false;
        size_t lo = vlo <= base ? 0 : (vlo - base) / kPageSize;
        size_t hi = (vhi - base + kPageSize - 1) / kPageSize;
        if (hi > contig) hi = contig;
        if (hi > states_->numPages()) hi = states_->numPages();
        // Bound the work. A clamped range may still need a split; then the
        // mprotect fails and we abort cleanly.
        if (page_idx - lo > kMaxVmaRunPages / 2) lo = page_idx - kMaxVmaRunPages / 2;
        if (hi - page_idx > kMaxVmaRunPages / 2) hi = page_idx + kMaxVmaRunPages / 2;
        return restoreRange(page_idx, data, lo, hi, /*whole_vma=*/true);
#else
        return false;
#endif
    }

    bool restoreNearCap([[maybe_unused]] size_t page_idx, [[maybe_unused]] const void* data) {
#ifdef __linux__
        const size_t contig = vm_->contigPages();
        if (page_idx >= contig) return false;  // external / tracking-mode page
        size_t end = vm_->committedPages();
        if (end > contig) end = contig;
        if (end > states_->numPages()) end = states_->numPages();
        if (page_idx >= end) return false;
        const PageState cls = states_->get(page_idx);
        if (cls != PageState::COMPRESSED && cls != PageState::ACTIVE_MONITORING) return false;
        const size_t limit = nearCapVmaLimit();
        // Run of pages in the faulting page's state, scanned at most `limit`
        // pages each way. An unlocked read: restoreRange rechecks under lock.
        size_t l = page_idx, r = page_idx + 1;
        while (l > 0 && page_idx - l < limit && states_->get(l - 1) == cls) --l;
        while (r < end && r - page_idx - 1 < limit && states_->get(r) == cls) ++r;
        const bool left_end = l == 0 || states_->get(l - 1) != cls;
        const bool right_end = r == end || states_->get(r) != cls;
        size_t lo, hi;
        if (left_end && right_end && r - l - 1 <= limit) {
            lo = l; hi = r;                                   // whole run: -2
        } else if (left_end && (!right_end || page_idx - l <= r - 1 - page_idx)) {
            lo = l; hi = page_idx + 1;                        // left piece: +0
        } else if (right_end) {
            lo = page_idx; hi = r;                            // right piece: +0
        } else {
            return false;  // both ends too far: no better than one page
        }
        if (hi - lo < 2) return false;  // nothing beyond the page itself
        return restoreRange(page_idx, data, lo, hi, /*whole_vma=*/false);
#else
        return false;
#endif
    }

#ifdef __linux__
    // Shared body of restoreWholeVma / restoreNearCap: restore [lo, hi),
    // which contains page_idx. See the comment above kMaxVmaRunPages.
    // `*needs_split` (if given) is set when everything was in place but the
    // final mprotect failed: [lo, hi) is not a whole VMA.
    bool restoreRange(size_t page_idx, const void* data, size_t lo, size_t hi,
                      bool whole_vma, bool* needs_split = nullptr) {
        if (unitWhole(page_idx)) return false;   // restoreUnit's, 2 MiB at a time
        const uintptr_t base = reinterpret_cast<uintptr_t>(vm_->base());
        const uintptr_t addr = base + page_idx * kPageSize;
        auto unlockOthers = [&](size_t end) {
            for (size_t k = lo; k < end; ++k)
                if (k != page_idx) locks_->unlock(k);
        };
        size_t j = lo;
        for (; j < hi; ++j) {
            if (j == page_idx) continue;
            if (!locks_->tryLock(j)) break;
            const PageState sj = states_->get(j);
            if (sj == PageState::COMPRESSING || sj == PageState::EMPTY || unitWhole(j)) {
                locks_->unlock(j);
                break;
            }
        }
        if (j < hi) {
            unlockOthers(j);
            return false;
        }

        bool ok = !data || writeViaMem(reinterpret_cast<void*>(addr), data);
        int slot = -1;
        for (size_t k = lo; ok && k < hi; ++k) {
            if (k == page_idx || states_->get(k) != PageState::COMPRESSED) continue;
            if (slot < 0 && (slot = acquireFaultSlot()) < 0) { ok = false; break; }
            noteDecompressed(engine_->decompressWithDCtx(
                slotDCtx(slot),
                compressed_[k].data, fault_slots_[slot].buf,
                compressed_[k].compressedSize(), kPageSize,
                compressed_[k].algorithm(), lookupSizeClass(k)));
            ok = writeViaMem(reinterpret_cast<void*>(base + k * kPageSize), fault_slots_[slot].buf);
        }
        if (slot >= 0) releaseFaultSlot(slot);
        if (ok) {
            ok = vm::protectPages(reinterpret_cast<void*>(base + lo * kPageSize),
                                  (hi - lo) * kPageSize, true, true);
            if (!ok && needs_split) *needs_split = true;
        }
        if (!ok) {
            unlockOthers(hi);
            return false;
        }
        testReopened(reinterpret_cast<void*>(base + lo * kPageSize), hi - lo);

        // Every page in [lo, hi) is now PROT_RW with correct contents.
        for (size_t k = lo; k < hi; ++k) {
            if (k == page_idx) continue;
            const PageState st = states_->get(k);
            if (st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW) {
                // A shadow's blob is only valid while writes fault; the page
                // is writable now, so the shadow is dropped too.
                if (deferred_pending_ && deferred_pending_[k].exchange(false, std::memory_order_acq_rel))
                    deferred_pending_n_.fetch_sub(1, std::memory_order_relaxed);
                releaseBlob(k);
                compressed_[k] = {};
                if (shadow_tick_) shadow_tick_[k] = 0;
                if (page_tier_) page_tier_[k] = kTierNone;
                cold_count_[k] = refaultColdStart();
                noteRestored(k);
                states_->set(k, PageState::ACTIVE);   // last: see releaseCompressedPages
            } else if (st == PageState::ACTIVE_MONITORING) {
                // Made writable with no write seen: like a group restore's
                // neighbours, its cold count must not grow while unwatched.
                if (group_unwatched_) group_unwatched_[k] = 1;
                states_->set(k, PageState::ACTIVE);
            }
            locks_->unlock(k);
        }
        if (vma_cap_run_restores_.fetch_add(1, std::memory_order_relaxed) == 0) {
            char buf[192];
            int n = smash::safe_snprintf(buf, sizeof(buf),
                "[smash WARN] near vm.max_map_count: restored %s of %zu "
                "pages around %p instead of splitting a VMA\n",
                whole_vma ? "whole VMA" : "run", hi - lo, reinterpret_cast<void*>(addr));
            if (n > static_cast<int>(sizeof(buf)) - 1) n = static_cast<int>(sizeof(buf)) - 1;
            if (n > 0) (void)!::write(2, buf, (size_t)n);
        }
        return true;
    }
#endif

    // Fault path: make a page whose backing already holds its live data
    // (ACTIVE / ACTIVE_MONITORING) writable. Caller holds the page lock.
    // At the VMA cap (ENOMEM) the remapPages fallback was wrong twice over:
    // it fails too (MAP_FIXED over part of a VMA also splits it), and if it
    // ever succeeded it replaced the live page with zeros. Restore the whole
    // VMA instead. Returns false if the page is still inaccessible. Near the
    // cap it tries restoreNearCap first, as handleFault does for compressed
    // pages.
    //
    // And never remapPages for any other refusal either (from upstream
    // #167; on macOS that was every refusal): the page then came back
    // accessible and zero. It stays as it is and the access faults again.
    bool makeResidentPageWritable([[maybe_unused]] size_t page_idx, void* page_addr) {
        if (testFailResidentMprotect(page_addr)) return false;
#ifdef __linux__
        const int split = page_idx < vm_->contigPages() ? inaccessibleNeighbors(page_idx) : 0;
        if (split > 0 && nearVmaCap() && restoreNearCap(page_idx, nullptr))
            return true;
        if (vm::protectPages(page_addr, kPageSize, true, true)) {
            noteFaultSplits(split);
            return true;
        }
        if (errno == ENOMEM) return restoreWholeVma(page_idx, nullptr);
        return false;
#else
        return vm::protectPages(page_addr, kPageSize, true, true);
#endif
    }

    // A fault that could not make its page accessible at the VMA cap (every
    // restore above failed: a neighbour's lock was busy, or a page in the
    // VMA was mid-compression or free) returns with the page in its old
    // state, a compressed page's blob intact, and no page lock held: the
    // access re-faults and retries. Upstream retries for ever; this branch
    // used to wait under the page lock and abort after 2 s. Here retries
    // yield, then sleep 1 ms, and a thread that has made no progress for
    // kCapStallMs says so and aborts as before: something keeps the VMA from
    // being restored, and silently spinning would hide it. Signal-safe.
    static constexpr uint64_t kCapStallMs = 2000;
    static uint64_t monoMs() {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<uint64_t>(ts.tv_sec) * 1000u + static_cast<uint64_t>(ts.tv_nsec) / 1000000u;
    }
    void capStall(void* page_addr) {
        const uint64_t now = monoMs() | 1;   // 0 means "not stalled"
        if (t_cap_stall_since_ms == 0) {
            t_cap_stall_since_ms = now;
            t_cap_stall_n = 0;
            pc_.restore_retries.fetch_add(1, std::memory_order_relaxed);
        } else if (now - t_cap_stall_since_ms > kCapStallMs) {
            char buf[224];
            int n = smash::safe_snprintf(buf, sizeof(buf),
                "[smash FATAL] page %p could not be made accessible for 2 s "
                "(vm.max_map_count exhausted, and neither its run nor its whole "
                "VMA could be restored); aborting\n", page_addr);
            if (n > static_cast<int>(sizeof(buf)) - 1) n = static_cast<int>(sizeof(buf)) - 1;
            if (n > 0) (void)!::write(2, buf, (size_t)n);
            abort();
        }
        if (++t_cap_stall_n <= 16) {
            sched_yield();
        } else {
            struct timespec ts = {0, 1000 * 1000};
#ifdef __linux__
            syscall(SYS_nanosleep, &ts, nullptr);
#else
            nanosleep(&ts, nullptr);
#endif
        }
    }
    static void capStallDone() {
        if (t_cap_stall_since_ms) [[unlikely]] t_cap_stall_since_ms = 0;
    }

    // Read pagemap entries for the smash region [start, end) and OR the
    // soft-dirty bit (PTE bit 55, exposed in pagemap bit 55) into
    // accessed_[i]. Reads in a single bulk pread; no syscall per page.
    void readSoftDirty(size_t start, size_t end) {
#ifdef __linux__
        if (pagemap_fd_ < 0 || end <= start) return;
        if (!vm_) return;
        const size_t contig_pages = vm_->contigPages();
        constexpr size_t kBatchPages = 4096;  // 32 KiB pagemap reads
        uint64_t buf[kBatchPages];
        // The first read after the probe (softDirtyWorks), whose clear took
        // the bit of every page written until then: a page that is in
        // memory or in swap (bits 63, 62) has been written, and that is all
        // there is to know. Read as unwritten, a page written in the
        // process's first second had its idle count a tick ahead for good.
        const uint64_t dirty = sd_seed_present_ ? (1ULL << 55) | (1ULL << 63) | (1ULL << 62)
                                                : (1ULL << 55);

        // Phase 1: Contiguous arena pages (can read in bulk)
        size_t contig_end = (end < contig_pages) ? end : contig_pages;
        // With an external page tracked, `end` lies past the whole arena
        // (external indices start behind it): the arena in use still ends
        // at the bump pointer, and the rest of the reservation was 33 MiB
        // of pagemap read per tick for a 16 GiB arena.
        if (const size_t bump = vm_->rawNextPage(); contig_end > bump) contig_end = bump;
        size_t i = start;
        while (i < contig_end) {
            size_t batch = contig_end - i;
            if (batch > kBatchPages) batch = kBatchPages;
            void* pa = vm_->pageAddress(i);
            if (!pa) { ++i; continue; }
            uint64_t pfn_off =
                (reinterpret_cast<uintptr_t>(pa) / kPageSize) *
                sizeof(uint64_t);
            ssize_t got = pread(pagemap_fd_, buf,
                                batch * sizeof(uint64_t), pfn_off);
            if (got <= 0) break;
            size_t got_pages = static_cast<size_t>(got) / sizeof(uint64_t);
            for (size_t k = 0; k < got_pages; ++k) {
                if (buf[k] & dirty) {
                    accessed_[i + k].store(true, std::memory_order_relaxed);
                }
            }
            i += got_pages;
            if (got_pages < batch) break;
        }

        // Phase 2: External pages (non-contiguous, must read individually)
        // External pages are at indices [contig_pages, end). Each has its own
        // virtual address from a separate mmap, so we can't batch-read pagemap.
        //
        // Skip if profile says external pages are hot — we won't compress them
        // anyway, so there's no point reading 130K pagemap entries per tick.
        if (external_pages_hot_from_profile_) {
            // Mark all external pages as accessed so phase2 skips them
            for (i = contig_pages; i < end; ++i) {
                accessed_[i].store(true, std::memory_order_relaxed);
            }
        } else {
            // A mapping's pages take consecutive slots, so consecutive
            // indices with consecutive addresses are read in one call (it
            // was one pread per page: a million a tick for 4 GiB tracked).
            // A page that is neither written (bit 55) nor in memory or in
            // swap (63, 62) was never touched, or its owner has thrown it
            // away: there is nothing to compress, and compressing it turned
            // its owner's first touch into a fault (the untouched part of a
            // MAP_NORESERVE reservation; from upstream #127). It counts as
            // written, so it never goes cold.
            if (start < contig_pages) start = contig_pages;
            for (i = start; i < end;) {
                const auto a0 = reinterpret_cast<uintptr_t>(vm_->pageAddress(i));
                if (!a0 || states_->get(i) == PageState::EMPTY) { ++i; continue; }
                size_t n = 1;
                while (i + n < end && n < kBatchPages &&
                       reinterpret_cast<uintptr_t>(vm_->pageAddress(i + n)) == a0 + n * kPageSize)
                    ++n;
                const ssize_t got = pread(pagemap_fd_, buf, n * sizeof(uint64_t),
                                          static_cast<off_t>(a0 / kPageSize * sizeof(uint64_t)));
                const size_t have = got > 0 ? static_cast<size_t>(got) / sizeof(uint64_t) : 0;
                for (size_t k = 0; k < have; ++k)
                    if ((buf[k] & dirty) || !(buf[k] & (3ULL << 62)))
                        accessed_[i + k].store(true, std::memory_order_relaxed);
                i += n;
            }
        }
#else
        (void)start; (void)end;
#endif
    }

    // Clear soft-dirty for the entire process. One syscall.
    void clearSoftDirty() {
#ifdef __linux__
        if (clear_refs_fd_ < 0) return;
        // "4\n" — see Documentation/admin-guide/mm/soft-dirty.rst.
        const char buf[3] = {'4', '\n', 0};
        (void)!write(clear_refs_fd_, buf, 2);
#endif
    }

    // ── Time-budget marginal-efficiency recompute ─────────────────────────
    //
    // Walks every (arena, size_class) bucket aggregated across workers and
    // sets `budget_decision_hint` to one of {EXPLORE, COMPRESS, SKIP} per
    // the SMASH_TIME_BUDGET_PCT design (TIME_BUDGET.md):
    //
    //   - count < 8                          → EXPLORE (always compress)
    //   - SMASH_TIME_BUDGET_PCT unset / 100  → COMPRESS (no skip; legacy)
    //   - otherwise: rank buckets by efficiency desc; admit while
    //     cumulative time_cost ≤ pct × elapsed_wall_us; reject the rest.
    //
    // Cost: O(B log B) where B = kNumArenas * kTotalBucketsPerArena ≤ 7680
    // (kMaxArenas=128 × (kNumClasses=52 + kNumLargeClasses=8)). With
    // kBudgetRecomputeEveryTicks=8 (one second cadence at 1Hz tick) the
    // amortized overhead is well under 1% even on the slowest machines.
    void recomputeMarginalEfficiency() {
        int budget_pct = getTimeBudgetPct();
        const size_t total = static_cast<size_t>(kNumArenas) * kTotalBucketsPerArena;

        // Aggregate per-bucket counters across workers. Worker 0 is the
        // canonical sink for cross-thread updates (fault decompress path),
        // but worker N's compressPage writes to its own slot — sum them.
        struct BucketAgg {
            uint32_t bidx;
            uint32_t count;
            uint64_t bytes_saved;
            uint64_t time_cost_us;
            uint32_t efficiency_x256;  // bytes_saved/time_cost × 256, saturated
        };
        // Bucket count is bounded; allocate from bootstrap once and reuse.
        // Simplest: stack-allocate up to a reasonable cap. kMaxArenas *
        // kTotalBucketsPerArena = 128 * 60 = 7680 entries × 32 B = 240 KB
        // — too big for stack. Use a static-thread-local heap-bootstrapped
        // buffer since this only runs on the coordinator thread.
        // A member, not a function-local static: two compressors in one
        // process (the unit tests) shared the buffer, each coordinator
        // writing its own buckets into it.
        BucketAgg* aggs = static_cast<BucketAgg*>(eff_aggs_);
        if (!aggs) {
            aggs = bootstrapArray<BucketAgg>(total, "aggs");
            eff_aggs_ = aggs;
        }

        // Only a bucket with any signal gets an entry (n_aggs of them; from
        // upstream #153): an entry per bucket wrote the whole table, 240 KB,
        // at every recompute. A bucket without one has count 0 and no
        // efficiency; its decision is EXPLORE, which is what it gets below
        // if it ever had another.
        size_t n_aggs = 0;
        for (size_t i = 0; i < total; ++i) {
            uint32_t cnt = 0;
            uint64_t bs = 0, tc = 0;
            auto add = [&](CompressWorker& worker) {
                auto& s = worker.sc_stats[i];
                cnt += s.count;
                bs += s.bytes_saved_total.load(std::memory_order_relaxed);
                tc += s.time_cost_total_us.load(std::memory_order_relaxed);
            };
            forEachDefaultWorker(add);
            forEachNodeCompressWorker(add);
            if (cnt == 0 && bs == 0 && tc == 0) {
                auto& pub = bucket_pub_[i];
                if (pub.budget_decision_hint.load() != SizeClassStats::kBudgetExplore)
                    pub.budget_decision_hint = SizeClassStats::kBudgetExplore;
                continue;
            }
            uint32_t eff_x256 = 0;
            // Treat zero time_cost as "no signal" — let exploration keep going.
            if (tc > 0) {
                uint64_t e = (bs * 256ULL) / tc;
                eff_x256 = (e > 0xFFFFu) ? 0xFFFFu : static_cast<uint32_t>(e);
            }
            aggs[n_aggs++] = BucketAgg{static_cast<uint32_t>(i), cnt, bs, tc, eff_x256};
        }

        // Publish the efficiency (saveProfileFile persists it as a warm-start
        // hint) and, below, the decision, to the one table every worker
        // reads (bucket_pub_). They were fields of each worker's sc_stats,
        // written for every bucket with signal into every worker's table,
        // so the tables of workers that never compress were resident where
        // any bucket had signal: 940 KiB of sc_stats under Redis on 8 CPUs.
        // A store only where the value changes, as before.
        for (size_t k = 0; k < n_aggs; ++k) {
            const auto eff = static_cast<uint16_t>(aggs[k].efficiency_x256);
            auto& pub = bucket_pub_[aggs[k].bidx];
            if (pub.efficiency_x256.load() != eff) pub.efficiency_x256 = eff;
        }

        // Default decision when budget knob is unset: COMPRESS for every
        // bucket past exploration. Keeps behavior unchanged from legacy.
        auto setHint = [&](size_t i, uint8_t hint) {
            auto& pub = bucket_pub_[i];
            if (pub.budget_decision_hint.load() != hint) pub.budget_decision_hint = hint;
        };

        if (budget_pct < 0 || budget_pct >= 100) {
            for (size_t k = 0; k < n_aggs; ++k) {
                uint8_t hint = (aggs[k].count < 8)
                    ? SizeClassStats::kBudgetExplore
                    : SizeClassStats::kBudgetCompress;
                setHint(aggs[k].bidx, hint);
            }
            return;
        }

        // Available compress budget = elapsed_wall_us × pct / 100.
        auto now = std::chrono::steady_clock::now();
        uint64_t elapsed_us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                now - start_steady_time_).count());
        // Avoid degenerate boot-up cases where elapsed is zero.
        if (elapsed_us < 1000) elapsed_us = 1000;
        uint64_t available_us =
            (elapsed_us * static_cast<uint64_t>(budget_pct)) / 100ULL;

        // Rank buckets with count >= 8 by efficiency desc. Buckets with
        // count < 8 are EXPLORE (always-compress) and don't enter the sort.
        // Use a flat in-place insertion sort: B ≤ ~4600 and only the
        // count >= 8 subset participates, so we expect << 1k entries.
        // Re-purpose `aggs` as the sort buffer by partitioning in-place.
        size_t n_rank = 0;
        for (size_t i = 0; i < n_aggs; ++i) {
            if (aggs[i].count >= 8) {
                if (n_rank != i) std::swap(aggs[n_rank], aggs[i]);
                ++n_rank;
            }
        }
        // Stable partial sort by efficiency desc on aggs[0..n_rank).
        // std::sort with a comparator is fine — coordinator thread, not
        // a hot path.
        std::sort(aggs, aggs + n_rank, [](const BucketAgg& a, const BucketAgg& b) {
            return a.efficiency_x256 > b.efficiency_x256;
        });

        uint64_t budget_used = 0;
        size_t n_compress = 0, n_skip = 0;
        // Accept while cumulative time fits the budget. Buckets with no
        // observed time_cost (tc=0) are admitted for free — they'll either
        // compress productively (and accumulate cost in future ticks) or
        // turn out hot and fail fast.
        for (size_t k = 0; k < n_rank; ++k) {
            uint64_t inc = aggs[k].time_cost_us;
            if (budget_used + inc <= available_us) {
                budget_used += inc;
                setHint(aggs[k].bidx, SizeClassStats::kBudgetCompress);
                ++n_compress;
            } else {
                setHint(aggs[k].bidx, SizeClassStats::kBudgetSkip);
                ++n_skip;
            }
        }
        // Optional one-line summary to stderr per recompute under SMASH_DEBUG=1.
        // Splits the count into slab vs large-alloc buckets so we can see at
        // a glance whether the gating is firing on large allocs (the case
        // for SMASH_LARGE_ONLY workloads).
        if (debug_enabled_) {
            size_t n_compress_lg = 0, n_skip_lg = 0, n_explore_lg = 0;
            size_t n_rank_lg = 0;
            for (size_t i = 0; i < total; ++i) {
                size_t bucket_in_arena = i % kTotalBucketsPerArena;
                if (bucket_in_arena < kNumClasses) continue;  // slab bucket
                uint8_t hint = bucket_pub_[i].budget_decision_hint;
                if (worker(0).sc_stats[i].count >= 8) ++n_rank_lg;
                if (hint == SizeClassStats::kBudgetCompress) ++n_compress_lg;
                else if (hint == SizeClassStats::kBudgetSkip) ++n_skip_lg;
                else ++n_explore_lg;
            }
            char dbg[300];
            int dn = smash::safe_snprintf(dbg, sizeof(dbg),
                "[smash budget] tick=%u pct=%d elapsed_us=%llu avail_us=%llu "
                "buckets=%zu (%dx%d) n_rank=%zu compress=%zu skip=%zu explore=%zu "
                "large(rank=%zu compress=%zu skip=%zu explore=%zu)\n",
                tick_counter_, budget_pct,
                (unsigned long long)elapsed_us,
                (unsigned long long)available_us,
                total, kNumArenas, kTotalBucketsPerArena,
                n_rank, n_compress, n_skip, total - n_rank,
                n_rank_lg, n_compress_lg, n_skip_lg, n_explore_lg);
            if (dn > 0) (void)!write(2, dbg, (size_t)dn);
        }
        // Buckets that didn't make the rank cut (count < 8) are EXPLORE.
        // They sit at the tail of `aggs` after the partition.
        for (size_t k = n_rank; k < total; ++k) {
            setHint(aggs[k].bidx, SizeClassStats::kBudgetExplore);
        }
    }

    // ── Deferred madvise helpers ──────────────────────────────────────────

    // Queue a just-COMPRESSED page for deferred madvise. Caller MUST have
    // already transitioned state to COMPRESSED (the bit is consumed under
    // the per-page lock by the sweeper, which double-checks state before
    // dropping backing).
    [[gnu::always_inline]]
    inline void deferMadvise(size_t page_idx) {
        deferred_queue_tick_[page_idx] = tick_counter_;
        if (!deferred_pending_[page_idx].exchange(true, std::memory_order_acq_rel))
            deferred_pending_n_.fetch_add(1, std::memory_order_relaxed);
    }

    // Sweep the deferred-madvise queue. Called once per tick at the END of
    // tick(). For each pending page whose TTL has elapsed and whose state
    // is still COMPRESSED, drop the backing pages with madvise(DONTNEED).
    // The per-page lock provides ordering against handleFault and
    // releaseCompressedPages, both of which clear the pending bit BEFORE
    // any state transition out of COMPRESSED.
    // Max contiguous pages coalesced into one mprotect/madvise in the sweeper.
    // A single mprotect(PROT_NONE) over a contiguous run produces ONE VMA split
    // instead of one-per-page. Without this, a workload that compresses many
    // scattered cold pages (e.g. large in-memory SQLite) exhausts
    // vm.max_map_count (~65530 default): each per-page mprotect splits a VMA,
    // and once the cap is hit every subsequent mprotect/mmap/pwrite fails with
    // ENOMEM, which used to crash restorePageContents()'s fallback memcpy.
    // 512 pages = 2 MiB bounds the per-batch lock-hold time.
    static constexpr size_t kSweepCoalesceMax = 512;

    // vm.max_map_count, read once. Cap on VMAs per process; each per-page
    // mprotect(PROT_NONE) splits a VMA toward this limit.
    static long vmaMaxMapCount() {
        static const long cap = []{
#ifdef __linux__
            // Raw syscalls, no stdio (see readVmaCount).
            int fd = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/sys/vm/max_map_count",
                                              O_RDONLY | O_CLOEXEC));
            if (fd < 0) return 65530L;
            char buf[32];
            const ssize_t r = syscall(SYS_read, fd, buf, sizeof(buf) - 1);
            syscall(SYS_close, fd);
            long n = 0;
            for (ssize_t k = 0; k < r && buf[k] >= '0' && buf[k] <= '9'; ++k) n = n * 10 + (buf[k] - '0');
            return n > 0 ? n : 65530L;
#else
            return 65530L;
#endif
        }();
        return cap;
    }

    long vmaEstimate() const { return vma_estimate_.load(std::memory_order_relaxed); }
    void noteVmas(long n) { vma_estimate_.fetch_add(n, std::memory_order_relaxed); }
    // Re-read the real count when it is due: every second once the estimate
    // is within a quarter of the cap, otherwise at most every 20x the last
    // read's cost (and at least a second). One thread reads; the others keep
    // using the estimate. Merges (decompression) are not tracked, so the
    // estimate only errs high between reads — the safe direction.
    void syncVmaEstimate(bool force = false) {
        const auto now_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
        const long cap = vmaMaxMapCount();
        const bool near_cap = vmaEstimate() >= cap - cap / 4;
        uint64_t interval = 1000;
        if (!near_cap) {
            const uint64_t by_cost = 20ull * vma_read_cost_ms_.load(std::memory_order_relaxed);
            if (by_cost > interval) interval = by_cost;
        }
        const uint64_t last = vma_synced_ms_.load(std::memory_order_relaxed);
        if (!force && last != 0 && now_ms - last < interval) return;
        bool expected = false;
        if (!vma_syncing_.compare_exchange_strong(expected, true, std::memory_order_acquire))
            return;
        const auto t0 = std::chrono::steady_clock::now();
        const long n = readVmaCount();
        const auto cost = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        vma_estimate_.store(n, std::memory_order_relaxed);
        vma_read_cost_ms_.store(static_cast<uint32_t>(cost), std::memory_order_relaxed);
        vma_synced_ms_.store(now_ms, std::memory_order_relaxed);
        vma_syncing_.store(false, std::memory_order_release);
    }

    // Current VMA count for this process (lines in /proc/self/maps). Linux
    // only; returns 0 elsewhere so callers treat the budget as unbounded.
    // Costly with many mappings: callers go through syncVmaEstimate().
    //
    // Raw syscalls, no stdio (upstream #94). The stdio version read 0 on
    // Graviton whenever the count was high (Python heap teardown at 60K+
    // maps), which silently disabled every guard that uses it. Here fopen's
    // FILE comes from the managed heap too, inside the compressor.
    static long readVmaCount() {
#ifdef __linux__
        int fd = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/maps",
                                          O_RDONLY | O_CLOEXEC));
        if (fd < 0) return 0;
        long n = 0;
        char buf[4096];
        ssize_t r;
        while ((r = syscall(SYS_read, fd, buf, sizeof(buf))) > 0)
            for (ssize_t k = 0; k < r; ++k) n += buf[k] == '\n';
        syscall(SYS_close, fd);
        return n;
#else
        return 0;
#endif
    }

    // True if `dir` is a real-disk filesystem (NOT tmpfs/ramfs). A spill file on
    // a RAM-backed fs defeats the purpose (it costs RAM/swap, not disk).
    static bool isRealDiskDir(const char* dir) {
#ifdef __linux__
        struct statfs sfs;
        if (statfs(dir, &sfs) != 0) return false;
        auto t = static_cast<unsigned long>(sfs.f_type);
        if (t == TMPFS_MAGIC || t == RAMFS_MAGIC) return false;
        return true;
#else
        (void)dir;
        return false;
#endif
    }

    // One-shot setup of the file-backed spill store. Runs on the compressor
    // thread (never the signal handler), so open/statfs/fallocate/mmap and a
    // BootstrapAlloc metadata array are all fine. On ANY failure it gives up
    // permanently (spill_init_done_ = true, spill_ stays !ready) and the caller
    // falls back to anonymous storage — never crashes. Returns spill_.ready().
    bool ensureSpillReady() {
#ifdef __linux__
        if (spill_.ready()) return true;
        if (spill_init_done_) return false;   // already tried and gave up
        spill_init_done_ = true;
        if (!cfg_spill_) return false;

        // Pick a real-disk directory. SMASH_SPILL_DIR wins if it's real disk;
        // else /var/tmp (FHS persistent, real disk by convention — NOT /tmp,
        // commonly tmpfs), else cwd. Reject tmpfs/ramfs (see isRealDiskDir).
        const char* dir = nullptr;
        if (cfg_spill_dir_ && isRealDiskDir(cfg_spill_dir_)) {
            dir = cfg_spill_dir_;
        } else if (isRealDiskDir("/var/tmp")) {
            dir = "/var/tmp";
        } else if (isRealDiskDir(".")) {
            dir = ".";
        }
        if (!dir) return false;   // no real-disk dir available → disable

        // Create unique file, then unlink immediately: the inode is freed on
        // close/exit/crash, guaranteeing cleanup and no stray files.
        char path[4096];
        int n = smash::safe_snprintf(path, sizeof(path), "%s/smash-spill.%d.XXXXXX",
                                     dir, (int)getpid());
        if (n <= 0 || (size_t)n >= sizeof(path)) return false;
        int fd = mkostemp(path, O_CLOEXEC);
        if (fd < 0) return false;
        unlink(path);

        // Size the file to the cap, rounded down to whole 16 MB regions.
        size_t region = SpillStore::regionSize();
        size_t cap = (size_t)(cfg_spill_max_mb_ > 0 ? cfg_spill_max_mb_ : 1024)
                     * 1024 * 1024;
        size_t map_size = (cap / region) * region;
        if (map_size < region) map_size = region;
        // Pre-fallocate REAL blocks (not sparse) so ENOSPC surfaces here as a
        // failure rather than as SIGBUS on a later write through the mapping.
        if (fallocate(fd, 0, 0, (off_t)map_size) != 0) {
            close(fd);
            return false;   // disk too full to reserve → disable, fall back
        }
        void* map = mmap(nullptr, map_size, PROT_READ | PROT_WRITE,
                         MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) {
            close(fd);
            return false;
        }
        // Out-of-band region metadata from BootstrapAlloc (never freed; fine —
        // one-shot, bounded by map_size/16MB entries, e.g. 64 for a 1 GiB cap).
        size_t meta_bytes = SpillStore::metadataBytesFor(map_size);
        void* meta = BootstrapAlloc::instance().allocate(
            meta_bytes, alignof(SpillStore::Region));
        if (!meta) {
            munmap(map, map_size);
            close(fd);
            return false;
        }
        if (!spill_.init(fd, map, map_size,
                         reinterpret_cast<SpillStore::Region*>(meta),
                         map_size / region)) {
            munmap(map, map_size);
            close(fd);
            return false;
        }
        spill_fd_ = fd;
        spill_map_ = map;
        spill_map_size_ = map_size;
        spill_meta_ = reinterpret_cast<SpillStore::Region*>(meta);
        return true;
#else
        return false;
#endif
    }

    // Release the compressed blob for page_idx to the correct store. A
    // kTierSpilled blob lives in the file-backed SpillStore; everything else is
    // in the anonymous CompressStore. Centralizes the discriminator so no
    // release site has to special-case spill. Does NOT clear compressed_[] or
    // page_tier_ — callers already do that as today.
    // Relocate a very-cold page's compressed blob from the anonymous
    // CompressStore into the file-backed SpillStore (clean, kernel-evictable
    // page cache). Plain byte copy of the existing blob — no recompression, no
    // savings gate. Holds the per-page lock so it's serialized against the
    // fault handler (which reads compressed_[i].data under the same lock).
    // Best-effort: on spill exhaustion / not-ready it leaves the page anonymous.
    void maybeSpillPage(size_t page_idx) {
        // A blob in a node store stays on its node.
        if (blobIsNodeLocal(page_idx) || !ensureSpillReady()) return;
        if (!locks_->tryLock(page_idx)) return;  // contended → try a later tick
        // Re-check under lock: still COMPRESSED, still a terminal anonymous tier.
        if (states_->get(page_idx) != PageState::COMPRESSED ||
            !page_tier_ ||
            (page_tier_[page_idx] != kTierDeep &&
             page_tier_[page_idx] != kTierFastTried)) {
            locks_->unlock(page_idx);
            return;
        }
        void* old_data = compressed_[page_idx].data;
        size_t old_alloc = compressed_[page_idx].alloc_size;
        size_t csz = compressed_[page_idx].compressedSize();
        CompressAlgo algo = compressed_[page_idx].algorithm();
        if (!old_data || spill_.contains(old_data)) {  // nothing to do / already spilled
            locks_->unlock(page_idx);
            return;
        }
        size_t new_alloc = 0;
        void* new_data = spill_.store(old_data, csz, &new_alloc, page_idx);
        if (!new_data) { locks_->unlock(page_idx); return; }  // spill full → keep anon
        compressed_[page_idx].set(new_data, csz, new_alloc, algo);
        page_tier_[page_idx] = kTierSpilled;
        spilled_count_.fetch_add(1, std::memory_order_relaxed);
#ifdef __linux__
        if (cfg_spill_pageout_) {
            auto a = reinterpret_cast<uintptr_t>(new_data);
            uintptr_t s = a & ~(uintptr_t)(kPageSize - 1);
            size_t len = (a + csz) - s;
            len = (len + kPageSize - 1) & ~(size_t)(kPageSize - 1);
            (void)vm::rawMadvise(reinterpret_cast<void*>(s), len, MADV_PAGEOUT);
        }
#endif
        locks_->unlock(page_idx);
        // Release the old anonymous blob outside the page lock is unnecessary
        // (release takes the shard lock, not the page lock); do it here while we
        // still hold nothing that conflicts. Safe: we already repointed
        // compressed_[page_idx], so no fault can reach old_data.
        storeOfBlob(page_idx)->release(old_data, old_alloc, page_idx);
    }

    // Blob store compaction. Each store marks its regions that are mostly
    // holes (CompressStore::markDraining); returns how many are draining.
    size_t markDrainingRegions() {
        size_t n = store_ ? store_->markDraining() : 0;
#if defined(__linux__)
        for (uint32_t g = 0; g < vm::kMaxNumaNodes; ++g)
            if (NodeGroup* ng = __atomic_load_n(&node_groups_[g], __ATOMIC_ACQUIRE))
                if (ng->store) n += ng->store->markDraining();
#endif
        return n;
    }

    // Each store returns the pages its released blobs left wholly dead
    // (CompressStore::trim). End of tick, on the coordinator.
    void trimStores() {
        if (store_) store_->trim();
#if defined(__linux__)
        for (uint32_t g = 0; g < vm::kMaxNumaNodes; ++g)
            if (NodeGroup* ng = __atomic_load_n(&node_groups_[g], __ATOMIC_ACQUIRE))
                if (ng->store) ng->store->trim();
#endif
    }

    // Phase 1, for a compressed or shadow page while some region drains: if
    // its blob is in a draining region, copy it into the same store's
    // survivor region (storeMoved), repoint the page and release the old blob, so
    // the region empties and is decommitted. Under the page lock, like every
    // reader of compressed_[]; a contended page waits for a later tick. The
    // owner store is kept, so a node store's blob stays on its node.
    void moveBlobOutOfDraining(size_t i) {
        void* old = compressed_[i].data;
        if (!old || (page_tier_ && page_tier_[i] == kTierSpilled) || spill_.contains(old) ||
            !CompressStore::draining(old))
            return;
        if (!locks_->tryLock(i)) return;
        const PageState st = states_->get(i);
        old = compressed_[i].data;
        if ((st != PageState::COMPRESSED && st != PageState::COMPRESSED_SHADOW) || !old ||
            (page_tier_ && page_tier_[i] == kTierSpilled) || spill_.contains(old) ||
            !CompressStore::draining(old)) {
            locks_->unlock(i);
            return;
        }
        const size_t csz = compressed_[i].compressedSize();
        const size_t old_alloc = compressed_[i].alloc_size;
        CompressStore* const owner = CompressStore::ownerOf(old);
        size_t new_alloc = 0;
        void* moved = owner->storeMoved(old, csz, &new_alloc, i);
        if (!moved) { locks_->unlock(i); return; }
        compressed_[i].set(moved, csz, new_alloc, compressed_[i].algorithm());
        locks_->unlock(i);
        owner->release(old, old_alloc, i);
        pcAdd(pc_.blob_moved, 1);
        pcAdd(pc_.blob_moved_bytes, csz);
    }

    void releaseBlob(size_t page_idx) {
        // Zero-page sentinel: no blob was ever stored.
        if (!compressed_[page_idx].data) return;
        if (page_tier_ && page_tier_[page_idx] == kTierSpilled) {
            spill_.release(compressed_[page_idx].data,
                           compressed_[page_idx].alloc_size, page_idx);
            spilled_count_.fetch_sub(1, std::memory_order_relaxed);
        } else {
            storeOfBlob(page_idx)->release(compressed_[page_idx].data,
                                           compressed_[page_idx].alloc_size, page_idx);
            if (blob_node_) blob_node_[page_idx] = 0;
        }
    }

    void sweepDeferredMadvise() {
        if (!deferMadviseEnabled() || !deferred_pending_) return;
        if (deferred_pending_n_.load(std::memory_order_relaxed) == 0) return;
        const uint32_t now = tick_counter_;
        const uint32_t ttl = deferMadviseTicks();
        const size_t total = vm_->committedPages();
        pc_.sweep_scan_pages.fetch_add(total, std::memory_order_relaxed);

        // Mid-sweep VMA budget. This sweep is where deferred-madvise mode
        // actually issues mprotect(PROT_NONE) — each contiguous run splits
        // ~1 VMA. It runs EVERY tick (not gated by the tick-start defer_phases
        // guard), so on a hot/cold-interleaved workload (large in-memory
        // sqlite) it can split thousands of VMAs within a single tick and blow
        // past vm.max_map_count before the next tick's guard ever runs. When
        // that happened, mprotect started returning ENOMEM; the restore
        // fallback then bailed (no wild-store crash) but left the page
        // unrestorable → the faulting access re-faulted forever → LIVELOCK.
        //
        // Fix: bound VMA creation WITHIN the sweep. Read the live count once,
        // estimate +1 per run we apply, and stop arming new PROT_NONE regions
        // once we're within cfg_vma_margin_ of the cap. Pages left unswept stay
        // COMPRESSED+pending and are picked up a later tick, by which point
        // fault-driven decompression (which mprotect(PROT_RW)s pages and MERGES
        // their VMAs back) has freed headroom. Re-sync the real count every
        // kVmaResyncRuns runs to correct estimate drift (merges/other mmaps).
        long vma_now = vmaEstimate();
        const long vma_cap = vmaMaxMapCount() - cfg_vma_margin_;
        long applied_since_resync = 0;
        constexpr long kVmaResyncRuns = 256;

        // Buffer of page indices in the current contiguous run we hold locks on.
        size_t run[kSweepCoalesceMax];
        size_t i = 0;
        // Never-allocated contiguous pages [bump, contig) hold no pending bit;
        // with external pages tracked, total spans them — skip the gap.
        const size_t gap_lo = vm_->rawNextPage(), gap_hi = vm_->contigPages();
        while (i < total) {
            if (i >= gap_lo && i < gap_hi) { i = gap_hi; continue; }
            // VMA budget: stop arming new PROT_NONE regions when near the cap.
            // Leave remaining pending pages for a later tick (no crash, no
            // livelock — they're still COMPRESSED and fault-decompress fine).
            if (vma_cap > 0 && vma_now >= vma_cap) break;

            // Find the start of an eligible run.
            if (!deferred_pending_[i].load(std::memory_order_acquire) ||
                (now - deferred_queue_tick_[i] < ttl)) { ++i; continue; }

            // Greedily extend a CONTIGUOUS run of eligible+lockable pages.
            // Locks are acquired in strictly ascending page-index order, and
            // handleFault only ever holds a single page lock (blocking), so
            // there is no cross-page deadlock. Pages that fail any check break
            // the run (so the mprotect range stays contiguous AND uniform).
            //
            // ADDRESS contiguity — not just index contiguity — is required: the
            // flush below issues ONE mprotect/madvise over [pageAddress(run[0]),
            // +n*kPageSize). For contiguous-arena pages, index i maps to
            // base_+i*kPageSize, so consecutive indices are consecutive
            // addresses. But SMASH_TRACK_EXTERNAL pages get indices by
            // registration order (contig_pages_+local) and pageAddress() returns
            // their arbitrary registered mmap address, so consecutive external
            // indices are NOT adjacent in memory. Coalescing them would make the
            // single range walk off the first page's mapping into foreign memory
            // (issue #84's secondary bug). Require each page's address to equal
            // the previous page's address + kPageSize; a break here degrades
            // external pages to correct single-page runs while leaving the arena
            // fast path untouched. (protectPages only bounds-checks size<=4096,
            // so a multi-page external run would silently escape its guard.)
            size_t n = 0;
            size_t j = i;
            uintptr_t expect_addr = 0;
            while (j < total && n < kSweepCoalesceMax) {
                if (!deferred_pending_[j].load(std::memory_order_acquire) ||
                    (now - deferred_queue_tick_[j] < ttl))
                    break;                         // not eligible → end run
                // Address-contiguity gate (checked before locking so a
                // non-adjacent page simply ends the run without churn).
                void* aj = vm_->pageAddress(j);
                auto uaj = reinterpret_cast<uintptr_t>(aj);
                if (!aj) break;                    // no mapping → end run
                if (n > 0 && uaj != expect_addr) break;  // address gap → end run
                if (!locks_->tryLock(j)) break;    // contended → end run
                // Re-check under lock; on mismatch drop this page and end run.
                if (!deferred_pending_[j].load(std::memory_order_acquire) ||
                    states_->get(j) != PageState::COMPRESSED) {
                    // Defensively clear a stale pending bit; state moved on.
                    if (deferred_pending_[j].exchange(false, std::memory_order_acq_rel)) deferred_pending_n_.fetch_sub(1, std::memory_order_relaxed);
                    locks_->unlock(j);
                    break;
                }
                run[n++] = j;
                expect_addr = uaj + kPageSize;
                ++j;
            }

            if (n == 0) { ++i; continue; }

            // All `n` pages [run[0]..run[n-1]] are contiguous, COMPRESSED, and
            // locked by us. Clear their pending bits, then issue ONE
            // mprotect(PROT_NONE) + ONE madvise over the whole 4 KiB*n range —
            // a single VMA split instead of n.
            for (size_t k = 0; k < n; ++k)
                if (deferred_pending_[run[k]].exchange(false, std::memory_order_acq_rel)) deferred_pending_n_.fetch_sub(1, std::memory_order_relaxed);
            void* base = vm_->pageAddress(run[0]);
            if (base) {
                size_t bytes = n * kPageSize;
                // Dropped only once it is PROT_NONE (a fresh PROT_NONE
                // mapping has nothing left to drop): at vm.max_map_count
                // both can be refused, and a page dropped while accessible
                // reads zero with no fault. Its pending bit is clear, so it
                // keeps its frame beside its blob until it is used or freed.
                if (vm::protectPages(base, bytes, false, false))
                    dropInaccessible(base, bytes);
                else
                    (void)vm::remapPages(base, bytes, false, false);
                // One contiguous PROT_NONE run splits at most ~2 VMAs (a slice
                // out of the middle of a larger RW region). Charge 2 to stay
                // conservative; resync to the real count periodically.
                vma_now += 2;
                noteVmas(2);
                if (++applied_since_resync >= kVmaResyncRuns) {
                    syncVmaEstimate();       // rate-limited, shared
                    vma_now = vmaEstimate();
                    applied_since_resync = 0;
                }
            }
            for (size_t k = 0; k < n; ++k)
                locks_->unlock(run[k]);

            i = j;  // resume after the run (j == run[n-1]+1, or the break point)
        }
    }

    // ── Tick ──────────────────────────────────────────────────────────────

    __attribute__((cold)) void tick() {
#ifdef SMASH_RETENTION_TRACE
        rtrace::dump(false);
#endif
        // The kill switch first: while it is off a tick is not a tick (no
        // clock, no phase), and a wake ahead of the interval does only this.
        if (killSwitchTick()) [[unlikely]] return;
        ++tick_counter_;
        // Two ticks before a page can have reached the cold floor (at once
        // where Phase 3 watches every page), the hand-outs start looking
        // at their pages: see armAllocSettle.
        if (cfg_alloc_settle_ && !g_alloc_settle_armed.load(std::memory_order_relaxed) &&
            (tick_counter_ + 2 >= coldFloor() || write_tracker_ == WriteTracker::kProtRead ||
             write_tracker_ == WriteTracker::kNone)) [[unlikely]]
            armAllocSettle();
        if (be_win_ && thrash_window_ && (tick_counter_ % kBeRecomputeTicks) == 0) [[unlikely]]
            recomputeBreakEvenWindows();
        if (cg_active_) [[unlikely]] cgroupTick();
        {
            const auto now = std::chrono::steady_clock::now();
            uint64_t ms = kCompressIntervalMs;
            if (test_next_tick_ms_) {
                ms = test_next_tick_ms_;
                test_next_tick_ms_ = 0;
            } else if (last_tick_start_.time_since_epoch().count() != 0) {
                ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - last_tick_start_).count());
            }
            last_tick_start_ = now;
            uint64_t inc = (ms + kCompressIntervalMs / 2) / kCompressIntervalMs;
            if (inc < 1) inc = 1;
            if (inc > 255) inc = 255;
            tick_inc_ = static_cast<uint32_t>(inc);
            nominal_clock_ += tick_inc_;
            if (adaptive_ref_pages_ || observe_)
                resident_pages_last_ = p1_resident_acc_.exchange(0, std::memory_order_relaxed);
            // One floor per tick for every phase: SMASH_ADAPTIVE_COLD's, then
            // the refault budget's multiplier (SMASH_MAX_FAULT_RATE).
            if (adaptive_ref_pages_ || cfg_slo_on_) cold_floor_now_ = coldFloorLive();
            // SMASH_WRITE_TRACK=idle scans a slice every K ticks: what it
            // credits is the nominal time of the last K ticks.
            idle_inc_ring_[tick_counter_ % kIdleScanMaxTicks] = tick_inc_;
            const uint32_t k = idleScanTicks();
            uint32_t sum = 0;
            for (uint32_t j = 0; j < k; ++j)
                sum += idle_inc_ring_[(tick_counter_ + kIdleScanMaxTicks - j) % kIdleScanMaxTicks];
            idle_scan_elapsed_ = sum;
        }
        if (pre_tick_fn_) pre_tick_fn_(pre_tick_ctx_);
        if (fault_handler_) fault_handler_->ensureInstalled();
        // Time-budget recompute is cheap (~144-4600 buckets sorted) and only
        // runs every kBudgetRecomputeEveryTicks ticks. When the budget knob
        // is unset this still runs but the inner loop short-circuits to the
        // legacy "all buckets COMPRESS" branch — so cost stays negligible.
        if ((tick_counter_ % kBudgetRecomputeEveryTicks) == 0) {
            StepTimer st(pc_, kStepEfficiency);
            recomputeMarginalEfficiency();
        }
        // SMASH_DEFER_PHASES_MS=NNN: skip Phase 2 (compress) and Phase 3
        // (monitor PROT_READ) for the first NNN ms after start(). Useful
        // for workloads that establish IPC channels at startup with
        // buffers in smash-managed pages — once those buffers are no
        // longer hot, normal compressor operation resumes. Phase 1
        // (access tracking bookkeeping) still runs.
        const int defer_ms = cfg_defer_phases_ms_;
        static const auto start_time = std::chrono::steady_clock::now();
        bool defer_phases = false;
        if (defer_ms > 0) {
            auto now = std::chrono::steady_clock::now();
            auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - start_time).count();
            defer_phases = (elapsed_ms < defer_ms);
        }

        // VMA-cap guard. Each compressed page creates at least one VMA
        // boundary in /proc/self/maps; Linux's vm.max_map_count (default
        // 65530) caps total VMAs in a process. When we get within
        // kVmaSafetyMargin of the cap, mprotect starts failing with
        // ENOMEM, which has caused data corruption in walrus on big
        // HLOs (cut_batch-norm-training_33). Skip Phase 2 (compress) and
        // Phase 3 (PROT_READ monitor) entirely when we're close — better
        // to lose RSS savings than corrupt the host application.
        //
        // This tick-start check is the COARSE guard; the sweep itself
        // (sweepDeferredMadvise, where deferred-madvise mode actually issues
        // the mprotect(PROT_NONE) that splits VMAs) has its own mid-loop budget
        // so it can't blow past the cap WITHIN a single tick. See that function.
        //
        // VMA headroom kept below max_map_count. The guard's ONLY job is to
        // leave enough free VMA slots that fault-driven decompression (which
        // calls mprotect(PROT_RW) and tends to MERGE VMAs back, net-reducing
        // count) can always proceed — NOT to prevent every possible overshoot.
        //
        // The margin must NOT clip a workload whose natural cold-page working
        // set fits under the cap. Measured: 500K in-memory sqlite plateaus at
        // ~47.8K VMAs (73% of the 65530 cap) and is perfectly safe — a 20K
        // margin (trip @ 45,530) wrongly clipped it and cut its RSS reduction
        // from +24% to −29% vs glibc. An 8K margin (trip @ 57,530) clears that
        // plateau with room while still tripping 3M sqlite (which needs >65.5K
        // VMAs and would otherwise crash/livelock) before the cap. Read once at
        // startup into cfg_vma_margin_ (env SMASH_VMA_MARGIN); never call getenv
        // on the per-tick path.
        const long max_map_count = vmaMaxMapCount();
        const long kVmaSafetyMargin = cfg_vma_margin_;
        { StepTimer st(pc_, kStepVmaSync); syncVmaEstimate(); }
        vma_count_cached_ = vmaEstimate();
        // The fault handler's near-cap and whole-VMA restores (upstream #94)
        // need the cap; 0 where there is no count (not Linux).
        vma_cap_.store(vma_count_cached_ > 0 ? max_map_count : 0, std::memory_order_relaxed);
        if (vma_count_cached_ + kVmaSafetyMargin >= max_map_count) {
            // Can't safely fragment more VMAs — defer compression for
            // the remainder of this tick. Phase 1 (access tracking)
            // still runs so when VMA budget recovers (via in-flight
            // fault handlers reclaiming pages) we resume.
            defer_phases = true;
            pc_.deferred_ticks.fetch_add(1, std::memory_order_relaxed);
        }
        // Re-claim SIGUSR2 each tick so Firefox / other runtimes that
        // also install a SIGUSR2 handler can't permanently displace ours.
        // Cheap: one sigaction-read + one branch.
        //
        // OFF BY DEFAULT: stealing SIGUSR2 from a host that uses it for its
        // own control plane breaks that app. MariaDB, for example, sends
        // SIGUSR2 (its THR_KILL_SIGNAL) to end its signal thread during
        // shutdown; if smash has overwritten the disposition with its stats
        // dumper, that thread never exits and mysqld_main hangs forever in
        // wait_for_signal_thread_to_end(). The SIGUSR2 stats dump is a
        // debugging convenience, not core function — opt in with
        // SMASH_STATS_SIGNAL=1 (which also gates the initial install).
        if (statsSignalEnabled()) {
            struct sigaction current{};
            sigaction(SIGUSR2, nullptr, &current);
            if (current.sa_handler != &CompressorThread::sigusr1Handler) {
                struct sigaction sa{};
                sa.sa_handler = &CompressorThread::sigusr1Handler;
                sa.sa_flags = SA_RESTART;
                sigemptyset(&sa.sa_mask);
                sigaction(SIGUSR2, &sa, nullptr);
            }
        }

        // Re-warm stdio buffers each tick (macOS-only; no-op on Linux).
        // Without this, intra-libSystem getc_unlocked / __srget paths can
        // hit a protected stdin/stdout/stderr buffer and EFAULT inside libc
        // before our wrapper sees the call.
        warmStdioBuffers();

        // Record which arena page holds `environ` so phase2/phase3 never
        // compress it — a fork+exec child's getenv() must always find it
        // readable. Runs before dispatch(2)/(3) below, and environ is
        // populated + read heavily at startup (long before kColdTicks could
        // make it eligible), so it is excluded before it can ever compress.
        refreshEnvironExclusion();

        // SMASH_DEBUG=1: print a stats line every 5 ticks (~5s at the
        // 1000ms compressor cadence — kCompressIntervalMs). Mirrors the
        // SIGUSR2 stats format so log scrapers can use one parser.
        if (debug_enabled_) {
            static int debug_tick_counter = 0;
            if (++debug_tick_counter >= 5) {
                debug_tick_counter = 0;
                sigusr1Handler(0);
            }
        }

        size_t committed = vm_->committedPages();
        if (committed == 0) return;

        // If profile says external pages are hot, limit compressor scope to
        // contiguous pages only. This avoids iterating 130K+ external pages
        // every tick when we know they won't be compressed anyway.
        if (external_pages_hot_from_profile_) {
            size_t contig = vm_->contigPages();
            if (contig < committed) committed = contig;
        }

        // Rebuild chunk bitmap
        // The live-page bitmap is the state table's, kept by every store; a
        // tick used to rebuild it here from every state byte up to the
        // high-water mark (134M bytes on a 512 GiB arena, on this thread).

        // Reset per-worker tick counters
        int nw = active_workers_;
        for (int w = 0; w < nw; ++w) {
            worker_pages_eligible_[w].store(0, std::memory_order_relaxed);
            worker_pages_compressed_[w].store(0, std::memory_order_relaxed);
        }
        tick_busy_ns_.store(0, std::memory_order_relaxed);
        {
            // Start to start: the time this tick's work had to arrive in.
            // The first tick's is the interval it slept.
            const uint64_t now_ns = pstats::monoNs();
            tick_period_ns_ = tick_start_ns_ != 0 && now_ns > tick_start_ns_
                ? now_ns - tick_start_ns_
                : static_cast<uint64_t>(test_tick_ms_ > 0 ? test_tick_ms_ : kCompressIntervalMs) * 1000000ull;
            tick_start_ns_ = now_ns;
        }

        // The page range is handed out in slices to whichever worker asks
        // next (executePhase), not partitioned statically: see slice_pages_.
        {
            const size_t share = committed / static_cast<size_t>(nw > 0 ? nw : 1);
            size_t sl = std::max(kSliceMinPages, share / 16);
            // A scanning tracker's slice (1 << sliceShift(): 128 MiB for yt
            // at the default buffer) must sit inside one phase slice, or the
            // slice edge cuts the request: 9216-page slices made 7399-page yt
            // requests of a 32768-page slice (test_yt_tracker_slices).
            size_t align = std::max<size_t>(kChunkSize, kMaxWatchGroup);
            if (scanTracker()) align = std::max(align, size_t{1} << sliceShift());
            sl = (sl + align - 1) & ~(align - 1);
            slice_pages_ = sl;
            slice_end_ = committed;
        }
        for (int w = 0; w < nw; ++w) {
            worker(w).range_start = 0;
            worker(w).range_end = committed;
        }
        // The tick's compression budget starts afresh.
        {
            tick_reserved_.store(0, std::memory_order_relaxed);
            const uint64_t last = tick_compressed_.exchange(0, std::memory_order_relaxed);
            if (last > tick_compressed_max_.load(std::memory_order_relaxed))
                tick_compressed_max_.store(last, std::memory_order_relaxed);
        }
#if defined(__linux__)
        { StepTimer st(pc_, kStepNodeChunks); assignNodeChunks(committed); }
#endif

        // Kernel write tracking: bulk-read which pages were written into
        // accessed_ BEFORE Phase 1 consumes them (and re-arm for next tick).
        const WriteTracker tracker = writeTracker();
        if (tracker == WriteTracker::kSoftDirty) {
            readSoftDirty(0, committed);
            sd_seed_present_ = false;
        } else if (tracker == WriteTracker::kUffd) {
            readUffdWritten(0, committed);
        }
        // Every tracker but PROT_READ monitoring replaces Phase 3.
        const bool softdirty = tracker != WriteTracker::kProtRead;
        read_check_now_ = read_check_ && read_armed_ &&
            (tracker == WriteTracker::kSoftDirty || tracker == WriteTracker::kUffd);
#ifdef __linux__
        // Probe idle-page read tracking once (cached). No-op + fallback when the
        // kernel lacks CONFIG_IDLE_PAGE_TRACKING or we lack CAP_SYS_ADMIN (the
        // common unprivileged/LD_PRELOAD case). When active, phase1 reads the
        // idle bit for ACTIVE_MONITORING pages as the fault-free read signal.
        // The daemon's probe is not made here: idledProbeEarly().
        (void)ensureIdleReadFds();
        // What this tick or the last opened (a tracker's files, a log) is
        // refused to a close() from here on (util/fd_guard.h).
        fdguard::refresh();
        if (idled_) idledQuery(committed);
#endif
        // Observe mode: the read check only where arming it protects nothing.
        if (observe_ && !haveIdleBit()) read_check_now_ = false;
        if (!unit_decided_) decideUnitMode();

        // Blob store compaction: mark the regions to empty; phase 1 moves
        // the blobs it finds in them (moveBlobOutOfDraining).
        draining_regions_ = markDrainingRegions();

#ifdef __linux__
        // SMASH_YT_WHOLE: the whole arena in one resumed request, before any
        // Phase 1 range reads accessed_.
        if (write_tracker_ == WriteTracker::kYt && yt_whole_ && idleSliceDue(0)) ytScanWhole(committed);
#endif
        if (cfg_eager_fill_) updateGrowth(vm_->committedPages());
        // Before anything of this tick can protect a page: the pages under
        // futex words threads are blocked on, and under held robust mutexes.
        scanFutexWaiters();
        dispatch(1);  // Phase 1: access tracking
        probeMigration();

        const bool phase_b = !defer_phases && isDeferredReclaimMode();
        if (phase_b) {
            shadow_out_.store(0, std::memory_order_relaxed);
            dispatch(4);  // Phase B: reclaim confirmed-cold shadow pages
        }
        armShadowBudget(phase_b, committed);
        armPeakGuard(phase_b);

        // Arm the Phase 2/3 VMA budget (upstream #94). The estimate already
        // carries Phase B's reclaims above (noteVmas), so no fresh read.
        vma_budget_on_.store(false, std::memory_order_relaxed);
        if (!defer_phases && max_map_count > 0 && vma_count_cached_ > 0) {
            vma_budget_.store(max_map_count - kVmaSafetyMargin - vmaEstimate(),
                              std::memory_order_relaxed);
            vma_budget_on_.store(true, std::memory_order_relaxed);
        }

        if (!defer_phases) dispatch(2);  // Phase 2: compression
        idledFlushArms();
#if defined(__linux__)
        // Phase 5: every node group compresses the pages the other workers
        // handed to it, on its own CPUs and into its own store.
        if (!defer_phases) dispatch(5);
#endif
        // Phase 3 mprotects ACTIVE pages to PROT_READ for write-fault tracking.
        // This breaks any syscall / Mach trap that writes into a smash-managed
        // buffer it doesn't know to pin (e.g. mach_msg from CFRunLoop).
        // SMASH_NO_MONITOR=1 disables Phase 3 at runtime, trading off cold
        // detection accuracy for compatibility with such codepaths. Looked
        // up once at startup to keep the tick loop branch-free.
        const bool no_monitor = cfg_no_monitor_;
        // Selective Phase 3 skip: if many recent ticks all reported
        // 0 pages eligible AND 0 compressed, Phase 3 monitoring just
        // creates VMA-fragmenting mprotect storms with no payoff
        // (workload is steady-RW; monitoring won't help). Skip until
        // we hit a re-probe boundary so we don't go permanently blind.
        // Disabled by default (=0); user opt-in via SMASH_PHASE3_SKIP_THRESHOLD.
        static const int phase3_skip_thresh = []{
            const char* v = std::getenv("SMASH_PHASE3_SKIP_THRESHOLD");
            return v ? atoi(v) : 0;
        }();
        bool skip_phase3 = false;
        if (phase3_skip_thresh > 0) {
            uint64_t total_compressed = 0;
            uint64_t total_eligible = 0;
            for (int w = 0; w < nw; ++w) {
                total_compressed += worker_pages_compressed_[w].load(
                    std::memory_order_relaxed);
                total_eligible += worker_pages_eligible_[w].load(
                    std::memory_order_relaxed);
            }
            if (total_compressed == 0 && total_eligible == 0) {
                ++phase3_idle_ticks_;
                if (phase3_idle_ticks_ > phase3_skip_thresh &&
                    (phase3_idle_ticks_ % phase3_skip_thresh) != 0) {
                    skip_phase3 = true;
                }
            } else {
                phase3_idle_ticks_ = 0;
            }
        }
        // Phase 3 is replaced entirely when soft-dirty is enabled — the
        // kernel does the write tracking for us via PTE bits, no
        // mprotect storm needed.
        if (!no_monitor && !defer_phases && !skip_phase3 && !softdirty) {
            dispatch(3);  // Phase 3: monitoring
        }
        if (tracker == WriteTracker::kSoftDirty) {
            // End-of-tick clear so app writes during the next tick get
            // freshly tracked. One syscall, no per-page cost. (kUffd re-arms
            // inside its scan; kNone has nothing to clear.)
            clearSoftDirty();
        }

        // ── Adaptive worker scaling ──────────────────────────────────────
        // Measure this tick's workload and throughput, update EMAs, and
        // compute the number of workers needed for next tick.
        { StepTimer st(pc_, kStepAdapt); adaptWorkerCount(nw); }

        if constexpr (kMeasureCohorts) tallyCohorts(committed);

        { StepTimer st(pc_, kStepDict); trainDictionaries(); }

        // Drain any deferred-madvise queue entries whose TTL has elapsed.
        // Runs after all phase work so the sweeper observes the freshly
        // queued pages from this tick at full TTL on the next pass.
        { StepTimer st(pc_, kStepSweep); sweepDeferredMadvise(); }

        // Give back the blob-store pages whose blobs were all released this
        // tick (restores, frees): a region otherwise keeps every freed byte
        // resident until it is empty or compaction drains it.
        { StepTimer st(pc_, kStepSweep); trimStores(); }

        if (cfg_test_tick_delay_ms_ > 0) {
            struct timespec ts{cfg_test_tick_delay_ms_ / 1000,
                               static_cast<long>(cfg_test_tick_delay_ms_ % 1000) * 1000000L};
            while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
        }
    }

    // Adapt active worker count using Little's Law (see class comment above).
    // CPU-pressure cap on compressor workers. Returns the maximum number of
    // workers we should run given current system load, or 0 to mean "no
    // cap."
    //
    // The compressor is background work: every worker that runs competes
    // with the application for cores.
    //
    //   busy = round(1-minute load average)        // runnable, system-wide
    //   floor = nproc >= 4 ? clamp(nproc / 16, 2, kMaxCompressorWorkers) : 1
    //   cap = max(floor, nproc - busy)
    //
    // It used to subtract every thread of our own process, busy or asleep:
    // a process with nproc threads or more always got one worker. On a
    // 128-thread, 128-core arm64 application that left phases 1-4 of a
    // 145 GB heap on one thread, which then spent most of its time waiting
    // for a CPU (phase 2: 2527 s runq against 236 s user); test_worker_cap
    // (32 sleeping threads on 8 CPUs) saw 1 worker in every sample. The
    // floor keeps the compressor from starving outright on a saturated box:
    // a few extra runnable threads next to nproc busy ones cost the
    // application a few percent while phases run.
    //
    // Cheap, cached: re-evaluated at most every kCpuPressureSampleTicks
    // ticks. Behind SMASH_CPU_PRESSURE_CAP=0 to allow ablation.
    static bool cpuPressureCapEnabled() {
        static const bool enabled = []{
            const char* v = std::getenv("SMASH_CPU_PRESSURE_CAP");
            return !(v && v[0] == '0');
        }();
        return enabled;
    }
    int cpuPressureWorkerCap() {
        if (!cpuPressureCapEnabled()) return 0;

        static const long nproc_cached = []{
            long n = sysconf(_SC_NPROCESSORS_ONLN);
            return n > 0 ? n : 1;
        }();

        constexpr int kCpuPressureSampleTicks = 4;
        if (cpu_pressure_sample_age_ < kCpuPressureSampleTicks) {
            cpu_pressure_sample_age_++;
            return cpu_pressure_cached_cap_;
        }
        cpu_pressure_sample_age_ = 0;

        const int nproc = static_cast<int>(nproc_cached);
        int floor = 1;
        if (nproc >= 4) {
            floor = nproc / 16;
            if (floor < 2) floor = 2;
            if (floor > max_workers_) floor = max_workers_;
        }
        double loads[3] = {0.0, 0.0, 0.0};
        int busy = 0;
        if (getloadavg(loads, 1) >= 1) busy = static_cast<int>(loads[0] + 0.5);

        int cap = nproc - busy;
        if (cap < floor) cap = floor;
        cpu_pressure_cached_cap_ = cap;
        pc_.worker_cap.store(static_cast<uint64_t>(cap), std::memory_order_relaxed);
        return cap;
    }

    int test_workers_ = 0;   // SMASH_TEST_WORKERS
    int max_workers_ = kCompressorWorkers;   // SMASH_MAX_WORKERS; set in init()
    // SMASH_TEST_TICK_MS=N (tests only): start a tick every N ms instead of
    // every kCompressIntervalMs. Every tick still counts as at least one
    // nominal tick, so the whole pipeline -- cold timeout, shadow delay,
    // re-arm waits -- runs 1000/N times faster.
    int test_tick_ms_ = 0;
    int cpu_pressure_cached_cap_ = 0;
    int cpu_pressure_sample_age_ = 1000;  // force resample on first call

    // Sets the next tick's worker count from the CPU time this tick's phases
    // took the default workers and the time since the previous tick started:
    // N = ⌈2 x load⌉ (worker_scaling.h).
    // The count was ⌈eligible / (compressed per worker)⌉, which is nw x
    // eligible / compressed: with every eligible page compressed it kept the
    // count it had, however long the tick took (one worker at 100 % for
    // ticks of 3-9 s under 512 MiB/s of cold data, seven CPUs idle), and
    // with pages the default workers did not compress -- declined, or handed
    // to a node's group -- it went to the cap (8 workers for 20 ms of work a
    // tick). Its 32-bit fixed point also went negative past 2^23 eligible
    // pages in a tick (issue #8, test_worker_scaling, test_worker_count_*).
    void adaptWorkerCount(int nw) {
        for (int w = 0; w < nw; ++w)
            worker_total_compressed_[w] += worker_pages_compressed_[w].load(std::memory_order_relaxed);

        const uint64_t busy_ns = tick_busy_ns_.load(std::memory_order_relaxed);
        int n_needed = worker_scaler_.update(busy_ns, tick_period_ns_, max_workers_);
        pc_.busy_ms_last.store(busy_ns / 1000000ull, std::memory_order_relaxed);

        // CPU-pressure cap. The compressor's worker threads compete with
        // application threads for cores; on a saturated machine, scaling up
        // adds context-switch latency to the very fault handlers we depend on
        // for forward progress. Cap workers at (nproc − 1) when 1-minute load
        // average ≥ nproc. This leaves at least one core for the application
        // and prevents the worst-case scenario where every core is running
        // compressor work and the app times out waiting on a fault.
        int cap = cpuPressureWorkerCap();
        if (cap > 0 && n_needed > cap) n_needed = cap;
        // SMASH_TEST_WORKERS=N (tests only): exactly N workers every tick,
        // whatever the load -- integrity_stress_test's way to put worker
        // range boundaries through a heap too small to need them.
        if (test_workers_ > 0) n_needed = test_workers_;

        // Never more active workers than threads that exist (the coordinator
        // and the helpers start() created). No helper is created here: a
        // thread started mid-tick is the thing start() exists to avoid, and
        // a compressor that is only ever ticked by hand (compressTick()
        // without start(), the unit tests) runs every phase on the calling
        // thread and has no use for one. It used to create them all the
        // same, and since stop() returns at once for a compressor that was
        // never started, nothing ended them: each stayed parked on a word
        // inside its CompressorThread after the object was gone, and the
        // next object built at that address shared its words with them
        // (ThreadSanitizer: the constructor against helperEntry's load, in
        // test_compression and test_prefetch).
        if (n_needed > helpers_created_ + 1) n_needed = helpers_created_ + 1;
        for (int w = 0; w < n_needed; ++w)
            ensureWorkerState(w);

        active_workers_ = n_needed;
    }

    void tallyCohorts(size_t committed) {
        if (!cohort_pages_ || cohort_pages_len_ == 0) return;
        size_t lim = committed < cohort_pages_len_ ? committed : cohort_pages_len_;
        size_t active_total = 0, active_mixed_tid = 0, active_mixed_ra = 0;
        size_t comp_total = 0, comp_mixed_tid = 0, comp_mixed_ra = 0;
        size_t all_total = 0, all_mixed_tid = 0, all_mixed_ra = 0;
        for (size_t i = 0; i < lim; ++i) {
            auto& cp = cohort_pages_[i];
            if (cp.first_tid == 0) continue;
            all_total++;
            if (cp.mixed_tid) all_mixed_tid++;
            if (cp.mixed_ra) all_mixed_ra++;
            PageState st = states_->get(i);
            if (st == PageState::ACTIVE || st == PageState::ACTIVE_MONITORING) {
                active_total++;
                if (cp.mixed_tid) active_mixed_tid++;
                if (cp.mixed_ra) active_mixed_ra++;
            } else if (st == PageState::COMPRESSED) {
                comp_total++;
                if (cp.mixed_tid) comp_mixed_tid++;
                if (cp.mixed_ra) comp_mixed_ra++;
            }
        }
        auto pct = [](size_t n, size_t d) -> double {
            return d > 0 ? 100.0 * n / d : 0.0;
        };
        fprintf(stderr,
            "[cohort] committed=%zu stamped=%zu  "
            "all=%zu mixed_tid=%zu(%.1f%%) mixed_ra=%zu(%.1f%%)  "
            "active=%zu mixed_tid=%zu(%.1f%%) mixed_ra=%zu(%.1f%%)  "
            "compressed=%zu mixed_tid=%zu(%.1f%%) mixed_ra=%zu(%.1f%%)\n",
            committed, all_total,
            all_total, all_mixed_tid, pct(all_mixed_tid, all_total),
            all_mixed_ra, pct(all_mixed_ra, all_total),
            active_total, active_mixed_tid, pct(active_mixed_tid, active_total),
            active_mixed_ra, pct(active_mixed_ra, active_total),
            comp_total, comp_mixed_tid, pct(comp_mixed_tid, comp_total),
            comp_mixed_ra, pct(comp_mixed_ra, comp_total));
    }

    // ── Thread entry points ───────────────────────────────────────────────

    // Block all asynchronous signals on smash's own compressor/helper threads.
    // A process-directed signal (kill(getpid(), N) / sigqueue) is delivered to
    // an ARBITRARY thread that does not block it. If a smash background thread
    // is chosen, the host application's own handler/waiter never sees it. This
    // breaks apps that use process-directed signals for their control plane —
    // e.g. MariaDB sends SIGUSR2 to wake its signal thread during shutdown; if
    // a smash thread absorbs it, mysqld_main hangs forever in
    // wait_for_signal_thread_to_end(). Blocking here forces every async signal
    // to a host thread. Synchronous signals (SEGV/BUS/ABRT/FPE/ILL, and
    // SIGSYS/SIGTRAP -- a seccomp TRAP on a thread with SIGSYS blocked kills
    // the process) stay unblocked: see util/thread_signals.h.
    static void blockAsyncSignalsOnSelf() { blockAsyncSignalsOnSmashThread(); }

    // SMASH_COMPRESSOR_IDLE=1 (opt-in, from upstream #100; Linux): the
    // compressor's threads (coordinator, workers, node groups) run at
    // SCHED_IDLE, so they use only CPU nothing else wants and never preempt
    // an application thread. The price: on a host with no idle CPU a
    // compressor thread can be left off the CPU while it holds a page lock
    // or a store shard's lock, and a faulting thread then waits for it; and
    // compression itself can stop. Not for a host that is always saturated.
    static void maybeIdleSched() {
#ifdef __linux__
        static const bool idle = [] {
            const char* e = envOrProfile("SMASH_COMPRESSOR_IDLE");   // SMASH_PROFILE=latency sets it
            return e && e[0] == '1';
        }();
        if (idle) {
            struct sched_param sp{};
            sp.sched_priority = 0;
            (void)pthread_setschedparam(pthread_self(), SCHED_IDLE, &sp);
        }
#endif
    }

    __attribute__((cold)) static void* coordEntry(void* arg) {
        enterSmashThread();   // before anything here can allocate
        blockAsyncSignalsOnSelf();
        maybeIdleSched();
        exit_guard::ThreadRegistration exit_reg;  // not an application thread
        auto* self = static_cast<CompressorThread*>(arg);
        while (self->running_.load(std::memory_order_relaxed)) {
            // Sleep in 10 ms steps on a word that stop() changes
            // (coord_wake_), so a shutdown is answered at once: as a plain
            // usleep the step was what a process that exited while the
            // coordinator slept waited for, up to 10 ms of every such exit
            // (a process that starts and exits: 5.0 ms, or 15 when its exit
            // came a few microseconds after the thread got to its sleep;
            // test_compressor_shutdown_prompt_stop). The word is read before
            // running_ is: a stop() between the two has changed it, and the
            // wait returns. The interval
            // (kCompressIntervalMs, 1 second) ends at a time on the monotonic
            // clock, not after a count of sleeps (from upstream #126): a
            // sleep that runs late then costs its own lateness once, where a
            // hundred of them each added theirs. macOS stretches short timers
            // of background threads (5 ticks took 26-52 s there); on Linux a
            // compressor at SCHED_IDLE on a host with no idle CPU waits for
            // the CPU at every wake.
            constexpr uint64_t kSleepNs = 10 * 1000000ull;
            const int interval_ms = self->test_tick_ms_ > 0 ? self->test_tick_ms_ : kCompressIntervalMs;
            const uint64_t deadline_ns = monoNs() + static_cast<uint64_t>(interval_ms) * 1000000ull;
            bool early = false;
            for (;;) {
                const uint32_t seen = self->coord_wake_.load(std::memory_order_acquire);
                if (!self->running_.load(std::memory_order_acquire)) break;
                const uint64_t now = monoNs();
                if (now >= deadline_ns) break;
                const uint64_t left = deadline_ns - now;
#ifdef SMASH_TEST_HOOKS
                self->test_coord_sleeps_.fetch_add(1, std::memory_order_relaxed);
#endif
                parkForNs(self->coord_wake_, seen, (left < kSleepNs ? left : kSleepNs) + 1000);
                self->maybeSubTickWarm();   // SMASH_CGROUP_WARM_MS
                // A kill-switch request, or a drain with pages left: now,
                // not at the next interval.
                if (monoNs() + kSleepNs < deadline_ns && self->killSwitchWakes()) [[unlikely]] {
                    early = true;
                    break;
                }
            }
            if (!self->running_.load(std::memory_order_relaxed)) break;
            // Process-exit guard fallback: an application thread smash never
            // saw start cannot run the TLS-destructor trigger, so re-check
            // here once the main thread has retired via pthread_exit(). Costs
            // one relaxed atomic load per tick until that happens.
            if (exit_guard::applicationIsGone()) {
                exit_guard::runShutdown();   // stop() skips joining this thread
                break;
            }
            // Skip the tick if a fork is in progress. The atfork prepare
            // handler set paused_ and is waiting for in_tick_ to be 0;
            // entering tick() now would race the impending fork().
            //
            // Dekker-style ordering: PUBLISH in_tick_ = true FIRST, then
            // check paused_; pauseForFork() does the mirror image (store
            // paused_, then read in_tick_). With both stores and loads
            // sequentially consistent, at least one side observes the
            // other's store: either we see paused_ and skip (clearing
            // in_tick_), or prepare sees in_tick_ and waits the tick out.
            // The previous check-then-set order had a TOCTOU window: the
            // coordinator reads paused_ == false, prepare then sets
            // paused_ and reads in_tick_ == 0 (not stored yet), fork()
            // proceeds while tick() runs holding page/store locks — and
            // the child inherits those spinlocks locked forever. Modeled
            // in model/SmashForkPause.tla (the check-then-set cfg
            // reproduces the violation; this order passes) and proved in
            // model/SmashForkPause.lean.
            self->in_tick_.store(true, std::memory_order_seq_cst);
            if (self->paused_.load(std::memory_order_seq_cst)) {
                self->in_tick_.store(false, std::memory_order_release);
                continue;
            }
            if (early) {
                // Only the switch (killSwitchTick): not a tick for the
                // clocks, the samples or the counters below.
                self->ks_early_ = true;
                self->tick();
                self->in_tick_.store(false, std::memory_order_release);
                continue;
            }
            const auto tick_t0 = std::chrono::steady_clock::now();
            const uint64_t pst_c0 = pstats::enabled() ? pstats::threadCpuNs() : 0;
            self->tick();
            if (pstats::enabled()) [[unlikely]] {
                self->pressure_.coord_cpu_ns += pstats::threadCpuNs() - pst_c0;
                self->pressureSample();
            }
            self->runStatsTick();
            if (self->observe_) [[unlikely]] self->observeTickSample();
            {
                const auto ms = static_cast<uint64_t>(std::chrono::duration_cast<
                    std::chrono::milliseconds>(std::chrono::steady_clock::now() - tick_t0).count());
                auto& pc = self->pc_;
                pc.ticks.fetch_add(1, std::memory_order_relaxed);
                pc.tick_ms_last.store(ms, std::memory_order_relaxed);
                pcAdd(pc.tick_ms_total, ms);
                if (ms > pc.tick_ms_max.load(std::memory_order_relaxed))
                    pc.tick_ms_max.store(ms, std::memory_order_relaxed);
            }
            self->in_tick_.store(false, std::memory_order_release);
#ifdef SMASH_TEST_HOOKS
            self->test_ticks_.fetch_add(1, std::memory_order_relaxed);
#endif
        }
        return nullptr;
    }

    struct HelperArg {
        CompressorThread* self;
        int id;  // 0-based helper index (worker index = id + 1)
        uint32_t start_go;  // helper_go_[id] when created: later values are work
    };

    // Ends every helper: they exit at their next wakeup, or before parking.
    // Only with no dispatch in flight (stop() calls it after joining the
    // coordinator), since a helper that exits never answers one.
    void releaseHelpers() {
        helpers_exit_.store(true, std::memory_order_release);
        for (int i = 0; i < kMaxHelpers; ++i) {
            helper_go_[i].fetch_add(1, std::memory_order_release);
            unpark(helper_go_[i], 1);
        }
    }

    __attribute__((cold)) static void* helperEntry(void* arg) {
        enterSmashThread();   // before anything here can allocate
        blockAsyncSignalsOnSelf();
        maybeIdleSched();
        exit_guard::ThreadRegistration exit_reg;  // not an application thread
        auto* ha = static_cast<HelperArg*>(arg);
        auto* self = ha->self;
        const int helper_id = ha->id;
        const int worker_id = helper_id + 1;
        std::atomic<uint32_t>& go = self->helper_go_[helper_id];
        uint32_t last = ha->start_go;

        for (;;) {
            // The exit flag is checked before parking, not only after a
            // wakeup. `last` comes from the creator (start_go), so a helper
            // first scheduled after releaseHelpers() already sees its word
            // changed; the check is the convention's second guard against
            // the node-group hang (a worker that sampled its word at thread
            // start parked for good).
            if (self->helpers_exit_.load(std::memory_order_acquire)) break;
            const uint32_t g = go.load(std::memory_order_acquire);
            if (g == last) {
                park(go, g);
                continue;
            }
            last = g;
            if (self->helpers_exit_.load(std::memory_order_acquire)) break;
#ifdef SMASH_TEST_HOOKS
            while (self->test_hold_helpers_.load(std::memory_order_relaxed) &&
                   self->running_.load(std::memory_order_relaxed))
                usleep(1000);
#endif
            // Woken by dispatch(): this helper is active for this phase. It
            // answers whatever running_ says: stop() clears running_ while a
            // dispatch may be waiting for this answer, and a helper that
            // left its loop on running_ here left the coordinator waiting
            // for ever, and with it stop()'s join and the process's exit
            // (upstream #143 had that; test_compressor_shutdown_exit_race).
            self->executePhase(self->current_phase_, worker_id);
            if (self->helpers_pending_.fetch_sub(1, std::memory_order_acq_rel) == 1)
                unpark(self->helpers_pending_, 1);
        }
        return nullptr;
    }

public:
    // Pointer to the per-page cold-tick counter array, valid after init().
    // Slab::allocate exposes this to Span so freshly-allocated chunks reset
    // the cold counter for their containing page — pages still receiving
    // allocations should never be eligible for compression.
    Relaxed<uint8_t>* coldCounts() const { return cold_count_; }
    // Set by start()'s first lines, long before its threads exist (tests).
    bool running() const { return running_.load(std::memory_order_acquire); }
    // Per-page recompression count (the thrash back-off's per-page input);
    // read by the smash_page_info() test hook only.
    const Relaxed<uint8_t>* recompressCounts() const { return recompress_count_; }

    // Test hook (test_compression's testReclaimRange): Phase B over one page
    // range, as one worker runs it, ignoring the reclaim delay.
    void reclaimShadowRangeForTest(size_t start, size_t end) { reclaimShadowRange(start, end, 0); }
    // Test hooks: the paths that protect a page that is ACTIVE or watched,
    // one at a time (testWaitPins).
    bool readCheckArraysForTest() const { return read_armed_ && arm_cc_; }
    void armReadBatchForTest(const size_t* pages, size_t n) { armReadBatch(pages, n); }
    void escalateForTest(size_t i) { escalateToDeepMonitoring(i); }
    void escalateBatchForTest(const size_t* pages, size_t n) { escalateBatch(pages, n); }
    void flushPhase3RunForTest(size_t a, size_t b) { flushPhase3Run(a, b); }
    // Test hook (test_compression's testNominalTicks): is page `i` watched for
    // reads by a verified idle mark (escalateToDeepMonitoring)? It is then
    // PROT_READ, not PROT_NONE.
    bool idleWatchedForTest(size_t i) const { return idle_armed_ && idle_armed_[i]; }
    // Test hooks (test_compression's testInteriorBucketStats): one worker's
    // statistics of bucket (arena, sc), and the profile save.
    SizeClassStats& bucketStatsForTest(int worker_id, uint8_t arena, uint8_t sc) {
        ensureWorkerState(worker_id);
        return worker(worker_id).sc_stats[statsIndex(arena, sc)];
    }
    void saveProfileFileForTest() { saveProfileFile(); }
    void loadProfileFileForTest() { loadProfileFile(); }
    // Test hook (test_compression's testLazyBucketStats): the periodic
    // recompute of every bucket's efficiency and budget hint, as the
    // coordinator runs it every kBudgetRecomputeEveryTicks ticks.
    void recomputeEfficiencyForTest() { recomputeMarginalEfficiency(); }
    // The budget decision the recompute published for a bucket (one for all
    // workers: bucket_pub_).
    uint8_t budgetHintForTest(uint8_t arena, uint8_t sc) const {
        return bucket_pub_[statsIndex(arena, sc)].budget_decision_hint;
    }
    uint16_t budgetEfficiencyForTest(uint8_t arena, uint8_t sc) const {
        return bucket_pub_[statsIndex(arena, sc)].efficiency_x256;
    }

    void init(VmRegion* vm, PageStateTable* states, PageLockTable* locks,
              CompressStore* store, CompressEngine* engine,
              PageMap* page_map = nullptr,
              vm::FaultHandler* fault_handler = nullptr) {
        vm_ = vm;
        states_ = states;
        locks_ = locks;
        store_ = store;
        engine_ = engine;
        page_map_ = page_map;
        fault_handler_ = fault_handler;
        pre_tick_fn_ = nullptr;
        pre_tick_ctx_ = nullptr;
        pressureInit(states->numPages());

        size_t max_pages = vm->totalPages();
        compressed_ = bootstrapArray<CompressedPageInfo>(max_pages, "compressed");
        accessed_ = bootstrapArray<std::atomic<bool>>(max_pages, "accessed");
        cold_count_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "cold_count");
        hint_cold_ = bootstrapArray<uint8_t>(max_pages, "hint_cold");
        hold_ = bootstrapArray<uint32_t>(max_pages, "hold");
        // Migration hints: untouched zero pages until something asks.
        restore_mark_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "restore_mark");
        migrate_count_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "migrate_count");
        mig_bits_ = bootstrapArray<std::atomic<uint64_t>>((max_pages + 63) / 64, "mig_bits");
        if (const char* e = std::getenv("SMASH_RESTORE_MARK_TICKS")) {
            const int v = std::atoi(e);
            restore_mark_ticks_ = static_cast<uint8_t>(v < 1 ? 1 : v > 255 ? 255 : v);
        }
        // TAP's refault probation lasts as long as a page's restore mark, so
        // it needs the marks kept from the start.
        if (g_refault_probation) migrateActivate();
        if (const char* e = std::getenv("SMASH_MIGRATE_PROBE_PCT")) {
            const int v = std::atoi(e);
            probe_pct_ = static_cast<unsigned>(v < 0 ? 0 : v > 100 ? 100 : v);
        }
        if (probe_pct_) {
            probe_level_ = bootstrapArray<uint8_t>(max_pages, "probe_level");
            probe_skip_ = bootstrapArray<uint8_t>(max_pages, "probe_skip");
            probed_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "probed");
            if (!probe_level_ || !probe_skip_ || !probed_) probe_pct_ = 0, probed_ = nullptr;
        }
        if (const char* e = std::getenv("SMASH_READ_CHECK"); !(e && std::atoi(e) == 0)) {
            read_armed_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "read_armed");
            arm_cc_ = bootstrapArray<uint8_t>(max_pages, "arm_cc");
        }
        observeInit(max_pages);
        recompress_count_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "recompress_count");
        settle_ticks_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "settle_ticks");
        be_cfg_ = retention::Config::fromEnv();
        if (be_cfg_.on) {
            be_win_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "be_win");
            be_bucket_win_ = bootstrapArray<Relaxed<uint8_t>>(kBeSlots, "bucket_be");
            be_n_ = bootstrapArray<std::atomic<uint32_t>>(kBeSlots, "bucket_be");
            be_saved_kb_ = bootstrapArray<std::atomic<uint32_t>>(kBeSlots, "bucket_be");
            be_codec_us_ = bootstrapArray<std::atomic<uint32_t>>(kBeSlots, "bucket_be");
        }
#ifdef SMASH_RETENTION_TRACE
        rtrace::init(max_pages);
#endif
        page_bucket_ = bootstrapArray<Relaxed<uint16_t>>(max_pages, "page_bucket");
        compress_fail_count_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "compress_fail_count");
        rearm_exp_max_ = static_cast<uint8_t>(rearmBackoffMaxFromEnv());
        group_unwatched_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "group_unwatched");
        own_read_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "own_read");
        if (const char* g = std::getenv("SMASH_RESTORE_GRANULE_PAGES"); g && *g) {
            const long n = std::atol(g);
            size_t p2 = 1;
            while (p2 * 2 <= static_cast<size_t>(n > 512 ? 512 : n)) p2 *= 2;
            restore_granule_ = n > 1 ? p2 : 1;
        }
        if (const char* ls = std::getenv("SMASH_LARGE_STATS"); ls && ls[0] == '0')
            large_stats_ = false;
        if (const char* tt = std::getenv("SMASH_TEST_TICK_MS"); tt && *tt)
            test_tick_ms_ = std::max(0, std::atoi(tt));
        if (const char* tw = std::getenv("SMASH_TEST_WORKERS"); tw && *tw)
            test_workers_ = std::min(kMaxCompressorWorkers, std::max(0, std::atoi(tw)));
        // The runtime worker cap: clamp(nproc / 4, 8, kMaxCompressorWorkers)
        // unless SMASH_MAX_WORKERS says otherwise. Hosts of up to 32 CPUs get
        // the 8 the pool used to be; a 128-core host gets 32. Every worker
        // and helper thread up to the cap exists from start(), so a scale-up
        // never calls pthread_create mid-run.
        {
            long nproc = sysconf(_SC_NPROCESSORS_ONLN);
            if (nproc < 1) nproc = 1;
            int cap = static_cast<int>(std::clamp<long>(nproc / 4, 8, kMaxCompressorWorkers));
            if (const char* mw = std::getenv("SMASH_MAX_WORKERS"); mw && *mw)
                cap = std::clamp(std::atoi(mw), 1, kMaxCompressorWorkers);
            max_workers_ = std::max(cap, test_workers_);
        }
        if (const char* j = std::getenv("SMASH_TEST_JITTER_US"); j && *j)
            vm::g_test_jitter_us.store(static_cast<uint32_t>(std::clamp(std::atoi(j), 0, 100000)),
                                       std::memory_order_relaxed);
        if (const char* w = std::getenv("SMASH_PREFETCH_WINDOW"); w && *w) {
            char* end = nullptr;
            const long n = std::strtol(w, &end, 10);
            if (end != w && *end == '\0' && n >= 0) {
                prefetch_window_ = n > kMaxPrefetchWindow ? kMaxPrefetchWindow : n;
            } else {
                char buf[160];
                const int len = smash::safe_snprintf(buf, sizeof(buf),
                    "[smash WARN] SMASH_PREFETCH_WINDOW=%.40s not a page count; using %ld\n",
                    w, prefetch_window_);
                if (len > 0) (void)!::write(2, buf, static_cast<size_t>(len) < sizeof(buf)
                                                     ? static_cast<size_t>(len) : sizeof(buf) - 1);
            }
        }
        initPrefetchPolicy(max_pages);   // (after the window: 0 switches every mode off)
        if (const char* g = std::getenv("SMASH_WATCH_GROUP_PAGES"); g && *g) {
            const long n = std::atol(g);
            size_t p2 = 1;
            while (p2 * 2 <= static_cast<size_t>(n > static_cast<long>(kMaxWatchGroup)
                                                     ? static_cast<long>(kMaxWatchGroup) : n))
                p2 *= 2;
            watch_group_ = n > 1 ? p2 : 1;
            if (watch_group_ > restore_granule_) restore_granule_ = watch_group_;
        }
        if (rearm_exp_max_ > 0) {
            rearm_exp_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "rearm_exp");
            rearm_wait_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "rearm_wait");
        }
        // Soft-dirty ROI per-page arrays: only allocate when the gate is on
        // (~2 bytes/page = ~32 MiB at full VM otherwise wasted). Read the env
        // directly here — ROIConfig::init() runs later in this function, so the
        // singleton flag isn't set yet at allocation time.
        if (const char* sr = std::getenv("SMASH_SOFTDIRTY_ROI"); sr && std::atoi(sr) != 0) {
            write_clean_streak_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "write_clean_streak");
        }
        if (isDeferredReclaimMode())
            shadow_tick_ = bootstrapArray<Relaxed<uint32_t>>(max_pages, "shadow_tick");
        if (const char* u = std::getenv("SMASH_THP_UNIT"); u && u[0] == '1') {
            cfg_thp_unit_ = true;
            num_units_ = vm->contigPages() >> kUnitShift;
            unit_flags_ = bootstrapArray<std::atomic<uint8_t>>(num_units_ ? num_units_ : 1, "unit_flags");
        }
        page_tier_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "page_tier");
        page_node_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "page_node");
        blob_node_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "blob_node");
        // Always allocate; sweeper short-circuits on the env knob anyway,
        // and unconditional init keeps pointer-null checks out of fault path.
        deferred_pending_ = bootstrapArray<std::atomic<bool>>(max_pages, "deferred_pending");
        deferred_queue_tick_ = bootstrapArray<uint32_t>(max_pages, "deferred_queue_tick");

        // Per-bucket recompression EMA table (kNumArenas × kNumClasses entries).
        bucket_pub_ = bootstrapArray<BucketPub>(kBucketTableLen, "bucket_pub");
        bucket_back_ = bootstrapArray<std::atomic<uint16_t>>(kBucketTableLen, "bucket_back");
        bucket_kept_ = bootstrapArray<std::atomic<uint16_t>>(kBucketTableLen, "bucket_kept");

        // Chunk bitmap: the state table's, kept by every state store.
        num_chunks_ = (max_pages + kChunkSize - 1) / kChunkSize;
        live_chunks_ = states_->liveWords();

        // Pre-allocate per-worker state
        size_t max_comp = CompressEngine::maxCompressedSizeAny(kPageSize);
        // opaque is the context's item name for SMASH_DEBUG_STATS.
        ZSTD_customMem custom_mem = {
            [](void* what, size_t sz) -> void* {
                return BootstrapAlloc::instance().allocate(sz, 16, static_cast<const char*>(what));
            },
            [](void*, void*) {},
            const_cast<char*>("zstd_cctx_worker")
        };

        // Pre-allocate state for the initial worker count only. Additional
        // workers get their state allocated lazily on first scale-up via
        // ensureWorkerState(), saving ~300KB per deferred worker at startup.
        max_comp_size_ = max_comp;
        zstd_custom_mem_ = custom_mem;
        for (int w = 0; w < kCompressorWorkers; ++w) ensureWorkerState(w);

        // Pre-allocate fault handler slots with per-slot DCtx
        for (int i = 0; i < kFaultSlotCount; ++i) {
            fault_slots_[i].buf = BootstrapAlloc::instance().allocate(kPageSize, kPageSize, "fault_slot_buf");
            // Not built here: slotDCtx().
            fault_slots_[i].dctx_mem =
                BootstrapAlloc::instance().allocate(ZSTD_estimateDCtxSize(), 64, "zstd_dctx_fault_slot");
        }

        // Force-initialize all function-local statics that call getenv()
        // BEFORE the fault handler starts. If any of these first-init on the
        // compressor thread while inside a fault context, getenv traverses
        // environ on a smash-compressed page → recursive SIGSEGV → crash.
        warmupEnvStatics();
        warmupClassStatics();

        // Pre-open /proc/self/mem so the fault handler doesn't need to
        // call open() (which may trigger PLT resolution on a compressed page).
#ifdef __linux__
        openSelfMemFds();
        mem_fd_pid_ = static_cast<int>(syscall(SYS_getpid));
        if (!fork_canary_) {
            void* c = vm::rawMmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS);
            if (c != MAP_FAILED) {
#ifndef MADV_WIPEONFORK
#define MADV_WIPEONFORK 18
#endif
                if (vm::rawMadvise(c, 4096, MADV_WIPEONFORK) == 0) {
                    *static_cast<uint8_t*>(c) = 1;
                    fork_canary_ = static_cast<volatile uint8_t*>(c);
                } else {
                    (void)vm::rawMunmap(c, 4096);
                }
            }
        }
#endif

        // Initialize ROI model (auto-calibrate throughput, read env vars)
        ROIConfig::instance().init(engine_);
    }

    void setPreTickCallback(PreTickFn fn, void* ctx) { pre_tick_fn_ = fn; pre_tick_ctx_ = ctx; }

    // A3: feedback hook invoked once per successful page compression
    // with the originating span's arena_id and size_class.
    void setCompressedCallback(CompressedFn fn, void* ctx) {
        compressed_fn_ = fn;
        compressed_ctx_ = ctx;
    }

    void setDecompressedCallback(DecompressedFn fn, void* ctx) {
        decompressed_fn_ = fn;
        decompressed_ctx_ = ctx;
    }

    void setCohortData(void* pages, size_t len) {
        cohort_pages_ = static_cast<CohortPage*>(pages);
        cohort_pages_len_ = len;
    }

    // ── Profile persistence (P3) ─────────────────────────────────────────
    // SMASH_PROFILE_FILE=<path>: path to a binary file used to persist
    // per-bucket compression statistics across runs. On start() we load
    // the file (if it exists and has the right version); on stop() we
    // write a fresh snapshot atomically via rename(2). Buckets marked
    // ALWAYS_SKIP short-circuit phase2 immediately, eliminating ROI cost
    // and per-page lock acquisitions for known-uncompressible buckets.
    static constexpr uint32_t kProfileMagic = 0x53503031u;  // "SP01"
    // v3 added large-allocation pseudo size-classes (kNumLargeClasses entries
    // beyond kNumClasses), so the on-disk record array length grew from
    // kNumArenas*kNumClasses to kNumArenas*kTotalBucketsPerArena.
    // v4 appends a per-size-class dictionary section so warm-mode runs can
    // skip the (~50–200 ms) ZDICT_trainFromBuffer step.
    // v5 adds external_pages_hot flag in header.flags to skip external mmap
    // pages that thrashed in a prior profiling run.
    // Older v1/v2/v3/v4 files are silently rejected by loadProfileFile
    // (header version mismatch), matching the existing pattern for stale
    // persisted profiles.
    static constexpr uint32_t kProfileVersion = 6;

    // Sentinel size_class value marking the end of the dictionary section.
    // 255 was chosen because real size_class values are well below
    // kTotalBucketsPerArena (60), so 255 is a safe out-of-band marker.
    static constexpr uint8_t kDictSectionEnd = 255;
    // Hard cap on a single dict's serialized size. Matches kDictCapacity
    // (16 KiB), the same upper bound enforced by trainDictionary.
    static constexpr uint32_t kMaxDictBytes = 64 * 1024;

    struct ProfileHeader {
        uint32_t magic;
        uint32_t version;
        uint16_t num_arenas;
        // Total bucket count per arena (kTotalBucketsPerArena). Field name
        // kept as num_classes for ABI compatibility with older headers; the
        // version bump distinguishes v2/v3/v4 layouts.
        uint16_t num_classes;
        // Flags: bit 0 = external_pages_hot (external mmap pages thrashed
        // during the profiling run, so skip them in future runs).
        uint32_t flags;
    };
    static constexpr uint32_t kProfileFlagExternalHot = 1;

    static const char* profileFilePath() {
        // A copy: the path is read again when the profile is saved at exit.
        // Saved by temp and rename: never on a path another sink appends to.
        static const char* p = []() -> const char* {
            const char* v = bootstrapEnv("SMASH_PROFILE_FILE");
            return (v && logsink::refuseShared("SMASH_PROFILE_FILE", v)) ? nullptr : v;
        }();
        return p;
    }

    // Whether to persist the profile + dict at exit. SMASH_PROFILE_FILE_RW
    // implies SAVE; SMASH_PROFILE_FILE_SAVE controls it explicitly. Default
    // off so warm-only runs (the common case in production) don't overwrite
    // a carefully-trained file with their short-run observations.
    static bool shouldSaveProfile() {
        return getProfileFileSave() || getProfileFileRW();
    }

    void loadProfileFile() {
        const char* path = profileFilePath();
        if (!path) return;
        FILE* f = fopen(path, "rb");
        if (!f) return;
        ProfileHeader hdr{};
        if (fread(&hdr, sizeof(hdr), 1, f) != 1 ||
            hdr.magic != kProfileMagic ||
            hdr.version != kProfileVersion ||
            hdr.num_arenas != kNumArenas ||
            hdr.num_classes != kTotalBucketsPerArena) {
            fclose(f);
            return;
        }
        // Load external_pages_hot flag from profile
        if (hdr.flags & kProfileFlagExternalHot) {
            external_pages_hot_from_profile_ = true;
            // Also set the global flag so mmap interposers skip tracking
            g_smash_skip_external_tracking.store(true, std::memory_order_release);
            fprintf(stderr, "[smash] profile loaded: external_pages_hot=true\n");
        }
        size_t total = static_cast<size_t>(kNumArenas) * kTotalBucketsPerArena;
        for (size_t i = 0; i < total; ++i) {
            SizeClassStats::Persist rec{};
            if (fread(&rec, sizeof(rec), 1, f) != 1) {
                // Truncated profile section — accept what we read so far,
                // skip dict section. Cold-start the rest.
                fclose(f);
                return;
            }
            // Workers allocated later copy worker 0's buckets (ensureWorkerState).
            forEachDefaultWorker([&](CompressWorker& worker) {
                worker.sc_stats[i].deserialize(rec);
                worker.sc_stats[i].persist_hint = rec.decision_hint;
            });
            // The budget efficiency carries across runs as a warm-start
            // hint; recomputeMarginalEfficiency replaces it once the bucket
            // has signal of its own.
            if (bucket_pub_ && i < kBucketTableLen && rec.efficiency_x256)
                bucket_pub_[i].efficiency_x256 = rec.efficiency_x256;
        }

        // Optional dictionary section. Each record is
        //   u8 size_class
        //   u32 dict_size
        //   <dict_size bytes>
        // terminated by size_class == kDictSectionEnd. A truncated tail is
        // not fatal — we treat it the same as "no more dicts" and exit.
        // Stack buffer keeps us off bootstrap on the load-only fast path.
        uint8_t dict_buf[kMaxDictBytes];
        for (;;) {
            uint8_t sc = 0;
            if (fread(&sc, sizeof(sc), 1, f) != 1) break;
            if (sc == kDictSectionEnd) break;
            uint32_t dsize = 0;
            if (fread(&dsize, sizeof(dsize), 1, f) != 1) break;
            if (dsize == 0 || dsize > kMaxDictBytes || sc >= kNumClasses) {
                // Bad record — abort dict-load but leave already-loaded
                // dicts in place. Don't propagate the error: the profile
                // section was usable and we already have a partial load.
                break;
            }
            if (fread(dict_buf, dsize, 1, f) != 1) break;
            if (engine_) {
                engine_->setDictionary(sc, dict_buf, dsize);
                // Mark dict_train_ as already trained so the cold-start
                // sample-collection path is skipped for this size class.
                if (sc < kNumClasses) dict_train_[sc].trained = true;
            }
        }
        fclose(f);
    }

    void saveProfileFile() {
        if (!shouldSaveProfile()) return;
        const char* path = profileFilePath();
        if (!path) return;
        size_t total = static_cast<size_t>(kNumArenas) * kTotalBucketsPerArena;

        // Build THIS process's per-bucket records in memory first (aggregate
        // across workers: highest sample count wins per bucket). The thrash
        // rate comes from the counts of every worker, NUMA node groups
        // included: the fault handler charges every decompression to worker
        // 0, and the rate was the best worker's decompressions over its own
        // compressions -- 0 when another worker held the most samples, and
        // nothing at all for the buckets node groups compress, which on a
        // multi-node host is most of them (testInteriorBucketStats).
        SizeClassStats::Persist* mine = bootstrapArray<SizeClassStats::Persist>(total, "stats_persist");
        for (size_t i = 0; i < total; ++i) {
            const SizeClassStats* best = &worker(0).sc_stats[i];
            uint64_t cc = 0, dc = 0;
            auto visit = [&](CompressWorker& wk) {
                const auto& st = wk.sc_stats[i];
                if (st.count > best->count) best = &st;
                cc += st.compress_count.load(std::memory_order_relaxed);
                dc += st.decompress_count.load(std::memory_order_relaxed);
            };
            forEachDefaultWorker(visit);
            forEachNodeCompressWorker(visit);
            best->serialize(&mine[i]);
            mine[i].efficiency_x256 = bucket_pub_ && i < kBucketTableLen ? bucket_pub_[i].efficiency_x256.load() : 0;
            SizeClassStats::setThrash(&mine[i], cc, dc);
        }
        uint32_t my_flags = 0;
        if (external_pages_hot_.load(std::memory_order_relaxed))
            my_flags |= kProfileFlagExternalHot;

        // ── Cross-process merge ────────────────────────────────────────────
        // neuron-cc compiles in a ProcessPoolExecutor: the heavy slab churn
        // lives in hlo2penguin / walrus_driver subprocesses, while the parent
        // driver barely touches the managed heap. The old code did a bare
        // rename(tmp.PID -> path), i.e. last-writer-wins — so the parent's
        // EMPTY profile routinely clobbered the subprocesses' real bucket
        // histories, leaving a profile of all-zero buckets that guides
        // nothing. Verified empirically (90 KB profile, 5632 buckets, every
        // count==0). Fix: serialize all saves through an flock on a sidecar
        // lock file and MERGE into the existing profile, keeping whichever
        // record has the higher sample count per bucket. Concurrent
        // subprocess exits now accumulate instead of overwrite, and the
        // empty-heap parent can never wipe real data.
        char lockpath[1100];
        snprintf(lockpath, sizeof(lockpath), "%s.lock", path);
        int lockfd = open(lockpath, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
        if (lockfd >= 0) flock(lockfd, LOCK_EX);

        // Read existing profile records (if any, same version/dims) and merge.
        FILE* ex = fopen(path, "rb");
        if (ex) {
            ProfileHeader ehdr{};
            if (fread(&ehdr, sizeof(ehdr), 1, ex) == 1 &&
                ehdr.magic == kProfileMagic && ehdr.version == kProfileVersion &&
                ehdr.num_arenas == kNumArenas &&
                ehdr.num_classes == kTotalBucketsPerArena) {
                my_flags |= ehdr.flags;  // external-hot is sticky across procs
                for (size_t i = 0; i < total; ++i) {
                    SizeClassStats::Persist disk{};
                    if (fread(&disk, sizeof(disk), 1, ex) != 1) break;
                    // Higher sample count is the more-informed observation.
                    if (disk.count > mine[i].count) mine[i] = disk;
                }
            }
            fclose(ex);
        }

        // Write the merged result to a temp file and atomically rename.
        char tmp[1100];
        snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
        FILE* f = fopen(tmp, "wb");
        if (!f) {
            if (lockfd >= 0) { flock(lockfd, LOCK_UN); close(lockfd); }
            return;
        }
        ProfileHeader hdr{kProfileMagic, kProfileVersion,
                          static_cast<uint16_t>(kNumArenas),
                          static_cast<uint16_t>(kTotalBucketsPerArena), my_flags};
        fwrite(&hdr, sizeof(hdr), 1, f);
        for (size_t i = 0; i < total; ++i)
            fwrite(&mine[i], sizeof(mine[i]), 1, f);

        // Dictionary section (v4). Skipping the section is fine: the
        // sentinel is the only thing v4 readers require to find EOF before
        // returning, and a missing-dict-section is then equivalent to
        // "no dictionaries trained" — which is exactly the case if the
        // process never hit kDictTrainSamples. (Dicts are not merged across
        // processes; whichever save runs last contributes its own. The
        // per-bucket records — which drive persist_hint — are what matter for
        // churn suppression and those ARE merged above.)
        if (engine_) {
            for (int sc = 0; sc < kNumClasses; ++sc) {
                if (!engine_->hasDictionary(static_cast<uint8_t>(sc)))
                    continue;
                const void* db = engine_->dictBytes(static_cast<uint8_t>(sc));
                size_t ds = engine_->dictSize(static_cast<uint8_t>(sc));
                if (!db || ds == 0 || ds > kMaxDictBytes) continue;
                uint8_t sc8 = static_cast<uint8_t>(sc);
                uint32_t ds32 = static_cast<uint32_t>(ds);
                fwrite(&sc8, sizeof(sc8), 1, f);
                fwrite(&ds32, sizeof(ds32), 1, f);
                fwrite(db, ds, 1, f);
            }
        }
        uint8_t end = kDictSectionEnd;
        fwrite(&end, sizeof(end), 1, f);

        fclose(f);
        rename(tmp, path);
        if (lockfd >= 0) { flock(lockfd, LOCK_UN); close(lockfd); }
    }

    // Env-var cache: read once at init time, stored as member variables.
    // Avoids function-local statics with getenv() that could first-init
    // inside the signal handler on the compressor thread → crash.
    bool cfg_safe_memcpy_ = false;
    bool cfg_snapshot_verify_ = false;
    bool cfg_no_monitor_ = false;
    int cfg_phase3_skip_thresh_ = 20;
    int cfg_defer_phases_ms_ = 0;
    // SMASH_TEST_TICK_DELAY_MS: test-only; sleeps this long at the end of
    // every tick, to reproduce the multi-minute ticks of a large, contended
    // host (slow_tick_test).
    int cfg_test_tick_delay_ms_ = 0;
    // SMASH_TEST_NO_MEM_SNAPSHOT=1, test-only: never snapshot a page through
    // /proc/self/mem, so deferred mode takes its fallback (the page made
    // PROT_RW and copied) and shadow pages stay writable: Phase B's
    // shadowMatchesBlob is then all that stands between a write and its loss
    // (test_shadow_free_slots_rw).
    bool cfg_test_no_mem_snapshot_ = false;
    long cfg_vma_margin_ = 8192;   // SMASH_VMA_MARGIN; see VMA-cap guard in tick()
    bool cfg_spill_ = false;       // SMASH_SPILL: file-back very-cold blobs
    bool cfg_spill_pageout_ = false; // SMASH_SPILL_PAGEOUT: MADV_PAGEOUT accelerant
    long cfg_spill_max_mb_ = 1024; // SMASH_SPILL_MAX_MB: spill file size cap (default 1 GiB)
    const char* cfg_spill_dir_ = nullptr;  // SMASH_SPILL_DIR (else /var/tmp, cwd)

    void warmupClassStatics() {
        const char* v;
        v = std::getenv("SMASH_SAFE_MEMCPY");
        cfg_safe_memcpy_ = v && v[0] == '1';
        v = std::getenv("SMASH_SNAPSHOT_VERIFY");
        cfg_snapshot_verify_ = v && v[0] == '1';
        v = std::getenv("SMASH_NO_MONITOR");
        cfg_no_monitor_ = v && v[0] == '1';
        v = std::getenv("SMASH_PHASE3_SKIP_THRESHOLD");
        cfg_phase3_skip_thresh_ = v ? std::atoi(v) : 20;
        v = std::getenv("SMASH_DEFER_PHASES_MS");
        cfg_defer_phases_ms_ = v ? std::atoi(v) : 0;
        v = std::getenv("SMASH_TEST_TICK_DELAY_MS");
        cfg_test_tick_delay_ms_ = v ? std::atoi(v) : 0;
        v = std::getenv("SMASH_TEST_NO_MEM_SNAPSHOT");
        cfg_test_no_mem_snapshot_ = v && v[0] == '1';
        v = std::getenv("SMASH_THRASH_WINDOW_TICKS");
        if (v && *v) thrash_window_ = static_cast<uint32_t>(std::max(0, std::min(255, std::atoi(v))));
#ifdef SMASH_TEST_HOOKS
        v = std::getenv("SMASH_TEST_RESTORE_GAP_US");
        cfg_test_restore_gap_us_ = v ? static_cast<uint32_t>(std::max(0, std::atoi(v))) : 0;
        v = std::getenv("SMASH_TEST_NO_SELF_MEM");
        cfg_test_no_self_mem_ = v && v[0] == '1';
        v = std::getenv("SMASH_TEST_FAIL_PROTNONE");
        cfg_test_fail_protnone_ = v && v[0] == '1';
        v = std::getenv("SMASH_TEST_FAIL_STORE");
        cfg_test_fail_store_ = v && v[0] == '1';
        v = std::getenv("SMASH_TEST_FAIL_RESTORE_MPROTECT");
        test_fail_restore_mprotect_.store(v ? std::atoll(v) : 0, std::memory_order_relaxed);
        v = std::getenv("SMASH_TEST_FAIL_RESIDENT_MPROTECT");
        test_fail_resident_.store(v ? std::atoll(v) : 0, std::memory_order_relaxed);
#endif
        v = std::getenv("SMASH_TICK_PAGE_BUDGET");
        cfg_tick_page_budget_ = v ? static_cast<uint64_t>(std::max(0LL, std::atoll(v))) : 0;
        v = std::getenv("SMASH_SHADOW_CAP_DIV");
        cfg_shadow_cap_div_ = (v && v[0]) ? std::max(0, std::atoi(v)) : 8;
#ifdef __linux__
        // 0: off. 2: armed from the start, for measuring what it costs (a
        // short benchmark ends before a page has reached its floor).
        v = std::getenv("SMASH_ALLOC_SETTLE");
        cfg_alloc_settle_ = !(v && v[0] == '0');
        if (v && v[0] == '2') armAllocSettle();
        // The scan of blocked threads (scanFutexWaiters) is pins too.
        v = std::getenv("SMASH_WAIT_SCAN");
        cfg_wait_scan_ = !(v && v[0] == '0');
        v = std::getenv("SMASH_WAIT_PIN");
        if (v && v[0] == '0') cfg_wait_scan_ = false;
#endif
        // Opt-in, from upstream #125: see fill_mark_ and guard_budget_.
        v = std::getenv("SMASH_EAGER_FILL");
        cfg_eager_fill_ = v && std::atoi(v) != 0;
        v = std::getenv("SMASH_EAGER_FILL_TAIL");
        if (v && v[0]) cfg_eager_tail_ticks_ = static_cast<uint32_t>(std::min(60, std::max(0, std::atoi(v))));
        if (cfg_eager_fill_ && !fill_mark_ && vm_) fill_mark_ = bootstrapArray<uint8_t>(vm_->totalPages(), "fill_mark");
        if (!fill_mark_) cfg_eager_fill_ = false;
        v = std::getenv("SMASH_PEAK_GUARD");
        cfg_peak_guard_ = v && std::atoi(v) != 0;
        v = std::getenv("SMASH_LOCKED_RELEASE");
        lockfree_release_ = !(v && v[0] == '1');
        v = std::getenv("SMASH_TEST_CLAIM_DELAY_US");
        test_claim_delay_us_ = v ? static_cast<unsigned>(std::max(0, std::atoi(v))) : 0;
        v = std::getenv("SMASH_READ_CHECK");
        read_check_ = !(v && std::atoi(v) == 0);
        v = std::getenv("SMASH_READ_CHECK_TICKS");
        if (v) {
            const int t = std::atoi(v);
            read_check_ticks_ = static_cast<uint32_t>(t < 1 ? 1 : t > 60 ? 60 : t);
        }
        v = std::getenv("SMASH_ADAPTIVE_COLD");
        if (v && std::atoi(v) != 0) {
            const char* r = std::getenv("SMASH_ADAPTIVE_COLD_REF_MB");
            const long mb = r ? std::atol(r) : 64;
            adaptive_ref_pages_ = static_cast<size_t>(mb > 0 ? mb : 64) * 1024 * 1024 / kPageSize;
        }
        v = std::getenv("SMASH_VMA_MARGIN");
        cfg_vma_margin_ = v ? std::atol(v) : 8192L;
        v = std::getenv("SMASH_SPILL");
        cfg_spill_ = v && v[0] == '1';
        v = std::getenv("SMASH_SPILL_PAGEOUT");
        cfg_spill_pageout_ = v && v[0] == '1';
        v = std::getenv("SMASH_SPILL_MAX_MB");
        cfg_spill_max_mb_ = v ? std::atol(v) : 1024L;
        cfg_spill_dir_ = bootstrapEnv("SMASH_SPILL_DIR");  // may be null; a copy (bootstrapEnv)
        // The function-local statics that read the environment, initialized
        // here by calling their functions: reading the variable alone (what
        // this did) initialized none of them, and each was read at its first
        // use instead.
        (void)protectChunkPages();
        (void)p2ChunkEnabled();
        (void)isSoftDirtyEnabled();
        (void)idleReadTrackMode();
        (void)cpuPressureCapEnabled();
    }
    // Test hook (test_compression's testWarmStatics): the values those statics hold.
    static void envStaticsForTest(size_t* protect_chunk, bool* p2_chunk, bool* softdirty,
                                  int* idle_read_mode, bool* cpu_pressure_cap) {
        *protect_chunk = protectChunkPages();
        *p2_chunk = p2ChunkEnabled();
        *softdirty = isSoftDirtyEnabled();
        *idle_read_mode = idleReadTrackMode();
        *cpu_pressure_cap = cpuPressureCapEnabled();
    }

    void start() {
        // Before running_: a stop() that sees running_ set finds this set
        // too, until every handle it joins has been written.
        starting_.store(1, std::memory_order_seq_cst);
        struct Started {
            std::atomic<uint32_t>& w;
            ~Started() {
                w.store(0, std::memory_order_release);
                unpark(w, INT_MAX);
            }
        } started{starting_};
        ever_started_.store(true, std::memory_order_release);
        running_.store(true, std::memory_order_release);
        start_steady_time_ = std::chrono::steady_clock::now();

        // P3: load persisted bucket stats before any tick fires.
        loadProfileFile();

        // Kill switch, watchdog, refault budget (safety.h). A fork child
        // comes through here again and keeps the state it inherited.
        readSafetyConfig();
        cgroupInit();
#ifdef __linux__
        // Before main in the process the library was loaded into, so before
        // any filter: a tick makes no probe (idledProbeEarly).
        idledProbeEarly();
#endif
        fdguard::refresh();
        if (cfg_start_disabled_ && !ks_disabled_.load(std::memory_order_relaxed)) {
            setSafetyReason(safety::kReasonStartup, nullptr);
            ks_disabled_.store(true, std::memory_order_release);
            const bool inert = !g_any_page_compressed.load(std::memory_order_relaxed);
            ks_inert_.store(inert, std::memory_order_release);
            ks_logged_inert_ = inert;   // nothing was drained: no line about it
            ks_disable_ns_ = pstats::monoNs();
        }
        claimKillSwitchSignals();

        // SIGUSR2 stats dump: walk page-state table, write a one-line summary
        // to stderr. Lets us observe whether smash is actually compressing
        // anything during a Firefox run without rebuilding. Use SIGUSR2 (not
        // SIGUSR1) because Firefox installs a SIGUSR1 handler of its own.
        //
        // OFF BY DEFAULT (opt in with SMASH_STATS_SIGNAL=1). Claiming SIGUSR2
        // hijacks it from hosts that use it for their own control plane —
        // e.g. MariaDB sends SIGUSR2 to end its signal thread at shutdown, so
        // stealing it hangs mysqld_main forever. The env-var check is cached
        // once; the tests that drive the SIGUSR2 stats path set it explicitly.
        s_stats_instance_ = this;
        if (statsSignalEnabled()) {
            struct sigaction sa{};
            sa.sa_handler = &CompressorThread::sigusr1Handler;
            sa.sa_flags = SA_RESTART;
            sigemptyset(&sa.sa_mask);
            sigaction(SIGUSR2, &sa, nullptr);
        }

        // SMASH_STATS=1: also emit a stats line on every normal process
        // exit. atexit handlers are inherited across fork(), so each child
        // of a multi-process app (Firefox parent + content + GPU + …)
        // prints its own line as it shuts down. _exit() and SIGKILL skip
        // atexit by design.
        const char* stats_env = std::getenv("SMASH_STATS");
        if (stats_env && stats_env[0] == '1') {
            std::atexit([]() {
                if (s_stats_instance_) sigusr1Handler(0);
            });
        }

        // SMASH_REPORT: registered before the stop() handler below so that,
        // atexit being LIFO, the report runs after the compressor threads
        // are joined and their counters have settled. Registered once: a
        // fork child inherits the registration and calls start() again.
        runStatsInit();
        s_report_instance_ = this;
        if (cfg_report_ && !s_report_registered_) {
            s_report_registered_ = true;
            std::atexit([]() {
                if (s_report_instance_) s_report_instance_->writeReport();
            });
        }

        // Register an atexit handler to join the coordinator + helper
        // threads on normal process exit. Without this, the threads spin
        // in their `running_.load()` loops indefinitely after main()
        // returns and the host process can't exit cleanly (observed on
        // walrus_driver post-compile: state=I, no work to do, alive
        // 500+s). stop() is idempotent — guarded by `running_.load()` —
        // so it's safe to call multiple times and safe to inherit across
        // fork. atexit registers in LIFO order, so this runs before the
        // SMASH_STATS handler above; that's fine, stats only walks the
        // page-state table and doesn't depend on the threads being live.
        //
        // SMASH_NO_ATEXIT=1: Skip atexit registration for debugging. The
        // compressor threads will be orphaned on exit, which is fine for
        // testing atexit-ordering hypotheses (process exits via _exit anyway).
        const char* no_atexit = std::getenv("SMASH_NO_ATEXIT");
        if (!no_atexit || no_atexit[0] != '1') {
            s_stop_instance_ = this;
            std::atexit([]() {
                if (s_stop_instance_) s_stop_instance_->stop();
            });
        }

        // SMASH_DEBUG=1: emit a banner now (compressor came up) and a
        // stats line every Nth tick during the run. Distinct from
        // SMASH_STATS=1 (atexit-only) — SMASH_DEBUG is for watching
        // activity live without having to chase PIDs and send SIGUSR2.
        const char* dbg_env = std::getenv("SMASH_DEBUG");
        debug_enabled_ = dbg_env && dbg_env[0] == '1';
        if (debug_enabled_) {
            char ts[32] = {};
            vm::formatTimestamp(ts, sizeof(ts));
            char buf[200];
            int n = smash::safe_snprintf(buf, sizeof(buf),
                "[smash debug] [%s] compressor start pid=%d workers=%d\n",
                ts, (int)getpid(), kCompressorWorkers);
            if (n > 0) (void)!write(2, buf, (size_t)n);
        }

        // Pre-create ALL helper threads at startup. Calling pthread_create
        // later (during tick) crashes: glibc's _dl_allocate_tls_init walks all
        // loaded modules' link_maps, some of which live on smash-compressed
        // (PROT_NONE) pages. The signal handler handles a few faults but the
        // kernel stops delivering SIGSEGV after ~3 rapid cycles.
        // Helpers only run compressTick, which uses BootstrapAlloc-backed
        // buffers rather than the stack, so 128 KiB of their OWN stack is
        // plenty. createSmashThread() adds what glibc needs on top (the
        // application's static TLS + guard): a fixed 128 KiB total failed for
        // every thread once an app carried ~128 KiB of static TLS, silently
        // disabling compression (see util/thread_stack.h).
        constexpr size_t kSmashThreadStack = 128 * 1024;

        // Only up to the runtime cap: the pool is sized for a 128-core host.
        const int max_helpers = std::max(0, max_workers_ - 1);
        for (int w = 0; w < max_workers_; ++w) ensureWorkerState(w);
        // A compressor that is started again: no helper of the run before is
        // alive (stop() joined them; so does the failure path below), and
        // the flag that ended them must not end the new ones. It did: they
        // left at their first look at it, and the first dispatch that woke
        // one waited for it for ever (test_compressor_shutdown_restart).
        // The library itself starts a compressor again only in a fork
        // child, through resetForFork().
        helpers_exit_.store(false, std::memory_order_release);
        helpers_pending_.store(0, std::memory_order_relaxed);
        int created = 0;
        int helper_err = 0;
        for (int i = 0; i < max_helpers; ++i) {
            auto* ha = static_cast<HelperArg*>(
                BootstrapAlloc::instance().allocate(sizeof(HelperArg), alignof(HelperArg)));
            ha->self = this;
            ha->id = i;
            ha->start_go = helper_go_[i].load(std::memory_order_relaxed);
            // Under thread/memory exhaustion pthread_create returns EAGAIN.
            // Record only the helpers that actually exist: helpers_created_
            // drives both the adaptive worker cap and stop()'s joins, and
            // joining a never-created pthread_t{} is undefined behavior.
#ifdef SMASH_TEST_HOOKS
            if (test_fail_helper_create_.load(std::memory_order_relaxed)) {
                helper_err = EAGAIN;
                break;
            }
#endif
            helper_err = createSmashThread(&helper_threads_[i], kSmashThreadStack,
                                           helperEntry, ha);
            if (helper_err != 0) break;
            ++created;
        }
        helpers_created_ = created;
        // dispatch() waits for nw - 1 helpers: never more than exist (the
        // first tick runs before adaptWorkerCount() caps it).
        if (active_workers_ > created + 1) active_workers_ = created + 1;
        if (created < max_helpers) {
            char buf[160];
            int n = smash::safe_snprintf(buf, sizeof(buf),
                "[smash WARN] created %d of %d compressor helper threads "
                "(pthread_create error %d); compression runs with fewer workers\n",
                created, kMaxHelpers, helper_err);
            if (n > 0) (void)!write(2, buf, (size_t)n);
        }

#if defined(__linux__)
        // Node compressor groups: created here for the same reason as the
        // helpers (no pthread_create once pages may be compressed).
        startNodeThreads();
#endif

        // Start coordinator thread (same small stack). Without it nothing
        // ever ticks: roll back running_ and release the helpers so they
        // exit, stop() early-returns instead of joining a never-created
        // handle, and the library degrades to a plain allocator instead of
        // crashing at shutdown.
        int coord_err = 0;
#ifdef SMASH_TEST_HOOKS
        if (test_fail_coord_create_.load(std::memory_order_relaxed)) coord_err = EAGAIN;
#endif
        if (coord_err == 0)
            coord_err = createSmashThread(&coord_thread_, kSmashThreadStack, coordEntry, this);
        if (int err = coord_err; err != 0) {
            running_.store(false, std::memory_order_release);
            // Ended and joined here, since no stop() will (running_ is
            // clear): left parked, a later start() cleared the exit flag
            // under them and gave the node workers' stacks to new threads.
            releaseHelpers();
            for (int i = 0; i < helpers_created_; ++i) pthread_join(helper_threads_[i], nullptr);
            helpers_created_ = 0;
#if defined(__linux__)
            stopNodeThreads();
#endif
            char buf[160];
            int n = smash::safe_snprintf(buf, sizeof(buf),
                "[smash WARN] pthread_create(coordinator) failed (error %d: %s); "
                "compression disabled\n", err,
                err == EAGAIN ? "thread or memory limit" :
                err == EINVAL ? "invalid stack size" :
                err == EPERM ? "not permitted" : "see errno.h");
            if (n > 0) (void)!write(2, buf, (size_t)n);
        }
    }

    static inline CompressorThread* s_stats_instance_ = nullptr;
    static inline CompressorThread* s_stop_instance_ = nullptr;
    // SMASH_DEBUG=1, read in start(). Per instance (a static until upstream
    // #131): a second CompressorThread, which the unit tests run, rewrote a
    // field the first one's coordinator was reading.
    bool debug_enabled_ = false;

    // SMASH_STATS_SIGNAL=1 opts into installing the SIGUSR2 stats-dump handler
    // (and the per-tick reclaim). OFF by default so smash never hijacks
    // SIGUSR2 from a host application that uses it for its own control plane
    // (e.g. MariaDB's signal thread → shutdown hang). Cached once.
    static bool statsSignalEnabled() {
        static const bool enabled = []{
            const char* v = std::getenv("SMASH_STATS_SIGNAL");
            return v && v[0] == '1';
        }();
        return enabled;
    }

    // Blob memory over every store: the shared one and each node group's.
    // Lock-free (CompressStore::usage); node groups are created once in
    // start() and never freed.
    void blobUsage(size_t* live, size_t* held, size_t* regions, size_t* draining) const {
        if (store_) store_->usage(live, held, regions, draining);
#if defined(__linux__)
        for (uint32_t n = 0; n < vm::kMaxNumaNodes; ++n)
            if (const NodeGroup* g = __atomic_load_n(&node_groups_[n], __ATOMIC_ACQUIRE))
                if (g->store) g->store->usage(live, held, regions, draining);
#endif
    }

    // Resident set size in bytes, 0 if unknown. Async-signal-safe: raw
    // syscalls on Linux (never the interposed read), one Mach call on macOS.
    static size_t processRssBytes() {
#if defined(__linux__)
        const int fd = static_cast<int>(::syscall(SYS_openat, AT_FDCWD, "/proc/self/statm",
                                                  O_RDONLY | O_CLOEXEC));
        if (fd < 0) return 0;
        char text[128];
        const ssize_t n = ::syscall(SYS_read, fd, text, sizeof(text) - 1);
        ::syscall(SYS_close, fd);
        if (n <= 0) return 0;
        text[n] = '\0';
        // "size resident shared ...", in pages.
        const char* p = text;
        while (*p && *p != ' ') ++p;
        size_t pages = 0;
        for (++p; *p >= '0' && *p <= '9'; ++p) pages = pages * 10 + static_cast<size_t>(*p - '0');
        return pages * static_cast<size_t>(sysconf(_SC_PAGESIZE));
#elif defined(__APPLE__)
        // phys_footprint, not resident_size: on macOS a PROT_NONE page drops
        // out of resident_size without being reclaimed (see CLAUDE.md).
        task_vm_info_data_t info;
        mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
        if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info),
                      &count) != KERN_SUCCESS)
            return 0;
        return static_cast<size_t>(info.phys_footprint);
#else
        return 0;
#endif
    }

    static void sigusr1Handler(int) {
        auto* self = s_stats_instance_;
        if (!self || !self->states_ || !self->vm_) return;
        size_t empty = 0, active = 0, monitor = 0, compressing = 0,
               compressed = 0, shadow = 0, total = self->vm_->committedPages();
        // Of `compressed`, the pages stored as the all-zero sentinel (no blob):
        // read without the page lock, so a page being restored that instant
        // can be counted.
        size_t zero_now = 0;
        size_t raw_bump = self->vm_->rawNextPage();
        // Tracked external pages (SMASH_TRACK_EXTERNAL) have the indices
        // behind the arena's.
        const size_t ext_from = self->vm_->isTrackingMode() ? total : self->vm_->contigPages();
        size_t ext_compressed = 0;
        for (size_t i = 0; i < total; ++i) {
            switch (self->states_->get(i)) {
            case PageState::EMPTY: ++empty; break;
            case PageState::ACTIVE: ++active; break;
            case PageState::ACTIVE_MONITORING: ++monitor; break;
            case PageState::COMPRESSING: ++compressing; break;
            case PageState::COMPRESSED:
                ++compressed;
                if (i >= ext_from) ++ext_compressed;
                if (self->compressed_ && !self->compressed_[i].data &&
                    self->compressed_[i].algorithm() == CompressAlgo::NONE)
                    ++zero_now;
                break;
            case PageState::COMPRESSED_SHADOW: ++shadow; break;
            }
        }
        char ts[32] = {};
        vm::formatTimestamp(ts, sizeof(ts));
        uint64_t tier_attempts = self->tier_upgrade_attempts_.load(
            std::memory_order_relaxed);
        uint64_t tier_success = self->tier_upgrade_success_.load(
            std::memory_order_relaxed);
        size_t spilled = self->spilled_count_.load(std::memory_order_relaxed);
        // Metadata arena: every slab span costs a descriptor and a bitmap
        // there, and it is what runs out on a very large heap.
        size_t boot_used = 0, boot_cap = 0, boot_regions = 0;
        BootstrapAlloc::instance().usage(&boot_used, &boot_cap, &boot_regions);
        // What compression costs and what is left: blob memory across the
        // shared store and every node group's, and the process's RSS.
        size_t blob_live = 0, blob_held = 0, blob_regions = 0, blob_draining = 0;
        self->blobUsage(&blob_live, &blob_held, &blob_regions, &blob_draining);
        const size_t rss = processRssBytes();
        char buf[4096];   // stats + pipeline + phase time lines; ~1.6 KB on a 145 GB heap
        int n = smash::safe_snprintf(buf, sizeof(buf),
            "[smash stats] [%s] pid=%d committed=%zu  active=%zu  monitor=%zu"
            "  compressing=%zu  compressed=%zu  shadow=%zu  empty=%zu"
            "  tier_up=%llu/%llu  spilled=%zu  zero=%llu  zero_now=%zu  bump=%zu  arena_free=%zu"
            "  reheat=%llu  track=%s  codec=%s  cold_arenas=%u  boot=%zu/%zuMiB(%zu regions)"
            "  rss=%zuMiB  blob=%zu/%zuMiB(%zu regions, %zu draining, %lluMiB moved)"
            "  retention_w=%u/%llu\n",
            ts, (int)getpid(), total, active, monitor, compressing, compressed,
            shadow, empty,
            (unsigned long long)tier_success,
            (unsigned long long)tier_attempts,
            spilled,
            (unsigned long long)self->zero_pages_.load(std::memory_order_relaxed),
            zero_now, raw_bump, self->vm_->arenaFreePagesSnapshot(),
            (unsigned long long)g_reheat_events.load(std::memory_order_relaxed),
            writeTrackerName(self->write_tracker_),
            ROIConfig::instance().fastCodecName(),
            g_cold_arena_buckets.load(std::memory_order_relaxed),
            boot_used >> 20, boot_cap >> 20, boot_regions,
            rss >> 20, blob_live >> 20, blob_held >> 20, blob_regions, blob_draining,
            static_cast<unsigned long long>(
                self->pc_.blob_moved_bytes.load(std::memory_order_relaxed) >> 20),
            // SMASH_RETENTION=breakeven: mean window in ticks, compressions
            // that took one (0/0: off).
            self->be_win_mean_x16_.load(std::memory_order_relaxed) / 16,
            static_cast<unsigned long long>(self->be_stamped_.load(std::memory_order_relaxed)));
        // Where pages go in the pipeline (see PipelineCounters).
        if (n > 0 && static_cast<size_t>(n) < sizeof(buf)) {
            const auto& pc = self->pc_;
            auto v = [](const std::atomic<uint64_t>& a) {
                return static_cast<unsigned long long>(a.load(std::memory_order_relaxed));
            };
            n += smash::safe_snprintf(buf + n, sizeof(buf) - static_cast<size_t>(n),
                "[smash pipeline] ticks=%llu tick_ms=%llu/%llu deferred=%llu"
                " | p1 accessed=%llu idle=%llu | p2 at_floor=%llu escalated=%llu"
                " eligible=%llu routed=%llu hint_skip=%llu | compress tried=%llu"
                " stored=%llu gate_fail=%llu roi_skip=%llu roi_probe=%llu roi_zero=%llu roi_look=%llu"
                " roi_stale=%llu"
                " | release checked=%llu released=%llu"
                " changed=%llu vma_stop=%llu | faults monitor=%llu shadow=%llu"
                " compressed=%llu active=%llu alloc_reopen=%llu | phase_ms=%llu/%llu/%llu/%llu"
                " max=%llu/%llu/%llu/%llu | p1 minflt=%llu range_ms_max=%llu workers=%llu cap=%llu"
                " busy_ms=%llu"
                " | p3 armed=%llu calls=%llu p2 mprotect=%llu"
                " | p5 ms=%llu max=%llu | rearm hot=%llu waits=%llu"
                " | group nbr_active=%llu restored=%llu\n",
                v(pc.ticks), v(pc.tick_ms_last), v(pc.tick_ms_max), v(pc.deferred_ticks),
                v(pc.p1_accessed), v(pc.p1_idle), v(pc.p2_at_floor), v(pc.p2_escalated),
                v(pc.p2_eligible), v(pc.p2_routed), v(pc.p2_hint_skip), v(pc.cp_attempts),
                v(pc.cp_stored), v(pc.cp_gate_fail), v(pc.cp_roi_skip), v(pc.cp_roi_probe),
                v(pc.cp_roi_zero), v(pc.cp_roi_look), v(pc.cp_roi_stale), v(pc.rc_checked),
                v(pc.rc_released),
                v(pc.rc_changed), v(pc.rc_vma_stop), v(pc.f_monitor), v(pc.f_shadow),
                v(pc.f_compressed), v(pc.f_active), v(pc.f_alloc_reopen), v(pc.phase_ms[1]), v(pc.phase_ms[2]),
                v(pc.phase_ms[3]), v(pc.phase_ms[4]), v(pc.phase_ms_max[1]),
                v(pc.phase_ms_max[2]), v(pc.phase_ms_max[3]), v(pc.phase_ms_max[4]),
                v(pc.p1_minflt), v(pc.p1_range_ms_max), v(pc.workers_last), v(pc.worker_cap),
                v(pc.busy_ms_last),
                v(pc.p3_pages), v(pc.p3_calls), v(pc.p2_mprotect),
                v(pc.phase_ms[5]), v(pc.phase_ms_max[5]), v(pc.f_monitor_hot),
                v(pc.p3_backoff), v(pc.f_nbr_active), v(pc.f_group_restored));
            if (n >= static_cast<int>(sizeof(buf))) n = static_cast<int>(sizeof(buf)) - 1;
            // Thread time per phase in ms: usr/sys/runq/blocked, where blocked
            // is the wall time left over (see PipelineCounters::pt_*).
            if (static_cast<size_t>(n) < sizeof(buf)) {
                auto ms = [](uint64_t us) { return static_cast<unsigned long long>(us / 1000u); };
                n += smash::safe_snprintf(buf + n, sizeof(buf) - static_cast<size_t>(n),
                    "[smash phase time] thread ms usr/sys/runq/blocked:");
                for (int p = 1; p <= 5 && n > 0 && static_cast<size_t>(n) < sizeof(buf); ++p) {
                    const uint64_t wall = pc.pt_wall_us[p].load(std::memory_order_relaxed);
                    const uint64_t usr = pc.pt_usr_us[p].load(std::memory_order_relaxed);
                    const uint64_t sys = pc.pt_sys_us[p].load(std::memory_order_relaxed);
                    const uint64_t wait = pc.pt_wait_us[p].load(std::memory_order_relaxed);
                    const uint64_t used = usr + sys + wait;
                    n += smash::safe_snprintf(buf + n, sizeof(buf) - static_cast<size_t>(n),
                        " p%d=%llu/%llu/%llu/%llu", p, ms(usr), ms(sys), ms(wait),
                        ms(wall > used ? wall - used : 0));
                }
                if (n > 0 && static_cast<size_t>(n) < sizeof(buf))
                    n += smash::safe_snprintf(buf + n, sizeof(buf) - static_cast<size_t>(n),
                        " | tick ms total=%llu phases=%llu efficiency=%llu vma_sync=%llu"
                        " bitmap=%llu node_chunks=%llu adapt=%llu dict=%llu sweep=%llu"
                        " | syscall ms memread=%llu (%llu calls) p2_mprotect=%llu p3_mprotect=%llu"
                        " p4_release=%llu idle_scan=%llu (%llu calls, %llu pages, %llu words, %llu other idle, %llu pagemap)"
                        " yt_scan=%llu (%llu calls, %llu pages, cut=%llu, resumed=%llu, max_req_us=%llu,"
                        " node_hints=%llu)"
                        " node_query=%llu (%llu calls, %llu pages)"
                        " help=%llu/%llu/%llu thp_units=%llu/%llu/%llu/%llu\n",
                        v(pc.tick_ms_total), v(pc.phases_ms_total), v(pc.step_ms[kStepEfficiency]),
                        v(pc.step_ms[kStepVmaSync]), v(pc.step_ms[kStepBitmap]),
                        v(pc.step_ms[kStepNodeChunks]), v(pc.step_ms[kStepAdapt]),
                        v(pc.step_ms[kStepDict]), v(pc.step_ms[kStepSweep]),
                        v(pc.sc_memread_us) / 1000, v(pc.sc_memread_n),
                        v(pc.sc_p2_mprotect_us) / 1000, v(pc.sc_p3_mprotect_us) / 1000,
                        v(pc.sc_p4_us) / 1000, v(pc.sc_idle_us) / 1000, v(pc.sc_idle_n),
                        v(pc.idle_pages), v(pc.idle_words), v(pc.idle_other), v(pc.idle_pagemap), v(pc.sc_yt_us) / 1000, v(pc.sc_yt_n), v(pc.yt_pages),
                        v(pc.yt_cut), v(pc.yt_resumed), v(pc.yt_req_max_us), v(pc.yt_node_hints),
                        v(pc.sc_nodeq_us) / 1000, v(pc.sc_nodeq_n),
                        v(pc.nodeq_pages), v(pc.numa_queue_helped),
                        v(pc.shared_slices_by_node), v(pc.node_units_helped),
                        v(pc.unit_compressed), v(pc.unit_reclaimed), v(pc.unit_restored),
                        v(pc.unit_rolled_back));
                if (n >= static_cast<int>(sizeof(buf))) n = static_cast<int>(sizeof(buf)) - 1;
            }
            // Fault handler time per kind: count, mean, percentiles as the
            // upper bound of the log2 bucket they fall in, and the worst.
            if (n > 0 && static_cast<size_t>(n) < sizeof(buf)) {
                static const char* const kNames[PipelineCounters::kFaultKinds] = {
                    "compressed", "shadow", "monitor", "active"};
                n += smash::safe_snprintf(buf + n, sizeof(buf) - static_cast<size_t>(n),
                                          "[smash faults] handler us:");
                for (int k = 0; k < PipelineCounters::kFaultKinds; ++k) {
                    if (n <= 0 || static_cast<size_t>(n) >= sizeof(buf)) break;
                    const uint64_t cnt = pc.ft_count[k].load(std::memory_order_relaxed);
                    auto pct = [&](uint64_t num, uint64_t den) -> unsigned long long {
                        if (cnt == 0) return 0;
                        const uint64_t want = (cnt * num + den - 1) / den;
                        uint64_t acc = 0;
                        for (int b = 0; b < PipelineCounters::kFaultBuckets; ++b) {
                            acc += pc.ft_hist[k][b].load(std::memory_order_relaxed);
                            if (acc >= want) return 1ull << (b + 1);
                        }
                        return 1ull << PipelineCounters::kFaultBuckets;
                    };
                    n += smash::safe_snprintf(buf + n, sizeof(buf) - static_cast<size_t>(n),
                        " %s n=%llu avg=%.1f p50<%llu p99<%llu p99.9<%llu max=%llu%s", kNames[k],
                        static_cast<unsigned long long>(cnt),
                        cnt ? static_cast<double>(pc.ft_ns[k].load(std::memory_order_relaxed)) / cnt / 1000.0 : 0.0,
                        pct(50, 100), pct(99, 100), pct(999, 1000),
                        static_cast<unsigned long long>(pc.ft_max_ns[k].load(std::memory_order_relaxed) / 1000),
                        k + 1 < PipelineCounters::kFaultKinds ? " |" : "\n");
                }
                if (n >= static_cast<int>(sizeof(buf))) n = static_cast<int>(sizeof(buf)) - 1;
            }
        }
        // The per-CPU run cache (SMASH_RUN_CACHE_MIB), when on: whether it is
        // actually absorbing the large-block churn, or evicting as fast as it
        // parks (a free that evicts still goes through releasePages).
        if (n > 0 && self->vm_ && self->vm_->runCacheEnabled() &&
            static_cast<size_t>(n) < sizeof(buf)) {
            const auto rc = self->vm_->runCacheStats();
            n += smash::safe_snprintf(buf + n, sizeof(buf) - static_cast<size_t>(n),
                "[smash runcache] takes=%llu hits=%llu puts=%llu evict=%llu trim=%llu"
                " declined_cold=%llu declined_big=%llu cached=%lluMiB\n",
                (unsigned long long)rc.takes, (unsigned long long)rc.hits,
                (unsigned long long)rc.puts, (unsigned long long)rc.evictions,
                (unsigned long long)rc.trimmed, (unsigned long long)rc.declined_cold,
                (unsigned long long)rc.declined_big, (unsigned long long)(rc.bytes >> 20));
            if (n >= static_cast<int>(sizeof(buf))) n = static_cast<int>(sizeof(buf)) - 1;
        }
        // Kill switch, watchdog and refault budget (safety.h). Upstream
        // appends these to the first line; a line of their own here.
        if (n > 0 && static_cast<size_t>(n) < sizeof(buf)) {
            n += smash::safe_snprintf(buf + n, sizeof(buf) - static_cast<size_t>(n),
                "[smash safety] disabled=%d inert=%d trips=%llu cold_floor=%u slo_x256=%u"
                " fault_rate=%llu fault_p99_us=%llu faults=%llu decomp_fail=%llu\n",
                self->ks_disabled_.load(std::memory_order_relaxed) ? 1 : 0,
                self->ks_inert_.load(std::memory_order_relaxed) ? 1 : 0,
                (unsigned long long)self->ks_trips_.load(std::memory_order_relaxed),
                self->coldFloorLive(), self->health_.multX256(),
                (unsigned long long)self->h_last_rate_.load(std::memory_order_relaxed),
                (unsigned long long)self->h_last_p99_.load(std::memory_order_relaxed),
                (unsigned long long)self->faultsServed(),
                (unsigned long long)self->pc_.f_decomp_fail.load(std::memory_order_relaxed));
            if (n >= static_cast<int>(sizeof(buf))) n = static_cast<int>(sizeof(buf)) - 1;
        }
        // SMASH_CGROUP, when a limit was found: the level (0 none, 1
        // elevated, 2 critical), the headroom, and what the policy did.
        if (self->cg_level_pub_.load(std::memory_order_relaxed) >= 0 && n > 0 &&
            static_cast<size_t>(n) < sizeof(buf)) {
            const CgroupInfo c = self->cgroupInfo();
            n += smash::safe_snprintf(buf + n, sizeof(buf) - static_cast<size_t>(n),
                "[smash cgroup] level=%d headroom_mb=%lld pressure_ticks=%llu skipped=%llu"
                " warm_pages=%llu readback_pages=%llu warm_sub=%llu\n",
                c.level, (long long)(c.headroom >> 20), (unsigned long long)c.pressure_ticks,
                (unsigned long long)c.skipped, (unsigned long long)c.warm_pages,
                (unsigned long long)c.readback_pages, (unsigned long long)c.warm_sub_passes);
            if (n >= static_cast<int>(sizeof(buf))) n = static_cast<int>(sizeof(buf)) - 1;
        }
        // Cast to void to silence -Wunused-result on glibc (write is
        // marked __wur there). We're inside a signal handler — there's
        // no useful recovery if write() short-returns.
        if (n > 0) (void)!write(2, buf, (size_t)n);
        // A second line once an external mapping has been tracked: pages
        // tracked now, how many of them are compressed, and the slots ever
        // in use (they are recycled; from upstream #127).
        if (total > ext_from) {
            n = smash::safe_snprintf(buf, sizeof(buf),
                "[smash stats] external live=%zu cpages=%zu slots_hw=%zu\n",
                self->vm_->externalLivePages(), ext_compressed, total - ext_from);
            if (n >= static_cast<int>(sizeof(buf))) n = static_cast<int>(sizeof(buf)) - 1;
            if (n > 0) (void)!write(2, buf, (size_t)n);
        }
#ifdef __linux__
        // The scan of blocked threads (from upstream #148), once it has run:
        // scans, their mean time, threads read per scan, pages it holds now.
        // Under a prefix of its own: tests and tools take the newest
        // "[smash stats]" line for the one above (upstream prints it with
        // that prefix).
        if (self->scans_) {
            n = smash::safe_snprintf(buf, sizeof(buf),
                "[smash waitscan] scans=%llu avg_us=%llu threads=%llu pins=%d\n",
                (unsigned long long)self->scans_,
                (unsigned long long)(self->scan_ns_total_ / self->scans_ / 1000),
                (unsigned long long)(self->scan_threads_ / self->scans_), self->scan_pin_n_);
            if (n > 0) (void)!write(2, buf, (size_t)n);
        }
#endif

        // SMASH_BUCKET_STATS=1: dump per-(arena, size_class) stats
        static const bool bucket_stats = []{
            const char* v = std::getenv("SMASH_BUCKET_STATS");
            return v && v[0] == '1';
        }();
        if (bucket_stats) {
            dumpBucketStats();
        }
    }

    // Dump per-(arena, size_class) bucket compressibility and coldness stats.
    // Output format: one line per bucket with samples, sorted by sample count.
    // Columns: arena, sc, obj_size, samples, ratio%, compress, decompress, thrash%
    // noinline + static summary storage: the table is kNumArenas ×
    // kTotalBucketsPerArena entries (~180-240 KB since the finer size
    // classes). On the stack, and inlined into sigusr1Handler, it made every
    // stats line (SMASH_DEBUG on the 128 KiB coordinator stack, or SIGUSR2 on
    // an app thread) probe ~246 KB of stack and die with SIGBUS on macOS.
    // A try-lock keeps concurrent dumps (signal on two threads) from sharing
    // the buffer; a dump that loses the race is skipped.
    __attribute__((noinline, cold)) static void dumpBucketStats() {
        auto* self = s_stats_instance_;
        if (!self) return;
        static std::atomic_flag busy = ATOMIC_FLAG_INIT;
        if (busy.test_and_set(std::memory_order_acquire)) return;
        struct Release { ~Release() { busy.clear(std::memory_order_release); } } release;

        // Aggregate across workers: take worker with max count per bucket
        struct BucketSummary {
            uint8_t arena;
            uint8_t sc;
            size_t obj_size;
            uint8_t count;
            uint16_t ratio_sum;  // sum of ratios (divide by count for mean)
            uint32_t compress_count;
            uint32_t decompress_count;
        };
        constexpr size_t kMaxBuckets = kNumArenas * kTotalBucketsPerArena;
        static BucketSummary summaries[kMaxBuckets];
        size_t num_summaries = 0;

        for (int arena = 0; arena < kNumArenas; ++arena) {
            for (int sc = 0; sc < static_cast<int>(kTotalBucketsPerArena); ++sc) {
                size_t idx = statsIndex(static_cast<uint8_t>(arena),
                                        static_cast<uint8_t>(sc));
                // Find the worker with the most samples — default workers
                // and NUMA node-group workers alike: on a multi-node host the
                // groups compress most pages, and a dump of the default
                // workers alone showed nothing for them.
                const SizeClassStats* best = &self->worker(0).sc_stats[idx];
                uint32_t cc = 0, dc = 0;
                auto visit = [&](const CompressWorker& wk) {
                    const auto& st = wk.sc_stats[idx];
                    if (st.count > best->count) best = &st;
                    cc += st.compress_count.load(std::memory_order_relaxed);
                    dc += st.decompress_count.load(std::memory_order_relaxed);
                };
                self->forEachDefaultWorker(visit);
                self->forEachNodeCompressWorker([&](CompressWorker& wk) { visit(wk); });
                const auto& s = *best;
                if (s.count == 0) continue;  // skip empty buckets

                size_t obj_size = sc < kNumClasses
                    ? kSizeClasses[sc].size
                    : (1ULL << (sc - kNumClasses + 14));
                BucketSummary bs;
                bs.arena = static_cast<uint8_t>(arena);
                bs.sc = static_cast<uint8_t>(sc);
                bs.obj_size = obj_size;
                bs.count = s.count;
                bs.ratio_sum = s.sum;
                bs.compress_count = cc;
                bs.decompress_count = dc;
                summaries[num_summaries++] = bs;
            }
        }

        // Sort by sample count descending (simple insertion sort)
        for (size_t i = 1; i < num_summaries; ++i) {
            auto key = summaries[i];
            size_t j = i;
            while (j > 0 && summaries[j-1].count < key.count) {
                summaries[j] = summaries[j-1];
                --j;
            }
            summaries[j] = key;
        }

        // Header
        const char* hdr = "[smash bucket] arena  sc  obj_size  samples  ratio%  compress  decompress  thrash%\n";
        (void)!write(2, hdr, strlen(hdr));

        // Dump each bucket
        for (size_t i = 0; i < num_summaries; ++i) {
            const auto& b = summaries[i];
            double mean_ratio = b.count > 0 ? (b.ratio_sum * 100.0 / 255.0 / b.count) : 0;
            double thrash_pct = b.compress_count > 0
                ? (b.decompress_count * 100.0 / b.compress_count) : 0;
            char line[160];
            int n = smash::safe_snprintf(line, sizeof(line),
                "[smash bucket] %5d %3d %9zu %8u %6.1f%% %9u %11u %7.1f%%\n",
                b.arena, b.sc, b.obj_size, b.count, mean_ratio,
                b.compress_count, b.decompress_count, thrash_pct);
            if (n > 0) (void)!write(2, line, (size_t)n);
        }
    }

    // Walk every page; for COMPRESSED / COMPRESSED_SHADOW pages,
    // decompress the blob back into the page and restore PROT_RW; for
    // ACTIVE_MONITORING pages, just restore PROT_RW. After this every
    // smash-managed page is plain anonymous RW memory, so any
    // post-shutdown access (CPython's __cxa_finalize, TLS destructors,
    // mimalloc cleanup, etc.) sees ordinary memory and doesn't fault.
    //
    // This must run BEFORE we join compressor threads (we still need
    // the per-page lock infrastructure) and BEFORE we uninstall the
    // fault handler (decompression here doesn't fault, but we want to
    // be defensive — a fault during drain wouldn't be a no-op).
    // ── SMASH_PRESSURE_LOG: time/space accounting (upstream #95) ──────────
    // Measurement only (util/pressure_stats.h). One "tick" line per
    // compressor tick (deltas since the previous line) plus "hist" lines at
    // exit, read by scripts/pressure_report.py. Off unless the variable is
    // set; then each tick walks the live-page bitmap once (not every
    // committed page, as upstream does: a tick must not read anything
    // proportional to the arena's high-water mark).
    struct PressureState {
        int fd = -1;
        bool dumped = false;
        const char* path = nullptr;  // SMASH_PRESSURE_LOG, a copy (bootstrapEnv)
        uint64_t coord_cpu_ns = 0;  // coordinator CPU across tick()
        uint64_t last_ns = 0, last_proc_cpu_ns = 0, last_entries = 0;
        uint64_t last_exits[pstats::kNumExits] = {};
        uint64_t last_fault_ns = 0, last_decomp_ns = 0;
        uint64_t last_phase_cpu = 0, last_phase_wall = 0;
        uint64_t last_helper_cpu = 0, last_coord_cpu = 0;
        uint64_t last_psi_some = 0, last_psi_full = 0;
    } pressure_;

    // An append sink (util/log_sink.h, from upstream #145): O_APPEND, one
    // write per line, every line with its pid, "%p" in the path is the pid.
    // A failure is said on stderr. The table is mapped with the raw system
    // call, like all of smash's own memory, and no longer through the
    // exported mmap, which is the application's. Upstream's wrapper failed
    // that call outright while the heap was being constructed, which left
    // its log empty under a preload; this branch's fell back to the system
    // call, and did not register the table as an external mapping only
    // because the region is published to the wrappers after this runs.
    void pressureInit(size_t num_pages) {
        const char* path = bootstrapEnv("SMASH_PRESSURE_LOG");
        if (!path) return;
        pressure_.path = path;
        const int fd = pressureOpen();
        if (fd < 0) return;
        void* m = vm::rawMmap(nullptr, num_pages * sizeof(uint32_t), PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE);
        if (m == MAP_FAILED) {
            pressureWarn("cannot map the page-stamp table", errno);
            if (fd != 2) close(fd);
            return;
        }
        pressure_.fd = fd;
        pstats::g_base_ns = pstats::monoNs();
        pressure_.last_ns = pstats::g_base_ns;
        pressure_.last_proc_cpu_ns = processCpuNs();
        readPsi(pressure_.last_psi_some, pressure_.last_psi_full);
        pstats::g_stamp = static_cast<uint32_t*>(m);  // publish last
        pressureMeta();
    }

    int pressureOpen() {
        const char* path = pressure_.path;
        if (std::strcmp(path, "stderr") == 0) return 2;
        char p[1024];
        if (!logsink::expandPid(path, p, sizeof(p))) {
            pressureWarn("path too long", ENAMETOOLONG);
            return -1;
        }
        const int fd = open(p, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd < 0) pressureWarn("cannot open the log", errno);
        return fd;
    }

    static void pressureWarn(const char* what, int err) {
        char b[200];
        int n = smash::safe_snprintf(b, sizeof(b),
                                     "[smash] SMASH_PRESSURE_LOG: %s (errno %d); no log\n", what, err);
        if (n > static_cast<int>(sizeof(b)) - 1) n = static_cast<int>(sizeof(b)) - 1;
        if (n > 0) (void)!write(2, b, static_cast<size_t>(n));
    }

    // A fork child. The descriptor it inherits is the parent's O_APPEND
    // one, so its lines go behind the parent's and over none of them; with
    // "%p" in the path it gets its own file. Either way it says who it is:
    // without the meta line its exit lines were a pid nothing introduced.
    void pressureAfterFork() {
        if (pressure_.fd < 0 || !pressure_.path) return;
        if (pressure_.fd != 2 && std::strstr(pressure_.path, "%p")) {
            fdguard::closeOwn(pressure_.fd);
            pressure_.fd = pressureOpen();
            if (pressure_.fd < 0) return;
        }
        pressureMeta();
    }

    void pressureMeta() {
        const int fd = pressure_.fd;
        char buf[200];
        int n = smash::safe_snprintf(buf, sizeof(buf),
            "meta pid=%d ppid=%d nproc=%ld tick_ms=%d page=%zu hist_buckets=%d"
            " write_bit=%d\n",
            (int)getpid(), (int)getppid(), sysconf(_SC_NPROCESSORS_ONLN), kCompressIntervalMs,
            kPageSize, pstats::kHistBuckets,
#if defined(__x86_64__) && defined(__linux__)
            1
#else
            0
#endif
            );
        if (n > static_cast<int>(sizeof(buf)) - 1) n = static_cast<int>(sizeof(buf)) - 1;
        if (n > 0) (void)!write(fd, buf, (size_t)n);
    }

    static uint64_t processCpuNs() {
        struct rusage ru;
        if (getrusage(RUSAGE_SELF, &ru) != 0) return 0;
        auto tv = [](const timeval& t) {
            return static_cast<uint64_t>(t.tv_sec) * 1000000000ull +
                   static_cast<uint64_t>(t.tv_usec) * 1000ull;
        };
        return tv(ru.ru_utime) + tv(ru.ru_stime);
    }

    // Linux PSI: cumulative microseconds in which some / all runnable tasks
    // were stalled waiting for a CPU. Zeros where unavailable (macOS).
    static void readPsi(uint64_t& some, uint64_t& full) {
        some = full = 0;
#if defined(__linux__)
        int fd = open("/proc/pressure/cpu", O_RDONLY | O_CLOEXEC);
        if (fd < 0) return;
        char buf[512];
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n <= 0) return;
        buf[n] = 0;
        for (char* line = buf; line && *line;) {
            char* nl = std::strchr(line, '\n');
            if (nl) *nl = 0;
            char* t = std::strstr(line, "total=");
            if (t) {
                uint64_t v = std::strtoull(t + 6, nullptr, 10);
                if (std::strncmp(line, "some", 4) == 0) some = v;
                else if (std::strncmp(line, "full", 4) == 0) full = v;
            }
            line = nl ? nl + 1 : nullptr;
        }
#endif
    }

    // Where the process's resident memory is, by smash's own accounting
    // (from upstream #134; the walk of the stores is this branch's): the
    // arena's and the tracked external pages that hold a frame, by page
    // state; every blob store, the shared one and each node's (header
    // pages, data pages, live blob bytes); the bootstrap metadata. `other`
    // is RSS less all of these: the program, its libraries and stacks,
    // system-malloc memory, and what of smash is in none of the above (a
    // node group's bound memory, thread stacks, the early allocator).
    // Reads one pagemap entry per arena page below the bump pointer, per
    // tracked external page and per store page, 512 to a call, on the
    // coordinator: only for the metrics file, and only when asked for.
    struct RssBreakdown {
        uint64_t rss = 0;
        uint64_t data_live = 0;      // ACTIVE, ACTIVE_MONITORING, COMPRESSING
        uint64_t data_shadow = 0;    // COMPRESSED_SHADOW: frame and blob both held
        uint64_t data_pending = 0;   // COMPRESSED, its deferred madvise not yet run
        uint64_t data_compressed_resident = 0;  // COMPRESSED, not pending, a frame all the same
        uint64_t data_empty = 0;     // EMPTY (freed) and still holding a frame
        uint64_t store_header = 0, store_data = 0, store_live = 0, store_regions = 0;
        uint64_t metadata = 0;       // BootstrapAlloc's regions and direct maps
        uint64_t other = 0;
        uint64_t data_external = 0;  // of the data_* parts: tracked external pages
        // What the breakdown itself cost (from upstream #144): the pages it
        // asked about, the runs of consecutive addresses the external ones
        // made, the system calls for the data pages, and the time by part.
        uint64_t scan_arena_pages = 0, scan_external_pages = 0, scan_external_runs = 0;
        uint64_t scan_calls = 0;
        uint64_t scan_ns = 0, arena_ns = 0, external_ns = 0, store_ns = 0, metadata_ns = 0;
    };
    // All breakdowns of this process (a fork child's start at the fork).
    mutable std::atomic<uint64_t> rss_scan_ns_total_{0}, rss_scans_total_{0};
    __attribute__((noinline, cold)) RssBreakdown rssBreakdown() const {
        RssBreakdown b;
        const uint64_t t0 = rstats::monoNs();
        b.rss = residentKb() * 1024;
#if defined(__linux__) || defined(__APPLE__)
        if (states_ && vm_) {
            const size_t total = vm_->committedPages();
            const size_t gap_lo = vm_->rawNextPage(), gap_hi = vm_->contigPages();
            auto bucket = [&](size_t i) {
                const PageState st = states_->get(i);
                uint64_t* slot = &b.data_live;
                if (st == PageState::EMPTY) slot = &b.data_empty;
                else if (st == PageState::COMPRESSED_SHADOW) slot = &b.data_shadow;
                else if (st == PageState::COMPRESSED)
                    slot = (deferred_pending_ && deferred_pending_[i].load(std::memory_order_relaxed))
                        ? &b.data_pending : &b.data_compressed_resident;
                *slot += kPageSize;
            };
            vm::ResidentScan rs;
            // The arena, up to the bump pointer.
            size_t contig_end = gap_lo < total ? gap_lo : total;
            if (contig_end > gap_hi) contig_end = gap_hi;
            const uint64_t ta = rstats::monoNs();
            if (contig_end && kPageSize == rs.pageSize()) {
                rs.scan(vm_->pageAddress(0), contig_end, bucket);
                b.scan_arena_pages = contig_end;
            }
            const uint64_t te = rstats::monoNs();
            b.arena_ns = te - ta;
            const uint64_t arena_data = b.data_live + b.data_shadow + b.data_pending +
                                        b.data_compressed_resident + b.data_empty;
            // Tracked external pages (SMASH_TRACK_EXTERNAL): any address,
            // but a mapping's pages take consecutive slots, so slots with
            // consecutive addresses are asked about together, 512 to a
            // call (from upstream #144). One call per page was 91 ms for
            // 96000 pages in four mappings; by run, 2 ms. A slot that is
            // EMPTY inside a run is read and not counted.
            for (size_t i = gap_hi > contig_end ? gap_hi : contig_end; i < total;) {
                const auto a0 = reinterpret_cast<uintptr_t>(vm_->pageAddress(i));
                if (!a0 || states_->get(i) == PageState::EMPTY) { ++i; continue; }
                size_t j = i + 1;
                while (j < total &&
                       reinterpret_cast<uintptr_t>(vm_->pageAddress(j)) == a0 + (j - i) * kPageSize)
                    ++j;
                ++b.scan_external_runs;
                if (kPageSize == rs.pageSize()) {
                    rs.scan(reinterpret_cast<void*>(a0), j - i, [&](size_t k) {
                        if (states_->get(i + k) != PageState::EMPTY) bucket(i + k);
                    });
                } else {
                    for (size_t k = i; k < j; ++k)
                        if (states_->get(k) != PageState::EMPTY &&
                            rs.residentBytes(reinterpret_cast<void*>(a0 + (k - i) * kPageSize), kPageSize))
                            bucket(k);
                }
                for (size_t k = i; k < j; ++k)
                    b.scan_external_pages += states_->get(k) != PageState::EMPTY;
                i = j;
            }
            b.scan_calls = rs.calls();
            b.data_external = b.data_live + b.data_shadow + b.data_pending +
                              b.data_compressed_resident + b.data_empty - arena_data;
            b.external_ns = rstats::monoNs() - te;
        }
        const uint64_t ts = rstats::monoNs();
        auto one = [&](const CompressStore* st) {
            if (!st) return;
            const auto r = st->resident();
            b.store_header += r.header; b.store_data += r.data;
            b.store_live += r.live; b.store_regions += r.regions;
        };
        one(store_);
#if defined(__linux__)
        for (uint32_t n = 0; n < vm::kMaxNumaNodes; ++n)
            if (NodeGroup* g = __atomic_load_n(&node_groups_[n], __ATOMIC_ACQUIRE)) one(g->store);
#endif
        const uint64_t tm = rstats::monoNs();
        b.store_ns = tm - ts;
        b.metadata = BootstrapAlloc::instance().resident();
        b.metadata_ns = rstats::monoNs() - tm;
#endif
        const uint64_t acc = b.data_live + b.data_shadow + b.data_pending + b.data_compressed_resident +
                             b.data_empty + b.store_header + b.store_data + b.metadata;
        b.other = b.rss > acc ? b.rss - acc : 0;
        b.scan_ns = rstats::monoNs() - t0;
        rss_scan_ns_total_.fetch_add(b.scan_ns, std::memory_order_relaxed);
        rss_scans_total_.fetch_add(1, std::memory_order_relaxed);
        return b;
    }

    static uint64_t residentKb() {
#if defined(__linux__)
        int fd = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
        if (fd < 0) return 0;
        char buf[128];
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n <= 0) return 0;
        buf[n] = 0;
        char* sp = std::strchr(buf, ' ');
        if (!sp) return 0;
        return std::strtoull(sp + 1, nullptr, 10) *
               static_cast<uint64_t>(sysconf(_SC_PAGESIZE)) / 1024;
#elif defined(__APPLE__)
        mach_task_basic_info_data_t info;
        mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
        if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                      reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS)
            return 0;
        return info.resident_size / 1024;
#else
        return 0;
#endif
    }

    // Threads in the process: /proc/self/task entries (Linux, raw getdents64:
    // opendir would allocate from the heap smash manages) or task_threads()
    // (macOS). -1 on error.
    static int countOwnThreads() {
#if defined(__linux__)
        int fd = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/task",
                                          O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (fd < 0) return -1;
        alignas(8) char buf[4096];
        int count = 0;
        long r;
        while ((r = syscall(SYS_getdents64, fd, buf, sizeof(buf))) > 0) {
            for (long off = 0; off < r;) {
                // struct linux_dirent64: d_ino(8) d_off(8) d_reclen(2) d_type(1) d_name
                unsigned short reclen;
                std::memcpy(&reclen, buf + off + 16, sizeof(reclen));
                const char* name = buf + off + 19;
                if (name[0] != '.') ++count;
                off += reclen;
            }
        }
        syscall(SYS_close, fd);
        return count > 0 ? count : -1;
#elif defined(__APPLE__)
        thread_array_t threads;
        mach_msg_type_number_t n = 0;
        if (task_threads(mach_task_self(), &threads, &n) != KERN_SUCCESS)
            return -1;
        for (mach_msg_type_number_t i = 0; i < n; ++i)
            mach_port_deallocate(mach_task_self(), threads[i]);
        vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads),
                      n * sizeof(thread_t));
        return static_cast<int>(n);
#else
        return -1;
#endif
    }

    // Every page that is not EMPTY, from the live bitmap (PageStateTable).
    template <typename F>
    void forEachLivePageAll(F&& f) const {
        const size_t committed = vm_->committedPages();
        const auto* words = states_->liveWords();
        for (size_t w = 0; w < (committed + 63) / 64; ++w) {
            uint64_t bits = words[w].load(std::memory_order_relaxed);
            while (bits) {
                const size_t i = w * 64 + static_cast<size_t>(__builtin_ctzll(bits));
                bits &= bits - 1;
                if (i < committed) f(i);
            }
        }
    }

    // Coordinator thread, after each tick.
    void pressureSample() {
        auto& ps = pressure_;
        if (ps.fd < 0 || ps.dumped) return;
        uint64_t now = pstats::monoNs();
        size_t L = 0, shadow = 0;
        uint64_t blob = 0;
        forEachLivePageAll([&](size_t i) {
            const PageState st = states_->get(i);
            if (st == PageState::COMPRESSED) {
                ++L; blob += compressed_[i].alloc_size;
            } else if (st == PageState::COMPRESSED_SHADOW) {
                ++shadow; blob += compressed_[i].alloc_size;
            }
        });
        uint64_t proc_cpu = processCpuNs();
        uint64_t psi_some, psi_full;
        readPsi(psi_some, psi_full);
        double la[1] = {0};
        int load_x100 = getloadavg(la, 1) >= 1 ? static_cast<int>(la[0] * 100) : -1;
        auto& g = pstats::g;
        auto ld = [](const std::atomic<uint64_t>& a) {
            return a.load(std::memory_order_relaxed);
        };
        uint64_t entries = ld(g.entries);
        uint64_t ex[pstats::kNumExits];
        for (int k = 0; k < pstats::kNumExits; ++k) ex[k] = ld(g.exits[k]);
        uint64_t fault = ld(g.fault_ns), dec = ld(g.decomp_ns);
        uint64_t pcpu = ld(g.phase_cpu_ns), pwall = ld(g.phase_wall_ns);
        uint64_t hcpu = ld(g.helper_cpu_ns), ccpu = ps.coord_cpu_ns;

        char buf[768];
        int n = smash::safe_snprintf(buf, sizeof(buf),
            "tick pid=%d t_ms=%llu dt_ms=%llu L=%zu shadow=%zu blob_kb=%llu"
            " rss_kb=%llu enter=%llu rr=%llu rw=%llu sd=%llu pf=%llu rs=%llu fr=%llu"
            " proc_cpu_us=%llu comp_cpu_us=%llu phase_cpu_us=%llu"
            " phase_wall_us=%llu fault_us=%llu decomp_us=%llu"
            " psi_some_us=%llu psi_full_us=%llu load_x100=%d threads=%d"
            " cap=%d workers=%d eager=%llu eager_back=%llu\n",
            (int)getpid(),
            (unsigned long long)((now - pstats::g_base_ns) / 1000000),
            (unsigned long long)((now - ps.last_ns) / 1000000),
            L, shadow, (unsigned long long)(blob / 1024),
            (unsigned long long)residentKb(),
            (unsigned long long)(entries - ps.last_entries),
            (unsigned long long)(ex[0] - ps.last_exits[0]),
            (unsigned long long)(ex[1] - ps.last_exits[1]),
            (unsigned long long)(ex[2] - ps.last_exits[2]),
            (unsigned long long)(ex[3] - ps.last_exits[3]),
            (unsigned long long)(ex[4] - ps.last_exits[4]),
            (unsigned long long)(ex[5] - ps.last_exits[5]),
            (unsigned long long)((proc_cpu - ps.last_proc_cpu_ns) / 1000),
            (unsigned long long)((ccpu - ps.last_coord_cpu + hcpu - ps.last_helper_cpu) / 1000),
            (unsigned long long)((pcpu - ps.last_phase_cpu) / 1000),
            (unsigned long long)((pwall - ps.last_phase_wall) / 1000),
            (unsigned long long)((fault - ps.last_fault_ns) / 1000),
            (unsigned long long)((dec - ps.last_decomp_ns) / 1000),
            (unsigned long long)(psi_some - ps.last_psi_some),
            (unsigned long long)(psi_full - ps.last_psi_full),
            load_x100, countOwnThreads(), cpu_pressure_cached_cap_,
            active_workers_,
            (unsigned long long)eager_compressed_.load(std::memory_order_relaxed),
            (unsigned long long)eager_refaulted_.load(std::memory_order_relaxed));
        if (n > static_cast<int>(sizeof(buf)) - 1) n = static_cast<int>(sizeof(buf)) - 1;
        if (n > 0) (void)!write(ps.fd, buf, (size_t)n);

        ps.last_ns = now; ps.last_proc_cpu_ns = proc_cpu;
        ps.last_entries = entries;
        for (int k = 0; k < pstats::kNumExits; ++k) ps.last_exits[k] = ex[k];
        ps.last_fault_ns = fault; ps.last_decomp_ns = dec;
        ps.last_phase_cpu = pcpu; ps.last_phase_wall = pwall;
        ps.last_helper_cpu = hcpu; ps.last_coord_cpu = ccpu;
        ps.last_psi_some = psi_some; ps.last_psi_full = psi_full;
    }

    // Exit: residence-time histograms per exit kind, plus "censored" ages of
    // pages still compressed (their residence is at least this long).
    void pressureDump() {
        auto& ps = pressure_;
        if (ps.fd < 0 || ps.dumped) return;
        pressureSample();
        ps.dumped = true;
        uint64_t censored[pstats::kHistBuckets] = {};
        uint64_t censored_n = 0, censored_age = 0;
        uint32_t now = pstats::stampNow();
        forEachLivePageAll([&](size_t i) {
            const PageState st = states_->get(i);
            if (st != PageState::COMPRESSED && st != PageState::COMPRESSED_SHADOW) return;
            uint32_t s = pstats::g_stamp[i];
            if (!s) return;
            uint32_t age = now > s ? now - s : 0;
            ++censored[pstats::ageBucket(age)];
            ++censored_n; censored_age += age;
        });
        static const char* const kNames[pstats::kNumExits + 1] = {
            "refault_read", "refault_write", "shadow_discard", "prefetch",
            "restored", "freed", "censored"};
        for (int k = 0; k <= pstats::kNumExits; ++k) {
            const uint64_t* h;
            uint64_t tmp[pstats::kHistBuckets];
            uint64_t cnt, age;
            if (k < pstats::kNumExits) {
                for (int b = 0; b < pstats::kHistBuckets; ++b)
                    tmp[b] = pstats::g.hist[k][b].load(std::memory_order_relaxed);
                h = tmp;
                cnt = pstats::g.exits[k].load(std::memory_order_relaxed);
                age = pstats::g.exit_age_ms[k].load(std::memory_order_relaxed);
            } else {
                h = censored; cnt = censored_n; age = censored_age;
            }
            char buf[640];
            int n = smash::safe_snprintf(buf, sizeof(buf),
                "hist pid=%d kind=%s n=%llu age_ms_sum=%llu buckets=",
                (int)getpid(), kNames[k], (unsigned long long)cnt,
                (unsigned long long)age);
            for (int b = 0; b < pstats::kHistBuckets && n > 0 && n < 600; ++b)
                n += smash::safe_snprintf(buf + n, sizeof(buf) - n, "%s%llu",
                                          b ? "," : "", (unsigned long long)h[b]);
            if (n > static_cast<int>(sizeof(buf)) - 2) n = static_cast<int>(sizeof(buf)) - 2;
            if (n > 0) { buf[n++] = '\n'; (void)!write(ps.fd, buf, (size_t)n); }
        }
    }

    // ── SMASH_REPORT / SMASH_METRICS_FILE (from upstream #117) ────────────
    // SMASH_REPORT=1 (stderr) or =path: a summary at normal exit.
    // SMASH_METRICS_FILE=path: Prometheus text exposition, rewritten
    // atomically (temp + rename) every SMASH_METRICS_INTERVAL_SEC (default
    // 10) by the coordinator thread, for node_exporter's textfile collector.
    // In both paths "%p" expands to the pid. No network listener on purpose.
    //
    // Upstream keeps separate always-on counters for these (and times every
    // fault a second time for them); here they read what the stats line
    // already counts: pc_.cp_stored / cp_gate_fail, the fault counts and the
    // handler times per kind (ft_*), the stores' blob bytes. New for them:
    // the bytes in and out of stored compressions, the compressor threads'
    // CPU time, and an RSS sample per tick taken only when one of the two is
    // on (util/run_stats.h). The page counts come from the live bitmap, not
    // from a walk of every committed page.
    const char* cfg_report_ = nullptr;        // SMASH_REPORT
    const char* cfg_metrics_path_ = nullptr;  // SMASH_METRICS_FILE
    logsink::SnapshotClaim metrics_claim_;    // whether this process owns that path
    bool run_stats_cfg_read_ = false;         // read once: a fork child keeps what the parent read
    uint64_t cfg_metrics_interval_ns_ = 10ull * 1000000000ull;
    // SMASH_METRICS_RSS_PARTS=1 (from upstream #134): the metrics file also
    // says where the process's RSS is (rssBreakdown). Off unless asked for:
    // it reads a pagemap entry for every committed page at each interval.
    bool cfg_metrics_rss_parts_ = false;
    uint64_t metrics_last_ns_ = 0;
    char* metrics_buf_ = nullptr;             // BootstrapAlloc, kMetricsBufSize
    static constexpr size_t kMetricsBufSize = SMASH_DEBUG_STATS ? 262144 : 16384;
    static inline CompressorThread* s_report_instance_ = nullptr;
    static inline bool s_report_registered_ = false;

    // ── Observe (dry-run) mode (SMASH_MODE=observe; from upstream #118) ──
    // compressPage() claims, snapshots and compresses a cold page exactly
    // as a run would, and then throws the blob away: nothing is stored, no
    // page is made PROT_NONE or dropped, and no byte of the heap changes.
    // What is left is a per-page stage that mirrors deferred reclaim:
    //   kObsShadow    snapshot taken at nominal tick obs_tick_[i]. A run
    //                 holds frame and blob here; a write before the reclaim
    //                 delay is up cancels it at no cost (a discard).
    //   kObsReclaimed still the snapshot's contents after the delay: a run
    //                 would have dropped the frame. Any access the tracker
    //                 reports from then on is a fault back that the run
    //                 would have taken (a projected refault).
    // A stage ends with an exchange or a CAS, since a free clears it from an
    // application thread without the page lock (releaseCompressedPages) and
    // exactly one side may take the page's bytes out of the totals.
    //
    // What differs from a run, and why (agents/estimator.md has the rest):
    //   - Reads are seen only by a tracker that sees them without a fault:
    //     the idle bitmap (root, or smash-idled) and SMASH_WRITE_TRACK=
    //     idle|yt. The read check's and the escalation's PROT_NONE are never
    //     applied, so without one of those a page that is read and never
    //     written counts as cold, and its faults back are not projected.
    //   - With no write signal at all (kNone) every page would look cold
    //     for ever; observe mode takes PROT_READ monitoring there.
    //   - Under idle|yt the compressor's own two reads of a page (snapshot,
    //     and the compare at the end of the delay) are what the next scan
    //     reports; that scan says nothing about the application (own_read_).
    //   - The shadow cap counts the blobs of the pages in kObsShadow, so a
    //     heap that goes cold at once is paced as a run paces it.
    //   - SMASH_THP_UNIT is off: a unit is compressed and rolled back whole.
    static constexpr uint8_t kObsNone = 0, kObsShadow = 1, kObsReclaimed = 2;
    static constexpr int kObsHistBins = 7;   // see obsHistBin()
    bool observe_ = false;
    std::atomic<uint8_t>* obs_stage_ = nullptr;
    uint16_t* obs_blob_ = nullptr;   // what the store would charge for the blob (0: zero page)
    uint32_t* obs_hash_ = nullptr;   // hash of the snapshot, free slots zeroed
    uint32_t* obs_tick_ = nullptr;   // nominal_clock_ at the snapshot
    struct ObserveStats {
        std::atomic<uint64_t> snapshots{0};      // pages virtually compressed
        std::atomic<uint64_t> rejected{0};       // failed the ratio gate
        std::atomic<uint64_t> zero{0};           // all-zero snapshots (no blob)
        std::atomic<uint64_t> discards{0};       // written inside the shadow window
        std::atomic<uint64_t> reclaims{0};       // reached kObsReclaimed
        std::atomic<uint64_t> refault_w{0};      // write seen after reclaim
        std::atomic<uint64_t> refault_r{0};      // read (or, under idle|yt, any access) seen after reclaim
        std::atomic<uint64_t> freed{0};          // freed while virtually compressed
        std::atomic<int64_t> shadow_pages{0}, shadow_blob{0};
        std::atomic<int64_t> recl_pages{0}, recl_blob{0};
        std::atomic<uint64_t> hist[kObsHistBins] = {};
        // The coordinator's samples, one per tick.
        uint64_t ticks = 0;
        uint64_t rss_kb = 0, peak_rss_kb = 0, min_proj_rss_kb = UINT64_MAX;
        uint64_t max_saving_kb = 0;
        long double sum_rss_kb = 0, sum_proj_kb = 0;
        uint64_t last_report_sec = 0;
        // The read hold and the metadata terms (from upstream #134; see
        // obsReferencedTick, obsRefreshHold). Coordinator only, but for
        // own_reads, which every compressor thread counts.
        std::atomic<uint64_t> own_reads{0};      // pages observe mode read itself
        int64_t read_held_pages = 0, read_held_bytes = 0;
        int64_t obs_meta_bytes = 0;              // resident bytes of the arrays only a dry run has
        uint32_t meta_tick = 0;                  // tick of the last look at those arrays
        uint64_t meta_snaps = 0;                 // snapshots at that look
        int64_t ref_bytes = -1;                  // the window's referenced bytes; -1: no reading yet
        uint32_t ref_tick = 0;                   // tick of the last clear of the referenced bits
        uint64_t ref_own_mark = 0;               // own_reads at that clear
        static constexpr int kRefRing = 32;
        int64_t ref_ring[kRefRing] = {};
        uint32_t ref_ring_tick[kRefRing] = {};
        int ref_ring_n = 0;
    } obs_;
    bool cfg_obs_referenced_ = true;             // SMASH_OBSERVE_REFERENCED=0: no referenced-bit readings
    const char* cfg_observe_report_ = nullptr;   // SMASH_OBSERVE_REPORT=path (JSON)
    int cfg_observe_interval_ = 10;              // SMASH_OBSERVE_INTERVAL=seconds (0: at exit only)
    logsink::SnapshotClaim obs_claim_;           // whether this process owns the report's path
    std::atomic<bool> obs_final_done_{false};

    void observeInit(size_t max_pages) {
        observe_ = isObserveMode();
        if (!observe_) return;
        obs_stage_ = bootstrapArray<std::atomic<uint8_t>>(max_pages, "obs_stage");
        obs_blob_ = bootstrapArray<uint16_t>(max_pages, "obs_blob");
        obs_hash_ = bootstrapArray<uint32_t>(max_pages, "obs_hash");
        obs_tick_ = bootstrapArray<uint32_t>(max_pages, "obs_tick");
        if (!obs_stage_ || !obs_blob_ || !obs_hash_ || !obs_tick_) {
            static const char kMsg[] = "[smash observe] no memory for the per-page state; observe mode is off "
                                       "and NOTHING is compressed either\n";
            (void)!::write(2, kMsg, sizeof(kMsg) - 1);
            obs_stage_ = nullptr;   // compressPage declines every page (observe_ stays set)
            return;
        }
        cfg_observe_report_ = bootstrapEnv("SMASH_OBSERVE_REPORT");
        if (logsink::refuseShared("SMASH_OBSERVE_REPORT", cfg_observe_report_))
            cfg_observe_report_ = nullptr;
        if (const char* e = std::getenv("SMASH_OBSERVE_INTERVAL")) {
            const int v = std::atoi(e);
            cfg_observe_interval_ = v < 0 ? 0 : v;
        }
        if (const char* e = std::getenv("SMASH_OBSERVE_REFERENCED")) cfg_obs_referenced_ = std::atoi(e) != 0;
        static const char kMsg[] = "[smash observe] dry run: cold pages are compressed and the blobs thrown "
                                   "away; nothing is reclaimed and no page changes\n";
        (void)!::write(2, kMsg, sizeof(kMsg) - 1);
    }

    // CompressStore::store() rounds a blob up to 16 B, one FreeNode at
    // least: the bytes a run would charge to the store. Fragmentation and
    // the slack of a region are not in it.
    static uint32_t obsBlobCost(size_t comp_size) {
        const size_t a = (comp_size + 15) & ~static_cast<size_t>(15);
        return static_cast<uint32_t>(a < 16 ? 16 : a);
    }
    // 0 = failed the ratio gate, 1 = <2x, 2 = 2-4x, 3 = 4-8x, 4 = 8-16x,
    // 5 = >=16x, 6 = all-zero page.
    static int obsHistBin(size_t comp_size, bool zero_page) {
        if (zero_page) return 6;
        if (comp_size > kPageSize / 2) return 1;
        if (comp_size > kPageSize / 4) return 2;
        if (comp_size > kPageSize / 8) return 3;
        if (comp_size > kPageSize / 16) return 4;
        return 5;
    }
    static uint32_t obsHash(const void* p) {
        uint64_t h = 0x9E3779B97F4A7C15ULL;
        for (size_t k = 0; k < kPageSize / 8; ++k) {
            uint64_t w;
            __builtin_memcpy(&w, static_cast<const unsigned char*>(p) + k * 8, 8);
            h ^= w;
            h *= 0xff51afd7ed558ccdULL;
            h ^= h >> 29;
        }
        return static_cast<uint32_t>(h ^ (h >> 32));
    }
    // A page's bytes for the compare at the end of the delay, read as
    // compressPage reads a snapshot in observe mode: through /proc/self/mem
    // (an error, not a fault, when the page is gone), and directly where
    // that file cannot be used or a scanning tracker protects nothing. A
    // direct read is announced, as every direct snapshot is.
    bool obsReadPage(void* buf, const void* page_addr, size_t i) {
        if (!scanTracker()) {
            if (readPageViaMem(page_addr, buf)) return true;
#ifdef __linux__
            if (self_mem_fd_ >= 0 && !cfg_test_no_mem_snapshot_) return false;   // this page, not the file
#endif
        }
        t_snapshot_page_plus1 = i + 1;
        __builtin_memcpy(buf, page_addr, kPageSize);
        t_snapshot_page_plus1 = 0;
        return true;
    }
    // compressPage (page lock held): the blob exists and is not kept.
    void obsRecord(size_t i, const void* snapshot, size_t comp_size, size_t alloc_size, bool zero_page) {
        const uint32_t blob = zero_page ? 0u : static_cast<uint32_t>(alloc_size);
        obs_blob_[i] = static_cast<uint16_t>(blob > 0xFFFF ? 0xFFFF : blob);
        obs_hash_[i] = obsHash(snapshot);
        obs_tick_[i] = nominal_clock_;
        obs_.snapshots.fetch_add(1, std::memory_order_relaxed);
        if (zero_page) obs_.zero.fetch_add(1, std::memory_order_relaxed);
        obs_.hist[obsHistBin(comp_size, zero_page)].fetch_add(1, std::memory_order_relaxed);
        obs_.shadow_pages.fetch_add(1, std::memory_order_relaxed);
        obs_.shadow_blob.fetch_add(obs_blob_[i], std::memory_order_relaxed);
        // The shadow cap's budget, as the page's real shadow would take it.
        if (blob && shadow_cap_on_.load(std::memory_order_relaxed))
            shadow_budget_.fetch_sub(static_cast<int64_t>(blob), std::memory_order_relaxed);
        obs_stage_[i].store(kObsShadow, std::memory_order_release);
    }
    // The page leaves its stage. why: 0 = an access, 1 = freed (or gone),
    // 2 = contents changed inside the shadow window. One caller wins.
    void obsClear(size_t i, int why, bool was_write = true) {
        const uint8_t prev = obs_stage_[i].exchange(kObsNone, std::memory_order_acq_rel);
        if (prev == kObsNone) return;
        const int64_t blob = obs_blob_[i];
        if (prev == kObsShadow) {
            obs_.shadow_pages.fetch_sub(1, std::memory_order_relaxed);
            obs_.shadow_blob.fetch_sub(blob, std::memory_order_relaxed);
            if (why != 1) obs_.discards.fetch_add(1, std::memory_order_relaxed);
        } else {
            obs_.recl_pages.fetch_sub(1, std::memory_order_relaxed);
            obs_.recl_blob.fetch_sub(blob, std::memory_order_relaxed);
            if (why == 0) {
                (was_write ? obs_.refault_w : obs_.refault_r).fetch_add(1, std::memory_order_relaxed);
                // The fault back a run would have taken backs the page off
                // as that fault does (the restore path): twice the wait
                // before its next compression. Without it a page touched
                // once a period was projected compressed and faulted back
                // every period, where a run gives up after two. (A run does
                // not count a restore that an allocation on the page
                // caused; a dry run cannot tell one. The bucket's count of
                // pages that came back is not kept either.) As in a run,
                // not a page that had stayed reclaimed for the window
                // (thrash_window_): obs_tick_ is when it entered shadow.
                const uint32_t tw = pageThrashWindow(i);
                const bool soon = tw == 0 ||
                    nominal_clock_ - obs_tick_[i] <
                        static_cast<uint32_t>(getDeferredReclaimDelay()) + tw;
                if (soon && recompress_count_[i] < 255) recompress_count_[i]++;
            }
        }
        if (why == 1) obs_.freed.fetch_add(1, std::memory_order_relaxed);
    }
    // Phase 1, for a resident page with a stage. `accessed` is what the
    // tracker says of the application for this tick. Not inline: a page of
    // stack that must not be in phase1Range's frame.
    __attribute__((noinline, cold)) void obsPhase1(size_t i, bool accessed, bool written) {
        const uint8_t stg = obs_stage_[i].load(std::memory_order_acquire);
        if (stg == kObsNone) return;
        if (accessed) { obsClear(i, 0, written); return; }
        if (stg != kObsShadow) return;
        if (nominal_clock_ - obs_tick_[i] < static_cast<uint32_t>(getDeferredReclaimDelay())) return;
        // The reclaim phase's compare: a run drops the frame only if the
        // page still matches its blob, free slots zeroed on both sides.
        void* pa = vm_->pageAddress(i);
        alignas(64) unsigned char live[kPageSize];
        if (!pa || !obsReadPage(live, pa, i)) { obsClear(i, 1); return; }
        noteOwnRead(i);
#ifndef SMASH_ABLATION_NO_ZERO_DEFERRED
        zeroFreeSlots(live, i);
#endif
        if (obsHash(live) != obs_hash_[i]) { obsClear(i, 2); return; }
        uint8_t expect = kObsShadow;
        if (!obs_stage_[i].compare_exchange_strong(expect, kObsReclaimed, std::memory_order_acq_rel))
            return;   // freed meanwhile
        const int64_t blob = obs_blob_[i];
        obs_.shadow_pages.fetch_sub(1, std::memory_order_relaxed);
        obs_.shadow_blob.fetch_sub(blob, std::memory_order_relaxed);
        obs_.recl_pages.fetch_add(1, std::memory_order_relaxed);
        obs_.recl_blob.fetch_add(blob, std::memory_order_relaxed);
        obs_.reclaims.fetch_add(1, std::memory_order_relaxed);
        // A reclaimed page faults on a read too. Where the idle bitmap is
        // there, arm it (after the read above, which would have cleared the
        // mark): Phase 1 then reports a read as an access, with no fault.
        // A mark that does not take leaves reads of this page unseen.
        if (!scanTracker() && read_armed_ && haveIdleBit()) (void)armReadIdle(i);
    }

    // What a run writes for each page it compresses or holds in shadow and
    // a dry run never touches: the blob's record, the two ticks of the
    // deferred release and the shadow, and three bytes of flags (upstream
    // #134's count). Measured here, bench_rss at 128 MiB to 1 GiB, metadata
    // RSS of a run less a dry run's: 17 to 19 bytes a page, which with the
    // dry run's own arrays (11 bytes a page, credited below) is 28 to 30.
    // The same comparison leaves 2.0 to 2.5 MiB that do not grow with the
    // heap; they are not charged (cause not established).
    static constexpr int64_t kRunMetaPerPage =
        static_cast<int64_t>(sizeof(CompressedPageInfo) + 2 * sizeof(uint32_t) + 3);

    // The projection before the read hold. A reclaimed page gives its frame
    // back and keeps its blob; a page in shadow holds both, which is what a
    // run pays in between; each of them costs a run its metadata; and the
    // per-page arrays of the dry run itself are RSS a run does not have.
    int64_t obsSavingNoHold() const {
        const int64_t recl = obs_.recl_pages.load(std::memory_order_relaxed);
        const int64_t shadow = obs_.shadow_pages.load(std::memory_order_relaxed);
        return recl * static_cast<int64_t>(kPageSize)
             - obs_.recl_blob.load(std::memory_order_relaxed)
             - obs_.shadow_blob.load(std::memory_order_relaxed)
             - (recl + shadow) * kRunMetaPerPage
             + obs_.obs_meta_bytes;
    }
    // No tracker reports a read page by page: no idle bitmap (the process's
    // own or a daemon's), and no scanning tracker.
    bool obsReadBlind() const {
#ifdef __linux__
        return !scanTracker() && !idled_ && idle_read_ok_ != 1;
#else
        return true;
#endif
    }
    int64_t obsSavingBytes() const {
        return obsSavingNoHold() - (obsReadBlind() ? obs_.read_held_bytes : 0);
    }

    // Reads, where no tracker sees them (Linux; from upstream #134). A page
    // that is read and never written goes cold for a write tracker and is
    // projected reclaimed, while a run keeps it: its read check sees the
    // read, or the page faults back and backs off. bench_kv_store, whose
    // lookups walk hash chains through cold pages, was projected 12.6 points
    // above a run here (upstream: 13.3).
    //
    // The kernel's referenced bits say how MANY of the arena's pages were
    // touched, not which. Every kObsRefSub ticks: sum smaps' Referenced over
    // the arena's mappings, less the pages the dry run read itself since the
    // last clear (a read through /proc/self/mem marks the page too), then
    // clear the bits (clear_refs 1: the young bits of the whole process and
    // nothing else; no data and no protection changes, but the pages look
    // older to the kernel's reclaim). The window's figure is the largest
    // such reading of the last cold floor + 2 ticks, which is how long a
    // page a run compresses has gone untouched: a lower bound of the pages
    // touched in the window (one touched less often than every kObsRefSub
    // ticks may be in no reading's count twice, and the union is not taken).
    static constexpr uint32_t kObsRefSub = 2;
    __attribute__((noinline, cold)) void obsReferencedTick() {
#ifdef __linux__
        if (!cfg_obs_referenced_ || !obsReadBlind() || !vm_ || vm_->contigPages() == 0) return;
        auto& o = obs_;
        if (o.ref_tick != 0 && tick_counter_ - o.ref_tick < kObsRefSub) return;
        const uint64_t own = o.own_reads.load(std::memory_order_relaxed);
        if (o.ref_tick != 0) {
            const uintptr_t lo = reinterpret_cast<uintptr_t>(vm_->base());
            size_t end_page = vm_->rawNextPage();
            if (end_page > vm_->contigPages()) end_page = vm_->contigPages();
            const int64_t r = selfReferencedBytes(lo, lo + end_page * kPageSize);
            if (r >= 0) {
                const int64_t app = r - static_cast<int64_t>(own - o.ref_own_mark) * static_cast<int64_t>(kPageSize);
                const int k = o.ref_ring_n++ % ObserveStats::kRefRing;
                o.ref_ring[k] = app > 0 ? app : 0;
                o.ref_ring_tick[k] = tick_counter_;
                const uint32_t win = static_cast<uint32_t>(getColdTicks()) + 2;
                int64_t best = 0;
                const int n = o.ref_ring_n < ObserveStats::kRefRing ? o.ref_ring_n : ObserveStats::kRefRing;
                for (int q = 0; q < n; ++q)
                    if (tick_counter_ - o.ref_ring_tick[q] < win && o.ref_ring[q] > best) best = o.ref_ring[q];
                o.ref_bytes = best;
            }
        }
        o.ref_own_mark = own;
        const int fd = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/clear_refs",
                                                O_WRONLY | O_CLOEXEC));
        if (fd < 0) { cfg_obs_referenced_ = false; o.ref_bytes = -1; return; }
        const bool ok = syscall(SYS_write, fd, "1", 1) == 1;
        syscall(SYS_close, fd);
        if (!ok) { cfg_obs_referenced_ = false; o.ref_bytes = -1; return; }
        o.ref_tick = tick_counter_ ? tick_counter_ : 1;
#endif
    }

#ifdef __linux__
    // The sum of smaps' "Referenced:" over the mappings that overlap
    // [lo, hi). Raw system calls and a stack buffer; -1 if smaps cannot be
    // read. (Upstream #134's, as it is.)
    __attribute__((noinline, cold)) static int64_t selfReferencedBytes(uintptr_t lo, uintptr_t hi) {
        const int fd = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/smaps", O_RDONLY | O_CLOEXEC));
        if (fd < 0) return -1;
        char buf[16384];
        size_t have = 0;
        bool in = false;
        int64_t total = 0;
        for (;;) {
            const long n = syscall(SYS_read, fd, buf + have, sizeof(buf) - 1 - have);
            if (n <= 0 && have == 0) break;
            if (n > 0) have += static_cast<size_t>(n);
            buf[have] = 0;
            size_t pos = 0;
            for (;;) {
                char* nl = static_cast<char*>(memchr(buf + pos, '\n', have - pos));
                if (!nl) break;
                *nl = 0;
                const char* l = buf + pos;
                pos = static_cast<size_t>(nl - buf) + 1;
                // A mapping's line starts with its range in hex; a field's
                // line with a capital letter.
                if ((l[0] >= '0' && l[0] <= '9') || (l[0] >= 'a' && l[0] <= 'f')) {
                    char* e = nullptr;
                    const uintptr_t s = static_cast<uintptr_t>(strtoull(l, &e, 16));
                    const uintptr_t t = (e && *e == '-') ? static_cast<uintptr_t>(strtoull(e + 1, nullptr, 16)) : 0;
                    // Overlap, not containment: the arena's first mapping
                    // can start below its base, merged with a neighbour.
                    in = s < hi && t > lo;
                } else if (in && strncmp(l, "Referenced:", 11) == 0) {
                    total += static_cast<int64_t>(strtoull(l + 11, nullptr, 10)) * 1024;
                }
            }
            if (pos == 0 && have >= sizeof(buf) - 1) have = 0;  // a line longer than the buffer: drop it
            else { memmove(buf, buf + pos, have - pos); have -= pos; }
            if (n <= 0) break;
        }
        syscall(SYS_close, fd);
        return total;
    }
#endif

    // Coordinator, every tick. The read hold: of the pages the window saw
    // referenced, those that cannot be among the pages still counted as
    // resident must be among the reclaimed ones, and a run would hold them:
    // max(0, referenced - resident and not reclaimed), each at a frame less
    // the average blob and its metadata. Upstream's second hold, for a
    // back-off it assumes whenever it cannot see reads, is not here: it
    // models a bucket that waits twice the floor for good once one of its
    // pages has come back, and a run of this branch holds 2 MiB or less for
    // back-off on the three workloads upstream measured 54 MiB on.
    __attribute__((noinline, cold)) void obsRefreshHold() {
        auto& o = obs_;
        o.read_held_pages = o.read_held_bytes = 0;
        const int64_t recl = o.recl_pages.load(std::memory_order_relaxed);
        if (o.ref_bytes >= 0 && recl > 0 && obsReadBlind()) {
            const int64_t ref_pages = o.ref_bytes / static_cast<int64_t>(kPageSize);
            const int64_t not_recl = static_cast<int64_t>(resident_pages_last_) - recl;
            int64_t x = ref_pages - (not_recl > 0 ? not_recl : 0);
            if (x > recl) x = recl;
            if (x > 0) {
                const int64_t avg_blob = o.recl_blob.load(std::memory_order_relaxed) / recl;
                o.read_held_pages = x;
                o.read_held_bytes = x * (static_cast<int64_t>(kPageSize) - avg_blob - kRunMetaPerPage);
            }
        }
        // The dry run's own arrays, as far as the heap has been committed
        // (they are untouched past that). A pagemap entry per page of them,
        // so only when a snapshot has written to them since the last look,
        // and then every other tick at most.
        const uint64_t snaps = o.snapshots.load(std::memory_order_relaxed);
        if (snaps != o.meta_snaps && (o.meta_tick == 0 || tick_counter_ - o.meta_tick >= 2)) {
            o.meta_snaps = snaps;
            o.meta_tick = tick_counter_ ? tick_counter_ : 1;
            const size_t n = vm_ ? vm_->committedPages() : 0;
            vm::ResidentScan rs;
            o.obs_meta_bytes = static_cast<int64_t>(
                rs.residentBytes(obs_stage_, n * sizeof(obs_stage_[0])) +
                rs.residentBytes(obs_blob_, n * sizeof(obs_blob_[0])) +
                rs.residentBytes(obs_hash_, n * sizeof(obs_hash_[0])) +
                rs.residentBytes(obs_tick_, n * sizeof(obs_tick_[0])));
        }
    }
    static uint64_t obsElapsedSec() {
        const uint64_t t0 = rstats::g.start_ns.load(std::memory_order_relaxed);
        const uint64_t now = rstats::monoNs();
        return t0 && now > t0 ? (now - t0) / 1000000000ull : 0;
    }
    // Coordinator, end of every tick.
    __attribute__((noinline, cold)) void observeTickSample() {
        if (!obs_stage_) return;
        auto& o = obs_;
        obsReferencedTick();
        obsRefreshHold();
        const uint64_t rss = residentKb();
        const int64_t sav_b = obsSavingBytes();
        const uint64_t sav = sav_b > 0 ? static_cast<uint64_t>(sav_b) / 1024 : 0;
        const uint64_t proj = rss > sav ? rss - sav : 0;
        o.rss_kb = rss;
        if (rss > o.peak_rss_kb) o.peak_rss_kb = rss;
        if (sav > o.max_saving_kb) o.max_saving_kb = sav;
        if (proj < o.min_proj_rss_kb) o.min_proj_rss_kb = proj;
        o.sum_rss_kb += rss;
        o.sum_proj_kb += proj;
        ++o.ticks;
        const uint64_t el = obsElapsedSec();
        if (cfg_observe_interval_ > 0 &&
            el >= o.last_report_sec + static_cast<uint64_t>(cfg_observe_interval_)) {
            o.last_report_sec = el;
            observeReport(false);
        }
    }
    // Tenths of a percent, clamped to [-1000, 1000].
    static long obsPct10(long double num, long double den) {
        if (den <= 0) return 0;
        long double v = num * 1000.0L / den;
        if (v > 1000) v = 1000;
        if (v < -1000) v = -1000;
        return static_cast<long>(v + (v >= 0 ? 0.5L : -0.5L));
    }
    const char* obsReadTrackName() const {
#ifdef __linux__
        if (write_tracker_ == WriteTracker::kIdle) return "idle";
        if (write_tracker_ == WriteTracker::kYt) return "yt";
        if (idled_) return "smash-idled";
        if (idle_read_ok_ == 1) return "page_idle";
#endif
        return "none";
    }

    // One line on stderr and, with SMASH_OBSERVE_REPORT=path, a JSON file
    // written again at every report (temp file and rename, so a reader
    // never sees half of one, and a killed process leaves its last). No
    // allocation. The keys are upstream's; the tracker names are the exit
    // report's.
    __attribute__((noinline, cold)) void observeReport(bool final) {
        if (!obs_stage_) return;
        auto& o = obs_;
        const uint64_t rss_kb = final || o.ticks == 0 ? residentKb() : o.rss_kb;
        uint64_t peak_kb = peakRssKb();
        if (o.peak_rss_kb > peak_kb) peak_kb = o.peak_rss_kb;
        const uint64_t managed_b = static_cast<uint64_t>(snapshotPages().managed) * kPageSize;
        const int64_t sav_b = obsSavingBytes();
        const int64_t sav_nh = obsSavingNoHold();
        const int64_t read_held = obsReadBlind() ? o.read_held_bytes : 0;
        const int64_t run_meta = (o.recl_pages.load(std::memory_order_relaxed) +
                                  o.shadow_pages.load(std::memory_order_relaxed)) * kRunMetaPerPage;
        const uint64_t rss_b = rss_kb * 1024;
        const int64_t proj_b = static_cast<int64_t>(rss_b) - (sav_b > 0 ? sav_b : 0);
        const uint64_t n = o.ticks ? o.ticks : 1;
        const long double avg_rss = o.ticks ? o.sum_rss_kb * 1024.0L / n : static_cast<long double>(rss_b);
        const long double avg_proj = o.ticks ? o.sum_proj_kb * 1024.0L / n : static_cast<long double>(proj_b);
        const uint64_t reclaims = o.reclaims.load(std::memory_order_relaxed);
        const uint64_t rw = o.refault_w.load(std::memory_order_relaxed);
        const uint64_t rr = o.refault_r.load(std::memory_order_relaxed);
        const uint64_t minp = o.min_proj_rss_kb == UINT64_MAX ? rss_kb : o.min_proj_rss_kb;
        const long red = obsPct10(static_cast<long double>(sav_b > 0 ? sav_b : 0), rss_b);
        const long avg_red = obsPct10(avg_rss - avg_proj, avg_rss);
        const long peak_red = obsPct10(static_cast<long double>(peak_kb) - minp, peak_kb);
        const long rf = obsPct10(rw + rr, reclaims);
        const char* wt = writeTrackerName(write_tracker_);
        const char* rt = obsReadTrackName();
        const char* md = isLargeOnlyMode() ? "large_only" : "full";
        uint64_t h[kObsHistBins];
        for (int k = 0; k < kObsHistBins; ++k) h[k] = o.hist[k].load(std::memory_order_relaxed);
        const int64_t recl_pg = o.recl_pages.load(std::memory_order_relaxed);
        const int64_t shad_pg = o.shadow_pages.load(std::memory_order_relaxed);
        const int64_t blob_b = o.recl_blob.load(std::memory_order_relaxed) +
                               o.shadow_blob.load(std::memory_order_relaxed);
        const auto MiB = [](long double b) { return static_cast<long>(b / (1024.0L * 1024.0L) + (b >= 0 ? 0.5L : -0.5L)); };
        const auto sgn = [](long v) { return v < 0 ? "-" : ""; };
        const auto ab = [](long v) { return v < 0 ? -v : v; };
        using ull = unsigned long long;

        char buf[896];
        const int len = smash::safe_snprintf(buf, sizeof(buf),
            "[smash observe] %s pid=%d t=%llus mode=%s write_track=%s read_track=%s"
            " rss=%ldMiB peak_rss=%ldMiB managed=%ldMiB would_compress=%ldMiB blob=%ldMiB"
            " projected_saving=%ldMiB projected_rss=%ldMiB reduction=%s%ld.%ld%% read_held=%ldMiB"
            " avg_reduction=%s%ld.%ld%% peak_relative=%s%ld.%ld%% refaults=%llu(w=%llu,r=%llu)"
            " refault_rate=%ld.%ld%% discards=%llu rejected=%llu"
            " hist[rej,<2,2-4,4-8,8-16,16+,zero]=%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
            final ? "final" : "interval", static_cast<int>(getpid()), static_cast<ull>(obsElapsedSec()),
            md, wt, rt,
            MiB(rss_b), MiB(peak_kb * 1024.0L), MiB(static_cast<long double>(managed_b)),
            MiB(recl_pg * static_cast<long double>(kPageSize)), MiB(static_cast<long double>(blob_b)),
            MiB(static_cast<long double>(sav_b)), MiB(static_cast<long double>(proj_b)),
            sgn(red), ab(red) / 10, ab(red) % 10, MiB(static_cast<long double>(read_held)),
            sgn(avg_red), ab(avg_red) / 10, ab(avg_red) % 10,
            sgn(peak_red), ab(peak_red) / 10, ab(peak_red) % 10,
            static_cast<ull>(rw + rr), static_cast<ull>(rw), static_cast<ull>(rr), rf / 10, rf % 10,
            static_cast<ull>(o.discards.load(std::memory_order_relaxed)),
            static_cast<ull>(o.rejected.load(std::memory_order_relaxed)),
            (ull)h[0], (ull)h[1], (ull)h[2], (ull)h[3], (ull)h[4], (ull)h[5], (ull)h[6]);
        if (len > 0) writeAll(2, buf, static_cast<size_t>(len) < sizeof(buf) ? static_cast<size_t>(len) : sizeof(buf) - 1);

        if (!cfg_observe_report_ || !cfg_observe_report_[0]) return;
        // A snapshot sink (util/log_sink.h): the first process to write a
        // path without "%p" owns it; a fork child, and since upstream #145
        // any other process with the same setting, writes <path>.<pid>.
        char path[512], tmp[540];
        if (!logsink::snapshotPath(cfg_observe_report_, obs_claim_, path, sizeof(path))) return;
        const int tl = smash::safe_snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, static_cast<int>(getpid()));
        if (tl <= 0 || static_cast<size_t>(tl) >= sizeof(tmp)) return;
        char js[2560];
        const int jl = smash::safe_snprintf(js, sizeof(js),
            "{\"pid\": %d, \"final\": %s, \"elapsed_s\": %llu, \"ticks\": %llu,"
            " \"mode\": \"%s\", \"write_tracking\": \"%s\", \"read_tracking\": \"%s\",\n"
            " \"rss_bytes\": %llu, \"peak_rss_bytes\": %llu, \"managed_bytes\": %llu,\n"
            " \"would_compress_bytes\": %lld, \"shadow_bytes\": %lld, \"blob_bytes\": %lld,\n"
            " \"projected_saving_bytes\": %lld, \"projected_rss_bytes\": %lld,"
            " \"projected_reduction_pct\": %s%ld.%ld,\n"
            " \"avg_rss_bytes\": %llu, \"avg_projected_rss_bytes\": %llu, \"avg_projected_reduction_pct\": %s%ld.%ld,\n"
            " \"max_projected_saving_bytes\": %llu, \"min_projected_rss_bytes\": %llu,"
            " \"peak_relative_reduction_pct\": %s%ld.%ld,\n"
            " \"snapshots\": %llu, \"rejected\": %llu, \"zero_pages\": %llu, \"shadow_discards\": %llu,"
            " \"reclaims\": %llu, \"refaults_write\": %llu, \"refaults_read\": %llu,"
            " \"refault_rate_pct\": %ld.%ld, \"freed_while_compressed\": %llu,\n"
            " \"projected_saving_no_backoff_bytes\": %lld, \"read_held_bytes\": %lld,"
            " \"referenced_bytes\": %lld, \"observe_metadata_bytes\": %lld, \"run_metadata_bytes\": %lld,\n"
            " \"ratio_hist\": {\"rejected\": %llu, \"lt2x\": %llu, \"2_4x\": %llu, \"4_8x\": %llu,"
            " \"8_16x\": %llu, \"ge16x\": %llu, \"zero\": %llu}}\n",
            static_cast<int>(getpid()), final ? "true" : "false",
            static_cast<ull>(obsElapsedSec()), static_cast<ull>(o.ticks), md, wt, rt,
            (ull)rss_b, (ull)(peak_kb * 1024), (ull)managed_b,
            (long long)(recl_pg * static_cast<int64_t>(kPageSize)),
            (long long)(shad_pg * static_cast<int64_t>(kPageSize)), (long long)blob_b,
            (long long)sav_b, (long long)proj_b, sgn(red), ab(red) / 10, ab(red) % 10,
            (ull)avg_rss, (ull)avg_proj, sgn(avg_red), ab(avg_red) / 10, ab(avg_red) % 10,
            (ull)(o.max_saving_kb * 1024), (ull)(minp * 1024),
            sgn(peak_red), ab(peak_red) / 10, ab(peak_red) % 10,
            (ull)o.snapshots.load(std::memory_order_relaxed),
            (ull)o.rejected.load(std::memory_order_relaxed),
            (ull)o.zero.load(std::memory_order_relaxed),
            (ull)o.discards.load(std::memory_order_relaxed),
            (ull)reclaims, (ull)rw, (ull)rr, rf / 10, rf % 10,
            (ull)o.freed.load(std::memory_order_relaxed),
            (long long)sav_nh, (long long)read_held, (long long)(obsReadBlind() ? o.ref_bytes : -1),
            (long long)o.obs_meta_bytes, (long long)run_meta,
            (ull)h[0], (ull)h[1], (ull)h[2], (ull)h[3], (ull)h[4], (ull)h[5], (ull)h[6]);
        if (jl <= 0 || static_cast<size_t>(jl) >= sizeof(js)) return;
        const int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0) return;
        // A report that could not be written whole (a full disk, a file
        // size limit) must not replace the last good one (upstream #123).
        const bool ok = writeAll(fd, js, static_cast<size_t>(jl));
        close(fd);
        if (!ok || rename(tmp, path) != 0) unlink(tmp);
    }

    // ── Kill switch, watchdog, refault budget (from upstream #120; safety.h) ──
    // Disabled means: no phase runs, and the first disabled ticks give every
    // page back as plain memory (makeInert): compressed pages are restored in
    // place, shadow blobs dropped, watched pages unprotected. After that
    // smash causes no fault. The allocator keeps running, and so does its
    // own housekeeping (the pre-tick callback). All of it happens on the
    // coordinator, inside the in_tick_ / paused_ handshake a tick has with
    // fork(), one page under its lock at a time.
    //
    // This branch's version reads the counters the stats line keeps
    // (pc_.f_*) where upstream counts every fault a second time, takes the
    // fault's duration from the FaultTimer that is there already, and walks
    // the live bitmap where upstream walks every committed page. A restore
    // by the switch is not an access: it leaves the page's and its bucket's
    // thrash history alone (the fault handler's restore counts a fault back).
public:
    struct SafetyStatus {
        bool disabled = false, inert = false;
        uint64_t compressed = 0;      // COMPRESSED + COMPRESSED_SHADOW pages now
        uint64_t reclaimed = 0;       // of which COMPRESSED (frame dropped)
        uint64_t faults = 0;          // faults the handler served
        uint64_t decomp_faults = 0;   // of which restored a compressed page
        uint64_t decomp_failures = 0; // restores whose decompression came up short
        uint64_t trips = 0;           // watchdog trips
        uint32_t cold_floor = 0;      // cold floor in force now
        uint32_t slo_mult_x256 = 256; // refault budget's multiplier
        uint64_t fault_rate = 0;      // restores of compressed pages per second, last tick
        uint64_t p99_us = 0;          // fault service p99 (us), last tick (0 = not kept)
        const char* reason = "";      // why it was last disabled
    };
    uint64_t faultsServed() const {
        return pc_.f_monitor.load(std::memory_order_relaxed) +
               pc_.f_shadow.load(std::memory_order_relaxed) +
               pc_.f_compressed.load(std::memory_order_relaxed) +
               pc_.f_active.load(std::memory_order_relaxed);
    }
    SafetyStatus safetyStatus() const {
        SafetyStatus s;
        s.disabled = ks_disabled_.load(std::memory_order_acquire);
        s.inert = ks_inert_.load(std::memory_order_acquire);
        const PageSnapshot ps = snapshotPages();
        s.compressed = ps.compressed + ps.shadow;
        s.reclaimed = ps.compressed;
        s.faults = faultsServed();
        s.decomp_faults = pc_.f_compressed.load(std::memory_order_relaxed);
        s.decomp_failures = pc_.f_decomp_fail.load(std::memory_order_relaxed);
        s.trips = ks_trips_.load(std::memory_order_relaxed);
        s.cold_floor = coldFloorLive();
        s.slo_mult_x256 = health_.multX256();
        s.fault_rate = h_last_rate_.load(std::memory_order_relaxed);
        s.p99_us = h_last_p99_.load(std::memory_order_relaxed);
        s.reason = ks_reason_;
        return s;
    }
    bool killSwitchDisabled() const { return ks_disabled_.load(std::memory_order_acquire); }
    bool killSwitchInert() const { return ks_inert_.load(std::memory_order_acquire); }
    bool coordinatorRunning() const { return running_.load(std::memory_order_acquire); }
    // With no coordinator (before start(), SMASH_NO_COMPRESSOR) nothing is
    // compressed, so the switch is off and inert at once, and a later
    // start() begins disabled. Not in a fork child that has no coordinator
    // yet but may have inherited compressed pages.
    void disableBeforeStart(int reason) {
        if (running_.load(std::memory_order_acquire)) return;
        if (g_any_page_compressed.load(std::memory_order_relaxed)) return;
        if (!ks_disabled_.exchange(true)) setSafetyReason(reason, nullptr);
        ks_logged_inert_ = true;   // nothing to drain: no line about it
        ks_inert_.store(true, std::memory_order_release);
    }
    void enableBeforeStart() {
        if (running_.load(std::memory_order_acquire)) return;
        ks_disabled_.store(false, std::memory_order_release);
        ks_inert_.store(false, std::memory_order_release);
    }
    // The cold floor after SMASH_ADAPTIVE_COLD and the refault budget. A
    // page's idle count is one byte and 255 means "never": 254 at most.
    uint32_t coldFloorLive() const {
        const uint32_t f = safety::HealthMonitor::scaleFloor(
            effectiveColdFloor(ROIConfig::instance().cold_ticks_floor), health_.multX256());
        return f > 254 ? 254 : f;
    }

private:
    std::atomic<bool> ks_disabled_{false};
    std::atomic<bool> ks_inert_{false};
    std::atomic<uint64_t> ks_trips_{0};
    char ks_reason_[128] = "";
    uint64_t ks_disable_ns_ = 0;     // when this disable began
    uint64_t ks_drained_ = 0;        // pages this disable gave back
    bool ks_logged_inert_ = false;
    // Passes of this disable's drain that left pages behind. The first ones
    // are retried every 10 ms; a drain that stays stuck (the VMA cap) goes
    // on at the tick's pace, not in a loop.
    uint32_t ks_stuck_passes_ = 0;
    static constexpr uint32_t kDrainFastPasses = 100;
    // Coordinator's sleep: woken before the interval is over (a request, or
    // a drain that left pages behind). Such a tick does only the switch.
    bool ks_early_ = false;
    std::atomic<uint64_t> h_last_rate_{0}, h_last_p99_{0};
    uint64_t h_prev_decomp_ = 0, h_prev_ns_ = 0;
    safety::LatencyHist h_lat_;
    safety::HealthMonitor health_;
    bool cfg_fault_timing_ = false;   // keep h_lat_ (SMASH_WATCHDOG_P99_US)
    bool cfg_health_on_ = false;      // a watchdog limit or the budget is set
    bool cfg_slo_on_ = false;         // SMASH_MAX_FAULT_RATE
    // ── SMASH_CGROUP: a container's memory limit (from upstream #121) ───────
    // cgroupInit() finds the process's cgroup v2 chain and whether a level
    // of it has a limit; if none has, nothing below ever runs. cgroupTick()
    // samples the chain once a tick (util/cgroup_monitor.h: raw system
    // calls, stack buffers), decides (cgroup::decide) and acts: Phase 2
    // leaves pages the kernel has swapped out alone (cg_skip_nonresident_),
    // and the blob stores' resident pages are kept young, with swapped-out
    // ones asked back while there is room (CompressStore::keepWarm).
    // Upstream's two opt-ins that it measured as worse (a lower cold floor
    // under pressure, blobs to the spill store at the critical level) are
    // not here. Not run while the kill switch is off: there are no blobs to
    // keep, and nothing is compressed.
    cgroup::Monitor cg_mon_;
    bool cg_active_ = false;
    cgroup::Sample cg_last_{};
    cgroup::Pressure cg_level_ = cgroup::Pressure::kNone;
    uint32_t cg_hold_ = 0;
    cgroup::PolicyParams cg_params_{};       // SMASH_CGROUP_HEADROOM_PCT, _PSI_PCT
    std::atomic<bool> cg_skip_nonresident_{false};
    std::atomic<int> cg_level_pub_{-1};      // for the stats line and the test hook; -1 = off
    std::atomic<int64_t> cg_headroom_pub_{0};
    std::atomic<uint64_t> cg_skipped_nonresident_{0};
    std::atomic<uint64_t> cg_pressure_ticks_{0};
    std::atomic<uint64_t> cg_warm_pages_{0};
    std::atomic<uint64_t> cg_swapin_pages_{0};
    int cfg_cgroup_ = -1;                    // SMASH_CGROUP: -1 on when capped, 0 off, 1 on and say so
    const char* cfg_cgroup_root_ = nullptr;  // SMASH_CGROUP_ROOT: the cgroup's directory (tests)
    // SMASH_CGROUP_WARM_MS=N: at a pressure level, the stores are kept warm
    // every N ms between ticks too (from upstream #135; maybeSubTickWarm).
    // Off unless set: upstream's default is 20. A level is the steady state
    // of a container whose page cache fills its limit, and there this costs
    // up to a tenth of a CPU for as long as the process runs, whether or not
    // the container has swap for a store page to go to.
    uint32_t cfg_cgroup_warm_ms_ = 0;
    bool cg_warm_between_ = false;           // this tick's decision
    uint64_t cg_warm_next_ns_ = 0;           // no pass between ticks before this
    std::atomic<uint64_t> cg_warm_sub_passes_{0};
    bool cfg_cgroup_warm_ = true;            // SMASH_CGROUP_WARM=0
    bool cfg_cgroup_swapin_ = true;          // SMASH_CGROUP_SWAPIN=0

    void cgroupInit() {
        const char* v = std::getenv("SMASH_CGROUP");
        cfg_cgroup_ = !v || !*v ? -1 : (v[0] == '0' ? 0 : 1);
        cfg_cgroup_root_ = bootstrapEnv("SMASH_CGROUP_ROOT");
        v = std::getenv("SMASH_CGROUP_SKIP_SWAPPED");
        // 0 never / 1 at a pressure level / 2 whenever a limit is found.
        if (v && v[0] >= '0' && v[0] <= '2' && !v[1])
            cg_params_.skip_swapped = static_cast<uint8_t>(v[0] - '0');
        v = std::getenv("SMASH_CGROUP_WARM_MS");
        if (v && *v) cfg_cgroup_warm_ms_ = std::atoi(v) > 0 ? static_cast<uint32_t>(std::atoi(v)) : 0;
        v = std::getenv("SMASH_CGROUP_WARM");
        cfg_cgroup_warm_ = !(v && v[0] == '0');
        v = std::getenv("SMASH_CGROUP_SWAPIN");
        cfg_cgroup_swapin_ = !(v && v[0] == '0');
        v = std::getenv("SMASH_CGROUP_HEADROOM_PCT");
        if (v && std::atoi(v) > 0 && std::atoi(v) < 100) {
            cg_params_.elevated_pct = static_cast<uint32_t>(std::atoi(v));
            cg_params_.critical_pct = cg_params_.elevated_pct * 3 / 10;
        }
        v = std::getenv("SMASH_CGROUP_PSI_PCT");
        if (v && std::atoi(v) > 0) cg_params_.psi_critical_x100 = static_cast<uint32_t>(std::atoi(v)) * 100;

        cg_active_ = cfg_cgroup_ != 0 && cg_mon_.init(cfg_cgroup_root_);
        cg_level_ = cgroup::Pressure::kNone;
        cg_hold_ = 0;
        cg_warm_between_ = false;
        cg_warm_next_ns_ = 0;
        cg_skip_nonresident_.store(false, std::memory_order_relaxed);
        cg_level_pub_.store(cg_active_ ? 0 : -1, std::memory_order_relaxed);
        if (cfg_cgroup_ == 1) {
            const cgroup::Sample s = cg_active_ ? cg_mon_.sample() : cgroup::Sample{};
            char b[cgroup::kPathMax + 160];
            const int n = smash::safe_snprintf(b, sizeof(b),
                "[smash] cgroup: %s dir=%s limit=%lld current=%lld depth=%d\n",
                cg_active_ ? "memory limit found, policy on" : "no memory limit found, policy off",
                cg_mon_.leafDir(), (long long)s.limit, (long long)s.current, s.binding_depth);
            if (n > 0) (void)!write(2, b, static_cast<size_t>(n) < sizeof(b) ? static_cast<size_t>(n) : sizeof(b) - 1);
        }
    }

    // Coordinator, at the top of a tick, before any phase.
    void cgroupTick() {
        cg_last_ = cg_mon_.sample();
        cgroup::Decision d = cgroup::decide(cg_last_, cg_params_, cg_level_, &cg_hold_, coldFloor(), 1);
        cg_level_ = d.level;
        cg_level_pub_.store(static_cast<int>(d.level), std::memory_order_relaxed);
        cg_headroom_pub_.store(cg_last_.headroom, std::memory_order_relaxed);
        cg_skip_nonresident_.store(d.skip_nonresident, std::memory_order_relaxed);
        if (d.level != cgroup::Pressure::kNone) cg_pressure_ticks_.fetch_add(1, std::memory_order_relaxed);
        cg_warm_between_ = d.warm_between_ticks && cfg_cgroup_warm_;
        if (!d.keep_warm || !cfg_cgroup_warm_) return;
        // Room above half the warm threshold may be spent on reading back
        // store pages the kernel swapped out earlier: half of it, so that
        // the reading cannot itself put the cgroup under pressure.
        size_t budget = 0;
        if (cfg_cgroup_swapin_ && d.level == cgroup::Pressure::kNone) {
            const int64_t warm_at = cg_last_.limit / 100 * static_cast<int64_t>(cg_params_.warm_pct);
            const int64_t spare = cg_last_.headroom - warm_at / 2;
            if (spare > 0) budget = static_cast<size_t>(spare / 2) / kPageSize;
        }
        size_t asked = 0;
        cg_warm_pages_.fetch_add(warmStores(budget, &asked), std::memory_order_relaxed);
        cg_swapin_pages_.fetch_add(asked, std::memory_order_relaxed);
    }

    // keepWarm over every store: the shared one and each node's. Returns the
    // pages read; *asked: the store pages asked back, of at most `budget`.
    size_t warmStores(size_t budget, size_t* asked) {
        size_t warm = 0;
        *asked = 0;
        auto one = [&](CompressStore* st) {
            if (!st) return;
            size_t a = 0;
            warm += st->keepWarm(budget > *asked ? budget - *asked : 0, &a);
            *asked += a;
        };
        one(store_);
#if defined(__linux__)
        for (uint32_t n = 0; n < vm::kMaxNumaNodes; ++n)
            if (NodeGroup* g = __atomic_load_n(&node_groups_[n], __ATOMIC_ACQUIRE)) one(g->store);
#endif
        return warm;
    }

    // SMASH_CGROUP_WARM_MS=N (from upstream #135): at a pressure level the
    // stores' resident pages are read every N ms between ticks as well. A
    // cgroup at its limit has its reclaimer go round the whole LRU in well
    // under a second, so the young bit a tick sets is gone long before the
    // next one. Called from the coordinator's sleep; resident pages only,
    // nothing is asked back (that is the tick's, within its budget), and
    // like everything of the policy nothing while the switch is off.
    //
    // This branch's: a pass is followed by a pause of nine times what it
    // took, so the coordinator spends at most a tenth of its time here
    // whatever the stores' size (a pass is a mincore and a read per store
    // page), and every store is covered, the nodes' too.
    void maybeSubTickWarm() {
        if (!cg_warm_between_ || cfg_cgroup_warm_ms_ == 0) [[likely]] return;
        if (!cg_active_ || ks_disabled_.load(std::memory_order_relaxed)) return;
        if (paused_.load(std::memory_order_relaxed)) return;
        const uint64_t t0 = monoNs();
        if (t0 < cg_warm_next_ns_) return;
        size_t asked = 0;
        cg_warm_pages_.fetch_add(warmStores(0, &asked), std::memory_order_relaxed);
        cg_warm_sub_passes_.fetch_add(1, std::memory_order_relaxed);
        const uint64_t t1 = monoNs();
        const uint64_t period = static_cast<uint64_t>(cfg_cgroup_warm_ms_) * 1000000ull;
        const uint64_t pause = (t1 - t0) * 9;
        cg_warm_next_ns_ = t0 + period > t1 + pause ? t0 + period : t1 + pause;
    }

    // Is page i in memory? mincore over a kResChunk-page window of the
    // arena, kept per worker for the tick: one call per window (512 pages:
    // skipping whenever a limit is found asks about every absent page every
    // tick, and at 64 pages a window the calls for a block never written
    // cost 6.5 ms a tick per GiB, 2.4 now). A page
    // outside the arena is asked for alone. A mincore that fails says
    // "resident": only a page the kernel has said is out is skipped.
    bool pageResident([[maybe_unused]] size_t i, [[maybe_unused]] CompressWorker& worker) {
#if defined(__linux__)
        const size_t contig = vm_->contigPages();
        if (i >= contig) {
            unsigned char v = 1;
            void* a = vm_->pageAddress(i);
            if (!a || mincore(a, kPageSize, &v) != 0) return true;
            return (v & 1) != 0;
        }
        const size_t base = i - (i % kResChunk);
        if (worker.res_tick != tick_counter_ || worker.res_base != base) {
            const size_t n = contig - base < kResChunk ? contig - base : kResChunk;
            if (mincore(vm_->pageAddress(base), n * kPageSize, worker.res_vec) != 0)
                std::memset(worker.res_vec, 1, sizeof(worker.res_vec));
            worker.res_base = base;
            worker.res_tick = tick_counter_;
        }
        return (worker.res_vec[i - base] & 1) != 0;
#else
        return true;
#endif
    }

public:
    // Test hook (smash_cgroup_info) and the stats line.
    struct CgroupInfo {
        int level = -1;                 // -1 policy off, else cgroup::Pressure
        int64_t headroom = 0;           // bytes, as of the last tick
        uint64_t pressure_ticks = 0, skipped = 0, warm_pages = 0, readback_pages = 0;
        uint64_t warm_sub_passes = 0;   // keep-warm passes between ticks (SMASH_CGROUP_WARM_MS)
    };
    CgroupInfo cgroupInfo() const {
        CgroupInfo c;
        c.level = cg_level_pub_.load(std::memory_order_relaxed);
        c.headroom = cg_headroom_pub_.load(std::memory_order_relaxed);
        c.pressure_ticks = cg_pressure_ticks_.load(std::memory_order_relaxed);
        c.skipped = cg_skipped_nonresident_.load(std::memory_order_relaxed);
        c.warm_pages = cg_warm_pages_.load(std::memory_order_relaxed);
        c.readback_pages = cg_swapin_pages_.load(std::memory_order_relaxed);
        c.warm_sub_passes = cg_warm_sub_passes_.load(std::memory_order_relaxed);
        return c;
    }
private:

    int cfg_disable_signal_ = 0;      // SMASH_DISABLE_SIGNAL
    int cfg_enable_signal_ = 0;       // SMASH_ENABLE_SIGNAL
    bool cfg_start_disabled_ = false; // SMASH_START_DISABLED
    bool cfg_test_decomp_short_ = false;  // SMASH_TEST_DECOMP_SHORT (noteDecompressed)
    const char* cfg_control_file_ = nullptr;  // SMASH_CONTROL_FILE
    char ctl_last_[16] = "";          // the control file's word last acted on
    bool ctl_seen_ = false;

    void readSafetyConfig() {
        const char* v;
        safety::HealthConfig hc;
        if ((v = std::getenv("SMASH_WATCHDOG_FAULT_RATE"))) hc.wd_fault_rate = std::strtoull(v, nullptr, 10);
        if ((v = std::getenv("SMASH_WATCHDOG_P99_US"))) hc.wd_p99_us = std::strtoull(v, nullptr, 10);
        if ((v = std::getenv("SMASH_WATCHDOG_DECOMP_FAIL"))) hc.wd_decomp_fail = std::strtoull(v, nullptr, 10);
        if ((v = std::getenv("SMASH_WATCHDOG_WINDOW"))) {
            const long w = std::atol(v);
            hc.wd_window = static_cast<uint32_t>(w < 1 ? 1 : w > 120 ? 120 : w);
        }
        if ((v = std::getenv("SMASH_WATCHDOG_MIN_SAMPLES"))) hc.wd_min_samples = std::strtoull(v, nullptr, 10);
        if ((v = std::getenv("SMASH_MAX_FAULT_RATE"))) hc.max_fault_rate = std::strtoull(v, nullptr, 10);
        health_.configure(hc);
        cfg_fault_timing_ = hc.timingOn();
        cfg_slo_on_ = hc.max_fault_rate != 0;
        cfg_health_on_ = hc.watchdogOn() || cfg_slo_on_;
        // A signal that is refused is refused aloud: whoever named it
        // counts on it in an emergency. (Once per process and its fork
        // children, which come through here again.)
        static bool warned = false;
        auto refuse = [&](const char* var, const char* why) {
            if (warned) return;
            const char* val = std::getenv(var);
            char buf[256];
            const int n = smash::safe_snprintf(buf, sizeof(buf), "[smash WARN] %s=%s ignored: %s\n",
                                               var, val ? val : "", why);
            if (n > 0) (void)!write(2, buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1));
        };
        auto signalOf = [&](const char* var) {
            const char* val = std::getenv(var);
            const int sig = safety::parseSignal(val);
            if (val && *val && !sig)
                refuse(var, "not a signal smash takes (SIGUSR1, SIGUSR2, SIGHUP, SIGWINCH, "
                            "SIGRTMIN+n, SIGRTMAX-n or a number; never a fault signal, KILL or STOP)");
            return sig;
        };
        cfg_disable_signal_ = signalOf("SMASH_DISABLE_SIGNAL");
        cfg_enable_signal_ = signalOf("SMASH_ENABLE_SIGNAL");
        // One signal does one thing: never the stats signal, never both.
        if (statsSignalEnabled()) {
            if (cfg_disable_signal_ == SIGUSR2) {
                cfg_disable_signal_ = 0;
                refuse("SMASH_DISABLE_SIGNAL", "SIGUSR2 is the stats signal (SMASH_STATS_SIGNAL=1)");
            }
            if (cfg_enable_signal_ == SIGUSR2) {
                cfg_enable_signal_ = 0;
                refuse("SMASH_ENABLE_SIGNAL", "SIGUSR2 is the stats signal (SMASH_STATS_SIGNAL=1)");
            }
        }
        if (cfg_enable_signal_ && cfg_enable_signal_ == cfg_disable_signal_) {
            cfg_enable_signal_ = 0;
            refuse("SMASH_ENABLE_SIGNAL", "it is SMASH_DISABLE_SIGNAL's signal, which switches off only");
        }
        warned = true;
        v = std::getenv("SMASH_START_DISABLED");
        cfg_start_disabled_ = v && v[0] == '1';
        v = std::getenv("SMASH_TEST_DECOMP_SHORT");
        cfg_test_decomp_short_ = v && v[0] == '1';
        cfg_control_file_ = bootstrapEnv("SMASH_CONTROL_FILE");
    }

    static void ksDisableSignalHandler(int) { safety::post(safety::kDisable, safety::kReasonSignal); }
    static void ksEnableSignalHandler(int) { safety::post(safety::kEnable, safety::kReasonSignal); }
    // Installed at start() and claimed again each tick, like the stats
    // signal. No signal is taken unless its variable names one.
    void claimKillSwitchSignals() {
        auto claim = [](int sig, void (*h)(int)) {
            if (!sig) return;
            struct sigaction cur{};
            sigaction(sig, nullptr, &cur);
            if (cur.sa_handler == h) return;
            struct sigaction sa{};
            sa.sa_handler = h;
            sa.sa_flags = SA_RESTART;
            sigemptyset(&sa.sa_mask);
            sigaction(sig, &sa, nullptr);
        };
        claim(cfg_disable_signal_, &CompressorThread::ksDisableSignalHandler);
        claim(cfg_enable_signal_, &CompressorThread::ksEnableSignalHandler);
    }

    void setSafetyReason(int reason, const char* detail) {
        int n = smash::safe_snprintf(ks_reason_, sizeof(ks_reason_), "%s%s%s",
                                     safety::reasonName(reason), detail ? ": " : "",
                                     detail ? detail : "");
        if (n < 0) ks_reason_[0] = 0;
    }
    static void safetyLog(const char* line) {
        char ts[32] = {};
        vm::formatTimestamp(ts, sizeof(ts));
        char buf[256];
        int n = smash::safe_snprintf(buf, sizeof(buf), "[smash] [%s] pid=%d %s\n", ts,
                                     (int)getpid(), line);
        if (n > 0) (void)!write(2, buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1));
    }

    // SMASH_CONTROL_FILE: its first word, acted on when it changes. A file
    // left saying "enable" therefore cannot undo a watchdog trip; write
    // something else and then the word again to assert it once more.
    void pollControlFile() {
        if (!cfg_control_file_) return;
        int fd = open(cfg_control_file_, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return;
        char buf[32];
        ssize_t r = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (r < 0) return;
        buf[r] = 0;
        char word[16];
        size_t k = 0;
        const char* p = buf;
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') ++p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r' && k + 1 < sizeof(word))
            word[k++] = *p++;
        word[k] = 0;
        if (ctl_seen_ && std::strcmp(word, ctl_last_) == 0) return;
        ctl_seen_ = true;
        std::memcpy(ctl_last_, word, k + 1);
        if (!std::strcmp(word, "disable") || !std::strcmp(word, "off") || !std::strcmp(word, "0"))
            safety::post(safety::kDisable, safety::kReasonFile);
        else if (!std::strcmp(word, "enable") || !std::strcmp(word, "on") || !std::strcmp(word, "1"))
            safety::post(safety::kEnable, safety::kReasonFile);
    }

    // Once per tick: what the fault handler counted since the last one, to
    // the budget's controller and, while enabled, to the watchdog.
    void healthTick() {
        const uint64_t now = pstats::monoNs();
        const uint64_t d = pc_.f_compressed.load(std::memory_order_relaxed);
        if (h_prev_ns_ == 0) {  // first tick: the baseline
            h_prev_ns_ = now;
            h_prev_decomp_ = d;
            uint64_t p; (void)h_lat_.drain(&p);
            health_.resetWatchdog(pc_.f_decomp_fail.load(std::memory_order_relaxed));
            return;
        }
        safety::HealthSample s;
        s.dt_ns = now - h_prev_ns_;
        // A fork child's count starts again at 0 (runStatsResetForFork).
        s.decomp_faults = d >= h_prev_decomp_ ? d - h_prev_decomp_ : 0;
        s.latency_samples = h_lat_.drain(&s.p99_us);
        s.decomp_fail_total = pc_.f_decomp_fail.load(std::memory_order_relaxed);
        s.floor_ticks = coldFloor();
        h_prev_ns_ = now;
        h_prev_decomp_ = d;
        char why[96] = "";
        const bool armed = !ks_disabled_.load(std::memory_order_relaxed);
        if (health_.update(s, armed, why, sizeof(why))) {
            ks_trips_.fetch_add(1, std::memory_order_relaxed);
            char line[200];
            smash::safe_snprintf(line, sizeof(line),
                                 "watchdog tripped: %s; disabling compression (fail-open)", why);
            safetyLog(line);
            setSafetyReason(safety::kReasonWatchdog, why);
            beginDisable(safety::kReasonWatchdog, /*reason_set=*/true);
        }
        h_last_rate_.store(health_.lastRate(), std::memory_order_relaxed);
        h_last_p99_.store(health_.lastP99Us(), std::memory_order_relaxed);
    }

    void beginDisable(int reason, bool reason_set) {
        if (ks_disabled_.load(std::memory_order_relaxed)) return;
        if (!reason_set) setSafetyReason(reason, nullptr);
        ks_inert_.store(false, std::memory_order_release);
        ks_disabled_.store(true, std::memory_order_release);
        ks_disable_ns_ = pstats::monoNs();
        ks_drained_ = 0;
        ks_logged_inert_ = false;
        ks_stuck_passes_ = 0;
        if (reason != safety::kReasonWatchdog) {
            char line[200];
            smash::safe_snprintf(line, sizeof(line),
                                 "kill switch: compression disabled (%s); restoring compressed pages",
                                 ks_reason_);
            safetyLog(line);
        }
    }

    void beginEnable(int reason) {
        if (!ks_disabled_.load(std::memory_order_relaxed)) return;
        // Every page starts again from an idle count of 0 and unarmed: the
        // drain left it so (resetTracking), and only an inert switch is
        // turned on (killSwitchTick).
        health_.resetWatchdog(pc_.f_decomp_fail.load(std::memory_order_relaxed));
        ks_inert_.store(false, std::memory_order_release);
        ks_disabled_.store(false, std::memory_order_release);
        // The next tick is a whole interval away and counts as one.
        last_tick_start_ = std::chrono::steady_clock::now();
        char line[160];
        smash::safe_snprintf(line, sizeof(line), "kill switch: compression re-enabled (%s)",
                             safety::reasonName(reason));
        safetyLog(line);
    }

    // First thing in a tick. True: the tick does nothing else (the switch is
    // off, or was turned on by this call).
    bool killSwitchTick() {
        const bool early = ks_early_;
        ks_early_ = false;
        if (!early) {
            claimKillSwitchSignals();
            pollControlFile();
            if (cfg_health_on_) healthTick();
        }
        bool enabled_now = false;
        int enable_req = 0;
        if (safety::g_request.load(std::memory_order_relaxed)) {
            const int req = safety::takeRequest();
            if ((req & 0xf) == safety::kDisable) beginDisable(req >> 4, false);
            else if ((req & 0xf) == safety::kEnable) enable_req = req;
        }
        if (ks_disabled_.load(std::memory_order_relaxed) &&
            !ks_inert_.load(std::memory_order_relaxed)) {
            if (makeInert() != 0) {
                if (ks_stuck_passes_ < kDrainFastPasses) ++ks_stuck_passes_;
            } else {
                ks_inert_.store(true, std::memory_order_release);
            }
        }
        if (ks_inert_.load(std::memory_order_relaxed) &&
            ks_disabled_.load(std::memory_order_relaxed)) {
            if (!ks_logged_inert_) {
                ks_logged_inert_ = true;
                char line[160];
                smash::safe_snprintf(line, sizeof(line),
                                     "kill switch: inert (%llu pages restored in %llu ms)",
                                     (unsigned long long)ks_drained_,
                                     (unsigned long long)((pstats::monoNs() - ks_disable_ns_) / 1000000));
                safetyLog(line);
            }
        }
        if (enable_req) {
            if (ks_disabled_.load(std::memory_order_relaxed) &&
                !ks_inert_.load(std::memory_order_relaxed)) {
                // Mid-drain: the switch is turned on once the drain is
                // through, so that every page has been reset by then. The
                // request waits, unless a newer one has arrived.
                int none = 0;
                safety::g_request.compare_exchange_strong(none, enable_req, std::memory_order_acq_rel);
            } else {
                enabled_now = ks_disabled_.load(std::memory_order_relaxed);
                beginEnable(enable_req >> 4);
            }
        }
        if (!ks_disabled_.load(std::memory_order_relaxed)) return enabled_now || early;
        // What a tick does for the process whatever the compressor does: the
        // allocator's housekeeping, the handler (a page not restored yet
        // still faults), and the blobs the drain released.
        if (!early) {
            if (pre_tick_fn_) pre_tick_fn_(pre_tick_ctx_);
            if (fault_handler_) fault_handler_->ensureInstalled();
        }
        trimStores();
        return true;
    }
    // The coordinator's sleep ends early for a request, and while a drain
    // has pages left (a busy lock, the VMA cap): 10 ms, not a tick, later.
    bool killSwitchWakes() const {
        if (safety::g_request.load(std::memory_order_relaxed)) return true;
        return ks_disabled_.load(std::memory_order_relaxed) &&
               !ks_inert_.load(std::memory_order_relaxed) &&
               ks_stuck_passes_ < kDrainFastPasses;
    }

    // A page lock for the drain. Holders are fault handlers and frees, for
    // microseconds; the coordinator never waits for one (a holder may be
    // what a fork is waiting behind), it comes back on the next pass.
    bool drainLock(size_t i) {
        for (int k = 0; k < 64; ++k) {
            if (locks_->tryLock(i)) return true;
#if defined(__x86_64__)
            __builtin_ia32_pause();
#elif defined(__aarch64__)
            asm volatile("yield");
#endif
        }
        return false;
    }

    // Restore one COMPRESSED page in place, page lock held: the fault
    // handler's restore without what makes it an access (no fault counted,
    // no back-off for the page or its bucket, no prefetch). False: it could
    // not be made accessible (VMA cap, a busy neighbour) and stays
    // COMPRESSED with its blob.
    bool drainCompressedLocked(size_t i) {
        bool was_pending = false;
        if (deferred_pending_) {
            was_pending = deferred_pending_[i].exchange(false, std::memory_order_acq_rel);
            if (was_pending) deferred_pending_n_.fetch_sub(1, std::memory_order_relaxed);
        }
        void* page_addr = vm_->pageAddress(i);
        int slot;
        while ((slot = acquireFaultSlot()) < 0) {
#if defined(__x86_64__)
            __builtin_ia32_pause();
#elif defined(__aarch64__)
            asm volatile("yield");
#endif
        }
        noteDecompressed(engine_->decompressWithDCtx(
            slotDCtx(slot), compressed_[i].data, fault_slots_[slot].buf,
            compressed_[i].compressedSize(), kPageSize, compressed_[i].algorithm(),
            lookupSizeClass(i)));
        const void* buf = fault_slots_[slot].buf;
        const int split = inaccessibleNeighbors(i);
        bool restored = split > 0 && nearVmaCap() && restoreNearCap(i, buf);
        if (!restored) {
            restored = restorePageContents(page_addr, buf);
            if (restored) noteFaultSplits(split);
        }
        if (!restored) restored = restoreWholeVma(i, buf);
        releaseFaultSlot(slot);
        if (!restored) {
            if (was_pending && !deferred_pending_[i].exchange(true, std::memory_order_acq_rel))
                deferred_pending_n_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
#ifdef SMASH_TEST_HOOKS
        testNoteRestored(test_fork_, reinterpret_cast<uintptr_t>(page_addr));
        testStall(test_fork_, kWhereDrain, kPointRestored, reinterpret_cast<uintptr_t>(page_addr));
#endif
        releaseBlob(i);
        compressed_[i] = {};
#ifdef SMASH_TEST_HOOKS
        testStall(test_fork_, kWhereDrain, kPointReleased, reinterpret_cast<uintptr_t>(page_addr));
#endif
        if (page_tier_) page_tier_[i] = kTierNone;
        pstats::onExit(i, pstats::kRestored);
        cold_count_[i] = 0;
        states_->set(i, PageState::ACTIVE);   // last: see releaseCompressedPages
        return true;
    }

    // Every page to plain read-write memory. Returns how many still need
    // work (a busy lock, the VMA cap, a fork waiting); the caller comes back.
    size_t makeInert() {
        if (!vm_ || !states_ || !locks_ || !engine_) return 0;
        size_t left = 0;
        bool stop = false;
        // Placement policies 3 and 4 read a tag Phase 1 keeps: with no Phase
        // 1, no page is cold.
        const bool tags = g_tag_density || g_refault_probation;
        forEachLivePageAll([&](size_t i) {
            if (stop) return;
            if (paused_.load(std::memory_order_relaxed) || fork_gate_.closed()) [[unlikely]] {   // a fork is waiting
                stop = true;
                ++left;
                return;
            }
            const PageState st0 = states_->get(i);
            if (st0 == PageState::EMPTY) return;
            if (st0 != PageState::ACTIVE) {
                // A unit compressed whole comes back whole (restoreUnit takes
                // its pages' locks itself).
                if (unitWhole(i)) {
                    PageState ust = PageState::EMPTY;
                    size_t n = 0;
                    if (restoreUnit(i, ust, /*quiet=*/true, &n)) ks_drained_ += n;
                }
                if (!drainLock(i)) { ++left; return; }
                const PageState st = states_->get(i);
                if (st == PageState::COMPRESSED) {
                    if (drainCompressedLocked(i)) ++ks_drained_;
                    else ++left;
                } else if (st == PageState::COMPRESSED_SHADOW) {
                    // The page is mapped and is the truth (a write may be
                    // newer than the blob): the blob goes, nothing is
                    // restored. It may be read-only: the reclaim phase arms
                    // a run of shadow pages PROT_READ ahead of its compare,
                    // and a tick this request cut short leaves the ones it
                    // did not reach that way (so does the PROT_READ
                    // tracker). Made writable here, page by page: the sweep
                    // below sees the arena only, and in compress-only mode
                    // no page is in the arena (594 of 8465 pages were left
                    // read-only in one run of three).
                    if (makeResidentPageWritable(i, vm_->pageAddress(i))) {
                        releaseBlob(i);
                        compressed_[i] = {};
                        if (shadow_tick_) shadow_tick_[i] = 0;
                        if (page_tier_) page_tier_[i] = kTierNone;
                        pstats::onExit(i, pstats::kShadowDiscard);
                        states_->set(i, PageState::ACTIVE);
                        ++ks_drained_;
                    } else {
                        ++left;
                    }
                } else if (st == PageState::ACTIVE_MONITORING) {
                    // Watched (PROT_READ) or armed for the read check
                    // (PROT_NONE): unprotected, and not as an access.
                    if (makeResidentPageWritable(i, vm_->pageAddress(i)))
                        states_->set(i, PageState::ACTIVE);
                    else
                        ++left;
                } else if (st == PageState::COMPRESSING) {
                    ++left;   // a worker's, mid-tick: not between ticks
                }
                const bool plain = states_->get(i) == PageState::ACTIVE;
                locks_->unlock(i);
                if (!plain) return;
            }
            // Nothing counts the page's idle time while the switch is off,
            // so it starts again at 0: left standing, the counts would make
            // enabling compress the whole heap at once, and the placement
            // policies (SMASH_AGE_ORDER) would go on treating a page as
            // cooling for as long as the switch is off. A read check armed
            // before says nothing later either (and Phase 2 would take an
            // armed page that is ACTIVE for one that stayed unread). A store
            // only where the value differs: these arrays are zero pages
            // until a page of the heap needs them.
            if (cold_count_[i]) cold_count_[i] = 0;
            if (read_armed_ && read_armed_[i]) read_armed_[i] = 0;
            if (hint_on_.load(std::memory_order_relaxed) && __atomic_load_n(&hint_cold_[i], __ATOMIC_RELAXED))
                __atomic_store_n(&hint_cold_[i], uint8_t{0}, __ATOMIC_RELAXED);   // cold or hot
            // Eager fill: a page the drain restored did not come back, and
            // a raise does not outlast the count it raised.
            if (fill_mark_ && __atomic_load_n(&fill_mark_[i], __ATOMIC_RELAXED) > kFillSeen)
                __atomic_store_n(&fill_mark_[i], uint8_t{kFillSeen}, __ATOMIC_RELAXED);
            // A prefetch mark is the quick way back to a count that has
            // just been set to 0, for a restore from before the switch.
            if (pf_mark_ && pf_mark_[i]) pf_mark_[i] = 0;
#ifdef __linux__
            if (idle_armed_ && idle_armed_[i]) idle_armed_[i] = 0;
#endif
            if (tags) vm_->markPageCold(i, false);
        });
        // Only once every page has its state: the sweep reads the kernel's
        // map of the arena, and acts on what the states say.
        if (left == 0) left = sweepProtectedActive();
        return left;
    }

    // A page's state is not proof of its protection: a batched mprotect
    // (Phase 3's PROT_READ, the read check's PROT_NONE) can land on a page
    // a fault has just made writable, which then is ACTIVE and protected
    // until its next access faults (handleFault's ACTIVE case). Inert means
    // no such fault either: find those pages in the kernel's map and make
    // them writable. EMPTY pages are not touched: a freed range is made
    // accessible when it is handed out again. Only the arena: a tracked
    // external mapping (SMASH_TRACK_EXTERNAL) is not swept, and a page of
    // one left read-only is repaired by its next write's fault.
    size_t sweepProtectedActive() {
        const size_t committed = vm_->committedPages();
        const size_t contig = committed < vm_->contigPages() ? committed : vm_->contigPages();
        if (contig == 0) return 0;
        const uintptr_t lo = reinterpret_cast<uintptr_t>(vm_->base());
        const uintptr_t hi = lo + contig * kPageSize;
        size_t left = 0;
        forEachNonRwRange(lo, hi, [&](uintptr_t a, uintptr_t b) {
            for (uintptr_t p = a; p < b; p += kPageSize) {
                if (paused_.load(std::memory_order_relaxed)) [[unlikely]] { ++left; return; }
                const size_t i = (p - lo) / kPageSize;
                if (states_->get(i) == PageState::EMPTY) continue;
                if (!drainLock(i)) { ++left; continue; }
                const PageState st = states_->get(i);
                if (st == PageState::ACTIVE) {
                    if (!makeResidentPageWritable(i, reinterpret_cast<void*>(p))) ++left;
                } else if (st != PageState::EMPTY) {
                    ++left;   // the walk's: it comes back
                }
                locks_->unlock(i);
            }
        });
        return left;
    }

    // fn(a, b) for each stretch of [lo, hi) the kernel maps without both
    // read and write. No allocation. Upstream collects 256 ranges and stops:
    // an arena with more of them than that (freed ranges stay PROT_NONE
    // until they are handed out again) had the rest never looked at. Here
    // the file is read again from where the last batch ended.
    template <class Fn>
    static void forEachNonRwRange(uintptr_t lo, uintptr_t hi, Fn&& fn) {
#if defined(__linux__)
        constexpr int kMax = 256;
        uintptr_t ra[kMax], rb[kMax];
        uintptr_t from = lo;
        for (;;) {
            const int fd = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/maps",
                                                    O_RDONLY | O_CLOEXEC));
            if (fd < 0) return;
            // Collect, close, then act: acting changes the file under the
            // reader (mprotect merges and splits VMAs).
            int nr = 0;
            char buf[4096];
            uintptr_t s = 0, e = 0;
            int field = 0, pk = 0;
            bool rw = true, done = false;
            auto hexval = [](char ch) -> int {
                if (ch >= '0' && ch <= '9') return ch - '0';
                if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
                return -1;
            };
            ssize_t r;
            while (!done && (r = syscall(SYS_read, fd, buf, sizeof(buf))) > 0) {
                for (ssize_t k = 0; k < r && !done; ++k) {
                    const char ch = buf[k];
                    if (field == 0) {
                        if (ch == '-') field = 1;
                        else if (hexval(ch) >= 0) s = s * 16 + static_cast<uintptr_t>(hexval(ch));
                    } else if (field == 1) {
                        if (ch == ' ') { field = 2; pk = 0; rw = true; }
                        else if (hexval(ch) >= 0) e = e * 16 + static_cast<uintptr_t>(hexval(ch));
                    } else if (field == 2) {
                        if (pk == 0 && ch != 'r') rw = false;
                        if (pk == 1 && ch != 'w') rw = false;
                        if (++pk == 2) {
                            if (s >= hi) { done = true; break; }
                            if (!rw && e > from) {
                                ra[nr] = s < from ? from : s;
                                rb[nr] = e > hi ? hi : e;
                                if (++nr == kMax) { done = true; break; }
                            }
                            field = 3;
                        }
                    } else if (ch == '\n') {
                        field = 0;
                        s = e = 0;
                    }
                }
            }
            syscall(SYS_close, fd);
            for (int k = 0; k < nr; ++k) fn(ra[k], rb[k]);
            if (nr < kMax) return;
            from = rb[nr - 1];
        }
#elif defined(__APPLE__)
        mach_vm_address_t addr = lo;
        while (addr < hi) {
            mach_vm_size_t size = 0;
            vm_region_basic_info_data_64_t info{};
            mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
            mach_port_t obj = MACH_PORT_NULL;
            if (mach_vm_region(mach_task_self(), &addr, &size, VM_REGION_BASIC_INFO_64,
                               reinterpret_cast<vm_region_info_t>(&info), &cnt, &obj) != KERN_SUCCESS)
                break;
            if (obj != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), obj);
            if (addr >= hi) break;
            const mach_vm_address_t end = addr + size;
            if ((info.protection & (VM_PROT_READ | VM_PROT_WRITE)) != (VM_PROT_READ | VM_PROT_WRITE))
                fn(static_cast<uintptr_t>(addr < lo ? lo : addr),
                   static_cast<uintptr_t>(end > hi ? hi : end));
            addr = end;
        }
#else
        (void)lo; (void)hi; (void)fn;
#endif
    }

    // Phases look at this at each chunk: a fork() in prepare, or a request
    // to disable, does not wait for a long phase. Every phase picks up where
    // it stopped on the next tick.
    bool tickAbortRequested() const {
        return paused_.load(std::memory_order_relaxed) || safety::disablePending();
    }

    // A restore's decompression: anything but a whole page is data loss.
    // Counted (the stats line's decomp_fail=); SMASH_WATCHDOG_DECOMP_FAIL=N
    // turns smash off at N.
    // SMASH_TEST_DECOMP_SHORT=1 (tests): every restore counts as one, so the
    // way from the count to the watchdog can be run without a corrupt blob.
    void noteDecompressed(size_t got) {
        if (got != kPageSize || cfg_test_decomp_short_) [[unlikely]]
            pc_.f_decomp_fail.fetch_add(1, std::memory_order_relaxed);
    }

public:
    void runStatsInit() {
        // Copies, not getenv's pointers: the application may write over its
        // original environment block before these are used (bootstrapEnv).
        // And read once (from upstream #145): start() comes through here
        // again in a fork child, by which time the block may be written
        // over, and the child then had no report and no metrics file.
        if (!run_stats_cfg_read_) {
            run_stats_cfg_read_ = true;
            const char* r = bootstrapEnv("SMASH_REPORT");
            cfg_report_ = (r && std::strcmp(r, "0") != 0) ? r : nullptr;
            cfg_metrics_path_ = bootstrapEnv("SMASH_METRICS_FILE");
            // Replaced whole at every write: never on another sink's path.
            if (logsink::refuseShared("SMASH_METRICS_FILE", cfg_metrics_path_))
                cfg_metrics_path_ = nullptr;
        }
        if (const char* rp = std::getenv("SMASH_METRICS_RSS_PARTS")) cfg_metrics_rss_parts_ = std::atoi(rp) != 0;
        if (const char* iv = std::getenv("SMASH_METRICS_INTERVAL_SEC")) {
            double sec = std::atof(iv);
            if (!(sec >= 1)) sec = 1;
            if (sec > 86400) sec = 86400;
            cfg_metrics_interval_ns_ = static_cast<uint64_t>(sec * 1e9);
        }
        if (cfg_metrics_path_ && !metrics_buf_)
            metrics_buf_ = static_cast<char*>(
                BootstrapAlloc::instance().allocate(kMetricsBufSize, 64));
        if (rstats::g.start_ns.load(std::memory_order_relaxed) == 0)
            rstats::g.start_ns.store(rstats::monoNs(), std::memory_order_relaxed);
        const char* prof = std::getenv("SMASH_PROFILE");
        if (prof && std::strcmp(prof, "balanced") != 0 &&
            getSmashProfile() == SmashProfile::Balanced) {
            char b[160];
            int n = smash::safe_snprintf(b, sizeof(b),
                "[smash] SMASH_PROFILE=%.40s is not latency|balanced|memory; using balanced\n", prof);
            if (n > 0) (void)!write(2, b, n < (int)sizeof(b) ? (size_t)n : sizeof(b) - 1);
        }
    }

    // In a fork child: what the report and the metrics print starts again.
    // Of the pipeline counters only the ones those two read; nothing but
    // the stats line reads them otherwise.
    void runStatsResetForFork() {
        rstats::resetForFork();
        auto z = [](std::atomic<uint64_t>& a) { a.store(0, std::memory_order_relaxed); };
        z(pc_.cp_stored); z(pc_.cp_gate_fail); z(pc_.cp_roi_skip);
        z(pc_.cp_in_bytes); z(pc_.cp_out_bytes);
        z(pc_.pf_faults); z(pc_.pf_pages); z(pc_.pf_stream_hits); z(pc_.pf_speculative);
        z(pc_.pf_touched); z(pc_.pf_wasted);
        z(pc_.cb_soon); z(pc_.cb_late);
        z(pc_.f_monitor); z(pc_.f_shadow); z(pc_.f_compressed); z(pc_.f_active);
        for (int k = 0; k < PipelineCounters::kFaultKinds; ++k) {
            z(pc_.ft_count[k]); z(pc_.ft_ns[k]); z(pc_.ft_max_ns[k]);
            for (auto& h : pc_.ft_hist[k]) z(h);
        }
        z(rss_scan_ns_total_); z(rss_scans_total_);
        metrics_last_ns_ = 0;
    }

    bool runStatsOn() const { return cfg_report_ || cfg_metrics_path_; }

    // Coordinator thread, once per tick.
    void runStatsTick() {
        rstats::publishThreadCpu();
        if (!runStatsOn()) return;
        rstats::sampleRss(residentKb());
        if (cfg_metrics_path_ && metrics_buf_) {
            const uint64_t now = rstats::monoNs();
            if (metrics_last_ns_ == 0 || now - metrics_last_ns_ >= cfg_metrics_interval_ns_) {
                metrics_last_ns_ = now;
                writeMetricsFile();
            }
        }
    }

    struct PageSnapshot {
        size_t managed = 0, compressed = 0, shadow = 0;
        uint64_t stored_bytes = 0;  // blob bytes live in the stores
    };
    // Counted from the live bitmap (the pages that are not EMPTY), so the
    // cost follows what is in use, not the arena's high-water mark; the blob
    // bytes are the stores' own count, with no per-page read.
    PageSnapshot snapshotPages() const {
        PageSnapshot s;
        if (!states_ || !vm_) return s;
        forEachLivePageAll([&](size_t i) {
            const PageState st = states_->get(i);
            if (st == PageState::EMPTY) return;   // freed since the word was read
            ++s.managed;
            if (st == PageState::COMPRESSED) ++s.compressed;
            else if (st == PageState::COMPRESSED_SHADOW) ++s.shadow;
        });
        size_t live = 0, held = 0, regions = 0, draining = 0;
        blobUsage(&live, &held, &regions, &draining);
        s.stored_bytes = live;
        return s;
    }

    static uint64_t peakRssKb() {
        struct rusage ru{};
        if (getrusage(RUSAGE_SELF, &ru) != 0) return 0;
#ifdef __APPLE__
        uint64_t kb = static_cast<uint64_t>(ru.ru_maxrss) / 1024;  // bytes
#else
        uint64_t kb = static_cast<uint64_t>(ru.ru_maxrss);         // KiB
#endif
        // Linux updates hiwater_rss lazily, so ru_maxrss can trail both the
        // tick samples and the current RSS; take the largest.
        uint64_t best = rstats::g.rss_peak_kb.load(std::memory_order_relaxed);
        if (kb > best) best = kb;
        const uint64_t cur = residentKb();
        return cur > best ? cur : best;
    }

    const char* modeName() const {
        if (observe_) return isLargeOnlyMode() ? "observe+large_only" : "observe";
        if (isCompressOnlyMode()) return "compress_only";
        return isLargeOnlyMode() ? "large_only" : "full";
    }
    static double coldTimeoutSec() {
        return static_cast<double>(ROIConfig::instance().cold_ticks_floor) *
               kCompressIntervalMs / 1000.0;
    }

    // The faults that restored a page from its blob, as counted by the
    // handler's timer (FaultTimer, kind kFaultCompressed: from entry, lock
    // wait included, to return, prefetch included).
    struct FaultTimes {
        uint64_t hist[PipelineCounters::kFaultBuckets];
        uint64_t count = 0, ns = 0;
    };
    FaultTimes decompressFaultTimes() const {
        FaultTimes t;
        for (int b = 0; b < PipelineCounters::kFaultBuckets; ++b) {
            t.hist[b] = pc_.ft_hist[kFaultCompressed][b].load(std::memory_order_relaxed);
            t.count += t.hist[b];
        }
        t.ns = pc_.ft_ns[kFaultCompressed].load(std::memory_order_relaxed);
        return t;
    }
    // Faults handled without a decompression: a write to a watched page, to
    // a shadow page, or one that found the page writable again.
    uint64_t trackingFaults() const {
        return pc_.f_monitor.load(std::memory_order_relaxed) +
               pc_.f_shadow.load(std::memory_order_relaxed) +
               pc_.f_active.load(std::memory_order_relaxed);
    }

    // Expand "%p" to the pid. Returns false if it does not fit.
    static bool expandPidPath(const char* in, char* out, size_t cap) {
        return logsink::expandPid(in, out, cap);
    }

    // False when not all of it was written.
    static bool writeAll(int fd, const char* p, size_t n) {
        while (n > 0) {
            ssize_t w = write(fd, p, n);
            if (w <= 0) { if (w < 0 && errno == EINTR) continue; return false; }
            p += w; n -= static_cast<size_t>(w);
        }
        return true;
    }

    // Prometheus text exposition format 0.0.4. All values are read with
    // relaxed loads; a scrape may see counters from slightly different
    // instants, which Prometheus tolerates. The metric names are upstream's.
    size_t formatMetrics(char* buf, size_t cap) const {
        size_t n = 0;
        auto put = [&](const char* fmt, auto... args) {
            if (n >= cap) return;
            int k = smash::safe_snprintf(buf + n, cap - n, fmt, args...);
            if (k > 0) n += static_cast<size_t>(k) < cap - n ? static_cast<size_t>(k) : cap - n;
        };
        auto metric = [&](const char* name, const char* type, const char* help) {
            put("# HELP %s %s\n# TYPE %s %s\n", name, help, name, type);
        };
        auto& g = rstats::g;
        auto ld = [](const std::atomic<uint64_t>& a) { return a.load(std::memory_order_relaxed); };
        const PageSnapshot ps = snapshotPages();
        const uint64_t now = rstats::monoNs();
        const uint64_t start = ld(g.start_ns);

        metric("smash_info", "gauge", "smash build and effective configuration (value is always 1).");
        put("smash_info{version=\"%s\",profile=\"%s\",mode=\"%s\",tracking=\"%s\",pid=\"%d\"} 1\n",
            SMASH_VERSION_STRING, smashProfileName(getSmashProfile()), modeName(),
            trackerName(), (int)getpid());
        metric("smash_config_cold_timeout_seconds", "gauge", "Idle time before a page may be compressed.");
        put("smash_config_cold_timeout_seconds %.3f\n", coldTimeoutSec());
        metric("smash_config_roi_threshold", "gauge", "ROI cutoff (byte-seconds saved per us of codec CPU).");
        put("smash_config_roi_threshold %u\n", (unsigned)ROIConfig::instance().roi_threshold);
        metric("smash_config_large_only", "gauge", "1 if SMASH_LARGE_ONLY=1.");
        put("smash_config_large_only %d\n", isLargeOnlyMode() ? 1 : 0);
        metric("smash_uptime_seconds", "gauge", "Seconds since the compressor started.");
        put("smash_uptime_seconds %.3f\n", start && now > start ? (now - start) / 1e9 : 0.0);

        metric("smash_resident_bytes", "gauge", "Process resident set size at the last compressor tick.");
        put("smash_resident_bytes %llu\n", (unsigned long long)(ld(g.rss_last_kb) * 1024));
        metric("smash_resident_peak_bytes", "gauge", "Peak resident set size of the process.");
        put("smash_resident_peak_bytes %llu\n", (unsigned long long)(peakRssKb() * 1024));
        metric("smash_managed_bytes", "gauge", "Bytes of non-empty pages smash tracks.");
        put("smash_managed_bytes %llu\n", (unsigned long long)(ps.managed * kPageSize));
        metric("smash_compressed_pages", "gauge", "Pages currently compressed (memory released).");
        put("smash_compressed_pages %zu\n", ps.compressed);
        metric("smash_shadow_pages", "gauge", "Pages compressed but not yet released (deferred reclaim).");
        put("smash_shadow_pages %zu\n", ps.shadow);
        metric("smash_compressed_bytes", "gauge", "Uncompressed size of the currently compressed pages.");
        put("smash_compressed_bytes %llu\n", (unsigned long long)(ps.compressed * kPageSize));
        metric("smash_store_bytes", "gauge", "Bytes of compressed blobs held in the store.");
        put("smash_store_bytes %llu\n", (unsigned long long)ps.stored_bytes);
        if (cfg_metrics_rss_parts_) {
            const RssBreakdown rb = rssBreakdown();
            metric("smash_rss_part_bytes", "gauge",
                   "Resident bytes by owner (pagemap; mincore on macOS): data_* = smash data pages by state, "
                   "store_* = compressed-blob store, metadata = smash bookkeeping, other = the rest of RSS.");
            const struct { const char* k; uint64_t v; } parts[] = {
                {"data_live", rb.data_live}, {"data_shadow", rb.data_shadow},
                {"data_pending_madvise", rb.data_pending},
                {"data_compressed_resident", rb.data_compressed_resident},
                {"data_empty", rb.data_empty}, {"store_header", rb.store_header},
                {"store_data", rb.store_data}, {"metadata", rb.metadata}, {"other", rb.other}};
            for (const auto& p : parts)
                put("smash_rss_part_bytes{part=\"%s\"} %llu\n", p.k, (unsigned long long)p.v);
#if SMASH_DEBUG_STATS
            metric("smash_debug_meta_bytes", "gauge",
                   "SMASH_DEBUG_STATS build: smash's metadata by item (stat=count is a count).");
            BootstrapAlloc::instance().forEachMetaStat(
                [&](const char* item, const char* where, const char* stat, size_t v) {
                    put("smash_debug_meta_bytes{item=\"%s\",where=\"%s\",stat=\"%s\"} %zu\n", item, where, stat, v);
                });
            put("smash_debug_meta_bytes{item=\"sizeof_span\",where=\"type\",stat=\"bytes\"} %zu\n", sizeof(Span));
            put("smash_debug_meta_bytes{item=\"sizeof_compressed_page_info\",where=\"type\",stat=\"bytes\"} %zu\n",
                sizeof(CompressedPageInfo));
            put("smash_debug_meta_bytes{item=\"sizeof_size_class_stats\",where=\"type\",stat=\"bytes\"} %zu\n",
                sizeof(SizeClassStats));
            put("smash_debug_meta_bytes{item=\"vm_total_pages\",where=\"type\",stat=\"count\"} %zu\n",
                vm_ ? vm_->totalPages() : size_t{0});
            put("smash_debug_meta_bytes{item=\"vm_committed_pages\",where=\"type\",stat=\"count\"} %zu\n",
                vm_ ? vm_->committedPages() : size_t{0});
#endif
            metric("smash_store_live_bytes", "gauge", "Live blob bytes in the store (region accounting).");
            put("smash_store_live_bytes %llu\n", (unsigned long long)rb.store_live);
            metric("smash_store_regions", "gauge", "CompressStore regions mapped.");
            put("smash_store_regions %llu\n", (unsigned long long)rb.store_regions);
            // The external share, and what the breakdown cost (names from
            // upstream #144).
            metric("smash_rss_external_data_bytes", "gauge",
                   "Of the data_* parts: resident bytes of external (SMASH_TRACK_EXTERNAL) pages.");
            put("smash_rss_external_data_bytes %llu\n", (unsigned long long)rb.data_external);
            metric("smash_rss_parts_scan_pages", "gauge", "Pages the last RSS-by-owner scan asked about.");
            put("smash_rss_parts_scan_pages{range=\"arena\"} %llu\n", (unsigned long long)rb.scan_arena_pages);
            put("smash_rss_parts_scan_pages{range=\"external\"} %llu\n",
                (unsigned long long)rb.scan_external_pages);
            metric("smash_rss_parts_scan_external_runs", "gauge",
                   "Runs of consecutive addresses the external pages of the last scan made.");
            put("smash_rss_parts_scan_external_runs %llu\n", (unsigned long long)rb.scan_external_runs);
            metric("smash_rss_parts_scan_calls", "gauge",
                   "System calls the last scan made for the data pages (pagemap reads; mincore on macOS).");
            put("smash_rss_parts_scan_calls %llu\n", (unsigned long long)rb.scan_calls);
            metric("smash_rss_parts_scan_last_seconds", "gauge", "Wall time of the last RSS-by-owner scan.");
            put("smash_rss_parts_scan_last_seconds %.6f\n", static_cast<double>(rb.scan_ns) / 1e9);
            const struct { const char* k; uint64_t ns; } comps[] = {
                {"arena", rb.arena_ns}, {"external", rb.external_ns},
                {"store", rb.store_ns}, {"metadata", rb.metadata_ns}};
            for (const auto& c : comps)
                put("smash_rss_parts_scan_last_seconds{component=\"%s\"} %.6f\n", c.k,
                    static_cast<double>(c.ns) / 1e9);
            metric("smash_rss_parts_scan_seconds_total", "counter", "Wall time spent in RSS-by-owner scans.");
            put("smash_rss_parts_scan_seconds_total %.6f\n",
                static_cast<double>(rss_scan_ns_total_.load(std::memory_order_relaxed)) / 1e9);
            metric("smash_rss_parts_scans_total", "counter", "RSS-by-owner scans run.");
            put("smash_rss_parts_scans_total %llu\n",
                (unsigned long long)rss_scans_total_.load(std::memory_order_relaxed));
        }

        metric("smash_compressions_total", "counter", "Pages compressed and kept.");
        put("smash_compressions_total %llu\n", (unsigned long long)ld(pc_.cp_stored));
        metric("smash_compress_input_bytes_total", "counter", "Page bytes compressed and kept.");
        put("smash_compress_input_bytes_total %llu\n", (unsigned long long)ld(pc_.cp_in_bytes));
        metric("smash_compress_output_bytes_total", "counter", "Blob bytes produced by kept compressions.");
        put("smash_compress_output_bytes_total %llu\n", (unsigned long long)ld(pc_.cp_out_bytes));
        metric("smash_compress_rejected_total", "counter", "Pages compressed but discarded by the ratio gate.");
        put("smash_compress_rejected_total %llu\n", (unsigned long long)ld(pc_.cp_gate_fail));
        metric("smash_tracking_faults_total", "counter", "Faults handled without decompression (tracking, first touch).");
        put("smash_tracking_faults_total %llu\n", (unsigned long long)trackingFaults());
        metric("smash_prefetch_faults_total", "counter", "Decompression faults that also restored at least one neighbour.");
        put("smash_prefetch_faults_total %llu\n", (unsigned long long)ld(pc_.pf_faults));
        metric("smash_prefetch_pages_total", "counter", "Pages restored by fault prefetch.");
        put("smash_prefetch_pages_total %llu\n", (unsigned long long)ld(pc_.pf_pages));
        metric("smash_prefetch_stream_hits_total", "counter", "Adaptive prefetch: faults that joined a sequential stream.");
        put("smash_prefetch_stream_hits_total %llu\n", (unsigned long long)ld(pc_.pf_stream_hits));
        metric("smash_prefetch_speculative_total", "counter", "Adaptive prefetch: faults outside a stream given the fixed window by their bucket.");
        put("smash_prefetch_speculative_total %llu\n", (unsigned long long)ld(pc_.pf_speculative));
        metric("smash_prefetch_touched_total", "counter", "Prefetched pages later seen accessed (writes; reads where the tracker sees them).");
        put("smash_prefetch_touched_total %llu\n", (unsigned long long)ld(pc_.pf_touched));
        metric("smash_prefetch_wasted_total", "counter", "Prefetched pages compressed again with no access seen.");
        put("smash_prefetch_wasted_total %llu\n", (unsigned long long)ld(pc_.pf_wasted));
        if (be_win_) {   // SMASH_RETENTION=breakeven (names from upstream #194)
            metric("smash_retention_window_seconds", "gauge",
                   "SMASH_RETENTION=breakeven: mean break-even window, weighted by compressions.");
            put("smash_retention_window_seconds %.3f\n",
                be_win_mean_x16_.load(std::memory_order_relaxed) / 16.0 * kCompressIntervalMs / 1000.0);
            metric("smash_retention_buckets", "gauge", "Buckets with a break-even window.");
            put("smash_retention_buckets %u\n", be_buckets_.load(std::memory_order_relaxed));
            metric("smash_retention_window_updates_total", "counter",
                   "Changes of a bucket's break-even window (flat once settled).");
            put("smash_retention_window_updates_total %llu\n",
                (unsigned long long)be_updates_.load(std::memory_order_relaxed));
            metric("smash_retention_stamped_total", "counter",
                   "Compressions that took a break-even window (the rest use the shared one).");
            put("smash_retention_stamped_total %llu\n",
                (unsigned long long)be_stamped_.load(std::memory_order_relaxed));
            metric("smash_retention_price", "gauge",
                   "CPU-seconds one GiB held uncompressed for a second is worth (SMASH_RETENTION_PRICE).");
            put("smash_retention_price %.4f\n", be_cfg_.price);
        }
        metric("smash_compressor_cpu_seconds_total", "counter", "CPU time of the compressor threads.");
        put("smash_compressor_cpu_seconds_total %.6f\n", ld(g.compressor_cpu_ns) / 1e9);

        // The handler's histogram is log2 in microseconds: bucket b ends
        // below 2^(b+1) us, the last is open-ended.
        static constexpr const char* kLe[] = {
            "2e-06", "4e-06", "8e-06", "1.6e-05", "3.2e-05", "6.4e-05", "0.000128",
            "0.000256", "0.000512", "0.001024", "0.002048", "0.004096", "0.008192",
            "0.016384", "0.032768"};
        static_assert(sizeof(kLe) / sizeof(kLe[0]) == PipelineCounters::kFaultBuckets - 1,
                      "one bound per bucket but the open-ended one");
        metric("smash_fault_service_seconds", "histogram",
               "Time to service a fault on a compressed page (lock wait, decompress, restore, prefetch).");
        const FaultTimes ft = decompressFaultTimes();
        uint64_t acc = 0;
        for (int b = 0; b < PipelineCounters::kFaultBuckets - 1; ++b) {
            acc += ft.hist[b];
            put("smash_fault_service_seconds_bucket{le=\"%s\"} %llu\n", kLe[b], (unsigned long long)acc);
        }
        put("smash_fault_service_seconds_bucket{le=\"+Inf\"} %llu\n", (unsigned long long)ft.count);
        put("smash_fault_service_seconds_sum %.9f\n", ft.ns / 1e9);
        put("smash_fault_service_seconds_count %llu\n", (unsigned long long)ft.count);
        return n;
    }

    void writeMetricsFile() {
        if (!cfg_metrics_path_ || !metrics_buf_) return;
        // A snapshot sink (util/log_sink.h, from upstream #145): a path
        // without "%p" belongs to the first process that writes it, and any
        // other writes <path>.<pid>. A program started by this one with the
        // same environment, or a fork child that starts threads, replaced
        // this process's file at every interval.
        char path[1024], tmp[1100];
        if (!logsink::snapshotPath(cfg_metrics_path_, metrics_claim_, path, sizeof(path))) return;
        if (smash::safe_snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid()) >= (int)sizeof(tmp))
            return;
        const size_t len = formatMetrics(metrics_buf_, kMetricsBufSize);
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0) return;
        const bool ok = writeAll(fd, metrics_buf_, len);   // as the observe report
        close(fd);
        if (!ok || rename(tmp, path) != 0) unlink(tmp);
    }

    static void fmtBytes(char* out, size_t cap, uint64_t b) {
        if (b >= (1ull << 30))
            smash::safe_snprintf(out, cap, "%.2f GiB", b / 1073741824.0);
        else if (b >= (1ull << 20))
            smash::safe_snprintf(out, cap, "%.1f MiB", b / 1048576.0);
        else
            smash::safe_snprintf(out, cap, "%.1f KiB", b / 1024.0);
    }

    // Exit report. Runs from atexit on the exiting thread, after stop() has
    // joined the compressor threads. No malloc: stack buffers + write(2).
    void writeReport() {
        if (!cfg_report_) return;
        int fd = 2;
        bool close_fd = false;
        if (std::strcmp(cfg_report_, "1") != 0 && std::strcmp(cfg_report_, "stderr") != 0) {
            char path[1024];
            if (!expandPidPath(cfg_report_, path, sizeof(path))) return;
            fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
            if (fd < 0) return;
            close_fd = true;
        }
        auto& g = rstats::g;
        auto ld = [](const std::atomic<uint64_t>& a) { return a.load(std::memory_order_relaxed); };
        const PageSnapshot ps = snapshotPages();
        const uint64_t now = rstats::monoNs(), start = ld(g.start_ns);
        const double ran = start && now > start ? (now - start) / 1e9 : 0.0;
        const double cold = coldTimeoutSec();
        const uint64_t cur_kb = residentKb();
        uint64_t peak_kb = peakRssKb();
        if (cur_kb > peak_kb) peak_kb = cur_kb;   // read a moment apart
        const uint64_t drop_kb = ld(g.rss_drop_kb), drop_peak_kb = ld(g.rss_drop_peak_kb);
        const uint64_t ncomp = ld(pc_.cp_stored), in_b = ld(pc_.cp_in_bytes),
                       out_b = ld(pc_.cp_out_bytes), rej = ld(pc_.cp_gate_fail),
                       declined = ld(pc_.cp_roi_skip);
        const FaultTimes ft = decompressFaultTimes();
        const int pid = (int)getpid();

        char out[4096];
        size_t n = 0;
        auto put = [&](const char* fmt, auto... args) {
            if (n >= sizeof(out)) return;
            int k = smash::safe_snprintf(out + n, sizeof(out) - n, fmt, args...);
            if (k > 0) n += static_cast<size_t>(k) < sizeof(out) - n ? static_cast<size_t>(k) : sizeof(out) - n;
        };
        char a[32], b[32], c[32];
        put("[smash report] pid=%d ran %.1f s  profile=%s mode=%s tracking=%s cold-timeout=%.0f s\n",
            pid, ran, smashProfileName(getSmashProfile()), modeName(), trackerName(), cold);
        fmtBytes(a, sizeof(a), peak_kb * 1024);
        fmtBytes(c, sizeof(c), cur_kb * 1024);
        put("[smash report]   RSS: peak %s, at exit %s\n", a, c);
        if (drop_kb && drop_peak_kb) {
            fmtBytes(a, sizeof(a), drop_peak_kb * 1024);
            fmtBytes(b, sizeof(b), drop_kb * 1024);
            put("[smash report]   deepest drop: %s -> %s (%.0f%% below the peak up to then; sampled once a second)\n",
                a, b, 100.0 * (1.0 - static_cast<double>(drop_kb) / static_cast<double>(drop_peak_kb)));
        }
        fmtBytes(a, sizeof(a), ps.managed * kPageSize);
        put("[smash report]   managed by smash: %s (%zu pages)\n", a, ps.managed);
        fmtBytes(a, sizeof(a), ps.compressed * kPageSize);
        fmtBytes(b, sizeof(b), ps.stored_bytes);
        put("[smash report]   compressed now: %zu pages (%s) released, %zu awaiting release; blobs %s",
            ps.compressed, a, ps.shadow, b);
        if (ps.stored_bytes > 0)
            put(" (%.1fx)", static_cast<double>((ps.compressed + ps.shadow) * kPageSize) /
                                static_cast<double>(ps.stored_bytes));
        put("\n");
        fmtBytes(a, sizeof(a), in_b);
        fmtBytes(b, sizeof(b), out_b);
        put("[smash report]   compressed over the run: %llu pages, %s -> %s",
            (unsigned long long)ncomp, a, b);
        if (out_b) put(" (%.1fx)", static_cast<double>(in_b) / out_b);
        put("; %llu pages compressed too poorly to keep\n", (unsigned long long)rej);
        if (ft.count) {
            const uint32_t p50 = rstats::log2QuantileUs(ft.hist, PipelineCounters::kFaultBuckets, 0.50),
                           p99 = rstats::log2QuantileUs(ft.hist, PipelineCounters::kFaultBuckets, 0.99);
            const unsigned top = 1u << (PipelineCounters::kFaultBuckets - 1);   // us
            char p50s[24], p99s[24];
            if (p50 == UINT32_MAX) smash::safe_snprintf(p50s, sizeof(p50s), "> %u us", top);
            else smash::safe_snprintf(p50s, sizeof(p50s), "<= %u us", p50);
            if (p99 == UINT32_MAX) smash::safe_snprintf(p99s, sizeof(p99s), "> %u us", top);
            else smash::safe_snprintf(p99s, sizeof(p99s), "<= %u us", p99);
            put("[smash report]   decompression faults: %llu, service time p50 %s, p99 %s, mean %.1f us\n",
                (unsigned long long)ft.count, p50s, p99s,
                ft.ns / 1000.0 / static_cast<double>(ft.count));
        } else {
            put("[smash report]   decompression faults: 0\n");
        }
        put("[smash report]   tracking faults (no decompression): %llu\n",
            (unsigned long long)trackingFaults());
        put("[smash report]   prefetch (%s, window %ld, max %d): %llu pages on %llu faults; stream hits %llu, "
            "speculative %llu; seen accessed %llu, compressed again with no access seen %llu\n",
            prefetchModeName(), prefetch_window_, pf_max_,
            (unsigned long long)ld(pc_.pf_pages), (unsigned long long)ld(pc_.pf_faults),
            (unsigned long long)ld(pc_.pf_stream_hits), (unsigned long long)ld(pc_.pf_speculative),
            (unsigned long long)ld(pc_.pf_touched), (unsigned long long)ld(pc_.pf_wasted));
        put("[smash report]   pages that came back: %llu backed off, %llu had stayed compressed for the window "
            "(%u ticks) and did not\n",
            (unsigned long long)ld(pc_.cb_soon), (unsigned long long)ld(pc_.cb_late), thrash_window_);
        if (be_win_)
            put("[smash report]   break-even windows (SMASH_RETENTION, price %.3g): mean %.1f ticks over "
                "%u buckets, %llu compressions took one\n",
                be_cfg_.price, be_win_mean_x16_.load(std::memory_order_relaxed) / 16.0,
                be_buckets_.load(std::memory_order_relaxed),
                (unsigned long long)be_stamped_.load(std::memory_order_relaxed));
        put("[smash report]   compressor CPU: %.2f s\n", ld(g.compressor_cpu_ns) / 1e9);

        // Why nothing was compressed, most specific cause first.
        if (observe_) {
            // Observe mode keeps no blob: the projection is in its own report.
            put("[smash report]   note: SMASH_MODE=observe compresses nothing; what a run would save is in "
                "the [smash observe] line and SMASH_OBSERVE_REPORT.\n");
        } else if (ncomp == 0) {
            if (ps.managed == 0 && isLargeOnlyMode()) {
                put("[smash report]   hint: nothing was compressed because smash managed no pages: with "
                    "SMASH_LARGE_ONLY=1 only allocations of %zu bytes or more "
                    "(SMASH_LARGE_ALLOC_VM_THRESHOLD) go through smash, and this program made none that "
                    "stayed live. Run without SMASH_LARGE_ONLY to manage small objects too.\n",
                    largeAllocVmThreshold());
            } else if (cfg_defer_phases_ms_ > 0 && ran * 1000.0 < cfg_defer_phases_ms_ + cold * 1000.0) {
                put("[smash report]   hint: nothing was compressed because SMASH_DEFER_PHASES_MS=%d holds "
                    "compression off at startup and the process ran only %.1f s.\n",
                    cfg_defer_phases_ms_, ran);
            } else if (ran < cold + 2.0) {
                put("[smash report]   hint: nothing was compressed because the process ran %.1f s and smash "
                    "compresses a page only after it has been idle for %.0f s (SMASH_COLD_TIMEOUT_SEC). That "
                    "is intended for long-running services; for a quick test set SMASH_COLD_TIMEOUT_SEC=1 or "
                    "keep the program running past the timeout.\n", ran, cold);
            } else if (rej > 0) {
                put("[smash report]   hint: nothing was kept compressed: %llu idle pages were tried but did "
                    "not shrink below %.0f%% of their size (incompressible data).\n",
                    (unsigned long long)rej, ROIConfig::instance().min_compress_ratio * 100.0);
            } else if (declined > 0) {
                put("[smash report]   hint: nothing was compressed because the cost model declined %llu idle "
                    "pages: what their size class had compressed to before did not pay for the time they "
                    "had been idle (SMASH_ROI_THRESHOLD; 0 switches the model off).\n",
                    (unsigned long long)declined);
            } else if (ps.managed * kPageSize < (size_t{1} << 20)) {
                put("[smash report]   hint: nothing was compressed; smash manages under 1 MiB in this "
                    "process, so there was little to compress.\n");
            } else {
                put("[smash report]   hint: nothing was compressed because no page stayed idle for %.0f s "
                    "(the working set stayed hot; SMASH_PROFILE=memory compresses sooner).\n", cold);
            }
        }
        writeAll(fd, out, n);
        if (close_fd) close(fd);
    }

    void stop() {
#ifdef SMASH_RETENTION_TRACE
        rtrace::dump(true);
#endif
        pressureDump();
        // Shutdown tracing for debugging (SMASH_SHUTDOWN_TRACE=1)
        static const bool trace = []{
            const char* v = std::getenv("SMASH_SHUTDOWN_TRACE");
            return v && v[0] == '1';
        }();
        auto trace_msg = [](const char* msg) {
            if (!trace) return;
            char buf[120];
            char ts[32] = {};
            vm::formatTimestamp(ts, sizeof(ts));
            int n = smash::safe_snprintf(buf, sizeof(buf), "[smash shutdown] [%s] %s pid=%d\n", ts, msg, (int)getpid());
            if (n > 0) (void)!write(2, buf, (size_t)n);
        };

        trace_msg("stop() called");
        if (!running_.load(std::memory_order_relaxed)) {
            trace_msg("not running, returning early");
            return;
        }
        // A start() still under way on another thread has set running_ and
        // not yet created the coordinator, which it creates last: joining
        // now would join a handle that is not one (a null pthread_t; glibc
        // reads through it). It happens: a process that exits while the
        // thread that started compression is still in start() runs this
        // from exit()'s handlers (a fork child's first new thread restarts
        // compression on that thread; so does the first smash thread of a
        // second heap, in the unit tests). Wait for start() to finish, it
        // creates some twenty threads and nothing else, and then stop what
        // it started. Not for ever: exit must not hang on it, and a stop
        // that joins nothing leaves threads the exit ends anyway.
        if (starting_.load(std::memory_order_seq_cst) != 0) {
            trace_msg("start() in flight, waiting");
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (starting_.load(std::memory_order_acquire) != 0) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    trace_msg("start() still in flight, nothing joined");
                    return;
                }
                parkFor(starting_, 1, 20);
            }
            // start() rolls running_ back when it cannot create a coordinator.
            if (!running_.load(std::memory_order_acquire)) return;
        }
#ifdef SMASH_TEST_HOOKS
        test_stop_waiting_.fetch_add(1, std::memory_order_relaxed);
        while (test_hold_stop_.load(std::memory_order_relaxed)) usleep(1000);
#endif
        // An exchange, not a store after the check above (from upstream
        // #143): of two callers that both read running_ set, exit() on two
        // threads, one joins the threads and the other returns. Both
        // joining is two pthread_joins of one thread.
        trace_msg("setting running=false");
        if (!running_.exchange(false, std::memory_order_acq_rel)) {
            trace_msg("another stop() has it, returning");
            return;
        }
#ifdef SMASH_TEST_HOOKS
        test_stop_joins_.fetch_add(1, std::memory_order_relaxed);
#endif
        // The process-exit guard can call this from the coordinator itself
        // (its fallback path), and a thread cannot join itself: pthread_join
        // would return EDEADLK and leave the handle unjoined. Skip self — the
        // caller returns from its entry function immediately afterwards.
        const pthread_t me = pthread_self();
        trace_msg("joining coord_thread...");
        // End the coordinator's sleep (see coordEntry).
        coord_wake_.fetch_add(1, std::memory_order_seq_cst);
        unpark(coord_wake_, 1);
        if (!pthread_equal(coord_thread_, me))
            pthread_join(coord_thread_, nullptr);
        trace_msg("coord_thread joined");
        trace_msg("joining helper threads...");
        releaseHelpers();
        for (int i = 0; i < helpers_created_; ++i)
            if (!pthread_equal(helper_threads_[i], me))
                pthread_join(helper_threads_[i], nullptr);
        trace_msg("all helpers joined");
#if defined(__linux__)
        stopNodeThreads();
        trace_msg("NUMA node group threads joined");
#endif
        // The compressed pages stay compressed and the fault handler stays
        // installed: a post-shutdown access (CPython's __cxa_finalize, TLS
        // destructors, mimalloc's cleanup) faults and is restored on the
        // accessing thread, which needs no compressor thread. stop() used to
        // decompress every compressed page here first, on this one thread --
        // minutes of exit for tens of millions of pages, with nothing printed,
        // for pages most of which nothing would touch again. A foreign fault
        // still chains to the application's handler or the default
        // disposition, as it always did. The blob stores and the spill
        // mapping are kept for the same reason (the process is exiting; the
        // spill file was unlinked at creation).
        // P3: write the profile file so future runs benefit from this
        // run's per-bucket ratio + cost observations.
        writeMetricsFile();   // last snapshot: threads joined, counters settled
        if (observe_ && !obs_final_done_.exchange(true, std::memory_order_acq_rel)) observeReport(true);
        trace_msg("saving profile...");
        saveProfileFile();
        trace_msg("profile saved");
        trace_msg("stop() complete");
    }

    // Manually trigger one compression tick (for testing/manual control)
    void compressTick() { tick(); }
    // Group size (pages, power of two) a write fault on a watched page makes
    // writable; 1 = the page alone. Set from SMASH_RESTORE_GRANULE_PAGES.
    void setRestoreGranulePages(size_t g) { restore_granule_ = g; }
    // Coarse watching group (unit tests); also restores whole groups.
    void setWatchGroupPages(size_t g) {
        watch_group_ = g;
        if (g > restore_granule_) restore_granule_ = g;
    }
    // Unit tests: count the next tick as having come `ms` after the last.
    void pretendNextTickAfterMs(uint32_t ms) { test_next_tick_ms_ = ms; }

    // Dict experiment counters (try-both)
    uint64_t dictWinCount() const { return dict_win_count_.load(std::memory_order_relaxed); }
    uint64_t dictLossCount() const { return dict_loss_count_.load(std::memory_order_relaxed); }
    uint64_t dictTieCount() const { return dict_tie_count_.load(std::memory_order_relaxed); }
    int64_t dictTotalDelta() const { return dict_total_delta_.load(std::memory_order_relaxed); }

    int dictsTrainedCount() const {
        int count = 0;
        for (int sc = 0; sc < kNumClasses; ++sc)
            if (dict_train_[sc].trained) ++count;
        return count;
    }

    // Called by the fault handler when a protected page is accessed.
    // Returns true if the fault was handled (page restored).
    // SMASH_THP_UNIT: a fault anywhere in a unit compressed as one brings
    // all of it back. Takes the unit's 512 page locks in ascending order with
    // none held (every other taker of several page locks uses tryLock or the
    // same order). Each compressed page's bytes go back through
    // /proc/self/mem while it is still PROT_NONE -- the first write allocates
    // a huge page for the whole unit -- shadow pages lose their blobs, and
    // one mprotect makes the unit readable and writable without splitting
    // it. A page written one at a time would leave the rest of a huge page
    // the kernel allocated for it resident and full of zeros. `fault_st` gets
    // the faulting page's state. False when the unit is not whole any more:
    // the caller handles the page alone.
    // quiet: the kill switch's drain, which is not an access (no thrash
    // signal, no migration window, no node hint). *restored_n: pages given back.
    bool restoreUnit(size_t i, PageState& fault_st, bool quiet = false, size_t* restored_n = nullptr) {
        const size_t b = i & ~(kUnitPages - 1);
        if (b + kUnitPages > vm_->contigPages()) return false;
        for (size_t q = b; q < b + kUnitPages; ++q) locks_->lock(q);
        std::atomic<uint8_t>& fl = unit_flags_[b >> kUnitShift];
        if (!(fl.load(std::memory_order_acquire) & kUnitWhole)) {
            for (size_t q = b; q < b + kUnitPages; ++q) locks_->unlock(q);
            return false;
        }
        fault_st = states_->get(i);
        const size_t bidx = bucketOfPage(i);
        // The bytes of every compressed page, still PROT_NONE.
        int slot = -1;
        bool via_mem = true;
        auto decompressInto = [&](size_t q) {
            if (slot < 0) {
                while ((slot = acquireFaultSlot()) < 0) {
#if defined(__x86_64__)
                    __builtin_ia32_pause();
#elif defined(__aarch64__)
                    asm volatile("yield");
#endif
                }
            }
            noteDecompressed(engine_->decompressWithDCtx(
                slotDCtx(slot), compressed_[q].data, fault_slots_[slot].buf,
                compressed_[q].compressedSize(), kPageSize, compressed_[q].algorithm(),
                lookupSizeClass(q)));
        };
        for (size_t q = b; q < b + kUnitPages && via_mem; ++q) {
            if (states_->get(q) != PageState::COMPRESSED) continue;
            decompressInto(q);
            via_mem = writeViaMem(vm_->pageAddress(q), fault_slots_[slot].buf);
        }
        // Then accessible: one mprotect per stretch of pages that are backed
        // now (the whole unit, unless it lost pages to a free). Without
        // /proc/self/mem, or if a stretch cannot be changed, each compressed
        // page the way the per-page path restores it.
        auto backed = [&](size_t q) {
            const PageState st = states_->get(q);
            return st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW || st == PageState::ACTIVE;
        };
        // Compressed pages the per-page path could not make accessible
        // either (VMA cap): they keep their blobs and stay COMPRESSED, and an
        // access to one re-faults into the per-page path (the unit is no
        // longer whole by then), which restores its whole VMA.
        uint64_t stuck[kUnitPages / 64] = {};
        for (size_t q = b; q < b + kUnitPages;) {
            if (!backed(q)) { ++q; continue; }
            size_t e = q + 1;
            while (e < b + kUnitPages && backed(e)) ++e;
            if (!via_mem || !vm::protectPages(vm_->pageAddress(q), (e - q) * kPageSize, true, true)) {
                for (size_t r = q; r < e; ++r) {
                    if (states_->get(r) == PageState::COMPRESSED) {
                        decompressInto(r);
                        if (!restorePageContents(vm_->pageAddress(r), fault_slots_[slot].buf))
                            stuck[(r - b) >> 6] |= uint64_t{1} << ((r - b) & 63);
                    } else {
                        vm::protectPages(vm_->pageAddress(r), kPageSize, true, true);
                    }
                }
            }
            q = e;
        }
        if (slot >= 0) releaseFaultSlot(slot);
        for (size_t q = b; q < b + kUnitPages; ++q) {
            const PageState st = states_->get(q);
            if (st != PageState::COMPRESSED && st != PageState::COMPRESSED_SHADOW) continue;
            if ((stuck[(q - b) >> 6] >> ((q - b) & 63)) & 1) continue;
            if (deferred_pending_ && deferred_pending_[q].exchange(false, std::memory_order_acq_rel))
                deferred_pending_n_.fetch_sub(1, std::memory_order_relaxed);
            releaseBlob(q);
            compressed_[q] = {};
            if (shadow_tick_) shadow_tick_[q] = 0;
            if (page_tier_) page_tier_[q] = kTierNone;
            cold_count_[q] = 0;
            if (!quiet) {
                notePageNode(q);
                noteRestored(q);
            }
            if (restored_n) ++*restored_n;
            states_->set(q, PageState::ACTIVE);   // last: see releaseCompressedPages
        }
        if (!quiet) compress_fail_count_[i] = 0;   // access → verdict stale
        // The faulting page carries the unit's thrash signal, as a faulting
        // page carries its prefetched neighbours'.
        if (!quiet && (fault_st == PageState::COMPRESSED || fault_st == PageState::COMPRESSED_SHADOW)) {
            const bool by_alloc = states_->takeAllocReopened(i);
            if (by_alloc) pc_.f_alloc_reopen.fetch_add(1, std::memory_order_relaxed);
            // (thrash_window_: a unit's pages are compressed together, so
            // the faulting page's stay is the unit's.)
            const bool counts = !by_alloc && cameBackSoon(i);
            if (!by_alloc) (counts ? pc_.cb_soon : pc_.cb_late).fetch_add(1, std::memory_order_relaxed);
            if (counts && recompress_count_[i] < 255) recompress_count_[i]++;
            // (Not an eager fill page: see fill_mark_.)
            if (counts && fault_st == PageState::COMPRESSED && bidx < kBucketTableLen && !eagerPage(i))
                noteBucketOutcome(bidx, true);
        }
        fl.fetch_and(static_cast<uint8_t>(~kUnitWhole), std::memory_order_seq_cst);
        for (size_t q = b; q < b + kUnitPages; ++q) locks_->unlock(q);
        pc_.unit_restored.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    // fork() must not land inside a restore (fork_gate_). A fault on a page
    // this thread holds the lock of (smash's own access) never waits: it is
    // not inside a restore of that page.
    bool handleFault(uintptr_t addr) {
        if (!vm_->contains(addr)) return false;
        if (locks_->heldByThisThread(vm_->pageIndex(addr))) return handleFaultGated(addr);
        ForkGateScope gate(this);
        return handleFaultGated(addr);
    }
    bool handleFaultGated(uintptr_t addr) {
        FaultTimer fault_timer(pc_);
        if (cfg_fault_timing_) [[unlikely]] fault_timer.lat = &h_lat_;

        size_t page_idx = vm_->pageIndex(addr);

        // Reentrancy guard. compressPage / recompressPage hold the
        // per-page lock while doing memcpy after PROT_READ. If the
        // memcpy SIGSEGVs on the same thread (TLB inconsistency or an
        // underlying smash state-machine bug), the signal handler
        // runs on that same thread; calling locks_->lock(page_idx)
        // would self-deadlock on the non-recursive spinlock.  Detect
        // and bail so the SIGSEGV propagates with a real backtrace.
        if (locks_->heldByThisThread(page_idx)) {
            // The worker's own direct snapshot read (t_snapshot_page_plus1)
            // of a page that is not readable: make it so and let the read
            // run. Loosening protection under the lock cannot fault anyone.
            if (t_snapshot_page_plus1 == page_idx + 1) {
                void* page_addr = vm_->pageAddress(page_idx);
                if (page_addr && vm::protectPages(page_addr, kPageSize, true, true)) {
                    pc_.cp_direct_faults.fetch_add(1, std::memory_order_relaxed);
                    return true;
                }
            }
            return false;
        }

        if (unitWhole(page_idx)) {
            PageState ust = PageState::EMPTY;
            if (restoreUnit(page_idx, ust)) {
                if (ust == PageState::COMPRESSED) {
                    pc_.f_compressed.fetch_add(1, std::memory_order_relaxed);
                    fault_timer.kind = kFaultCompressed;
                } else if (ust == PageState::COMPRESSED_SHADOW) {
                    pc_.f_shadow.fetch_add(1, std::memory_order_relaxed);
                    fault_timer.kind = kFaultShadow;
                }
                return true;
            }
        }

        const uint64_t pst_t0 = pstats::enabled() ? pstats::monoNs() : 0;
        locks_->lock(page_idx);

        PageState st = states_->get(page_idx);

        // This thread is about to place the page: a restore allocates it on
        // this CPU's node, and a monitored write-fault means this thread owns
        // it. Cheapest node signal there is, and only ever a hint.
        notePageNode(page_idx);

        switch (st) {
        case PageState::COMPRESSED: {
            pc_.f_compressed.fetch_add(1, std::memory_order_relaxed);
            fault_timer.kind = kFaultCompressed;
            // Clear deferred-madvise pending BEFORE the state transitions
            // out of COMPRESSED. The per-page lock is held; the sweeper
            // tryLock+recheck will observe the cleared bit (or skip the
            // page entirely because state is no longer COMPRESSED).
            bool was_pending = false;
            if (deferred_pending_) {
                was_pending = deferred_pending_[page_idx].exchange(false, std::memory_order_acq_rel);
                if (was_pending) deferred_pending_n_.fetch_sub(1, std::memory_order_relaxed);
            }
            void* page_addr = vm_->pageAddress(page_idx);
            CompressAlgo algo = compressed_[page_idx].algorithm();
            uint8_t sc = lookupSizeClass(page_idx);

            // Spin-wait for a fault slot - cannot skip since thread is faulted.
            // With 128 slots this should rarely spin, but under extreme load
            // it ensures we always use thread-safe per-slot DCtx.
            int slot;
            while ((slot = acquireFaultSlot()) < 0) {
#if defined(__x86_64__)
                __builtin_ia32_pause();
#elif defined(__aarch64__)
                asm volatile("yield");
#endif
            }

            // Decompress using per-slot DCtx (no data race). Time it for
            // the budget machinery — refault cost is part of the bucket's
            // amortized time per compressed page.
            auto dec_t0 = std::chrono::steady_clock::now();
            noteDecompressed(engine_->decompressWithDCtx(
                slotDCtx(slot),
                compressed_[page_idx].data, fault_slots_[slot].buf,
                compressed_[page_idx].compressedSize(), kPageSize,
                algo, sc));
            auto dec_t1 = std::chrono::steady_clock::now();
            uint32_t dec_us = static_cast<uint32_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    dec_t1 - dec_t0).count());

            // Restore the page. CRITICAL: the decompressed bytes must be in
            // the page's backing BEFORE the page becomes readable — otherwise
            // a concurrent application thread (which does not take the per-page
            // lock and does not go through this handler for an ordinary load)
            // could observe a readable-but-empty page and read stale/zero
            // data. restorePageContents() populates the backing while the page
            // is still PROT_NONE (Linux /proc/self/mem fast path) and only then
            // flips it to PROT_RW. See restorePageContents() for the full
            // rationale and the fallback path.
            //
            // VMA cap (upstream #94): restoring one page in the middle of an
            // inaccessible run splits its VMA (+2). Scattered faults (e.g.
            // interpreter teardown freeing every object) ratchet the count to
            // vm.max_map_count that way; past it the single-page mprotect
            // fails. Near the cap, restore the page's run up to its nearer
            // end (restoreNearCap: no net new VMA). At the cap, restore the
            // whole VMA (needs no split, merges with RW neighbours).
            const void* buf = fault_slots_[slot].buf;
            // A page whose neighbours are both plain RW is alone in its VMA:
            // the single-page restore merges, so nothing to count or avoid.
            const int split = inaccessibleNeighbors(page_idx);
            bool restored = split > 0 && nearVmaCap() && restoreNearCap(page_idx, buf);
            if (!restored) {
                restored = restorePageContents(page_addr, buf);
                if (restored) noteFaultSplits(split);
            }
            if (!restored) restored = restoreWholeVma(page_idx, buf);
            releaseFaultSlot(slot);
            if (!restored) {
                // Could not make the page accessible (a page in its VMA was
                // busy). It stays COMPRESSED with its blob, so the access
                // re-faults and retries. Before #94 upstream released the
                // blob and marked the still-inaccessible page ACTIVE, which
                // no later fault could repair.
                if (was_pending && !deferred_pending_[page_idx].exchange(true, std::memory_order_acq_rel))
                    deferred_pending_n_.fetch_add(1, std::memory_order_relaxed);
                locks_->unlock(page_idx);
                capStall(page_addr);
                return true;
            }
            capStallDone();
#ifdef SMASH_TEST_HOOKS
            testNoteRestored(test_fork_, reinterpret_cast<uintptr_t>(page_addr));
            testStall(test_fork_, kWhereFault, kPointRestored, reinterpret_cast<uintptr_t>(page_addr));
#endif

            // The page's bucket for the bias and the statistics below, read
            // while the page lock still keeps a release from clearing it. A
            // zero page (no blob) counted neither compression time nor a
            // compression there, so its restore counts neither either.
            const size_t bidx = bucketOfPage(page_idx);
            const bool zero_blob = compressed_[page_idx].data == nullptr;

            // Release compressed blob (sharded store)
            releaseBlob(page_idx);
            compressed_[page_idx] = {};
#ifdef SMASH_TEST_HOOKS
            testStall(test_fork_, kWhereFault, kPointReleased, reinterpret_cast<uintptr_t>(page_addr));
#endif
            if (page_tier_) page_tier_[page_idx] = kTierNone;

#ifdef SMASH_RETENTION_TRACE
            // The ticks spent compressed are settle_ticks_ here (upstream's
            // comp_age_).
            rtrace::onExit(page_idx, vm::faultWasWrite() == 0 ? pstats::kRefaultRead
                                                              : pstats::kRefaultWrite,
                           static_cast<uint32_t>(settle_ticks_[page_idx]));
#endif
            if (pst_t0) [[unlikely]] {
                pstats::onExit(page_idx, vm::faultWasWrite() == 0
                                             ? pstats::kRefaultRead
                                             : pstats::kRefaultWrite);
                pstats::g.decomp_ns.fetch_add(
                    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        dec_t1 - dec_t0).count()), std::memory_order_relaxed);
            }
            cold_count_[page_idx] = refaultColdStart();
            noteRestored(page_idx);
            compress_fail_count_[page_idx] = 0;  // access → verdict stale
            states_->set(page_idx, PageState::ACTIVE);   // last: see releaseCompressedPages
            locks_->unlock(page_idx);
            if (pst_t0) [[unlikely]]
                pstats::g.fault_ns.fetch_add(pstats::monoNs() - pst_t0,
                                             std::memory_order_relaxed);

            // Recompression-thrash signal. The act of faulting back from
            // COMPRESSED is direct evidence the page was hotter than we
            // thought; bump the per-page count and count the page as come
            // back for its bucket, so phase2 backs off on this page (and on
            // fresh pages from the same allocation site) the next round --
            // unless the allocator
            // handed out a block on the page, which is no evidence about the
            // page at all (see PageStateTable::markAllocReopened).
            //
            // Nor does a page count that had stayed compressed for the
            // window (thrash_window_): it was cold, and it has been touched.
            const bool by_alloc = states_->takeAllocReopened(page_idx);
            const bool counts = !by_alloc && cameBackSoon(page_idx);
            uint8_t prev_rc = recompress_count_[page_idx];
            if (counts && prev_rc < 255) recompress_count_[page_idx] = prev_rc + 1;
            if (by_alloc) pc_.f_alloc_reopen.fetch_add(1, std::memory_order_relaxed);
            else (counts ? pc_.cb_soon : pc_.cb_late).fetch_add(1, std::memory_order_relaxed);
            // An eager fill page that comes back says it was not written
            // once; it says nothing of the pages of its bucket that waited
            // out the floor (upstream #125: counted, SQLite's cold wave came
            // 13 s late after its hot rows had been compressed eagerly).
            if (counts && bidx < kBucketTableLen && !eagerPage(page_idx)) noteBucketOutcome(bidx, true);

            // Soft-dirty ROI: classify this decompress as a WRITE re-dirty (the
            // blob was genuinely invalidated → real churn) vs a READ fault (the
            // blob would have survived → not a re-dirty), using the hardware
            // fault write-bit captured by the signal handler. This is the exact
            // per-fault signal — far better than inferring from soft-dirty a
            // tick later (the workload re-touches the page within the tick, so
            // a next-tick check can't separate the two). When the bit is unknown
            // (-1, e.g. Mach path), fall back to "treat as write" (conservative:
            // a re-dirty defers future compression, the safe direction).
            if (write_clean_streak_) {
                write_clean_streak_[page_idx] = 0;  // freshly live again
                bool was_write = (vm::faultWasWrite() != 0);  // -1 unknown → treat as write
                recordRedirtyForPage(page_idx, was_write);
            }

            // Adaptive cap: decompression = re-warm evidence.  Notify the
            // heap so it can bias cap sizing for this (arena, sc) toward
            // "hot" (no cap / larger cap).
            bool is_external = page_idx >= vm_->contigPages();
            if (is_external) {
                // External page thrashed — mark for profile persistence so
                // future runs skip external pages entirely.
                external_pages_hot_.store(true, std::memory_order_relaxed);
            }
            if (page_map_ && decompressed_fn_) {
                Span* sp = page_map_->get(reinterpret_cast<uintptr_t>(page_addr));
                // Slab-only feedback (decompressed_fn_ keys on real
                // slab size_class for the heap's adaptive-cap tables).
                if (sp && !sp->is_large && sp->size_class < kNumClasses) {
                    decompressed_fn_(page_idx, sp->arena_id, sp->size_class,
                                     decompressed_ctx_);
                }
            }
            // Time budget and thrash rate, in the page's own bucket: the
            // page map found a large block's first page only, so restores of
            // its other pages were never charged, while compressPage counted
            // every page's compression -- the rate came out up to the block's
            // page count too low, and a profile saved it as stable_cold
            // (test_compression's testInteriorBucketStats). Worker 0 is the
            // canonical sink since we can't know which worker compressed this
            // page; recomputeMarginalEfficiency and the profile aggregate
            // across workers. A restore the allocator caused is time spent,
            // but not thrash (see PageStateTable::markAllocReopened).
            if (bidx < kBucketTableLen && !zero_blob) {
                worker(0).sc_stats[bidx].time_cost_total_us.fetch_add(
                    dec_us, std::memory_order_relaxed);
                if (!by_alloc)
                    worker(0).sc_stats[bidx].decompress_count.fetch_add(
                        1, std::memory_order_relaxed);
            }

            // What else comes back with it (the policy: prefetchAfterFault).
            prefetchAfterFault(page_idx, bidx);

            return true;
        }

        case PageState::COMPRESSING: {
            // TLA+ model proves this is unreachable: fault handler acquires
            // the page lock, but compressor holds it during COMPRESSING.
            // Verified unreachable via TLA+ model checking and
            // 576 benchmark runs with __builtin_trap() (zero crashes).
            // Retained as defensive fallback.
            void* page_addr = vm_->pageAddress(page_idx);
            if (!vm::commitPages(page_addr, kPageSize)) {
                vm::remapPages(page_addr, kPageSize, true, true);
            }
            states_->set(page_idx, PageState::ACTIVE);
            cold_count_[page_idx] = 0;
            compress_fail_count_[page_idx] = 0;
            locks_->unlock(page_idx);
            return true;
        }

        case PageState::ACTIVE_MONITORING: {
            pc_.f_monitor.fetch_add(1, std::memory_order_relaxed);
            fault_timer.kind = kFaultMonitor;
            noteFaultLocality(page_idx);
            void* page_addr = vm_->pageAddress(page_idx);
            if ((restore_granule_ <= 1 || !restoreGroup(page_idx)) &&
                !makeResidentPageWritable(page_idx, page_addr)) {
                // VMA cap, a page of its VMA busy: stay watched, re-fault, retry.
                locks_->unlock(page_idx);
                capStall(page_addr);
                return true;
            }
            capStallDone();
            accessed_[page_idx].store(true, std::memory_order_relaxed);
            // The re-arm back-off is the PROT_READ tracker's, and Phase 3
            // is what counts its wait down. A page the read check armed has
            // its own back-off (Phase 1): given a wait here, with a cold
            // floor of 1 tick, it stayed ACTIVE at cold count 0 for ever
            // under soft-dirty, where Phase 3 never runs
            // (test_integrity_stress: 10433 of 49078 units never compressed).
            if (rearm_exp_ && !(read_armed_ && read_armed_[page_idx])) noteMonitorWrite(page_idx);
            states_->set(page_idx, PageState::ACTIVE);
            locks_->unlock(page_idx);
            return true;
        }

        case PageState::ACTIVE: {
            pc_.f_active.fetch_add(1, std::memory_order_relaxed);
            fault_timer.kind = kFaultActive;
            // Race: Phase 3's batched mprotect(PROT_READ) can overwrite a
            // per-page PROT_RW restoration done by a concurrent fault handler.
            void* page_addr = vm_->pageAddress(page_idx);
            const bool writable = makeResidentPageWritable(page_idx, page_addr);
            locks_->unlock(page_idx);
            if (writable) capStallDone();
            else capStall(page_addr);   // VMA cap: retry
            return true;
        }

        case PageState::COMPRESSED_SHADOW: {
            pc_.f_shadow.fetch_add(1, std::memory_order_relaxed);
            fault_timer.kind = kFaultShadow;
            // Page was still accessible (PROT_RW or PROT_READ from Phase 3).
            // Fault means Phase 3 set PROT_READ and a write occurred.
            // Discard the shadow blob, restore to ACTIVE.
            void* page_addr = vm_->pageAddress(page_idx);
            vm::protectPages(page_addr, kPageSize, true, true);
            releaseBlob(page_idx);
            compressed_[page_idx] = {};
            if (shadow_tick_) shadow_tick_[page_idx] = 0;
            if (page_tier_) page_tier_[page_idx] = kTierNone;
            cold_count_[page_idx] = 0;
            compress_fail_count_[page_idx] = 0;  // write → contents changed
            // A write to a block the allocator put here is not thrash (see
            // the COMPRESSED case).
            if (states_->takeAllocReopened(page_idx))
                pc_.f_alloc_reopen.fetch_add(1, std::memory_order_relaxed);
            else if (recompress_count_[page_idx] < 255)
                recompress_count_[page_idx]++;
            pstats::onExit(page_idx, pstats::kShadowDiscard);
            states_->set(page_idx, PageState::ACTIVE);
            locks_->unlock(page_idx);
            return true;
        }

        default:
            locks_->unlock(page_idx);
            return false;
        }
    }

    // ── smash_hint_cold / smash_hint_hot / smash_get_stats ─────────────────
    // (include/smash/smash.h; the interface is upstream #124's.)
    //
    // Cold: every page lying wholly inside [lo, hi) is marked, and the
    // page's next Phase 1 scan puts it at its cold floor (phase1Range). From
    // there it goes the way of any page that has waited: the read check,
    // the back-offs and the gates all apply. The mark and not a store to
    // the count, which the same scan would reset for a page written since
    // the scan before.
    //
    // Hot: every page overlapping [lo, hi) is marked accessed, so its cold
    // wait starts again, and what would fault at its next use is brought
    // back now, on the caller's thread (hintRestore): a compressed page is
    // restored, a shadow page loses its blob (it is resident and a touch
    // does not change what it holds, so the reclaim phase would still
    // release it). Neither is a fault back: nothing is counted and nothing
    // backs off. Through the fault handler (upstream reads the page) every
    // page a hot hint restored counted against its bucket, and once more
    // pages of the bucket had come back than stayed, the bucket's pages
    // waited twice the floor: after one hot hint for 8 MiB a cold hint for
    // another block of that size did nothing for a minute. A page
    // protected for the read check or for deep monitoring is read.
    //
    // Pages of the arena only: one outside it (an external mapping, a block
    // that fell back to a mapping of its own) is not looked at. Nothing
    // while the kill switch is off.
    void hintRange(uintptr_t lo, uintptr_t hi, bool cold) {
        if (!vm_ || !states_ || !locks_ || !hint_cold_ || !accessed_ || hi <= lo) return;
        if (ks_disabled_.load(std::memory_order_relaxed)) return;
        const uintptr_t pm = kPageSize - 1;
        const uintptr_t b = reinterpret_cast<uintptr_t>(vm_->base());
        const size_t np = vm_->committedPages() < vm_->contigPages() ? vm_->committedPages()
                                                                     : vm_->contigPages();
        const uintptr_t e = b + np * kPageSize;
        if (hi <= b || lo >= e) return;
        uintptr_t a = lo <= b ? b : cold ? (lo + pm) & ~pm : lo & ~pm;
        const uintptr_t end = hi >= e ? e : cold ? hi & ~pm : (hi + pm) & ~pm;
        if (a >= end) return;
        if (!hint_on_.load(std::memory_order_relaxed)) hint_on_.store(true, std::memory_order_seq_cst);
        if (cold) {
            for (; a < end; a += kPageSize) {
                const size_t i = (a - b) / kPageSize;
                const PageState st = states_->get(i);
                if ((st == PageState::ACTIVE || st == PageState::ACTIVE_MONITORING) &&
                    __atomic_load_n(&hint_cold_[i], __ATOMIC_RELAXED) != kHintCold)
                    __atomic_store_n(&hint_cold_[i], kHintCold, __ATOMIC_RELAXED);
            }
            return;
        }
        // Hot, a stretch at a time: the marks, one barrier, then the states
        // (compressPage's claim has the other half of this).
        constexpr uintptr_t kStretch = 512 * kPageSize;
        while (a < end) {
            const uintptr_t se = end - a > kStretch ? a + kStretch : end;
            for (uintptr_t p = a; p < se; p += kPageSize) {
                const size_t i = (p - b) / kPageSize;
                if (states_->get(i) == PageState::EMPTY) continue;
                __atomic_store_n(&hint_cold_[i], kHintHot, __ATOMIC_RELAXED);
                accessed_[i].store(true, std::memory_order_relaxed);
            }
            std::atomic_thread_fence(std::memory_order_seq_cst);
            for (uintptr_t p = a; p < se; p += kPageSize) {
                const size_t i = (p - b) / kPageSize;
                const PageState st = states_->get(i);
                if (st == PageState::EMPTY) continue;
                if (st == PageState::ACTIVE && !(read_armed_ && read_armed_[i])) continue;
                if (st == PageState::COMPRESSED || st == PageState::COMPRESSING ||
                    st == PageState::COMPRESSED_SHADOW) {
                    // What could not be brought back quietly (the VMA cap, a
                    // page still with its worker) goes through the handler.
                    if (!hintRestore(i)) vm::touchByteWritable(p);
                    continue;
                }
                (void)*reinterpret_cast<volatile const unsigned char*>(p);
            }
            a = se;
        }
    }

    // ── Holds ─────────────────────────────────────────────────────────────
    // A call of the application's on malloc'd memory after which the kernel
    // treats the pages in a way a compressed page does not survive (the
    // wrappers in linux_syscall_wrappers.cpp decide which; measured there):
    //   MADV_WIPEONFORK   a fork child must read zeros; of a compressed
    //                     page it read the parent's data, from the blob
    //   MADV_DONTFORK     the child has no mapping there, and the kernel
    //                     puts what the child maps next into the gap: the
    //                     child's compressor must leave those addresses
    //                     alone (the marks are the child's too)
    //   MADV_GUARD_INSTALL
    //   UFFDIO_REGISTER   the application's own userfaultfd: a page smash
    //                     dropped is a missing page to it
    //   io_uring fixed buffers: the kernel holds the frames, and a page
    //                     that was dropped and restored is another frame
    // An external mapping is untracked at such a call (upstream #141). A
    // page of the arena cannot be: it is held instead. What is compressed
    // in the range comes back as a hot hint brings it back, and from then
    // on Phase 2 passes the page over and compressPage refuses it, by the
    // hot mark's protocol: the mark, a full barrier, then the states here;
    // the state, a full barrier, then the mark in the claim. Unlike a
    // hint the hold is not taken by a scan or by the kill switch's drain.
    // It ends when the application takes its rule back (unholdRange) or
    // the page is freed (dropHold).
    void holdRange(uintptr_t lo, uintptr_t hi, uint8_t bits) {
        if (!vm_ || !states_ || !hold_ || hi <= lo || !bits) return;
        const uintptr_t pm = kPageSize - 1;
        const uintptr_t b = reinterpret_cast<uintptr_t>(vm_->base());
        const size_t np = vm_->committedPages() < vm_->contigPages() ? vm_->committedPages()
                                                                     : vm_->contigPages();
        const uintptr_t e = b + np * kPageSize;
        if (hi <= b || lo >= e) return;
        const uintptr_t a = lo <= b ? b : lo & ~pm;
        const uintptr_t end = hi >= e ? e : (hi + pm) & ~pm;
        if (!hold_bits_on_.load(std::memory_order_relaxed)) hold_bits_on_.store(true, std::memory_order_seq_cst);
        if (!hold_on_.load(std::memory_order_relaxed)) hold_on_.store(true, std::memory_order_seq_cst);
        for (uintptr_t p = a; p < end; p += kPageSize) {
            const size_t i = (p - b) / kPageSize;
            if (states_->get(i) == PageState::EMPTY) continue;
            if ((__atomic_fetch_or(&hold_[i], uint32_t{bits}, __ATOMIC_RELAXED) & hold::kReasons) == 0)
                held_pages_.fetch_add(1, std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        hintRange(a, end, /*cold=*/false);
    }
    void unholdRange(uintptr_t lo, uintptr_t hi, uint8_t bits) {
        if (!vm_ || !hold_ || hi <= lo || !hold_on_.load(std::memory_order_relaxed)) return;
        const uintptr_t pm = kPageSize - 1;
        const uintptr_t b = reinterpret_cast<uintptr_t>(vm_->base());
        const uintptr_t e = b + vm_->contigPages() * kPageSize;
        if (hi <= b || lo >= e) return;
        const uintptr_t a = lo <= b ? b : lo & ~pm;
        const uintptr_t end = hi >= e ? e : (hi + pm) & ~pm;
        for (uintptr_t p = a; p < end; p += kPageSize) {
            const size_t i = (p - b) / kPageSize;
            const uint32_t h = __atomic_load_n(&hold_[i], __ATOMIC_RELAXED);
            if (!(h & bits)) continue;
            if ((__atomic_and_fetch(&hold_[i], ~uint32_t{bits}, __ATOMIC_RELAXED) & hold::kReasons) == 0)
                held_pages_.fetch_sub(1, std::memory_order_relaxed);
        }
    }
    // Test hook: the slots, and how many have had their context built.
    void faultSlotInfo(uint64_t* total, uint64_t* built) const {
        uint64_t n = 0;
        for (const FaultSlot& fs : fault_slots_) {
            // Read under the slot, like any holder: a slot in use is counted
            // at the next call.
            bool expected = false;
            auto& used = const_cast<std::atomic<bool>&>(fs.used);
            if (!used.compare_exchange_strong(expected, true, std::memory_order_acquire)) {
                ++n;   // held right now: its context is built or about to be
                continue;
            }
            n += fs.dctx != nullptr;
            used.store(false, std::memory_order_release);
        }
        *total = kFaultSlotCount;
        *built = n;
    }

    size_t heldPages() const { return held_pages_.load(std::memory_order_relaxed); }

    // A held page is freed: the hold ends, and advice that lives on the
    // mapping is taken back for the run [lo, lo+n), or it would be the next
    // block's. It was: after MADV_WIPEONFORK and free(), a fork child read
    // zeros in the block malloc() gave out next, and after MADV_DONTFORK
    // the child died at its first touch of it (glibc unmaps a block of that
    // size at free, which takes the advice with it).
    struct HoldUndo { size_t lo = 0, n = 0; uint8_t bits = 0; };
    void flushHoldUndo(HoldUndo& u) {
        if (!u.n) return;
#ifdef __linux__
        const int saved = errno;
        void* const a = vm_->pageAddress(u.lo);
        const size_t len = u.n * kPageSize;
        if (a) {
            // (In a fork child a MADV_DONTFORK run is no mapping of the
            // arena's: this fails there, and nothing more is done. The
            // kernel gives that address space to whatever the child maps
            // next, a thread's stack for one, so mapping the run again
            // here would map over it. A child that frees such a block is
            // wrong with any allocator: glibc's munmap would take the
            // same stack.)
            if (u.bits & hold::kDontFork) (void)vm::rawMadvise(a, len, 11 /* MADV_DOFORK */);
            if (u.bits & hold::kWipeOnFork) (void)vm::rawMadvise(a, len, 19 /* MADV_KEEPONFORK */);
            if (u.bits & hold::kGuard) (void)vm::rawMadvise(a, len, 103 /* MADV_GUARD_REMOVE */);
        }
        errno = saved;
#endif
        u = {};
    }
    void dropHold(size_t i, HoldUndo& u) {
        // (A waiter's count stays: its thread takes it back, block or no block.)
        const uint8_t h = static_cast<uint8_t>(
            __atomic_fetch_and(&hold_[i], ~hold::kReasons, __ATOMIC_RELAXED) & hold::kReasons);
        if (!h) return;
        held_pages_.fetch_sub(1, std::memory_order_relaxed);
        if (!(h & (hold::kDontFork | hold::kWipeOnFork | hold::kGuard))) return;
        if (u.n && u.lo + u.n != i) flushHoldUndo(u);
        if (!u.n) u.lo = i;
        ++u.n;
        u.bits |= h;
    }

    // ── Wait pins (interface from upstream #146) ────────────────────────
    // A thread blocked in a futex wait runs nothing, and when the wait is
    // interrupted (a handled signal, a group stop, a ptrace attach) the
    // kernel starts it again by itself and reads the futex word again, in
    // kernel mode. On a page that is PROT_NONE that read fails, no signal
    // is raised for smash's handler to answer, the futex call returns
    // EFAULT and glibc aborts ("The futex facility returned an unexpected
    // error code"); a PI futex needs the word writable too. The wrappers of
    // the pthread and semaphore waits (linux_syscall_wrappers.cpp,
    // waitpin::Guard) pin the pages of the object for as long as the wait
    // lasts.
    //
    // A pin is a hold that is counted: compressPage, Phase 2 and a unit
    // refuse the page as they refuse any held page. What a hold does not
    // need and a pin does is to keep the page out of every watch that
    // protects it. The protocol is the hot mark's: the count, a full
    // barrier, then the state here; the state (every way out of ACTIVE is a
    // CAS), a full barrier, then the count on the other side (compressPage,
    // armReadBatch, flushPhase3Run, which also looks once more after its
    // mprotect, made with no page lock held). So either that side sees the
    // count and leaves the page alone, or this one sees a page that is not
    // ACTIVE and waits for the page's lock (pinSettle): what is compressed
    // comes back as for a hot hint, and a write (an atomic add of zero)
    // takes any protection through the fault handler. A page seen ACTIVE
    // needs nothing: a protection left on it from before is taken off by
    // the waiter's own look at the futex word, in user mode, which every
    // wait begins with. (With the count taken under the page's lock instead
    // a mutex four threads fight over measured the same, 60.5 against 61.7 M
    // lock/unlock pairs a second: what a contended lock pays is the
    // wrapper's try, see there.)
    //
    // Arena pages and tracked external ones. A fork child starts another
    // generation: the counts of the parent's waiters, which the child has
    // no threads to take back, mean nothing there.
    // False: not a live page of smash's, nothing to take back.
    bool pinWaitPage(uintptr_t addr, size_t& idx_out) {
        if (!vm_ || !states_ || !locks_ || !hold_ || !vm_->contains(addr)) return false;
        const size_t i = vm_->pageIndex(addr);
        if (i >= vm_->totalPages()) return false;
        if (!hold_on_.load(std::memory_order_relaxed)) [[unlikely]]
            hold_on_.store(true, std::memory_order_seq_cst);
        uint32_t w = __atomic_load_n(&hold_[i], __ATOMIC_RELAXED);
        for (;;) {
            const uint32_t n = waitPinnedWord(w) ? (w & hold::kWaitMask) : 0;
            if (n == hold::kWaitMask) return false;   // 32767 waiters: theirs keep the page
            const uint32_t nw =
                (w & (hold::kLow | hold::kSettled)) | (n + hold::kWaitOne) | (hold_gen_ << hold::kGenShift);
            if (__atomic_compare_exchange_n(&hold_[i], &w, nw, true, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
                break;
        }
#if !defined(__x86_64__)
        std::atomic_thread_fence(std::memory_order_seq_cst);   // (x86: the locked exchange is one)
#endif
        idx_out = i;
        if (states_->get(i) == PageState::ACTIVE) [[likely]] return true;
        return pinSettle(i, addr);
    }
    __attribute__((noinline)) bool pinSettle(size_t i, uintptr_t addr) {
        locks_->lock(i);                  // whoever is changing the page has finished
        const PageState st = states_->get(i);
        locks_->unlock(i);
        if (st == PageState::EMPTY) {
            unpinWaitPage(i);
            return false;
        }
        // Quietly: the thread has just used the object, so the page is
        // compressed only if that raced with the compressor.
        if (st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW) (void)hintRestore(i);
        vm::touchByteWritable(addr);
        return true;
    }
    void unpinWaitPage(size_t i) {
        if (!vm_ || !hold_ || i >= vm_->totalPages()) return;
        uint32_t w = __atomic_load_n(&hold_[i], __ATOMIC_RELAXED);
        while (waitPinnedWord(w)) {
            uint32_t nw = w - hold::kWaitOne;
            if (!(nw & hold::kWaitMask)) nw &= hold::kLow | hold::kSettled;
            if (__atomic_compare_exchange_n(&hold_[i], &w, nw, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                break;
        }
    }
    // Test hook: called where the non-deferred compressPage has let the
    // page's lock go for its snapshot's mprotect (a member, not a static:
    // the unit tests run more than one compressor in a process).
    void setTestSnapshotGap(void (*fn)(void*, size_t), void* arg) {
        test_snapshot_gap_arg_ = arg;
        test_snapshot_gap_ = fn;
    }
    // Test hook: threads waiting on page i now.
    uint32_t waitPins(size_t i) const {
        if (!hold_ || i >= vm_->totalPages()) return 0;
        const uint32_t w = __atomic_load_n(&hold_[i], __ATOMIC_RELAXED);
        return waitPinnedWord(w) ? (w & hold::kWaitMask) >> 8 : 0;
    }

    // ── The scan of blocked threads (from upstream #148) ────────────────
    // The wrappers pin for a wait that goes through a pthread or semaphore
    // function or through libc's syscall(). A futex call made inline never
    // passes there: glibc's own locks (a stdio stream's), a statically
    // linked runtime. And a robust mutex is no wait at all: when its
    // holder dies the kernel writes the word itself, long after the holder
    // last touched the page, and where it cannot it gives up, and the next
    // thread to lock the mutex waits for a dead owner instead of getting
    // EOWNERDEAD.
    //
    // So once a tick, before any phase, the coordinator reads what every
    // thread of the application is blocked in (/proc/self/task/<tid>/
    // syscall: the call and its arguments, or "running") and each thread's
    // robust list, and holds a pin on every page under a futex word that a
    // thread waits on and under every held robust mutex, until a scan no
    // longer finds it. A page that is compressed already comes back
    // (pinSettle). Smash's own threads are passed over: they wait on words
    // in smash's own memory.
    //
    // Unlike the wrappers' pins this has a window: a thread that starts
    // its wait after a tick's scan is not pinned before the next one. The
    // page it waits on was written just before (a waiter stores to the
    // word before it sleeps), so it is a tick or more from any floor,
    // unless the tracker is PROT_READ and the page was armed before.
    //
    // A scan costs about 10 us per thread of the application (measured:
    // 2.4 to list it, 5 to open and close its file in /proc, 0.5 to read
    // it, 2.4 for its robust list), so 9 ms with 1000 threads. It waits
    // one tick for each 2 ms it took, which keeps it under 2 ms a second,
    // but never as long as half the cold floor: a page that a waiter wrote
    // to before it slept, or a holder when it locked, is a whole floor
    // from being protected. SMASH_WAIT_SCAN=0 switches it off, and so does
    // SMASH_WAIT_PIN=0.
#ifdef __linux__
    static constexpr int kScanPinMax = 4096;
    struct ScanWord { size_t idx; uintptr_t addr; };
    size_t* scan_pins_ = nullptr;       // the pages the last scan holds, ascending
    ScanWord* scan_new_ = nullptr;      // what this scan found
    int scan_pin_n_ = 0;
    bool cfg_wait_scan_ = true;
    uint32_t scan_skip_ = 0;            // ticks to pass before the next scan
    uint64_t scan_ns_total_ = 0, scans_ = 0, scan_threads_ = 0;

    void scanAddWord(uintptr_t a, int& n) {
        if (!a || n >= kScanPinMax || !vm_->contains(a)) return;
        scan_new_[n++] = {vm_->pageIndex(a), a};
    }
    // The process's own memory, read so that a page that is gone is an
    // error and not a fault (a thread's control block goes with the thread).
    static bool scanRead(void* dst, uintptr_t src, size_t len) {
        struct iovec l{dst, len}, r{reinterpret_cast<void*>(src), len};
        return syscall(SYS_process_vm_readv, getpid(), &l, 1, &r, 1, 0) == static_cast<long>(len);
    }
    // The mutexes on a thread's robust list, and the one it is locking or
    // unlocking. A list entry is inside its mutex: on a page that is
    // compressed it cannot be read, so the page is brought back first (its
    // word is in the set already, which is what keeps it).
    void scanRobust(long tid, int& n) {
        uintptr_t head = 0;
        size_t len = 0;
        if (syscall(SYS_get_robust_list, tid, &head, &len) != 0 || !head) return;
        struct { uintptr_t next; long off; uintptr_t pending; } h{};
        if (!scanRead(&h, head, sizeof(h))) return;
        if (h.pending) scanAddWord(h.pending + static_cast<uintptr_t>(h.off), n);
        uintptr_t e = h.next;
        for (int k = 0; k < 1024 && e && e != head; ++k) {
            scanAddWord(e + static_cast<uintptr_t>(h.off), n);
            uintptr_t next = 0;
            if (!scanRead(&next, e, sizeof(next))) {
                size_t ix = 0;
                if (!pinWaitPage(e, ix)) return;
                const bool ok = scanRead(&next, e, sizeof(next));
                unpinWaitPage(ix);
                if (!ok) return;
            }
            e = next;
        }
    }
    void scanFutexWaiters() {
        if (!cfg_wait_scan_ || !vm_ || !hold_) return;
        if (scan_skip_ > 0) { --scan_skip_; return; }
        if (!scan_pins_) {
            scan_pins_ = bootstrapArray<size_t>(kScanPinMax, "scan_pins");
            scan_new_ = bootstrapArray<ScanWord>(kScanPinMax, "scan_new");
            if (!scan_pins_ || !scan_new_) { cfg_wait_scan_ = false; return; }
        }
        const uint64_t t0 = pstats::monoNs();
        const int dfd = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/task",
                                                 O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (dfd < 0) return;   // no /proc: the wrappers' pins are all there is
        const long self = syscall(SYS_gettid);
        int n = 0;
        uint64_t threads = 0;
        alignas(8) char dents[4096];
        for (;;) {
            const long got = syscall(SYS_getdents64, dfd, dents, sizeof(dents));
            if (got <= 0) break;
            for (long off = 0; off < got;) {
                auto* d = reinterpret_cast<struct dirent64*>(dents + off);
                off += d->d_reclen;
                if (d->d_name[0] < '0' || d->d_name[0] > '9') continue;
                const long tid = std::atol(d->d_name);
                if (tid <= 0 || tid == self || exit_guard::isSmashTid(static_cast<int>(tid))) continue;
                ++threads;
                char path[48], buf[256];
                smash::safe_snprintf(path, sizeof(path), "%ld/syscall", tid);
                const int fd = static_cast<int>(syscall(SYS_openat, dfd, path, O_RDONLY | O_CLOEXEC));
                if (fd >= 0) {
                    const long r = syscall(SYS_read, fd, buf, sizeof(buf) - 1);
                    syscall(SYS_close, fd);
                    if (r > 0) {
                        buf[r] = 0;
                        // "<nr> 0x<arg0> ... 0x<arg5> 0x<sp> 0x<pc>", or
                        // "running", or "-1 ..." outside a system call.
                        char* q = buf;
                        const long nr = std::strtol(q, &q, 10);
                        unsigned long a[6] = {};
                        for (int k = 0; k < 6; ++k) a[k] = std::strtoul(q, &q, 16);
                        if (nr == SYS_futex) {
                            // The calls that sleep: WAIT, LOCK_PI, WAIT_BITSET,
                            // WAIT_REQUEUE_PI (which also sleeps towards the
                            // PI lock in its fifth argument), LOCK_PI2.
                            const unsigned cmd = static_cast<unsigned>(a[1]) & 127;
                            if (cmd == 0 || cmd == 6 || cmd == 9 || cmd == 11 || cmd == 13) {
                                scanAddWord(a[0], n);
                                if (cmd == 11) scanAddWord(a[4], n);
                            }
                        } else if (nr == 449 /* futex_waitv */ && a[1] && a[1] <= 128) {
                            struct { uint64_t val, uaddr; uint32_t flags, rsv; } v[128];
                            if (scanRead(v, a[0], a[1] * sizeof(v[0])))
                                for (unsigned long k = 0; k < a[1]; ++k) scanAddWord(v[k].uaddr, n);
                        }
                    }
                }
                scanRobust(tid, n);
            }
        }
        syscall(SYS_close, dfd);
        std::sort(scan_new_, scan_new_ + n, [](const ScanWord& x, const ScanWord& y) { return x.idx < y.idx; });
        n = static_cast<int>(std::unique(scan_new_, scan_new_ + n,
                                         [](const ScanWord& x, const ScanWord& y) { return x.idx == y.idx; }) -
                             scan_new_);
        // What is new is pinned, what is gone is let go; a page found again
        // keeps the pin it has.
        int i = 0, j = 0;
        while (i < n || j < scan_pin_n_) {
            if (j >= scan_pin_n_ || (i < n && scan_new_[i].idx < scan_pins_[j])) {
                size_t ix = 0;
                // The pin may restore the page: not with a fork on its way.
                // Left unpinned, the next scan finds the word again.
                ForkGateScope gate(this, Try{});
                const bool ok = gate.ok() && pinWaitPage(scan_new_[i].addr, ix);
                // (An external page untracked and tracked again since it
                // was found has another slot: not the one in the set.)
                if (ok && ix != scan_new_[i].idx) unpinWaitPage(ix);
                if (!ok || ix != scan_new_[i].idx) scan_new_[i].addr = 0;   // not held
                ++i;
            } else if (i >= n || scan_pins_[j] < scan_new_[i].idx) {
                unpinWaitPage(scan_pins_[j++]);
            } else {
                ++i; ++j;
            }
        }
        int m = 0;
        for (int k = 0; k < n; ++k)
            if (scan_new_[k].addr) scan_pins_[m++] = scan_new_[k].idx;
        scan_pin_n_ = m;
        const uint64_t dt = pstats::monoNs() - t0;
        scan_ns_total_ += dt;
        scan_threads_ += threads;
        ++scans_;
        const uint64_t want = dt / (2ull * 1000 * 1000);
        const uint32_t floor = effectiveColdFloor(ROIConfig::instance().cold_ticks_floor);
        const uint64_t cap = floor >= 4 ? floor / 2 - 1 : 0;
        scan_skip_ = static_cast<uint32_t>(want < cap ? want : cap);
    }
public:
    // Test hooks: one scan now; and the scans so far, their time, the
    // threads they read and the pages the last one holds.
    void scanFutexWaitersForTest() { scan_skip_ = 0; scanFutexWaiters(); }
    void waitScanInfo(uint64_t* scans, uint64_t* ns, uint64_t* threads, uint32_t* pins) const {
        *scans = scans_; *ns = scan_ns_total_; *threads = scan_threads_;
        *pins = static_cast<uint32_t>(scan_pin_n_);
    }
#else
    void scanFutexWaiters() {}
public:
    void scanFutexWaitersForTest() {}
    void waitScanInfo(uint64_t* scans, uint64_t* ns, uint64_t* threads, uint32_t* pins) const {
        *scans = 0; *ns = 0; *threads = 0; *pins = 0;
    }
#endif

    // smash_hint_hot on a page that is compressed, in shadow, or on its way
    // there (the lock is the worker's until it is). As the kill switch's
    // drain does it, and for its reason: the page was not used, so this is
    // no fault back. A unit compressed whole comes back whole. True: the
    // page is resident and writable.
    bool hintRestore(size_t i) {
        ForkGateScope gate(this);   // a restore: not across a fork()
        if (unitWhole(i)) {
            PageState ust = PageState::EMPTY;
            if (restoreUnit(i, ust, /*quiet=*/true)) return true;
        }
        locks_->lock(i);
        bool ok = false;
        const PageState st = states_->get(i);
        if (st == PageState::COMPRESSED) {
            ok = drainCompressedLocked(i);
        } else if (st == PageState::COMPRESSED_SHADOW) {
            // The frame is the truth: the blob goes, nothing is restored.
            if (makeResidentPageWritable(i, vm_->pageAddress(i))) {
                releaseBlob(i);
                compressed_[i] = {};
                if (shadow_tick_) shadow_tick_[i] = 0;
                if (page_tier_) page_tier_[i] = kTierNone;
                cold_count_[i] = 0;
                pstats::onExit(i, pstats::kShadowDiscard);
                states_->set(i, PageState::ACTIVE);   // last: see releaseCompressedPages
                ok = true;
            }
        } else {
            ok = st == PageState::ACTIVE;
        }
        locks_->unlock(i);
        return ok;
    }

    // smash_get_stats. Read from what the report and the stats line read:
    // the live bitmap, the stores' own byte count, the run's counters.
    struct ApiStats {
        uint64_t managed_bytes = 0, compressed_pages = 0, compressed_bytes = 0,
                 stored_bytes = 0, compressions = 0, decompress_faults = 0;
    };
    ApiStats apiStats() const {
        ApiStats a;
        const PageSnapshot ps = snapshotPages();
        a.managed_bytes = static_cast<uint64_t>(ps.managed) * kPageSize;
        a.compressed_pages = ps.compressed;
        a.compressed_bytes = static_cast<uint64_t>(ps.compressed) * kPageSize;
        a.stored_bytes = ps.stored_bytes;
        a.compressions = pc_.cp_stored.load(std::memory_order_relaxed);
        a.decompress_faults = pc_.f_compressed.load(std::memory_order_relaxed);
        return a;
    }

    // smash_migrate_hint / smash_migrate_map (see mig_on_). The first call
    // switches the bookkeeping on; hints are granted from the next tick.
    bool migrateActivate() {
        if (!restore_mark_ || !migrate_count_ || !mig_bits_) return false;
        if (!mig_on_.load(std::memory_order_relaxed)) mig_on_.store(true, std::memory_order_relaxed);
        return true;
    }
    const std::atomic<uint64_t>* migBits() const { return mig_bits_; }
    // Could page i grant a hint at all? One bit; most calls end here.
    bool migrateCandidate(size_t i) const {
        if (i >= vm_->totalPages()) return false;
        return (mig_bits_[i >> 6].load(std::memory_order_relaxed) >> (i & 63)) & 1;
    }
    // At most `cap` grants for a page per restore (migrate_count_).
    bool migrateHint(size_t i, unsigned cap) {
        if (i >= vm_->totalPages()) return false;
        if (migrate_count_[i] >= cap) { probeCapHit(i); return false; }
        const PageState st = states_->get(i);
        const bool cold = st == PageState::COMPRESSED || st == PageState::COMPRESSING ||
                          st == PageState::COMPRESSED_SHADOW || restore_mark_[i] != 0;
        if (cold) ++migrate_count_[i];
        return cold;
    }

    // Test hook: protection changes Phases 2 and 3 skipped for the budget.
    uint64_t vmaBudgetSkips() const { return vma_budget_skips_.load(std::memory_order_relaxed); }

    // Blobs the store refused and faults that had to retry at the VMA cap (capStall), so far
    // (diagnostic; smash_resilience_info).
    // What a tick's bookkeeping read (diagnostic; smash_tick_cost_info):
    // page bits the deferred-madvise sweep scanned, pages read through
    // /proc/self/mem for snapshots, and ticks run.
    void tickBudgetCounters(uint64_t* budget, uint64_t* max_per_tick, uint64_t* turned_away) const {
        *budget = cfg_tick_page_budget_;
        const uint64_t cur = tick_compressed_.load(std::memory_order_relaxed);
        const uint64_t mx = tick_compressed_max_.load(std::memory_order_relaxed);
        *max_per_tick = std::max(cur, mx);
        *turned_away = budget_turned_away_.load(std::memory_order_relaxed);
    }
    // The shadow cap: its divisor, the last tick's cap in bytes, the most
    // blob bytes Phase B ever left in shadow, and the pages turned away.
    void shadowCapCounters(uint64_t* div, uint64_t* cap_bytes, uint64_t* out_max, uint64_t* turned_away) const {
        *div = static_cast<uint64_t>(cfg_shadow_cap_div_);
        *cap_bytes = static_cast<uint64_t>(shadow_cap_last_.load(std::memory_order_relaxed));
        *out_max = static_cast<uint64_t>(shadow_out_max_.load(std::memory_order_relaxed));
        *turned_away = shadow_turned_away_.load(std::memory_order_relaxed);
    }
    void workerBalance(uint64_t* total, uint64_t* max_one, uint32_t* workers) const {
        uint64_t t = 0, m = 0;
        for (int w = 0; w < kMaxCompressorWorkers; ++w) {
            t += worker_total_compressed_[w];
            m = std::max(m, worker_total_compressed_[w]);
        }
        *total = t; *max_one = m; *workers = static_cast<uint32_t>(active_workers_);
    }
    void numaRouteCounters(uint64_t* queued, uint64_t* queue_full) const {
        *queued = pc_.numa_queued.load(std::memory_order_relaxed);
        *queue_full = pc_.numa_queue_full.load(std::memory_order_relaxed);
    }
    void workShareCounters(uint64_t* queue_helped, uint64_t* shared_by_node,
                           uint64_t* units_helped) const {
        *queue_helped = pc_.numa_queue_helped.load(std::memory_order_relaxed);
        *shared_by_node = pc_.shared_slices_by_node.load(std::memory_order_relaxed);
        *units_helped = pc_.node_units_helped.load(std::memory_order_relaxed);
    }
    void snapshotCounters(uint64_t* direct, uint64_t* direct_faults, uint64_t* via_mem) const {
        *direct = pc_.cp_direct.load(std::memory_order_relaxed);
        *direct_faults = pc_.cp_direct_faults.load(std::memory_order_relaxed);
        *via_mem = pc_.sc_memread_n.load(std::memory_order_relaxed);
    }
    // SMASH_THP_UNIT: units compressed, reclaimed, restored and rolled back
    // as one; 1 when the option is in effect, 0 when not (asked for and
    // refused, or not asked for).
    int unitCounters(uint64_t* compressed, uint64_t* reclaimed, uint64_t* restored, uint64_t* rolled_back) const {
        *compressed = pc_.unit_compressed.load(std::memory_order_relaxed);
        *reclaimed = pc_.unit_reclaimed.load(std::memory_order_relaxed);
        *restored = pc_.unit_restored.load(std::memory_order_relaxed);
        *rolled_back = pc_.unit_rolled_back.load(std::memory_order_relaxed);
        return unit_mode_ ? 1 : 0;
    }
    const char* trackerName() const { return writeTrackerName(write_tracker_); }
    // The idle tracker's pagemap reads and pages scanned so far, and ticks;
    // 1 when the tracker is `idle`, else 0 (smash_idle_scan_info).
    int idleScanCounters(uint64_t* pagemap_reads, uint64_t* pages, uint64_t* ticks) const {
        *pagemap_reads = pc_.idle_pagemap.load(std::memory_order_relaxed);
        *pages = pc_.idle_pages.load(std::memory_order_relaxed);
        *ticks = pc_.ticks.load(std::memory_order_relaxed);
        return write_tracker_ == WriteTracker::kIdle ? 1 : 0;
    }
    void tickCost(uint64_t* sweep_pages, uint64_t* memread_calls, uint64_t* ticks) const {
        *sweep_pages = pc_.sweep_scan_pages.load(std::memory_order_relaxed);
        *memread_calls = pc_.sc_memread_n.load(std::memory_order_relaxed);
        *ticks = pc_.ticks.load(std::memory_order_relaxed);
    }
    void resilienceCounters(uint64_t* store_fail, uint64_t* restore_retries) const {
        *store_fail = pc_.cp_store_fail.load(std::memory_order_relaxed);
        *restore_retries = pc_.restore_retries.load(std::memory_order_relaxed);
    }

    // Pages released through the per-page walk and through the bulk path so
    // far (diagnostic; smash_release_hook_info).
    void releaseCounters(uint64_t* walked, uint64_t* bulk) const {
        uint64_t w = 0, b = 0;
        for (const auto& c : release_counters_) {
            w += c.walked.load(std::memory_order_relaxed);
            b += c.bulk.load(std::memory_order_relaxed);
        }
        *walked = w;
        *bulk = b;
    }

    // What a free does to one page, its lock held: the blob goes, every
    // record kept of the page is cleared, and the page is left in `to`
    // (EMPTY for a free; ACTIVE for a page whose owner threw its contents
    // away and keeps it). Returns the access it may be left with, by its
    // state before: this changes no protection.
    RunAccess releasePageLocked(size_t i, PageState to, bool observing, uint8_t* fill) {
        // Clear deferred-madvise pending BEFORE the state transitions
        // away from COMPRESSED. Sweeper double-checks state under the
        // per-page lock; this just makes the bit consistent with the
        // observed state.
        if (deferred_pending_) {
            if (deferred_pending_[i].exchange(false, std::memory_order_acq_rel)) deferred_pending_n_.fetch_sub(1, std::memory_order_relaxed);
        }
        const PageState st = states_->get(i);
        if ((st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW)
            && compressed_[i].data) {
            releaseBlob(i);
            compressed_[i] = {};
        }
#ifdef SMASH_RETENTION_TRACE
        if (st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW)
            rtrace::onExit(i, pstats::kFreed, 0);
        else
            rtrace::onFreeResident(i);
#endif
        if (shadow_tick_) shadow_tick_[i] = 0;
        if (observing) [[unlikely]] obsClear(i, 1);
        if (rearm_exp_) { rearm_exp_[i] = 0; rearm_wait_[i] = 0; }
        if (group_unwatched_) group_unwatched_[i] = 0;
        // The page is going back to the allocator; whoever takes it next
        // decides its node.
        if (page_node_) page_node_[i] = 0;
        if (blob_node_) blob_node_[i] = 0;
        states_->set(i, to);
        cold_count_[i] = 0;
        recompress_count_[i] = 0;
        settle_ticks_[i] = 0;
        page_bucket_[i] = 0;
        (void)states_->takeAllocReopened(i);
        compress_fail_count_[i] = 0;
        if (own_read_) own_read_[i] = 0;
        if (fill && fill[i]) [[unlikely]] __atomic_store_n(&fill[i], uint8_t{kFillUnseen}, __ATOMIC_RELAXED);
        accessed_[i].store(false, std::memory_order_relaxed);
        if (st == PageState::COMPRESSED) return RunAccess::kCompressed;
        return st == PageState::ACTIVE || st == PageState::EMPTY ? RunAccess::kWritable : RunAccess::kProtected;
    }

    // ── External pages: what their owner does to them ─────────────────────
    // (SMASH_TRACK_EXTERNAL; from upstream #127, on this branch's restore.)
    //
    // A mapping smash did not make stays its owner's: a bundled allocator
    // (jemalloc, mimalloc, CPython's obmalloc) goes on unmapping, purging,
    // protecting and moving memory smash has registered and may have
    // compressed. The interposers settle smash's view of each page BEFORE
    // the owner's system call:
    //
    //   kUnmap    munmap, sbrk(<0): the page is released as a free releases
    //             one (the blob used to leak) and its slot goes back.
    //   kPurge    madvise(DONTNEED / FREE / REMOVE): the contents are being
    //             thrown away. The blob goes and the page is made accessible;
    //             it stays tracked. A later access used to decompress the
    //             old blob over a page its owner takes for zero.
    //   kRestore  mprotect, mremap, mmap(MAP_FIXED) over it, mlock: the
    //             owner takes the mapping in hand. The contents go back,
    //             then the page is untracked: mprotect(PROT_READ) showed a
    //             dropped (zero) page, mremap moved a PROT_NONE page away
    //             from its blob, and a PROT_NONE guard page was made
    //             read-write, compressed, and came back zero.
    //
    // A restore here is the kill switch's (drainCompressedLocked): not an
    // access, so nothing is counted against the page or its bucket. Upstream
    // goes through the fault handler. Runs on an application thread outside
    // any handler and waits for each page's lock; the track lock is a leaf.
    // Returns the pages that were tracked.
    enum class ExtDetach : uint8_t { kUnmap = 0, kPurge = 1, kRestore = 2, kRestoreAll = 3 };

    size_t detachExternalRange(uintptr_t start, uintptr_t end, ExtDetach mode) {
        if (!vm_ || !states_ || !locks_ || !compressed_) return 0;
        ForkGateScope gate(this);   // page locks and restores: not across a fork()
        const size_t contig = vm_->contigPages();
        size_t n = 0;
        if (mode == ExtDetach::kRestoreAll) {   // mlockall
            const size_t total = vm_->committedPages();
            for (size_t idx = contig; idx < total; ++idx) {
                const auto a = reinterpret_cast<uintptr_t>(vm_->pageAddress(idx));
                if (a && detachExternalPage(a, idx, ExtDetach::kRestore)) ++n;
            }
            return n;
        }
        for (uintptr_t p = start; p < end; p += kPageSize) {
            const size_t idx = vm_->pageIndex(p);
            if (idx < contig) continue;   // 0: not tracked; otherwise the arena's
            if (detachExternalPage(p, idx, mode)) ++n;
        }
        return n;
    }

    bool detachExternalPage(uintptr_t addr, size_t idx, ExtDetach mode) {
        void* const pa = reinterpret_cast<void*>(addr);
        for (;;) {
            locks_->lock(idx);
            if (vm_->pageIndex(addr) != idx) {   // untracked meanwhile
                locks_->unlock(idx);
                return false;
            }
            const PageState st = states_->get(idx);
            bool ok = true;
            if (mode == ExtDetach::kRestore) {
                if (st == PageState::COMPRESSED)
                    ok = drainCompressedLocked(idx);
                else if (st == PageState::COMPRESSED_SHADOW || st == PageState::ACTIVE_MONITORING)
                    ok = makeResidentPageWritable(idx, pa);   // resident and the truth; perhaps PROT_READ or PROT_NONE
            }
            if (!ok) {
                // The VMA cap. With the page left as it is the owner's call
                // would act on a page without its contents: wait as a fault
                // does, and give up as loudly.
                locks_->unlock(idx);
                capStall(pa);
                continue;
            }
            capStallDone();
            if (mode == ExtDetach::kPurge) {
                // Stays tracked. What is armed or watched may stay so (its
                // next access is a fault the handler knows); what was
                // compressed has no frame and no access, and gets both back
                // from the owner's call and from here. Should the mprotect
                // fail at the VMA cap, the page is ACTIVE and inaccessible,
                // which the handler puts right at the first access.
                if (st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW)
                    (void)makeResidentPageWritable(idx, pa);
                const bool watched = st == PageState::ACTIVE_MONITORING;
                (void)releasePageLocked(idx, watched ? st : PageState::ACTIVE, obs_stage_ != nullptr, fill_mark_);
                resetExternalPageMeta(idx, /*keep_watch=*/watched);
                locks_->unlock(idx);
                return true;
            }
            (void)releasePageLocked(idx, PageState::EMPTY, obs_stage_ != nullptr, fill_mark_);
            resetExternalPageMeta(idx, false);
            vm_->untrackExternalPage(addr, /*recycle=*/true);
            locks_->unlock(idx);
            return true;
        }
    }

    // The records a free leaves alone because the next block on the page
    // inherits them harmlessly, or because Phase 1 clears them for a live
    // page. An external slot goes to an unrelated page next.
    void resetExternalPageMeta(size_t i, bool keep_watch) {
        if (!keep_watch && read_armed_ && read_armed_[i]) read_armed_[i] = 0;
        if (hint_cold_ && hint_cold_[i]) __atomic_store_n(&hint_cold_[i], uint8_t{0}, __ATOMIC_RELAXED);
        if (page_tier_ && page_tier_[i]) page_tier_[i] = kTierNone;
        if (restore_mark_ && restore_mark_[i]) restore_mark_[i] = 0;
#ifdef __linux__
        if (!keep_watch && idle_armed_ && idle_armed_[i]) idle_armed_[i] = 0;
#endif
    }

    // Release any compressed data for a range of pages (called during span
    // release). Returns the worst access of the run's pages: only kWritable
    // lets the caller reuse the run without restoring its protection. A page
    // that was watched, armed by the read check or in shadow used to count as
    // writable, since the fault handler answers its next owner's first store;
    // the kernel's first store into it was EFAULT (from upstream #218).
    // Not seen here: a page made PROT_READ by an mprotect that runs without
    // the page's lock (flushPhase3Run, flushShadowReadable, the reclaim
    // phase's look-ahead) and lands after the page's state has moved on.
    RunAccess releaseCompressedPages(size_t start_page, size_t num_pages) {
        // No compressor thread has ever existed (SMASH_NO_COMPRESSOR=1, or a
        // free before start()): the allocator's ACTIVE marks are the only
        // per-page state there is, so put the bytes back to EMPTY in bulk
        // and skip the walk. The walk was 16 384 lock/unlock pairs and ~15
        // scattered stores per page for a 64 MiB block, paid in the very
        // run meant to measure the allocator without the compressor.
        // g_any_page_compressed guards the fork child, whose pages may still
        // be COMPRESSED from the parent.
        const bool holds = hold_bits_on_.load(std::memory_order_relaxed);
        HoldUndo undo;
        if (!ever_started_.load(std::memory_order_acquire) &&
            !g_any_page_compressed.load(std::memory_order_relaxed)) {
            if (holds) [[unlikely]] {
                for (size_t i = start_page; i < start_page + num_pages; ++i)
                    if (__atomic_load_n(&hold_[i], __ATOMIC_RELAXED)) dropHold(i, undo);
                flushHoldUndo(undo);
            }
            states_->setRange(start_page, num_pages, PageState::EMPTY);
            release_counters_[currentCpuShard(kReleaseShards)].bulk
                .fetch_add(num_pages, std::memory_order_relaxed);
            return RunAccess::kWritable;
        }
        release_counters_[currentCpuShard(kReleaseShards)].walked
            .fetch_add(num_pages, std::memory_order_relaxed);
        RunAccess access = RunAccess::kWritable;
        // Read once: the loop's stores could alias a member, so the compiler
        // would load it again for every page.
        const bool observing = obs_stage_ != nullptr;
        // SMASH_EAGER_FILL: a page freed while compressed is not one that
        // came back when its next owner writes it. Only there: a page freed
        // while ACTIVE keeps its mark, which costs the free nothing and
        // changes nothing (freed space is refilled without the heap growing,
        // so its pages are no fill pages either way; a raise whose count the
        // free has cleared is void at the page's next scan).
        uint8_t* const fill = fill_mark_;
        for (size_t i = start_page; i < start_page + num_pages; ++i) {
            if (holds && __atomic_load_n(&hold_[i], __ATOMIC_RELAXED)) [[unlikely]] dropHold(i, undo);
            // A page that is still ACTIVE owns no blob, and nothing about it
            // needs its lock: every way a compressor thread takes a page out
            // of ACTIVE is a CAS (compressPage's claim, the read check's and
            // Phase 3's arming), so ACTIVE -> EMPTY here decides the race,
            // and whoever loses leaves the page alone. Taking the lock for
            // every page of every retired span was most of what the release
            // cost, and a free waited for whoever held one (from upstream
            // #102). The counters are cleared only where they are set: an
            // untouched page's entries are zero pages that stay untouched.
            // What this asks of a lock holder: the store of ACTIVE is the
            // last thing it does to a page that may be someone else's (a
            // prefetched neighbour, the rest of a unit, a group or a run),
            // since the page can be freed and handed out again from then on.
            if (lockfree_release_ && states_->transitionLogged(i, PageState::ACTIVE, PageState::EMPTY)) {
#ifdef SMASH_RETENTION_TRACE
                rtrace::onFreeResident(i);
#endif
                if (deferred_pending_ && deferred_pending_[i].load(std::memory_order_relaxed) &&
                    deferred_pending_[i].exchange(false, std::memory_order_acq_rel))
                    deferred_pending_n_.fetch_sub(1, std::memory_order_relaxed);
                if (shadow_tick_ && shadow_tick_[i]) shadow_tick_[i] = 0;
                if (observing) [[unlikely]] obsClear(i, 1);
                if (rearm_exp_) {
                    if (rearm_exp_[i]) rearm_exp_[i] = 0;
                    if (rearm_wait_[i]) rearm_wait_[i] = 0;
                }
                if (group_unwatched_ && group_unwatched_[i]) group_unwatched_[i] = 0;
                if (page_node_ && page_node_[i]) page_node_[i] = 0;
                if (blob_node_ && blob_node_[i]) blob_node_[i] = 0;
                if (cold_count_[i]) cold_count_[i] = 0;
                if (recompress_count_[i]) recompress_count_[i] = 0;
                if (settle_ticks_[i]) settle_ticks_[i] = 0;
                if (page_bucket_[i]) page_bucket_[i] = 0;
                (void)states_->takeAllocReopened(i);
                if (compress_fail_count_[i]) compress_fail_count_[i] = 0;
                if (own_read_ && own_read_[i]) own_read_[i] = 0;
                if (accessed_[i].load(std::memory_order_relaxed))
                    accessed_[i].store(false, std::memory_order_relaxed);
                continue;
            }
            locks_->lock(i);
            const RunAccess a = releasePageLocked(i, PageState::EMPTY, observing, fill);
            if (a > access) access = a;
            locks_->unlock(i);
        }
        if (holds) [[unlikely]] flushHoldUndo(undo);
        // SMASH_THP_UNIT: a unit with a page freed is no unit. After the
        // pages, so a compressUnit that marks it meanwhile sees them gone.
        if (unit_flags_ && num_pages) {
            const size_t u1 = std::min(num_units_, ((start_page + num_pages - 1) >> kUnitShift) + 1);
            for (size_t u = start_page >> kUnitShift; u < u1; ++u)
                unit_flags_[u].fetch_and(static_cast<uint8_t>(~kUnitWhole), std::memory_order_seq_cst);
        }
        return access;
    }

private:
    // SMASH_RETENTION=breakeven's state (see pageThrashWindow). **Last in
    // the class**: declared beside thrash_window_, where it is used, it
    // moved every later member by 96 bytes, and larson lost 3 % with the
    // mode off and no function of the allocator changed (140.6 -> 136.4 M
    // ops/s, 11 interleaved runs).
    retention::Config be_cfg_{};
    Relaxed<uint8_t>* be_win_ = nullptr;          // per page
    Relaxed<uint8_t>* be_bucket_win_ = nullptr;   // per bucket, and one for pages with none
    // Per bucket since the last recompute, halved there: compressions, KiB
    // saved, codec microseconds.
    std::atomic<uint32_t>* be_n_ = nullptr;
    std::atomic<uint32_t>* be_saved_kb_ = nullptr;
    std::atomic<uint32_t>* be_codec_us_ = nullptr;
    // The coordinator's: the handler's counters at the last recompute.
    uint64_t be_fault_ns_last_ = 0, be_restored_last_ = 0;
    double be_fault_us_ = 0;                     // handler time per page a fault restored, smoothed
    std::atomic<uint32_t> be_win_mean_x16_{0};   // mean window, weighted by compressions
    std::atomic<uint32_t> be_global_win_{0};     // all buckets pooled: for a bucket with none yet
    std::atomic<uint32_t> be_buckets_{0};        // buckets with a window
    std::atomic<uint64_t> be_updates_{0};        // window changes, all buckets
    std::atomic<uint64_t> be_stamped_{0};        // compressions that took a window

    // ── Blocks the kernel can write (from upstream #201) ────────────────
    // malloc handed out blocks on pages that were not plain memory: a slot
    // that had been in a thread's cache while its page went cold and was
    // compressed, a slot freed onto a compressed page and handed out again,
    // and a refill taking a slot on a compressed or armed page when its span
    // had no warm one. The program's first store to such a block is a fault
    // and smash answers it. A first write by the kernel, from inside libc
    // (glibc's pthread_getattr_np: realloc(NULL, 32), then sched_getaffinity
    // into it), fails with EFAULT: "pthread_getattr_np failed with error =
    // 14" at every HotSpot thread start once the heap had gone cold.
    //
    // The rule: a small block is handed out only on a page that is held for
    // an allocation and has been made writable under that hold. The hold is
    // ticks in the page's hold word, above the reasons (hold::kAllocMask):
    // held() and keptWritable() answer for it, so every path that claims,
    // arms or watches a page passes it over by the protocol the waiters'
    // pins have, with nothing added to any of them. Phase 1 takes a tick off
    // (allocHoldTick), and nothing else: the page's cold wait goes on under
    // the hold.
    //
    // Every hand-out looks at its page's word (SmashHeap::
    // noteBlockOnHeldPages, the lean malloc's noteHeld: one load, where the
    // look at the page's state was) and calls settleAllocPage unless the
    // word says that a settle has finished under a hold with two ticks or
    // more to go (hold::kSettled). So a page that blocks keep being handed
    // out on is settled once every two ticks, and one that has gone cold, or
    // been compressed, with slots of it in a thread's cache or free in its
    // span, when the first of them is handed out.
    //
    // Upstream does it from the other end: a refill settles its batch, the
    // coordinator scans every thread's cache each tick, holds the pages
    // under the slots it finds and marks the stacks stale, and the owner of
    // a stale stack settles its slots; the lean malloc looks at nothing.
    // That leaves a slot freed onto a cold page and popped before the next
    // scan (upstream's default placement sends such a free past the cache;
    // this branch's default does not: 64 of 64 kernel writes refused), it
    // makes every access to a stack an atomic one and every refill a walk
    // over its batch's pages, and it brings back pages whose slots nobody
    // asks for. It was the port's first form here, with the look at the
    // hand-out beside it; the mutants showed that the look alone covered
    // every case the tests produce.
    bool cfg_alloc_settle_ = true;
    std::atomic<uint64_t> alloc_settles_{0};   // pages a settle found other than ACTIVE

    // From here on a page may be other than plain memory. The coordinator
    // sets it two ticks before a page can have reached the cold floor
    // (tick()); the phases that claim or arm set it as well, for a page that
    // is early (a cold hint, eager fill).
    void armAllocSettle() {
        if (!g_alloc_settle_armed.load(std::memory_order_relaxed)) [[unlikely]]
            g_alloc_settle_armed.store(true, std::memory_order_seq_cst);
    }
    // Phase 1: one tick of page i's hold is used up, and with fewer than
    // two left the word no longer vouches for the page (hold::kSettled).
    void allocHoldTick(size_t i) {
        uint32_t w = __atomic_load_n(&hold_[i], __ATOMIC_RELAXED);
        while (w & hold::kAllocMask) {
            uint32_t nw = w - hold::kAllocOne;
            if ((nw & hold::kAllocMask) < 2 * hold::kAllocOne) nw &= ~hold::kSettled;
            if (__atomic_compare_exchange_n(&hold_[i], &w, nw, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
        }
    }

public:
    bool allocSettleOn() const { return cfg_alloc_settle_; }
    // The hold words, for the hand-out's look. Null when nothing settles.
    const uint32_t* holdWords() const { return cfg_alloc_settle_ ? hold_ : nullptr; }
    // The page under byte b of a block this thread is being handed: held
    // for three ticks, writable, and marked so when this returns. An
    // application thread with no lock of smash's held, never a signal
    // handler.
    void settleAllocPage(uintptr_t b) {
        if (!cfg_alloc_settle_ || !vm_ || !states_ || !hold_ || !vm_->contains(b)) return;
        const size_t i = vm_->pageIndex(b);
        if (i >= vm_->totalPages()) return;
        if (!hold_on_.load(std::memory_order_relaxed)) [[unlikely]] hold_on_.store(true, std::memory_order_seq_cst);
        for (int attempt = 0; attempt < 64; ++attempt) {
            // The hold, a full barrier, then the state: the other half is in
            // compressPage, armReadBatch and flushPhase3Run (see pinWaitPage).
            __atomic_fetch_or(&hold_[i], hold::kAllocMask, __ATOMIC_SEQ_CST);
#if !defined(__x86_64__)
            std::atomic_thread_fence(std::memory_order_seq_cst);   // (x86: the locked OR is one)
#endif
            PageState st = states_->get(i);
            if (st != PageState::ACTIVE && st != PageState::EMPTY) [[unlikely]] {
                alloc_settles_.fetch_add(1, std::memory_order_relaxed);
                locks_->lock(i);                  // whoever is changing the page has finished
                st = states_->get(i);
                locks_->unlock(i);
                // A compressed page comes back as it did before there was a
                // settle, by the fault of the store below, only sooner: a
                // fault for the counters and for the placement policies (a
                // page a fault restored counts as cooling:
                // test_placement_tap_sparse), and the allocator's for the
                // back-off (test_alloc_reopen). A page in shadow has its
                // frame, and under soft-dirty a store there is no fault:
                // its blob is dropped, as for a waiter's pin.
                if (st == PageState::COMPRESSED_SHADOW) (void)hintRestore(i);
                else if (st == PageState::COMPRESSED || st == PageState::COMPRESSING)
                    states_->markAllocReopened(i);
            }
            // A store in user mode, whatever the state said: a compressed
            // or armed page is a fault here, which the handler answers, and
            // not an EFAULT in the kernel later; and so is a page that is
            // ACTIVE or EMPTY by its state and protected all the same (a
            // page's state is not proof of its protection). Storing only
            // where the state was something else was tried, for the frame
            // the store gives a page of the block that the program may
            // never write: pthread_getattr_np then failed in 4 to 11 of 64
            // fresh threads once the other cases of malloc_kernel_write_test
            // had run in the process, under soft-dirty tracking. The pages
            // were ACTIVE, PROT_NONE and still flagged as armed by the read
            // check: a page freed while it is armed keeps its protection
            // (releasePageLocked) and is ACTIVE when its span is used again.
            vm::touchByteWritable(b);
            // Writable, under a hold stored before the look at the state.
            // The word says so if the hold still has two ticks (at most one
            // Phase 1 has passed) and the page is plain memory; otherwise
            // (the thread was off the CPU meanwhile, or the page was on its
            // way somewhere) once more.
            st = states_->get(i);
            uint32_t w = __atomic_load_n(&hold_[i], __ATOMIC_RELAXED);
            if ((st == PageState::ACTIVE || st == PageState::EMPTY) &&
                (w & hold::kAllocMask) >= 2 * hold::kAllocOne &&
                __atomic_compare_exchange_n(&hold_[i], &w, w | hold::kSettled, false, __ATOMIC_SEQ_CST,
                                            __ATOMIC_RELAXED))
                return;
        }
    }
    // Test hooks: the ticks page i's hold has left, whether the word
    // vouches for the page, and the counter.
    uint32_t allocHoldTicks(size_t i) const {
        if (!hold_ || i >= vm_->totalPages()) return 0;
        return (__atomic_load_n(&hold_[i], __ATOMIC_RELAXED) & hold::kAllocMask) / hold::kAllocOne;
    }
    bool allocSettledForTest(size_t i) const {
        return hold_ && i < vm_->totalPages() && hold::allocHeld(__atomic_load_n(&hold_[i], __ATOMIC_RELAXED));
    }
    uint64_t allocSettlesForTest() const { return alloc_settles_.load(std::memory_order_relaxed); }
};

} // namespace smash

