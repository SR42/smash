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
#include "retention.h"            // SMASH_RETENTION=breakeven thrash window
#include "../vm/vm_region.h"
#include "../vm/page_state.h"
#include "../vm/platform_mem.h"
#include "../core/bootstrap_alloc.h"
#include "../core/page_map.h"
#include "../core/thread_cache.h"  // cached-slot scan (holdCachedRange)
#include "../util/waker.h"
#include "../util/spinlock.h"
#include "../util/relaxed.h"
#include "../util/safe_printf.h"  // signal-handler-safe snprintf for SIGUSR2 stats
#include "../util/run_stats.h"    // SMASH_REPORT / SMASH_METRICS_FILE counters
#include "../util/log_sink.h"     // append / snapshot sink conventions (%p, ownership)
#include "safety.h"               // kill switch / watchdog / SLO controller
#include "../util/cgroup_monitor.h" // SMASH_CGROUP: container memory-limit policy
#include "../util/test_hooks.h"      // SMASH_TEST_HOOKS fork/restore fault injection
#include "../util/fork_gate.h"       // fork() vs application-thread page transitions
#include "../sysguard/sysguard.h"   // the syscall guard's counters (SMASH_REPORT)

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
#ifdef __linux__
#include <sys/socket.h>
#include <sys/un.h>
#include "smash/idled_protocol.h"
#include "../vm/page_idle.h"
#endif
#include "../vm/syscall_compat.h"

#include <algorithm>
#include <atomic>
#include <type_traits>
#include <chrono>
#include <pthread.h>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <dirent.h>
#include <sys/resource.h>   // getrusage (SMASH_PRESSURE_LOG)
#include <sys/file.h>         // flock — cross-process profile-merge lock
#ifdef SMASH_TEST_HOOKS
#include <dlfcn.h>            // test hooks: smash_test_gap_callback
#endif
#if defined(__linux__)
#include <sys/uio.h>          // process_vm_readv
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/mman.h>         // mmap/munmap for the spill mapping
#include <sys/vfs.h>          // statfs — reject tmpfs/ramfs spill dirs
#include <sys/syscall.h>      // SYS_membarrier
#include <linux/membarrier.h> // MEMBARRIER_CMD_*
#include <linux/userfaultfd.h> // SMASH_UFFD
#include <poll.h>               // struct pollfd (REMOVE-event reader)
#include <sys/eventfd.h>        // the REMOVE-event reader's stop wake
#include <sys/prctl.h>          // PR_SET_NAME (the REMOVE-event reader)
#include <sys/ioctl.h>
#ifndef UFFD_USER_MODE_ONLY
#define UFFD_USER_MODE_ONLY 1
#endif
#ifndef UFFD_FEATURE_WP_ASYNC
#define UFFD_FEATURE_WP_UNPOPULATED (1ULL << 13)
#define UFFD_FEATURE_WP_ASYNC (1ULL << 15)
#endif
#ifndef PAGEMAP_SCAN  // Linux 6.7 uAPI (linux/fs.h)
struct page_region { __u64 start; __u64 end; __u64 categories; };
struct pm_scan_arg {
    __u64 size, flags, start, end, walk_end, vec, vec_len, max_pages;
    __u64 category_inverted, category_mask, category_anyof_mask, return_mask;
};
#define PAGEMAP_SCAN _IOWR('f', 16, struct pm_scan_arg)
#define PM_SCAN_WP_MATCHING (1ULL << 0)
#define PM_SCAN_CHECK_WPASYNC (1ULL << 1)
#define PAGE_IS_WRITTEN (1ULL << 1)
#endif
#ifndef PAGE_IS_PRESENT
#define PAGE_IS_PRESENT (1ULL << 3)
#endif
#ifndef PAGE_IS_SWAPPED
#define PAGE_IS_SWAPPED (1ULL << 4)
#endif
#ifndef PAGE_IS_PFNZERO
#define PAGE_IS_PFNZERO (1ULL << 5)
#endif
#ifndef UFFDIO_MOVE  // Linux 6.8 uAPI; older headers lack it
#define UFFD_FEATURE_MOVE (1ULL << 16)
#define _UFFDIO_MOVE (0x05)
struct uffdio_move { __u64 dst; __u64 src; __u64 len; __u64 mode; __s64 move; };
#define UFFDIO_MOVE _IOWR(UFFDIO, _UFFDIO_MOVE, struct uffdio_move)
#endif
#ifndef TMPFS_MAGIC
#define TMPFS_MAGIC 0x01021994
#endif
#ifndef RAMFS_MAGIC
#define RAMFS_MAGIC 0x858458f6
#endif
#endif
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>  // mach_vm_region (kill-switch protection sweep)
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
// a fault just restored from compressed is not proof of a hot page: the access
// may be the application reading an object header on its way to free() (Redis's
// sdsfree reads the sds header), or a prefetch/near-cap neighbour nobody
// touched. With probation the page restarts its cold streak at the cooling
// threshold instead of 0, so placement treats it as cooling (its holes are not
// refilled) until Phase 3 monitoring or a write proves it hot again; if nothing
// does, it recompresses.
inline bool g_refault_probation = false;
// SMASH_AGE_ORDER=4: publish "dense page of an aged span" in the page tag
// (VmRegion::kPageTagCold, read by the lean free as "do not cache").
inline bool g_tag_density = false;
// Publish "cooling or compressed" in the page tag (VmRegion::kPageTagCold):
// TAP, and every other SMASH_AGE_ORDER unless SMASH_COLD_FREE=0 or
// SMASH_ALLOC_SETTLE=0 (Slab::coldFreeEnabled). Set by SmashHeap at init.
inline bool g_tag_temperature = false;


// Compressor thread bypass flag. inline thread_local (C++17) gives a single
// definition across all TUs — both libsmash.so and test executables that
// include this header directly without linking smash_heap.cpp.
inline __attribute__((tls_model("initial-exec")))
    thread_local bool g_compressor_thread = false;
// With the TSD slot (macOS arm64) the flag smash's malloc path reads is a
// ThreadState field (smash_heap.h, isCompressorThread()), because a Mach-O
// thread_local read inside malloc can recurse through dyld's TLV allocation.
// ThreadState is defined after this header, so the compressor threads set it
// through this hook (installed by smash_heap.cpp).
inline void (*g_mark_compressor_thread_hook)() = nullptr;
inline void markCompressorThread() {
#if defined(SMASH_USE_TSD)
    if (g_mark_compressor_thread_hook) { g_mark_compressor_thread_hook(); return; }
#endif
    g_compressor_thread = true;
}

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
    // Ticks left in which a page counts as "just restored from compressed"
    // (set on fault/prefetch/near-cap restore, decremented by Phase 1). Feeds
    // smash_migrate_hint(): a hot object on such a page is a hot passenger
    // on a mostly cold page, worth moving.
    Relaxed<uint8_t>* restore_mark_ = nullptr;
    // Ticks a restored page stays open for migration (SMASH_RESTORE_MARK_TICKS,
    // default 3). Read once in init(): this runs on the fault path, where a
    // lazy getenv can fault on a compressed environment string and deadlock
    // on its own static-init guard.
    uint8_t restore_mark_ticks_ = 3;
    uint8_t restoreMarkTicks() const { return restore_mark_ticks_; }

    // ── Fault prefetch policy (see kPrefetchWindow in config.h) ──────────
    // Read once in init(); the fault path only loads these.
    enum class PrefetchMode : uint8_t { kOff = 0, kFixed = 1, kAdaptive = 2 };
    PrefetchMode pf_mode_ = kPrefetchWindow > 0 ? PrefetchMode::kAdaptive : PrefetchMode::kOff;
    int pf_max_ = kPrefetchMaxWindowDefault;  // adaptive: SMASH_PREFETCH_MAX
    // SMASH_PREFETCH_FAST_RECOMPRESS (default 1): a prefetched page that Phase 1
    // has not seen accessed since is recompressed at the base cold floor, with
    // none of the profile / recompression / bucket back-offs. Prefetch is a
    // guess, not evidence the page is hot; without this it inherited the
    // bucket's thrash back-off (e.g. 2x the floor once any page of the size
    // class refaulted) and stayed resident that long for nothing.
    bool pf_fast_recompress_ = true;
    // Adaptive mode: a confirmed stream prefetches across span boundaries
    // (into any smash span; never external pages), since the fault sequence
    // itself is the evidence of a scan. A scan over small objects otherwise
    // stops at every slab span (a few pages). SMASH_PREFETCH_SPAN_ONLY=1
    // keeps the fixed mode's same-span rule.
    bool pf_cross_span_ = true;
    // Per page: nonzero = restored by prefetch, not yet seen accessed.
    // kPfMarkFresh until the first Phase 1 pass after the restore, which
    // ignores that pass's access bit (the restore itself writes the page and
    // sets its soft-dirty bit: measured on Redis, 9724 of 9727 prefetched
    // pages "touched" when counted from the first pass), then kPfMarkArmed:
    // a later Phase 1 access clears it and counts a touch; compressPage
    // clears it and counts a waste. Null when prefetch is off.
    static constexpr uint8_t kPfMarkArmed = 1, kPfMarkFresh = 2;
    Relaxed<uint8_t>* pf_mark_ = nullptr;
    // Adaptive mode's sequential-stream table, a software stream prefetcher.
    // Each entry is one stream: the page range [lo, hi] its recent faults
    // covered (kept at most window + 2 pages wide, so the stream stays
    // local), its depth (faults that landed within reach of it) and its
    // trend (net forward minus backward range extensions, clamped to +-3).
    // A fault within reach of a stream's range (window + 2 pages beyond
    // either end) joins it; otherwise it replaces the least recently used
    // entry and prefetches nothing. A range, not just the last page: real
    // allocators lay consecutive objects out locally permuted (glibc-sized
    // 512 B objects under smash on Linux: page order 1,0,3,2,5,4,...), which
    // a last-page/strict-direction rule never confirms. Guarded by pf_lock_,
    // taken with tryLock only (the fault path never waits on it: contention
    // just means no prefetch this fault).
    // Two adjacent faults from different buckets are not yet a stream: one
    // operation that reads two objects from two call sites (a Redis lookup:
    // hash entry, then key) faults on neighbouring spans every time, at random
    // places. Such a pair prefetches nothing until a third fault joins it.
    struct PfStream {
        size_t lo = 0, hi = 0;
        uint32_t stamp = 0;  // 0 = empty
        int8_t trend = 0;    // > 0 forward, < 0 backward
        int8_t last_dir = 0; // direction of the latest range extension
        uint8_t depth = 0;
        uint8_t probe = 0;   // created by a probe fault, not yet credited
        uint32_t bucket = UINT32_MAX;  // pfBucketOf() of the creating fault (UINT32_MAX: none)
    };
    PfStream pf_streams_[kPrefetchStreams] = {};
    uint32_t pf_clock_ = 0;
    Spinlock pf_lock_;
    // Speculative prefetch (adaptive mode; SMASH_PREFETCH_SPECULATE=0 turns
    // it off). A fault that joins no stream prefetches +-kPrefetchWindow
    // pages of its span when faults in its (arena, size class) bucket are
    // usually followed by a fault next to them: pf_adj_ is the bucket's EMA
    // (alpha 1/16, 0..255) of "a probe fault's stream got a second fault",
    // measured on probe faults, which prefetch nothing (every non-stream
    // fault of a non-speculating bucket, one in 8 of a speculating one, so
    // the estimate stays honest while speculation hides the adjacent
    // faults). pf_adj_n_ counts probes (saturating). Prefetched-page
    // outcomes (pf_mark_) cannot drive this: they resolve only when the page
    // recompresses, and reads are invisible to write tracking. Measured
    // motivation: SQLite cold point lookups fault on a leaf and then its
    // neighbour (~50% of faults joined a stream) and lost the fixed window's
    // neighbours (cold p50 3 -> 14 us); Redis/Valkey GETs fault on isolated
    // pages and must not get them.
    bool pf_speculate_ = true;
    std::atomic<uint8_t>* pf_adj_ = nullptr;
    std::atomic<uint8_t>* pf_adj_n_ = nullptr;
    std::atomic<uint32_t> pf_probe_ctr_{1};
    static constexpr uint8_t kPfMinProbes = 16, kPfAdjOn = 102;  // 40%
    // Hints granted for page i since its last restore.  migrateHint() stops
    // granting once a page has given up `cap` objects (a fraction of its
    // slots): a page whose objects are *all* being read (a keyspace scan) is
    // hot, not a cold page with hot passengers, and moving everything off it
    // would only duplicate it.
    Relaxed<uint8_t>* migrate_count_ = nullptr;
    // Migration pre-filter: one bit per page, set when a page is (or may be)
    // cold for migration purposes (compressing/compressed/shadow or restore
    // mark open). Set eagerly at those transitions, rebuilt each phase 1.
    // False positives fall through to migrateHint's full check; the point is
    // that the per-lookup hint touches 1 bit in a small array (100K pages =
    // 12.5 KB, cache resident) instead of two random byte-array loads.
    std::atomic<uint64_t>* mig_bits_ = nullptr;
    void migBitSet(size_t i) {
        if (mig_bits_) mig_bits_[i >> 6].fetch_or(1ULL << (i & 63), std::memory_order_relaxed);
    }

    // ACTIVE/ACTIVE_MONITORING pages counted by the last phase 1.
    std::atomic<size_t> p1_resident_acc_{0};
    size_t resident_pages_last_ = 0;
    static constexpr uint32_t kCgroupMinTicks = 2;  // SMASH_CGROUP_EARLY's shortest cold floor
    // Migration probing (SMASH_MIGRATE_PROBE_PCT, default 0 = off). A page
    // holding a few hot objects among many cold ones never goes cold, so it
    // is never compressed and smash_migrate_hint() never fires for it. Each
    // tick, probeMigration() opens the migration window (restore_mark_) on a
    // rotating pct% of resident pages without compressing them: hot objects
    // the app reads in the window move off; cold ones stay. A page that gives
    // up its whole cap is hot-dense (e.g. a migration destination); it backs
    // off exponentially (probe_level_/probe_skip_) so it is not churned.
    // Read check before compression (SMASH_READ_CHECK, default 1). With
    // soft-dirty write tracking, Phase 3 never moves pages to
    // ACTIVE_MONITORING, so the base-floor escalation (the only pre-compress
    // READ detection) never ran: a page that is read constantly but never
    // written looked cold, was compressed, and refaulted within a tick,
    // dragging its prefetch neighbors with it. Now an ACTIVE page reaching
    // the base floor is armed first (idle bit if privileged, else PROT_NONE
    // via ACTIVE_MONITORING) and compressed only if it stays unread.
    // ── userfaultfd mode (SMASH_UFFD=1, Linux, deferred reclaim) ─────────
    // The PROT_NONE design changes protections on every reclaim (PROT_READ,
    // then PROT_NONE) and every restore (PROT_RW): each mprotect takes the
    // mmap_lock for WRITE and splits VMAs, so a busy compressor stalls the
    // app's page faults (perf: 57% of Redis main-thread blocking was in
    // rwsem_down_write_slowpath under mprotect) and VMAs run into
    // vm.max_map_count. In uffd mode the contiguous arena is registered once
    // for MISSING + WP faults with UFFD_FEATURE_SIGBUS, so faults stay
    // in-thread (SIGBUS into the existing handler):
    //   reclaim  = UFFDIO_MOVE the frame to a scratch page (the arena page
    //              is now MISSING: any access faults and waits on the page
    //              lock), verify the scratch copy, then drop it, or move it
    //              back on a mismatch                             (read lock)
    //   restore  = UFFDIO_COPY of the decompressed page         (read lock)
    //   1st touch/decommitted page = UFFDIO_ZEROPAGE
    // No protection changes, no VMA splits. Pages protected PROT_NONE before
    // a fork (prot_none_) keep the classic path; the child never uses uffd.
    int uffd_ = -1;
    // ── Discards smash does not see (UFFD_EVENT_REMOVE) ──────────────────────
    // A raw madvise(MADV_DONTNEED / MADV_REMOVE) syscall bypasses the libc
    // madvise interposer (the Go runtime scavenges its heap that way). On a
    // page smash had compressed, the zap is a no-op (the page is already
    // MISSING) and the next access restored the OLD contents where the
    // kernel guarantees zeros. Go 1.26 skips zeroing fully scavenged spans
    // (mheap.go initSpan, needZeroAfterSysUnused), so go-ycsb read stale
    // heap metadata ("found pointer to free object", type confusion).
    //
    // External pages smash reclaims through uffd (kExtMiss) are registered on
    // a SECOND userfaultfd, ext_uffd_, opened with UFFD_FEATURE_EVENT_REMOVE:
    // the kernel then tells smash about every DONTNEED / REMOVE of such a
    // range, before it zaps the pages, and blocks the madvise until a reader
    // has read the event. (The arena stays on uffd_: smash's own decommits
    // would otherwise each wait for the reader.) smash never madvises a
    // kExtMiss page itself; the libc interposer path releases every page
    // lock before its syscall. So the madvising thread never holds a page
    // lock the reader could wait for.
    //
    // Protocol (model/SmashRawDiscard.tla, SmashRawDiscard.lean). The kernel
    // queues the event and blocks the madvise (UFFDIO_COPY / ZEROPAGE / MOVE
    // into ext_uffd_ meanwhile fail EAGAIN); the reader's read() releases it;
    // the madvise thread then zaps the range (present PTEs freed, MISSING
    // ones untouched) and returns, with no further signal to smash. So a
    // "discarded?" check made before an effect (COPY, MOVE back, commit) can
    // be overtaken by the zap, and a page smash takes custody of after the
    // read can still be zapped later.
    //   gate      rm_gate_, a writer-preferring rwlock. The reader holds it
    //             exclusively from before read() until every page of the
    //             event is flagged; each effect on a kExtMiss page runs in a
    //             shared section together with its flag check (gateEnter /
    //             gateExit, under the page lock; never a page lock inside).
    //             An effect that fails EAGAIN leaves the section and retries
    //             from the check (the reader needs the gate to release it).
    //   reader    flags every tracked page in the range zpend_ ("the zap may
    //             still come") and every page smash holds the contents of
    //             (any state but ACTIVE) removed_; after releasing the gate,
    //             settles the removed_ pages it can tryLock (zapSettleLocked;
    //             a busy page is left to the restore that holds it).
    //   restore   COPY of the blob (uffdCopy): if removed_, nothing is copied
    //             and the page stays MISSING, i.e. zero (ACTIVE, zero-filled
    //             on its next fault). zapPendingLocked settles a flagged
    //             page early on the fault, prefetch and drain paths.
    //   custody   a page enters smash's custody only in a shared section that
    //             finds zpend_ clear: the snapshot commit (compressPage) and
    //             the reclaim MOVE out (uffdMove from an ext page, also
    //             refused if removed_). MOVE back (restoreScratchLocked) of a
    //             removed_ page drops the frame instead.
    //   zpend_    cleared only on observing the PTE empty, in a shared section
    //             with the clear: a MISSING fault zero-filled (which also
    //             clears removed_), mincore() == 0 before a snapshot, or the
    //             libc path's zero-fill after its own madvise. If a zap is
    //             still outstanding at that point, what smash takes custody
    //             of later is zero plus writes made before the zap, i.e.
    //             concurrent with the madvise, which may keep them.
    //   removed_  cleared when custody ends: a settle (zero), a refused MOVE
    //             or a dropped shadow. A stale flag on an ACTIVE or SHADOW
    //             page is harmless: MOVE out refuses it (and clears it).
    //
    // Remap note: moves smash does not see (UFFD_EVENT_REMAP). A raw mremap
    // (an inline syscall; libc's syscall() is dispatched to the mremap
    // interposer) of a registered range moved its MISSING PTEs to an address
    // smash did not track: the kernel drops the uffd context of the moved
    // VMA unless EVENT_REMAP is on, so every compressed page read zero there
    // (256 of 256 pages measured). ext_uffd_ also has EVENT_REMAP: the moved
    // VMA stays registered, and the kernel holds the mremap until the reader
    // has read the event (model/SmashRawRemap.tla, SmashRawRemap.lean).
    //   re-key    the reader, holding the gate exclusively and the tracking
    //             lock from before its read() until the re-key is done, gives
    //             every tracked page of the old range its new address (same
    //             index: blob, state and flags stay). A page still tracked in
    //             the destination belonged to a mapping the move replaced:
    //             untracked, its blob freed.
    //   effects   the kernel moves the pages without waiting for smash. So
    //             every effect takes the page's address from its index inside
    //             its shared section (uffdCopy / uffdMove / uffdResolve /
    //             zeroFillObservedLocked / custodyAllowedLocked take the
    //             index), never one computed before it. Every ioctl on
    //             ext_uffd_ fails EAGAIN from the start of an mremap until
    //             its event is read (ctx->mmap_changing, under
    //             map_changing_lock), and the section is then excluded until
    //             the re-key: an ioctl in a section either precedes the move
    //             or sees the new address.
    //   MOVE out  must be issued on ext_uffd_ for that EAGAIN, and MOVE needs
    //             its destination on the issuing uffd: an ext page reclaims
    //             into the twin scratch (ext_twin_, on ext_uffd_). Issued on
    //             uffd_ into the scratch, a MOVE at a stale address took
    //             whatever frame was mapped there next (a foreign mapping),
    //             and a verify mismatch then put that frame into our page.
    //   snapshot  the compressor reads an ext page under vm::SnapGuard
    //             (snapRead): a SIGSEGV on a page moved meanwhile lands back
    //             in the reader (skip the page) instead of killing the
    //             process. A snapshot of whatever is at a stale address is
    //             harmless: reclaim compares the moved-out frame with the blob
    //             (reclaimVerify) and puts a mismatch back.
    //   stray     a MISSING fault at an untracked address is zero-filled in a
    //             shared section, after re-checking: a moved page is
    //             untracked at its new address until the re-key.
    // Not covered: classic reclaim (SMASH_UFFD=0, or no UFFDIO_MOVE), where
    // an inline-syscall mremap of a PROT_NONE compressed page still faults
    // at an unknown address (SIGSEGV).
    //   unmap     EVENT_UNMAP too: a raw munmap (or the part of a range an
    //             mremap shrinks away) untracks its pages the same way, so a
    //             later mapping at that address is not taken for them.
    // SMASH_EXT_REMOVE=0 turns all this off (external pages back on uffd_,
    // no events), SMASH_EXT_REMAP=0 only the remap part: negative tests.
    int ext_uffd_ = -1;
    bool ext_remove_ = false;   // ext_uffd_ has EVENT_REMOVE and a reader runs
    std::atomic<uint8_t>* removed_ = nullptr;  // per page idx (external only)
    std::atomic<uint8_t>* zpend_ = nullptr;    // per page idx (external only)
    static constexpr uint32_t kGateW = 1u << 31;
    std::atomic<uint32_t> rm_gate_{0};
    static inline thread_local int t_gate_depth_ = 0;
    std::atomic<uint64_t> rm_events_{0}, rm_pages_{0}, rm_zeroed_{0}, rm_deferred_{0},
        rm_reclaim_drop_{0}, rm_cleared_{0}, rm_refused_{0}, rm_remaps_{0}, rm_remap_pages_{0},
        rm_remap_stale_{0}, rm_unmaps_{0}, rm_stale_busy_{0}, snap_skips_{0};
    static inline thread_local bool t_rm_reader_ = false;
    pthread_t rm_thread_{};
    // The reader runs for the object's lifetime. The process's heap object is
    // never destroyed, but a test that owns a CompressorThread destroys it,
    // and the reader must not outlive it (it reads ext_uffd_, the gate, the
    // VM): ~CompressorThread sets rm_stop_, wakes the reader through
    // rm_wake_fd_ (an eventfd it polls next to ext_uffd_) and joins it.
    int rm_wake_fd_ = -1;
    bool rm_joinable_ = false;
    std::atomic<bool> rm_stop_{false};
    bool extMiss(size_t i) const {
        return ext_wp_ && i >= vm_->contigPages() && (ext_wp_[i] & kExtMiss);
    }
    // The uffd an ioctl on this page must use: ext_uffd_ for an external
    // page registered there for MISSING faults, uffd_ otherwise (arena,
    // scratch, uffd-wp-only external runs).
    int fdForPage(size_t i) const { return (ext_uffd_ >= 0 && extMiss(i)) ? ext_uffd_ : uffd_; }
    // Page index of an ext_uffd_ page, 0 otherwise.
    size_t extIdxForAddr(const void* a) const {
        if (ext_uffd_ < 0 || !vm_) return 0;
        const uintptr_t p = reinterpret_cast<uintptr_t>(a);
        if (p >= vm::g_uffd_lo && p < vm::g_uffd_hi) return 0;
        if (uffd_scratch_ && p >= reinterpret_cast<uintptr_t>(uffd_scratch_) &&
            p < reinterpret_cast<uintptr_t>(uffd_scratch_) +
                    static_cast<size_t>(kFaultSlotCount + 1 + kReclaimBatch) * kPageSize)
            return 0;
        const size_t i = vm_->pageIndex(p);
        return (i != 0 && extMiss(i)) ? i : 0;
    }
    int fdForAddr(const void* a) const { return extIdxForAddr(a) ? ext_uffd_ : uffd_; }
    // The gated ext page an effect targets: the caller's index if it names
    // one (the address it passed may be stale after a raw mremap; the gated
    // section recomputes it), else the page at the address.
    size_t extTarget(size_t idx, const void* a) const {
        if (!ext_remove_) return 0;
        if (idx) return extGated(idx) ? idx : 0;
        return extIdxForAddr(a);
    }
    bool removedFlag(size_t i) const {
        return removed_ && removed_[i].load(std::memory_order_seq_cst) != 0;
    }
    bool zpendFlag(size_t i) const {
        return zpend_ && zpend_[i].load(std::memory_order_seq_cst) != 0;
    }
    bool extGated(size_t i) const { return ext_remove_ && i != 0 && extMiss(i); }
    static void gateRelax(unsigned spin) {
#ifdef __linux__
        if (spin > 64) syscall(SYS_sched_yield);
#else
        (void)spin;
#endif
#if defined(__x86_64__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        asm volatile("yield");
#endif
    }
    // Shared section (re-entrant on a thread: a nested section, e.g. a fault
    // inside one, is part of the outer one).
    void gateEnter() {
        if (t_gate_depth_++ > 0) return;
        for (unsigned spin = 0;; ++spin) {
            uint32_t v = rm_gate_.load(std::memory_order_seq_cst);
            if (!(v & kGateW) &&
                rm_gate_.compare_exchange_weak(v, v + 1, std::memory_order_seq_cst))
                return;
            gateRelax(spin);
        }
    }
    void gateExit() {
        if (--t_gate_depth_ > 0) return;
        rm_gate_.fetch_sub(1, std::memory_order_seq_cst);
    }
    // In a shared section already? An effect that gets EAGAIN retries only
    // from outside every section: an outer section on this thread keeps the
    // reader (which needs the gate exclusively to read the event that ends
    // the EAGAIN) out, so retrying there would never end. Ask BEFORE entering
    // the effect's own section: inside it this is always true, and asked
    // there (as it was) it made every EAGAIN give up at once
    // (model/SmashGateRetry.tla, tests/ext_eagain_test.cpp).
    bool gateNested() const { return t_gate_depth_ > 0; }
    void gateExclusive() {  // the reader only
        rm_gate_.fetch_or(kGateW, std::memory_order_seq_cst);
        for (unsigned spin = 0; (rm_gate_.load(std::memory_order_seq_cst) & ~kGateW) != 0; ++spin)
            gateRelax(spin);
    }
    void gateRelease() { rm_gate_.fetch_and(~kGateW, std::memory_order_seq_cst); }
    struct GateGuard {
        CompressorThread* t;
        bool on;
        GateGuard(CompressorThread* c, bool o) : t(c), on(o) { if (on) t->gateEnter(); }
        ~GateGuard() { if (on) t->gateExit(); }
        GateGuard(const GateGuard&) = delete;
        GateGuard& operator=(const GateGuard&) = delete;
    };
    // Page lock held, removed_[i] set: settle the page for a discard the app
    // made (or is making). A compressed page becomes the zero page; a shadow
    // loses its blob (its frame is zapped by the discard itself; zpend_ keeps
    // it out of custody until that is observed). Either way custody ends:
    // removed_ cleared. A MISSING page in a fault (`missing_fault`) is
    // zero-filled (both flags cleared).
    void zapSettleLocked(size_t i, bool missing_fault) {
        void* a = vm_->pageAddress(i);
        if (!a) return;
        const PageState st = states_->get(i);
        if (st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW) {
            if (deferred_pending_) deferred_pending_[i].store(false, std::memory_order_release);
            if (compressed_[i].data) releaseBlob(i);
            compressed_[i] = {};
            const bool zp = zpendFlag(i);
            resetExternalPageMeta(i);  // clears both flags
            if (zp) zpend_[i].store(1, std::memory_order_seq_cst);
            pstats::onExit(i, pstats::kShadowDiscard);
            states_->set(i, PageState::ACTIVE);
            rm_zeroed_.fetch_add(1, std::memory_order_relaxed);
            if (st == PageState::COMPRESSED && prot_none_ && prot_none_[i]) {
                // PROT_NONE (protected for a fork): make it RW; its frame was
                // dropped, so it faults MISSING -> zero.
                if (makeResidentPageWritable(i, a)) prot_none_[i] = 0;
            } else if (st == PageState::COMPRESSED) {
                // MISSING -> zero page (best effort: else zero on its fault).
                (void)zeroFillObservedLocked(i);
            }
            return;
        }
        if (missing_fault && st == PageState::ACTIVE) zeroFillObservedLocked(i);
    }
    // Page lock held: a MISSING ext page is zero-filled; a successful
    // ZEROPAGE observed the PTE empty, so both flags are cleared with it, in
    // one shared section. EAGAIN (an event not yet read): leave the section
    // and retry.
    bool zeroFillObservedLocked(size_t i) {
        void* a = vm_->pageAddress(i);
        if (!a) return false;
        if (!extGated(i)) return uffdResolve(a);
#ifdef __linux__
        const bool nested = gateNested();  // before the section (see gateNested)
        for (unsigned spin = 0;; ++spin) {
            {
                GateGuard g(this, true);
                a = vm_->pageAddress(i);  // in the section: see the remap note
                if (!a) return false;
                struct uffdio_zeropage z{};
                z.range.start = reinterpret_cast<uintptr_t>(a);
                z.range.len = kPageSize;
                if (syscall(SYS_ioctl, ext_uffd_, UFFDIO_ZEROPAGE, &z) == 0) {
                    removed_[i].store(0, std::memory_order_seq_cst);
                    zpend_[i].store(0, std::memory_order_seq_cst);
                    rm_cleared_.fetch_add(1, std::memory_order_relaxed);
                    return true;
                }
                if (errno == EAGAIN) ext_eagain_.fetch_add(1, std::memory_order_relaxed);
                if (errno != EAGAIN || nested || t_rm_reader_) break;
            }
            gateRelax(spin);
        }
#endif
        if (t_rm_reader_) return false;  // EAGAIN on the reader: MISSING, zero on fault
        return uffdResolve(a);  // EEXIST: present (or a wp marker)
    }
    // Page lock held, before putting contents into page i. True if a discard
    // covered the page: it has been settled (zero), the caller must not
    // restore it. An optimization: uffdCopy re-checks in the gate.
    bool zapPendingLocked(size_t i, bool missing_fault = false) {
        if (!extGated(i)) return false;
        if (!removedFlag(i)) {
            if (missing_fault && states_->get(i) == PageState::ACTIVE && zpendFlag(i)) {
                zeroFillObservedLocked(i);
                return true;
            }
            return false;
        }
        const PageState st = states_->get(i);
        const bool act = st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW ||
                         (missing_fault && st == PageState::ACTIVE);
        if (act) zapSettleLocked(i, missing_fault);
        return act;
    }
    // Page lock held, before a snapshot of ACTIVE ext page i: may it enter
    // custody? A zpend_ page may once the PTE is observed empty (mincore).
    bool custodyAllowedLocked(size_t i) {
        if (!extGated(i) || !zpendFlag(i)) return true;
        void* a = vm_->pageAddress(i);
        if (!a) return false;
#ifdef __linux__
        GateGuard g(this, true);
        a = vm_->pageAddress(i);  // in the section: see the remap note
        if (!a) return false;
        unsigned char v = 1;
        if (syscall(SYS_mincore, a, kPageSize, &v) == 0 && !(v & 1)) {
            zpend_[i].store(0, std::memory_order_seq_cst);
            rm_cleared_.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
#endif
        return false;
    }
    // Read by app threads (fault handler, detach / pin paths) while uffdInit
    // sets it: atomic. Set once uffd_, uffd_scratch_ and prot_none_ are in
    // place and the fd is published, before the zero-fill pass.
    std::atomic<bool> uffd_mode_{false};
    bool uffd_init_done_ = false;
    uint8_t* prot_none_ = nullptr;
    char* uffd_scratch_ = nullptr;  // one page per fault slot, uffd-registered
    // The twin of the scratch area (same length), registered MISSING on
    // ext_uffd_: an ext page's reclaim MOVEs its frame there instead of into
    // the scratch, so the MOVE is issued on ext_uffd_ (MOVE needs its
    // destination on the issuing uffd) and fails EAGAIN while a raw mremap /
    // munmap is in flight (see the remap note at ext_uffd_). Its frames are
    // dropped by dropTwin(), outside any gated section.
    char* ext_twin_ = nullptr;
    // Twin drops without an event (dropTwin). A madvise of a range registered
    // on ext_uffd_ queues a REMOVE event: the madvise blocks until the reader
    // has read it, and every ioctl on ext_uffd_ (an app's restore COPY, a
    // reclaim MOVE, a ZEROPAGE) fails EAGAIN meanwhile (mmap_changing). On
    // HotSpot every REMOVE event the reader read came from these drops (#207).
    // So the dropped range is unregistered first: the madvise of an
    // unregistered range queues no event; it is registered again before the
    // owner's next MOVE into it. Only the range's owner MOVEs into it (the
    // fault slot's twin page, or the batch twin under rbatch_busy_), and it
    // drops synchronously, so no MOVE into the range runs while it is
    // unregistered. A failed re-register leaves it unregistered: a MOVE into
    // it then fails EINVAL, registers the page and retries once (uffdMove);
    // if that fails too the shadow is discarded and the page stays live
    // (model/SmashTwinDrop.tla, RegFail). The MOVE is never issued on the
    // event-less uffd_ instead (that is `_scratchmove_buggy` of
    // SmashRawRemap: a foreign frame at a stale address). The probe page of
    // vm::extChangeWait() is never in a dropped range.
    // SMASH_TWIN_UNREG=0: the old drop, with its event (A/B and tests).
    bool twin_unreg_ = true;
    std::atomic<uint64_t> twin_drops_{0}, twin_drop_ns_{0}, twin_reg_fail_{0}, rm_twin_events_{0},
        ext_eagain_{0};
    void dropTwin(char* p, size_t len) {
#ifdef __linux__
        const uint64_t t0 = pstats::monoNs();
        bool done = false;
        if (twin_unreg_) {
            struct uffdio_range r{};
            r.start = reinterpret_cast<uintptr_t>(p);
            r.len = len;
            if (ioctlRaw(ext_uffd_, UFFDIO_UNREGISTER, &r) == 0) {
                syscall(SYS_madvise, p, len, MADV_DONTNEED);  // no event: not registered
                (void)twinRegister(p, len);
                done = true;
            }
        }
        if (!done) syscall(SYS_madvise, p, len, MADV_DONTNEED);
        twin_drops_.fetch_add(1, std::memory_order_relaxed);
        twin_drop_ns_.fetch_add(pstats::monoNs() - t0, std::memory_order_relaxed);
#else
        (void)p; (void)len;
#endif
    }
    // (Re-)register a twin range MISSING on ext_uffd_. False (counted in
    // twin_reg_fail_) leaves it unregistered: see dropTwin.
    bool twinRegister(char* p, size_t len) {
#ifdef __linux__
#ifdef SMASH_TEST_HOOKS
        // twin_reg_fail: fail this many re-registers (twin_regfail test).
        if (testHooks().twin_reg_fail.load(std::memory_order_relaxed) > 0 &&
            testHooks().twin_reg_fail.fetch_sub(1, std::memory_order_relaxed) > 0) {
            twin_reg_fail_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
#endif
        struct uffdio_register reg{};
        reg.range.start = reinterpret_cast<uintptr_t>(p);
        reg.range.len = len;
        reg.mode = UFFDIO_REGISTER_MODE_MISSING;
        if (ioctlRaw(ext_uffd_, UFFDIO_REGISTER, &reg) == 0) return true;
        twin_reg_fail_.fetch_add(1, std::memory_order_relaxed);
#else
        (void)p; (void)len;
#endif
        return false;
    }
    // Drop one scratch page's frame: a twin page through dropTwin.
    void dropScratch(void* page) {
        if (isTwin(page)) dropTwin(static_cast<char*>(page), kPageSize);
        else uffdDrop(page);
    }
    bool isTwin(const void* p) const {
        const uintptr_t a = reinterpret_cast<uintptr_t>(p), b = reinterpret_cast<uintptr_t>(ext_twin_);
        return ext_twin_ && a >= b && a < b + scratchPages() * kPageSize;
    }
    // The scratch page an ext page i reclaims into: its twin.
    void* reclaimScratch(void* scratch, size_t i) const {
        return (ext_twin_ && extGated(i)) ? static_cast<void*>(extTwin(scratch)) : scratch;
    }
    static constexpr size_t scratchPages() { return static_cast<size_t>(kFaultSlotCount + 1 + kReclaimBatch); }
    char* extTwin(void* scratch) const {
        const uintptr_t p = reinterpret_cast<uintptr_t>(scratch);
        const uintptr_t b = reinterpret_cast<uintptr_t>(uffd_scratch_);
        if (!ext_twin_ || !uffd_scratch_ || p < b || p >= b + scratchPages() * kPageSize) return nullptr;
        return ext_twin_ + (p - b);
    }
    // Batched shadow reclaim: each uffd reclaim used to cost three TLB
    // flushes (WP clear, MOVE, scratch madvise), each an IPI to every CPU
    // running the app. After an idle period Phase B reclaims a whole-heap
    // shadow batch at once; perf on Redis: 19.5% of the main thread in
    // asm_sysvec_call_function_single for ~1 s, p50 doubled. reclaimBatch()
    // clears WP once per contiguous run and drops the scratch frames with one
    // madvise per batch, leaving one flush (the MOVE) per page.
    static constexpr int kReclaimBatch = 64;
    char* uffd_rbatch_ = nullptr;   // kReclaimBatch uffd-registered scratch pages
    std::atomic<bool> rbatch_busy_{false};
    // Write tracking without clear_refs (x86: uffd-wp): the arena is also
    // registered for async write-protect, and one PAGEMAP_SCAN per tick
    // returns the pages written since the last scan and re-protects them,
    // under mmap_lock READ. clear_refs (soft-dirty) holds mmap_lock WRITE for
    // its whole page-table walk: ~2.3 ms per tick on a 400 MB Redis, stalling
    // every app page fault behind it (the residual p99.9 tail).
    bool wp_scan_ = false;
    std::atomic<uint64_t> uffd_move_fail_{0}, uffd_move_ok_{0}, uffd_copy_fail_{0};
    // A page smash reclaims with UFFDIO_MOVE and restores with UFFDIO_COPY:
    // the arena, and every external page whose range is registered with
    // smash's uffd for MISSING faults (ext_wp_ & kExtMiss, see
    // registerExternalRun).
    bool uffdPage(size_t i) const {
        return uffd_mode_ && (i < vm_->contigPages() || (ext_wp_ && (ext_wp_[i] & kExtMiss)));
    }
    // Record that a still-ACTIVE uffd page was armed PROT_NONE (read-check
    // fallback). compressPage's deferred snapshot skips the PROT_RW mprotect
    // for uffd pages unless prot_none_ says otherwise, so an unrecorded arm
    // makes the worker read a PROT_NONE page and SIGSEGV (seen under a
    // cgroup memory cap, run as root: the idle-page read check falls back to
    // PROT_NONE whenever the page is swapped out and has no PFN).
    void notePageProtNone(size_t i) {
        if (uffdPage(i)) prot_none_[i] = 1;
    }
    // UFFDIO_MOVE refused this page (EBUSY: not exclusively owned, e.g. still
    // shared copy-on-write with a fork child, or pinned). Retrying MOVE every
    // tick left it in COMPRESSED_SHADOW indefinitely: the blob AND the page
    // resident, so compressing it cost memory instead of saving it. Reclaiming
    // it some other way would not help either: the child still maps the frame,
    // so dropping the parent's mapping frees nothing. (Routing it to the
    // classic drop path instead was tried and made fork children read wrong
    // data, 6-17/20 fork_stress runs on 2 cores.) Discard the shadow copy and
    // back off; the page compresses again once it is cold and unshared.
    // Page lock held; the caller unlocks.
    // True from pauseForFork() until the fork completes. pauseForFork caps
    // its wait for an in-flight tick (so a stuck tick can't deadlock fork()),
    // so a tick that outlives the cap could MOVE a page out (making it
    // MISSING) after uffdPrepareFork() passed it; the child, which has no
    // uffd, would then read that page as zeros. Checked under the page lock
    // (which uffdPrepareFork also takes) after paused_ is set.
    bool forkPending() const { return paused_.load(std::memory_order_seq_cst); }
    void noteMoveRefused(size_t i) {
        // Custody ends (the frame stays; zpend_ keeps a pending zap's page
        // out of custody): no removed_ left behind (see ext_uffd_).
        if (removed_) removed_[i].store(0, std::memory_order_seq_cst);
        releaseBlob(i);
        compressed_[i] = {};
        shadow_tick_[i] = 0;
        if (page_tier_) page_tier_[i] = kTierNone;
        cold_count_[i] = 0;
        if (compress_fail_count_ && compress_fail_count_[i] < 255)
            compress_fail_count_[i] = compress_fail_count_[i] + 1;
        pstats::onExit(i, pstats::kShadowDiscard);
        states_->set(i, PageState::ACTIVE);
    }
    // In handleFault: this fault is a uffd MISSING fault (SIGBUS); a SIGSEGV
    // is a protection fault and takes the classic path.
    bool uffdFault(size_t i) const { return uffdPage(i) && vm::faultSignal() == SIGBUS; }
    void* scratchPage(int slot) const { return uffd_scratch_ + static_cast<size_t>(slot) * kPageSize; }
    // smash's own ioctls bypass libsmash's exported ioctl() (which watches
    // for an app's UFFDIO_REGISTER, see linux_syscall_wrappers.cpp).
    static long ioctlRaw(int fd, unsigned long req, void* arg) {
#ifdef __linux__
        return syscall(SYS_ioctl, fd, req, arg);
#else
        (void)fd; (void)req; (void)arg;
        return -1;  // only the Linux uffd / pagemap paths use it
#endif
    }
    // uffd messages print only when SMASH_UFFD was set explicitly; the
    // default (try uffd, fall back quietly) must not write to the app's stderr.
    bool uffd_verbose_ = false;
    void uffdLog(const char* msg) const {
        if (uffd_verbose_) (void)!write(2, msg, std::strlen(msg));
    }
#ifdef __linux__
    // Set by uffdCopy when it refused to restore a discarded page (left it
    // MISSING, i.e. zero); read by restoreScratchLocked.
    static inline thread_local bool t_copy_dropped_ = false;
    bool uffdCopy(void* dst, const void* src, bool exist_ok = false, size_t dst_idx = 0) {
        struct uffdio_copy c{};
        c.dst = reinterpret_cast<uintptr_t>(dst);
        c.src = reinterpret_cast<uintptr_t>(src);
        c.len = kPageSize;
        c.mode = 0;
        t_copy_dropped_ = false;
        if (const size_t ei = extTarget(dst_idx, dst)) {
            // ext page: the check and the COPY in one shared section (see
            // ext_uffd_). Discarded: copy nothing; the page stays MISSING and
            // reads zero (ACTIVE: zero-filled on its next fault).
            const bool nested = gateNested();  // before the section (see gateNested)
            for (unsigned spin = 0;; ++spin) {
                {
                    GateGuard g(this, true);
                    // The address in the section: a raw mremap may have moved
                    // the page (see the remap note at ext_uffd_).
                    void* cur = vm_->pageAddress(ei);
                    if (!cur) { errno = ENOENT; break; }
                    c.dst = reinterpret_cast<uintptr_t>(cur);
                    if (removedFlag(ei)) {
                        removed_[ei].store(0, std::memory_order_seq_cst);
                        rm_zeroed_.fetch_add(1, std::memory_order_relaxed);
                        t_copy_dropped_ = true;
                        // The zero page, so a kernel access (a syscall-guard
                        // pin) finds the page present. EAGAIN: left MISSING,
                        // zero-filled on its next fault.
                        struct uffdio_zeropage z{};
                        z.range.start = c.dst;
                        z.range.len = kPageSize;
                        if (syscall(SYS_ioctl, ext_uffd_, UFFDIO_ZEROPAGE, &z) == 0)
                            zpend_[ei].store(0, std::memory_order_seq_cst);  // observed empty
                        return true;
                    }
                    if (syscall(SYS_ioctl, ext_uffd_, UFFDIO_COPY, &c) == 0) return true;
                    if (errno == EAGAIN) ext_eagain_.fetch_add(1, std::memory_order_relaxed);
                    if (errno != EAGAIN || nested) break;
                    c.copy = 0;
                }
                gateRelax(spin);
            }
        } else {
            for (int tries = 0; tries < 64; ++tries) {
                if (syscall(SYS_ioctl, fdForAddr(dst), UFFDIO_COPY, &c) == 0) return true;
                if (errno != EAGAIN) break;
                c.copy = 0;
            }
        }
        if (exist_ok && errno == EEXIST) return true;
        const int err = errno;
        uffd_copy_fail_.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<int> warned{0};
        if (warned.fetch_add(1, std::memory_order_relaxed) == 0) {
            char b[160];
            const uintptr_t d = reinterpret_cast<uintptr_t>(dst);
            const bool arena = vm_ && vm_->contains(d);
            const size_t pi = arena ? vm_->pageIndex(d) : 0;
            int n = smash::safe_snprintf(b, sizeof(b),
                                         "[smash] UFFDIO_COPY failed (errno %d, copy %lld, page %lld, state %d)\n",
                                         err, static_cast<long long>(c.copy), arena ? static_cast<long long>(pi) : -1LL,
                                         arena && states_ ? static_cast<int>(states_->get(pi)) : -1);
            if (n > 0) (void)!write(2, b, (size_t)n);
        }
        errno = err;
        return false;
    }
    // Missing page → zero page. Already present (a racing fault resolved
    // it, or a reclaim moved the frame back) → nothing to do.
    // With the page's index (`idx`, an ext page): the address is taken in a
    // shared section (see the remap note at ext_uffd_); untracked meanwhile:
    // nothing to do.
    bool uffdResolve(void* page, size_t idx) {
        if (const size_t ei = extTarget(idx, page)) {
            GateGuard g(this, true);
            void* cur = vm_->pageAddress(ei);
            return cur ? uffdResolve(cur) : true;
        }
        return uffdResolve(page);
    }
    bool uffdResolve(void* page) {
        struct uffdio_zeropage z{};
        z.range.start = reinterpret_cast<uintptr_t>(page);
        z.range.len = kPageSize;
        const int fd = fdForAddr(page);
        if (syscall(SYS_ioctl, fd, UFFDIO_ZEROPAGE, &z) == 0) return true;
        if (errno == EEXIST && wp_scan_) {
            // Present page, or a uffd-wp marker left by a zap: clearing wp
            // removes the marker; then zero-fill if it is really empty.
            uffdWp(page, false);
            z.zeropage = 0;
            if (syscall(SYS_ioctl, fd, UFFDIO_ZEROPAGE, &z) == 0) return true;
        }
        return errno == EEXIST || errno == EAGAIN;
    }
    bool uffdWp(void* page, bool on, size_t len = kPageSize) {
        struct uffdio_writeprotect w{};
        w.range.start = reinterpret_cast<uintptr_t>(page);
        w.range.len = len;
        w.mode = on ? UFFDIO_WRITEPROTECT_MODE_WP : 0;
        return syscall(SYS_ioctl, fdForAddr(page), UFFDIO_WRITEPROTECT, &w) == 0;
    }
    // Atomically move one frame src → dst (dst must be MISSING).
    bool uffdMove(void* dst, void* src, size_t dst_idx = 0, size_t src_idx = 0) {
        struct uffdio_move m{};
        m.dst = reinterpret_cast<uintptr_t>(dst);
        m.src = reinterpret_cast<uintptr_t>(src);
        m.len = kPageSize;
        m.mode = 0;
        const size_t src_ext = extTarget(src_idx, src);
        const size_t dst_ext = extTarget(dst_idx, dst);
        // The destination's uffd. An ext page's MOVE out goes into its twin
        // scratch, on ext_uffd_ (see ext_twin_).
        const int fd = (dst_ext || isTwin(dst)) ? ext_uffd_ : fdForAddr(dst);
        if (src_ext || dst_ext) {
            // See ext_uffd_: the flag check and the MOVE in one shared
            // section. Out of an ext page (custody begins): refused while a
            // discard may still zap it (zpend_) or has covered it (removed_;
            // cleared: the caller drops the shadow). Back into one: a
            // removed_ page gets nothing (ECANCELED; the caller drops the
            // frame and the page stays MISSING, i.e. zero).
            const bool nested = gateNested();  // before the section (see gateNested)
            bool rereg = false;  // the twin page re-registered once (see dropTwin)
            for (unsigned spin = 0;; ++spin) {
                {
                    GateGuard g(this, true);
                    // Addresses in the section (see the remap note at ext_uffd_).
                    void* cs = src_ext ? vm_->pageAddress(src_ext) : src;
                    void* cd = dst_ext ? vm_->pageAddress(dst_ext) : dst;
                    if (!cs || !cd) { errno = ENOENT; return false; }
                    m.src = reinterpret_cast<uintptr_t>(cs);
                    m.dst = reinterpret_cast<uintptr_t>(cd);
                    if (src_ext && (removedFlag(src_ext) || zpendFlag(src_ext))) {
                        removed_[src_ext].store(0, std::memory_order_seq_cst);
                        rm_refused_.fetch_add(1, std::memory_order_relaxed);
                        errno = ECANCELED;
                        return false;
                    }
                    if (dst_ext && removedFlag(dst_ext)) {
                        rm_reclaim_drop_.fetch_add(1, std::memory_order_relaxed);
                        errno = ECANCELED;
                        return false;
                    }
                    if (src_ext && ext_twin_ && !isTwin(dst)) { errno = EINVAL; return false; }
                    m.move = 0;
                    if (syscall(SYS_ioctl, fd, UFFDIO_MOVE, &m) == 0) return true;
                    if (errno == EAGAIN) ext_eagain_.fetch_add(1, std::memory_order_relaxed);
                    // EINVAL into a twin page: its re-register after a drop
                    // failed (see dropTwin). Register it (outside the
                    // section) and retry once; still EINVAL: refused.
                    if (errno == EINVAL && src_ext && isTwin(dst) && !rereg) {
                        rereg = true;
                        goto reregister;
                    }
                    if (errno != EAGAIN || nested) return false;
                }
                gateRelax(spin);
                continue;
            reregister:  // outside the section: REGISTER takes mmap_write_lock
                if (!twinRegister(static_cast<char*>(dst), kPageSize)) { errno = EINVAL; return false; }
            }
        }
        for (int tries = 0; tries < 16; ++tries) {
            m.move = 0;
            if (syscall(SYS_ioctl, fd, UFFDIO_MOVE, &m) == 0) return true;
            if (errno != EAGAIN) return false;
        }
        return false;
    }
    static void uffdDrop(void* page) {
        syscall(SYS_madvise, page, kPageSize, MADV_DONTNEED);  // never MADV_FREE here
    }
    // Will uffdInit() turn uffd reclaim on? Its preconditions plus a
    // capability probe; called during heap construction (SMASH_TRACK_EXTERNAL
    // auto), so no allocation and no dlsym.
public:
    bool uffdReclaimPlanned() const {
#ifdef __linux__
        if (observe_ || !vm_) return false;
        const char* e = std::getenv("SMASH_UFFD");
        if (e && e[0] == '0') return false;
        const char* mf = std::getenv("SMASH_MADV_FREE");
        if (!isDeferredReclaimMode() || (mf && mf[0] == '1') || vm_->contigPages() == 0) return false;
        return vm::uffdMoveSupported();
#else
        return false;
#endif
    }
private:
    void uffdInit() {
        if (uffd_init_done_) return;
        uffd_init_done_ = true;
        // Every way out but success: smash never registers memory with a uffd
        // in this process, so the madvise wrapper may leave MADV_FREE alone.
        struct OffUnlessOn {
            const std::atomic<bool>& on;
            ~OffUnlessOn() {
                if (!on.load(std::memory_order_relaxed)) vm::g_uffd_off.store(true, std::memory_order_release);
            }
        } off_unless_on{uffd_mode_};
        if (observe_) return;  // observe mode never reclaims: no uffd registration
        // Default on where the kernel supports it (UFFDIO_MOVE: Linux 6.8+);
        // SMASH_UFFD=0 opts out, SMASH_UFFD=1 also reports why it is off.
        const char* e = std::getenv("SMASH_UFFD");
        if (e && e[0] == '0') return;
        uffd_verbose_ = e && e[0] == '1';
        const char* mf = std::getenv("SMASH_MADV_FREE");
        if (!isDeferredReclaimMode() || (mf && mf[0] == '1') || vm_->contigPages() == 0) {
            uffdLog("[smash] SMASH_UFFD needs deferred reclaim and MADV_DONTNEED; off\n");
            return;
        }
        int fd = static_cast<int>(syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY));
        if (fd < 0) fd = static_cast<int>(syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK));
        if (fd < 0) { uffdLog("[smash] SMASH_UFFD: userfaultfd() failed; off\n"); return; }
        struct uffdio_api api{};
        api.api = UFFD_API;
        // WP_ASYNC only, NOT WP_UNPOPULATED: that feature lets the scan put
        // uffd-wp markers on empty PTEs, after which a dropped (compressed)
        // page no longer takes a clean MISSING fault (seen: fault loops).
        api.features = UFFD_FEATURE_SIGBUS | UFFD_FEATURE_MOVE | UFFD_FEATURE_WP_ASYNC;
        bool wp = true;
        {
            const char* w = std::getenv("SMASH_UFFD_WP_SCAN");
            if (w && w[0] == '0') wp = false;
        }
        if (!wp || ioctlRaw(fd, UFFDIO_API, &api) != 0) {
            // No async WP (e.g. arm64 6.8): UFFDIO_API is once per fd.
            close(fd);
            fd = static_cast<int>(syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY));
            if (fd < 0) fd = static_cast<int>(syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK));
            if (fd < 0) { uffdLog("[smash] SMASH_UFFD: userfaultfd() failed; off\n"); return; }
            api = {};
            api.api = UFFD_API;
            api.features = UFFD_FEATURE_SIGBUS | UFFD_FEATURE_MOVE;
            wp = false;
            if (ioctlRaw(fd, UFFDIO_API, &api) != 0) {
                uffdLog("[smash] SMASH_UFFD: UFFDIO_API failed (needs Linux 6.8 for MOVE); off\n");
                close(fd);
                return;
            }
        }
        auto fail = [&](const char* what) {
            char b[160];
            int n = smash::safe_snprintf(b, sizeof(b), "[smash] SMASH_UFFD: %s failed (errno %d); off\n", what, errno);
            if (n > 0 && uffd_verbose_) (void)!write(2, b, (size_t)n);
            close(fd);
        };
        // Scratch: one page per fault slot plus one for the self-test.
        const size_t scratch_len = static_cast<size_t>(kFaultSlotCount + 1 + kReclaimBatch) * kPageSize;
        // rawMmap, not mmap: under SMASH_TRACK_EXTERNAL=1 libsmash's own PLT
        // mmap re-enters its interposer and would register the scratch as an
        // external app page; Phase 2 then reads its unpopulated uffd-MISSING
        // pages and takes a fatal SIGBUS (UFFD_FEATURE_SIGBUS). See #84.
        void* sc = vm::rawMmap(nullptr, scratch_len, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS);
        if (sc == MAP_FAILED) return fail("scratch mmap");
        BootstrapAlloc::instance().noteForeign(sc, scratch_len, "uffd_scratch");
        struct uffdio_register sreg{};
        sreg.range.start = reinterpret_cast<uintptr_t>(sc);
        sreg.range.len = scratch_len;
        sreg.mode = UFFDIO_REGISTER_MODE_MISSING;
        if (ioctlRaw(fd, UFFDIO_REGISTER, &sreg) != 0) { vm::rawMunmap(sc, scratch_len); return fail("scratch REGISTER"); }
        uffd_ = fd;
        uffd_scratch_ = static_cast<char*>(sc);
        uffd_rbatch_ = uffd_scratch_ + static_cast<size_t>(kFaultSlotCount + 1) * kPageSize;
        // Self-test MOVE within the scratch area: fill page A (a MISSING
        // fault here would be fatal, so populate it with UFFDIO_COPY), move
        // it to page B, check B, drop B.
        {
            alignas(64) static unsigned char pat[kPageSize];
            for (size_t k = 0; k < kPageSize; ++k) pat[k] = static_cast<unsigned char>(k * 7 + 3);
            char* A = uffd_scratch_ + static_cast<size_t>(kFaultSlotCount - 1) * kPageSize;
            char* B = uffd_scratch_ + static_cast<size_t>(kFaultSlotCount) * kPageSize;
            const bool ok = uffdCopy(A, pat) && uffdMove(B, A) && std::memcmp(B, pat, kPageSize) == 0;
            uffdDrop(B);
            if (!ok) {
                uffd_ = -1; uffd_scratch_ = nullptr; uffd_rbatch_ = nullptr;
                vm::rawMunmap(sc, scratch_len);
                return fail("UFFDIO_MOVE self-test");
            }
        }
        // The arena last: from this REGISTER on, a MISSING arena page that
        // an app thread touches faults until uffd_mode_ is set below (the
        // ACTIVE fault path retries), and one the kernel touches fails
        // (EFAULT) until the zero-fill pass maps it.
        struct uffdio_register reg{};
        reg.range.start = reinterpret_cast<uintptr_t>(vm_->base());
        reg.range.len = vm_->contigPages() * kPageSize;
        reg.mode = UFFDIO_REGISTER_MODE_MISSING | (wp ? UFFDIO_REGISTER_MODE_WP : 0);
        if (ioctlRaw(fd, UFFDIO_REGISTER, &reg) != 0) {
            uffd_ = -1; uffd_scratch_ = nullptr; uffd_rbatch_ = nullptr;
            vm::rawMunmap(sc, scratch_len);
            return fail("arena REGISTER");
        }
        wp_scan_ = wp;
        prot_none_ = bootstrapArray<uint8_t>(vm_->totalPages(), "pp_prot_none");
        vm::g_uffd_wp = wp;
        vm::g_uffd_lo = reinterpret_cast<uintptr_t>(vm_->base());
        vm::g_uffd_hi = vm::g_uffd_lo + vm_->contigPages() * kPageSize;
        // App threads may be allocating and freeing right now (a thread a
        // shared library's constructor started runs before libsmash's
        // constructor gets here). Every page they make MISSING must end up
        // mapped to the zero page, or a kernel-mode access to it fails with
        // EFAULT (read() into a fresh malloc block) for good:
        // - a commit (fresh pages, MISSING from the start) checks the fd and
        //   advances the watermark under commit_lock_. Publish under the
        //   same lock and read the watermark there: a commit either sees the
        //   fd and fills its own range, or is below `committed`. (Before: a
        //   plain fd store, then a load of the bump pointer, which the
        //   commit had advanced before its fd check. Correct if the two
        //   threads' accesses interleave, but the CPU may perform the load
        //   before the store is visible (store buffering, allowed on x86 as
        //   on arm64): both then miss each other's write.)
        // - a drop (decommitPages) checks the fd after its madvise, behind a
        //   seq_cst fence that pairs with the one below: it either sees the
        //   fd, or its page is MISSING when the pass below reaches it.
        // - an app's MADV_FREE of a tracked page: the madvise wrapper turns
        //   it into DONTNEED unless vm::g_uffd_off (see there).
        // model/SmashUffdPublish.tla, SmashUffdPublish.lean.
        const size_t committed = vm_->publishUnderCommitLock(
            [&] { vm::g_uffd_fd.store(fd, std::memory_order_seq_cst); });
        std::atomic_thread_fence(std::memory_order_seq_cst);
        uffd_mode_.store(true, std::memory_order_seq_cst);
        // Everything committed so far that was never touched is MISSING:
        // map it to the zero page (present pages are skipped).
        vm::uffdZeroFill(vm_->base(), committed * kPageSize);
        vm::FaultHandler::ensureInstalledIfRunning();  // own SIGBUS now
        extUffdInit(wp_scan_);
        uffdLog(wp_scan_ ? "[smash] userfaultfd mode on (MOVE reclaim, UFFDIO_COPY restore, PAGEMAP_SCAN writes)\n"
                         : "[smash] userfaultfd mode on (MOVE reclaim, UFFDIO_COPY restore)\n");
    }
    // The external-page uffd (see ext_uffd_). Called at the end of a
    // successful uffdInit, before any external range is registered.
    void extUffdInit(bool wp) {
#ifdef __linux__
        if (!cfg_ext_uffd_) return;
        const char* e = std::getenv("SMASH_EXT_REMOVE");
        const bool want_remove = !(e && e[0] == '0');
        if (!want_remove) return;  // negative tests: external pages on uffd_, no events
        if (const char* tu = std::getenv("SMASH_TWIN_UNREG")) twin_unreg_ = tu[0] != '0';
        int fd = static_cast<int>(syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY));
        if (fd < 0) fd = static_cast<int>(syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK));
        if (fd < 0) { ext_uffd_fallback(); return; }
#ifdef SMASH_TEST_HOOKS
        if (const char* sd = std::getenv("SMASH_TEST_SNAP_DELAY_US")) s_test_snap_delay_us_ = std::atol(sd) % 1000000;
#endif
        // SMASH_EXT_REMAP=0: no UFFD_EVENT_REMAP (negative tests only).
        const char* er = std::getenv("SMASH_EXT_REMAP");
        const bool want_remap = !(er && er[0] == '0');
        struct uffdio_api api{};
        api.api = UFFD_API;
        api.features = UFFD_FEATURE_SIGBUS | UFFD_FEATURE_MOVE | UFFD_FEATURE_EVENT_REMOVE |
                       (want_remap ? UFFD_FEATURE_EVENT_REMAP | UFFD_FEATURE_EVENT_UNMAP : 0) |
                       (wp ? UFFD_FEATURE_WP_ASYNC : 0);
        if (ioctlRaw(fd, UFFDIO_API, &api) != 0) { close(fd); ext_uffd_fallback(); return; }
        if (want_remap) {
            // The twin scratch (see ext_twin_), the same flags as the scratch.
            // One more page: the probe of vm::extChangeWait(), kept present.
            const size_t tl = (scratchPages() + 1) * kPageSize;
            void* tw = vm::rawMmap(nullptr, tl, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS);
            struct uffdio_register treg{};
            treg.range.start = reinterpret_cast<uintptr_t>(tw);
            treg.range.len = tl;
            treg.mode = UFFDIO_REGISTER_MODE_MISSING;
            if (tw == MAP_FAILED || !tw || ioctlRaw(fd, UFFDIO_REGISTER, &treg) != 0) {
                if (tw && tw != MAP_FAILED) vm::rawMunmap(tw, tl);
                close(fd);
                ext_uffd_fallback();
                return;
            }
            BootstrapAlloc::instance().noteForeign(tw, tl, "uffd_ext_twin");
            ext_twin_ = static_cast<char*>(tw);
            struct uffdio_zeropage pz{};
            pz.range.start = reinterpret_cast<uintptr_t>(ext_twin_) + scratchPages() * kPageSize;
            pz.range.len = kPageSize;
            if (ioctlRaw(fd, UFFDIO_ZEROPAGE, &pz) == 0)
                vm::g_uffd_ext_probe.store(pz.range.start, std::memory_order_release);
        }
        removed_ = bootstrapArray<std::atomic<uint8_t>>(vm_->totalPages(), "pp_removed");
        zpend_ = bootstrapArray<std::atomic<uint8_t>>(vm_->totalPages(), "pp_zpend");
        if (!removed_ || !zpend_) { close(fd); ext_uffd_fallback(); return; }
        ext_uffd_ = fd;
        vm::g_uffd_ext_fd.store(fd, std::memory_order_seq_cst);
        // The reader must run before the first registration: from then on
        // every discard madvise of a registered range waits for it.
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 128 * 1024);
        rm_wake_fd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        const bool ok = rm_wake_fd_ >= 0 &&
                        pthread_create(&rm_thread_, &at, removeReaderEntry, this) == 0;
        pthread_attr_destroy(&at);
        if (!ok) {
            vm::g_uffd_ext_fd.store(-1, std::memory_order_seq_cst);
            ext_uffd_ = -1;
            close(fd);
            if (rm_wake_fd_ >= 0) { close(rm_wake_fd_); rm_wake_fd_ = -1; }
            ext_uffd_fallback();
            return;
        }
        rm_joinable_ = true;  // joined by ~CompressorThread (stopRemoveReader)
        ext_remove_ = true;
#else
        (void)wp;
#endif
    }
    // No REMOVE events: external pages must not use uffd reclaim (a raw
    // discard of a compressed page would resurrect its old contents);
    // registerExternalRun keeps them on the classic path, where the Go
    // runtime's own mappings are not tracked at all (external_track.h).
    void ext_uffd_fallback() {
        cfg_ext_uffd_ = false;
        uffdLog("[smash] SMASH_UFFD: no UFFD_EVENT_REMOVE for external pages; classic reclaim for them\n");
    }
    // Stop and join the REMOVE-event reader (see rm_wake_fd_). Only for an
    // object being destroyed: a discard madvise of a registered range waits
    // for a reader, so a live heap must keep its reader running.
    void stopRemoveReader() {
#ifdef __linux__
        if (!rm_joinable_) return;
        rm_stop_.store(true, std::memory_order_release);
        const uint64_t one = 1;
        (void)!write(rm_wake_fd_, &one, sizeof(one));
        pthread_join(rm_thread_, nullptr);
        rm_joinable_ = false;
        close(rm_wake_fd_);
        rm_wake_fd_ = -1;
#endif
    }
public:
    ~CompressorThread() { stopRemoveReader(); }
private:
#ifdef __linux__
    static void* removeReaderEntry(void* arg) {
        t_rm_reader_ = true;
        prctl(PR_SET_NAME, "smash-rmevents", 0, 0, 0);  // ps / test_stop_no_drain find it by name
        static_cast<CompressorThread*>(arg)->removeReaderLoop();
        return nullptr;
    }
    void removeReaderLoop() {
        constexpr int kMsgs = 32;
        constexpr int kDefer = 512;
        struct uffd_msg msgs[kMsgs];
        size_t defer[kDefer];
        size_t stale[kDefer];
        for (;;) {
            struct pollfd pfd[2] = {{ext_uffd_, POLLIN, 0}, {rm_wake_fd_, POLLIN, 0}};
            const int pr = static_cast<int>(syscall(SYS_ppoll, pfd, 2, nullptr, nullptr, 0));
            if (rm_stop_.load(std::memory_order_acquire)) return;
            if (pr < 0 && errno != EINTR) return;
            if (pr <= 0 || pfd[0].revents == 0) continue;  // only the wake fd: spurious
#ifdef SMASH_TEST_HOOKS
            if (const uint32_t us = testHooks().rm_delay_us.load(std::memory_order_relaxed)) {
                struct timespec ts{static_cast<time_t>(us / 1000000), static_cast<long>(us % 1000000) * 1000};
                syscall(SYS_nanosleep, &ts, nullptr);  // the event stays unread (ext_eagain_test)
            }
#endif
            // Exclusive from before the read that releases the madvising
            // thread until every page of the event is flagged: no effect on
            // an ext page falls between the two (see ext_uffd_). No page lock
            // is taken in here.
            int nd = 0, ns = 0;
            gateExclusive();
            // The tracking lock too, from before the read until the re-key
            // (UFFD_EVENT_REMAP): the read lets the mremap return, and an
            // mmap at the old address must not find the moved pages there.
            // (No holder of the tracking lock waits for the gate or makes a
            // syscall that waits for this reader.)
            if (ext_twin_) vm_->lockTracking();
            const ssize_t n = read(ext_uffd_, msgs, sizeof(msgs));
            if (n > 0) {
                const int cnt = static_cast<int>(static_cast<size_t>(n) / sizeof(struct uffd_msg));
                for (int m = 0; m < cnt; ++m) {
                    if (msgs[m].event == UFFD_EVENT_REMAP && ext_twin_) {
                        // A raw mremap moved a registered range (see the remap
                        // note at ext_uffd_): its pages keep their indices at
                        // the new address. A page still tracked inside the
                        // destination belonged to a mapping it replaced.
                        rm_remaps_.fetch_add(1, std::memory_order_relaxed);
                        const uintptr_t from = msgs[m].arg.remap.from, to = msgs[m].arg.remap.to;
                        const size_t len = static_cast<size_t>(msgs[m].arg.remap.len);
                        rm_remap_pages_.fetch_add(
                            vm_->rekeyExternalRangeLocked(from, to, len, [&](size_t d) {
                                rm_remap_stale_.fetch_add(1, std::memory_order_relaxed);
                                if (ns < kDefer) stale[ns++] = d;
                            }),
                            std::memory_order_relaxed);
                        continue;
                    }
                    if (msgs[m].event == UFFD_EVENT_UNMAP && ext_twin_) {
                        // A raw munmap / mremap shrink: the pages are gone.
                        rm_unmaps_.fetch_add(1, std::memory_order_relaxed);
                        (void)vm_->dropExternalRangeLocked(msgs[m].arg.remove.start, msgs[m].arg.remove.end,
                                                           [&](size_t d) {
                            rm_remap_stale_.fetch_add(1, std::memory_order_relaxed);
                            if (ns < kDefer) stale[ns++] = d;
                        });
                        continue;
                    }
                    if (msgs[m].event != UFFD_EVENT_REMOVE) continue;
                    rm_events_.fetch_add(1, std::memory_order_relaxed);
                    if (isTwin(reinterpret_cast<void*>(msgs[m].arg.remove.start)))
                        rm_twin_events_.fetch_add(1, std::memory_order_relaxed);  // smash's own drop (SMASH_TWIN_UNREG=0)
                    const uintptr_t lo = msgs[m].arg.remove.start & ~(uintptr_t{kPageSize} - 1);
                    const uintptr_t hi = msgs[m].arg.remove.end;
                    for (uintptr_t p = lo; p < hi; p += kPageSize) {
                        const size_t i = vm_->pageIndex(p);
                        if (i == 0 || !extMiss(i)) continue;
                        zpend_[i].store(1, std::memory_order_seq_cst);
                        rm_pages_.fetch_add(1, std::memory_order_relaxed);
                        if (states_->get(i) != PageState::ACTIVE) {
                            removed_[i].store(1, std::memory_order_seq_cst);
                            if (nd < kDefer) defer[nd++] = i;
                        }
                    }
                }
            }
            if (ext_twin_) vm_->unlockTracking();
            gateRelease();
            // Pages of a replaced mapping: free what smash held for them.
            // As detachExternalPage, the slot recycled. A busy page is left
            // as it is (untracked, never restored; its slot is not reused).
            for (int k = 0; k < ns; ++k) {
                const size_t i = stale[k];
                if (!locks_->tryLock(i)) {
                    rm_stale_busy_.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                if (!vm_->pageAddress(i)) {
                    const PageState st = states_->get(i);
                    if (deferred_pending_) deferred_pending_[i].store(false, std::memory_order_release);
                    if ((st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW) && compressed_[i].data)
                        releaseBlob(i);
                    compressed_[i] = {};
                    resetExternalPageMeta(i);
                    states_->set(i, PageState::EMPTY);
                    if (ext_wp_) {
                        if (ext_wp_[i] & kExtMiss) ext_uffd_pages_.fetch_sub(1, std::memory_order_relaxed);
                        ext_wp_[i] = 0;
                    }
                    if (prot_none_) prot_none_[i] = 0;
                    zpend_[i].store(0, std::memory_order_seq_cst);
                    vm_->recycleExternalSlot(i);
                }
                locks_->unlock(i);
            }
            // Free the blobs early. A busy page is skipped: whoever holds its
            // lock checks removed_ in the gate (and may be waiting on an
            // EAGAIN only a later read() can end: never block here).
            for (int k = 0; k < nd; ++k) {
                const size_t i = defer[k];
                if (!locks_->tryLock(i)) {
                    rm_deferred_.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                if (extMiss(i) && removedFlag(i)) zapSettleLocked(i, false);
                locks_->unlock(i);
            }
        }
    }
#endif
    // Parent, compressor paused: protect every dropped (COMPRESSED) arena page
    // PROT_NONE so a fork child (which inherits no uffd registration and would
    // read them as zero) faults into the classic SIGSEGV path instead.
    void uffdPrepareFork() {
        if (!uffd_mode_) return;
        const size_t n = vm_->contigPages() < vm_->committedPages() ? vm_->contigPages()
                                                                    : vm_->committedPages();
        for (size_t i = 0; i < n; ++i) {
            // COMPRESSED_SHADOW too, decided under the page lock: the uffd
            // reclaim MOVEs a page out (MISSING) before it marks it
            // COMPRESSED, and the verify-mismatch path MOVEs one out and
            // back, both while holding the lock. An unlocked "not COMPRESSED
            // yet" skip let such a page reach the child MISSING and RW, which
            // reads it as zeros (fork_stress: whole zero pages, prot rw-p).
            // Every COMPRESSED page is protected whatever prot_none_ says:
            // prot_none_ can be stale (set while the page is RW and MISSING),
            // and trusting it let such a page reach the child unprotected.
            // mprotect(PROT_NONE) on a PROT_NONE page is a no-op.
            const PageState pre = states_->get(i);
            if (pre != PageState::COMPRESSED && pre != PageState::COMPRESSED_SHADOW) continue;
            locks_->lock(i);
            if (states_->get(i) == PageState::COMPRESSED) protectForFork(i);
            locks_->unlock(i);
        }
        // External pages reclaimed through uffd are MISSING the same way;
        // the child's copy of their VMA is not registered either.
        const size_t committed = vm_->committedPages();
        if (!ext_wp_ || committed <= vm_->contigPages() || ext_uffd_pages_.load(std::memory_order_relaxed) == 0)
            return;
        for (size_t i = vm_->contigPages(); i < committed; ++i) {
            if (!(ext_wp_[i] & kExtMiss)) continue;
            const PageState pre = states_->get(i);
            if (pre != PageState::COMPRESSED && pre != PageState::COMPRESSED_SHADOW) continue;
            locks_->lock(i);
            if (states_->get(i) == PageState::COMPRESSED && uffdPage(i)) protectForFork(i);
            locks_->unlock(i);
        }
    }
    // The parent needs none of the PROT_NONEs uffdPrepareFork applied once
    // fork() has returned: the child has its own copy of the VMAs (and keeps
    // them protected), and the parent still has its uffd, under which a
    // MISSING page faults to smash anyway. Left in place they fragmented the
    // parent: bundled-jemalloc Valkey sat at ~40K VMAs after one BGSAVE (137
    // before it), each later fork adding more. The first tick after the fork
    // makes them RW again in address-contiguous runs (tryLock only:
    // loosening a protection cannot fault an app thread, and no lock is
    // waited for), never while another fork is pending; a page the app
    // touched in between was restored and unprotected by the fault path.
    static constexpr uint8_t kProtNoneFork = 2;  // prot_none_ value set by uffdPrepareFork
    std::atomic<bool> fork_unprotect_{false};
    void unprotectAfterFork() {
        fork_unprotect_.store(false, std::memory_order_relaxed);
        if (!uffd_mode_ || !prot_none_) return;
        bool retry = false;
        const size_t committed = vm_->committedPages();
        constexpr size_t kRun = 256;
        size_t run[kRun];
        size_t i = 0;
        while (i < committed) {
            if (prot_none_[i] != kProtNoneFork) { ++i; continue; }
            size_t n = 0, j = i;
            uintptr_t expect = 0;
            while (j < committed && n < kRun && prot_none_[j] == kProtNoneFork) {
                const uintptr_t a = reinterpret_cast<uintptr_t>(vm_->pageAddress(j));
                if (!a || (n && a != expect)) break;
                if (!locks_->tryLock(j)) { retry = true; break; }
                const PageState st = states_->get(j);
                if (forkPending()) retry = true;
                if (forkPending() || prot_none_[j] != kProtNoneFork ||
                    (st != PageState::COMPRESSED && st != PageState::EMPTY)) {
                    locks_->unlock(j);
                    break;
                }
                run[n++] = j;
                expect = a + kPageSize;
                ++j;
            }
            if (n) {
                if (vm::protectPages(vm_->pageAddress(run[0]), n * kPageSize, true, true)) {
                    for (size_t k = 0; k < n; ++k) prot_none_[run[k]] = 0;
                } else {
                    retry = true;
                }
                for (size_t k = 0; k < n; ++k) locks_->unlock(run[k]);
                i = j;
            } else {
                ++i;
            }
        }
        if (retry) fork_unprotect_.store(true, std::memory_order_relaxed);
    }
    // Page lock held, page COMPRESSED (MISSING). If the PROT_NONE fails (VMA
    // cap: the page sits between accessible neighbors), the child would read
    // the MISSING page as zeros: decompress it into place instead.
    void protectForFork(size_t i) {
        void* a = vm_->pageAddress(i);
        if (vm::protectPages(a, kPageSize, false, false)) {
            prot_none_[i] = kProtNoneFork;  // dropped again after the fork: unprotectAfterFork
            return;
        }
        if (!restoreCompressedLocked(i, a)) {
            // Cannot happen for a MISSING uffd page (UFFDIO_COPY needs no
            // VMA change); report it rather than fork silently.
            const char m[] = "[smash] fork: a compressed page could be neither protected nor restored\n";
            (void)!write(2, m, sizeof(m) - 1);
        }
    }
#else
    bool uffdCopy(void*, const void*, bool = false, size_t = 0) { return false; }
    bool uffdResolve(void*) { return false; }
    bool uffdResolve(void*, size_t) { return false; }
    bool uffdMove(void*, void*, size_t = 0, size_t = 0) { return false; }
    bool uffdWp(void*, bool) { return false; }
    static void uffdDrop(void*) {}
public:
    bool uffdReclaimPlanned() const { return false; }
private:
    void uffdInit() {}
    void uffdPrepareFork() {}
    static constexpr uint8_t kProtNoneFork = 2;
    std::atomic<bool> fork_unprotect_{false};
    void unprotectAfterFork() { fork_unprotect_.store(false, std::memory_order_relaxed); }
#endif
    // Shadow-verify mismatch in a uffd reclaim: the frame now in the
    // scratch page is the only copy of the live data and must go back.
    // These wrap the restore steps so tests can inject their failure.
    bool reclaimVerify(const void* scratch, const void* decompressed, size_t i) {
        const bool m = shadowMatches(scratch, decompressed, i);
#ifdef SMASH_TEST_HOOKS
        if (s_test_shadow_mismatch_.load(std::memory_order_relaxed)) return false;
        if (extGated(i)) {
            if (auto cb = testHooks().ext_moved_cb.load(std::memory_order_relaxed))
                cb(reinterpret_cast<uintptr_t>(vm_->pageAddress(i)));
            if (testHooks().ext_mismatch.load(std::memory_order_relaxed)) return false;
        }
#endif
        return m;
    }
    bool moveBack(void* dst, void* src, size_t i) {
#ifdef SMASH_TEST_HOOKS
        s_test_mismatch_restores_.fetch_add(1, std::memory_order_relaxed);
        if (s_test_restore_fail_.load(std::memory_order_relaxed) & 1) { errno = ENOMEM; return false; }
#endif
        return uffdMove(dst, src, i, 0);
    }
    bool copyBack(void* dst, const void* src, size_t i) {
#ifdef SMASH_TEST_HOOKS
        if (s_test_restore_fail_.load(std::memory_order_relaxed) & 2) { errno = ENOMEM; return false; }
#endif
        return uffdCopy(dst, src, false, i);
    }
    // /proc/self/mem writes use lseek + write, never pwrite64: sandboxes
    // (Firefox's seccomp policies) allow different syscalls per process type
    // and kill on the rest. Every Firefox policy allows read / write / lseek;
    // the RDD and utility policies do not allow pwrite64 (Nightly: "syscall
    // 18 ... Killing process"), and the utility policy not even
    // prctl(PR_GET_SECCOMP), so a process cannot ask whether it is
    // sandboxed. The fd offset is shared, so restores spread over a small
    // pool of fds, each with its own lock; all are opened before any sandbox
    // can exist (start(), the fork child handler; openSelfMemFds).
    static constexpr int kSelfMemFds = 4;
    int self_mem_fds_[kSelfMemFds] = {-1, -1, -1, -1};
    smash::Spinlock self_mem_locks_[kSelfMemFds];
    std::atomic<unsigned> self_mem_rr_{0};
    void openSelfMemFds() {
#ifdef __linux__
        for (int i = 0; i < kSelfMemFds; ++i)
            if (self_mem_fds_[i] < 0)
                self_mem_fds_[i] = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/mem", O_RDWR | O_CLOEXEC));
        if (self_mem_fd_ < 0) self_mem_fd_ = self_mem_fds_[0];
        // uffd mode: the zero-fill of a (partly) resident range scans for its
        // holes (vm::uffdZeroFill, #177). Opened here for the same reason.
        if (vm::g_uffd_pagemap_fd < 0)
            vm::g_uffd_pagemap_fd = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/pagemap", O_RDONLY | O_CLOEXEC));
#endif
    }
    // Fork child: the inherited fds name the parent's memory.
    void closeSelfMemFdsForFork() {
#ifdef __linux__
        for (int i = 0; i < kSelfMemFds; ++i) {
            if (self_mem_fds_[i] >= 0 && self_mem_fds_[i] != self_mem_fd_) syscall(SYS_close, self_mem_fds_[i]);
            self_mem_fds_[i] = -1;
            new (&self_mem_locks_[i]) smash::Spinlock();  // another thread may have held it across fork
        }
        // Same for the pagemap fd: it names the parent's page tables, whose
        // holes are not the child's. Reopened with the others (openSelfMemFds).
        if (vm::g_uffd_pagemap_fd >= 0) syscall(SYS_close, vm::g_uffd_pagemap_fd);
        vm::g_uffd_pagemap_fd = -1;
#endif
    }
    ssize_t selfMemPwrite(const void* p, size_t n, off_t off) {
#ifdef __linux__
        if (self_mem_fds_[0] < 0) self_mem_fds_[0] = self_mem_fd_;  // opened lazily elsewhere
        const unsigned start = self_mem_rr_.fetch_add(1, std::memory_order_relaxed);
        int k = -1;
        for (int t = 0; t < kSelfMemFds && k < 0; ++t) {
            const int i = static_cast<int>((start + t) % kSelfMemFds);
            if (self_mem_fds_[i] >= 0 && self_mem_locks_[i].tryLock()) k = i;
        }
        if (k < 0) {
            k = 0;
            if (self_mem_fds_[0] < 0) return -1;
            self_mem_locks_[0].lock();
        }
        ssize_t w = -1;
        if (syscall(SYS_lseek, self_mem_fds_[k], off, SEEK_SET) == off)
            w = syscall(SYS_write, self_mem_fds_[k], p, n);
        self_mem_locks_[k].unlock();
        return w;
#else
        (void)p; (void)n; (void)off;
        return -1;
#endif
    }
    // Write one page through /proc/self/mem (FOLL_FORCE: lands whatever the
    // page's protection). Only for a PRESENT page: on a MISSING uffd page the
    // kernel's fault takes the SIGBUS feature path and pwrite fails with
    // EFAULT; it never blocks.
    bool selfMemRestore(void* dst, const void* src) {
#ifdef SMASH_TEST_HOOKS
        if (s_test_restore_fail_.load(std::memory_order_relaxed) & 4) { errno = ENOMEM; return false; }
        if (s_test_selfmem_fail_n_.load(std::memory_order_relaxed) > 0 &&
            s_test_selfmem_fail_n_.fetch_sub(1, std::memory_order_relaxed) > 0) {
            errno = ENOMEM;
            return false;
        }
#endif
#ifdef __linux__
        if (self_mem_fd_ < 0)
            self_mem_fd_ = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/mem", O_RDWR | O_CLOEXEC));
        if (self_mem_fd_ < 0) return false;
        const char* p = static_cast<const char*>(src);
        size_t left = kPageSize;
        off_t off = static_cast<off_t>(reinterpret_cast<uintptr_t>(dst));
        while (left > 0) {
            const ssize_t w = selfMemPwrite(p, left, off);
            if (w <= 0) return false;
            p += w; off += w; left -= static_cast<size_t>(w);
        }
        return true;
#else
        (void)dst; (void)src;
        return false;
#endif
    }
    // Shadow mismatch restore events: the MOVE back failed (uffd_moveback_
    // fail_), and of those the page was restored another way (uffd_restore_
    // fallback_). A failure of every way aborts, so the two are equal unless
    // the process is about to die.
    std::atomic<uint64_t> uffd_moveback_fail_{0}, uffd_restore_fallback_{0};
    // Put the live frame in `scratch` back into the MISSING uffd page
    // `page_addr` after a shadow-verify mismatch (page lock held). The scratch
    // frame is then the ONLY copy of the page's data (the blob is stale), so
    // this never gives up silently: it returns only once the data is back in
    // the page, and aborts with a diagnostic if every way of restoring it
    // keeps failing. Returns true if the frame was MOVEd (the scratch page is
    // MISSING again), false if it was copied (the caller drops the scratch).
    // The old code tried MOVE then COPY, ignored the COPY result and dropped
    // the scratch: on a double failure the page stayed MISSING and ACTIVE and
    // the next access zero-filled it (formal audit, #157).
    bool restoreScratchLocked(size_t i, void* page_addr, void* scratch) {
        if (moveBack(page_addr, scratch, i)) return true;
        const int move_err = errno;
        // A raw mremap replaced the mapping this page was in (see the remap
        // note at ext_uffd_): the page no longer exists; drop the frame.
        if (extGated(i) && !vm_->pageAddress(i)) return false;
        if (move_err == ECANCELED) {
            // A discard covered the page (uffdMove): its pre-discard frame is
            // not put back; the caller drops it, the page stays MISSING (zero).
            removed_[i].store(0, std::memory_order_seq_cst);
            return false;
        }
        int copy_err = 0;
        uffd_moveback_fail_.fetch_add(1, std::memory_order_relaxed);
        constexpr int kRounds = 50;  // ~50 ms with the 1 ms backoff: ride out a transient ENOMEM
        // Set once step 3 has made the page PROT_NONE. From then on it stays
        // PROT_NONE until the data is back in it: a failed fill can leave the
        // zero page mapped, and making the page RW between rounds let an app
        // thread read that zero page, and lose a store to it when a later
        // round's write overwrote it (formal audit, SmashUffdMoveBack
        // chain159_buggy). Every step below works on a PROT_NONE page
        // (UFFDIO_COPY needs no access, /proc/self/mem uses FOLL_FORCE), and
        // an app access meanwhile faults (SIGSEGV) and waits for our lock.
        bool none = false;
        for (int round = 0; round < kRounds; ++round) {
            if (round) {
                struct timespec ts{0, 1000 * 1000};
#ifdef __linux__
                syscall(SYS_nanosleep, &ts, nullptr);
#else
                nanosleep(&ts, nullptr);
#endif
            }
            // An ext page's address in each round (a raw mremap may move it).
            if (extGated(i)) {
                void* cur = vm_->pageAddress(i);
                if (!cur) return false;  // its mapping is gone: drop the frame
                page_addr = cur;
            }
            // 1. UFFDIO_COPY: the normal way to fill a MISSING page.
            if (copyBack(page_addr, scratch, i)) break;
            copy_err = errno;
            // 2. The page is present after all (EEXIST: something mapped
            //    it): overwrite it in place.
            if (selfMemRestore(page_addr, scratch)) break;
            // 3. Still MISSING: make it PROT_NONE so no thread can read the
            //    zero page about to be mapped, map the zero page, and
            //    overwrite it through /proc/self/mem (FOLL_FORCE copies it
            //    on write). The page is made RW only after the loop, once
            //    the data is in place.
            if (!none && vm::protectPages(page_addr, kPageSize, false, false)) {
                none = true;
                prot_none_[i] = 1;
            }
            if (none && uffdResolve(page_addr, i) && selfMemRestore(page_addr, scratch)) break;
#ifdef SMASH_TEST_HOOKS
            if (auto cb = s_test_round_cb_.load(std::memory_order_relaxed)) cb(page_addr);
#endif
            if (round == kRounds - 1) {
                char b[224];
                const int n = smash::safe_snprintf(
                    b, sizeof(b),
                    "[smash] FATAL: uffd reclaim could not put page %lld back (MOVE errno %d, COPY errno %d, "
                    "/proc/self/mem failed); aborting rather than zero-filling its live data\n",
                    static_cast<long long>(i), move_err, copy_err);
                if (n > 0) (void)!write(2, b, static_cast<size_t>(n));
                abort();
            }
        }
        // The data is in place: only now make a page step 3 protected
        // accessible again. If that fails (VMA cap), prot_none_ stays set and
        // the fault path unprotects it on the next access.
        if (none && vm::protectPages(page_addr, kPageSize, true, true)) prot_none_[i] = 0;
        if (uffd_restore_fallback_.fetch_add(1, std::memory_order_relaxed) == 0) {
            char b[160];
            const int n = smash::safe_snprintf(b, sizeof(b),
                                               "[smash] uffd MOVE back failed (errno %d); page %lld restored by fallback\n",
                                               move_err, static_cast<long long>(i));
            if (n > 0) (void)!write(2, b, static_cast<size_t>(n));
        }
        return false;
    }
    // uffd mode never splits arena VMAs, so it skips the /proc scan — but
    // EXTERNAL pages always take the classic mprotect path, which splits
    // their VMAs. With external pages tracked the VMA guard must see the
    // real count: a scattered PROT_NONE pattern over a 1 GiB mimalloc arena
    // ran into vm.max_map_count, the PROT_NONE mprotect failed with ENOMEM,
    // and the page lost its contents while still accessible.
    long vmaCountNow() const {
        return (uffd_mode_ && vm_->externalLivePages() == 0) ? 1 : readVmaCount();
    }

    bool read_check_ = true;
    uint32_t read_check_ticks_ = 1;  // SMASH_READ_CHECK_TICKS: unread ticks after arming
    bool softdirty_now_ = false;   // soft-dirty tracking active this tick
    Relaxed<uint8_t>* read_armed_ = nullptr;
    uint8_t* arm_cc_ = nullptr;  // cold_count_ when armed
    bool readCheckPassed(size_t i) const {
        return read_armed_[i] &&
               (cold_count_[i] == 255 ||
                static_cast<uint32_t>(cold_count_[i]) >= static_cast<uint32_t>(arm_cc_[i]) + read_check_ticks_);
    }
    // Without the idle bitmap, uffd mode skips the read check: a PROT_NONE arm
    // is exactly the write-locked mprotect this mode removes, and a wrong
    // guess now costs one in-thread UFFDIO_COPY (refault backoff bounds it).
    // Observe mode skips it for the same reason: without the idle bitmap the
    // arm is a PROT_NONE, which observe mode never applies.
    bool readCheckOff() const { return (uffd_mode_ || observe_) && idle_read_ok_ != 1; }
    // Per-worker end (exclusive) of the run of pages this worker armed
    // PROT_NONE (arm_run_end_) or compressed (compress_run_end_) in the
    // current Phase 2 range; SIZE_MAX = no run. Phase 2 walks a range in
    // ascending order, so page i == run end means page i-1 just got the same
    // protection and the kernel merges page i into its VMA: no new VMAs.
    size_t arm_run_end_[kMaxCompressorWorkers]{};
    size_t compress_run_end_[kMaxCompressorWorkers]{};
    void armReadCheck(size_t i, int worker_id) {
#ifdef __linux__
        if (armIdleRead(i)) { read_armed_[i] = 1; arm_cc_[i] = cold_count_[i]; return; }
#endif
        if (observe_) return;  // never PROT_NONE in observe mode
        // Charge 2 VMAs per contiguous run, not per page: page i-1 armed
        // PROT_NONE earlier in this range means the kernel merges page i into
        // its VMA. Charging every page made a large cold wave (SQLite's 110K
        // pages after fill) spend the whole budget on accounting, so most
        // pages waited extra ticks for an arm and reclaim lagged (73% -> 59%
        // on the paper's SQLite metric). A concurrent restore of page i-1
        // can split the run after all; kVmaSafetyMargin covers that.
        if (waitPinned(i) || allocHeld(i)) return;  // futex waiter / fresh block: never PROT_NONE
        size_t& run_end = arm_run_end_[worker_id];
        if (run_end != i && !chargeVmaBudget(2)) return;
        locks_->lock(i);
        bool armed = !waitPinned(i) && states_->transition(i, PageState::ACTIVE, PageState::ACTIVE_MONITORING);
        if (armed) {
            // Same handshake as compressPage: back off for a fresh block.
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (allocHeld(i)) { states_->set(i, PageState::ACTIVE); armed = false; }
        }
        if (armed) {
            vm::protectPages(vm_->pageAddress(i), kPageSize, false, false);  // PROT_NONE
            notePageProtNone(i);
            read_armed_[i] = 1;
            arm_cc_[i] = cold_count_[i];
            run_end = i + 1;
        } else {
            run_end = SIZE_MAX;
        }
        locks_->unlock(i);
    }
    unsigned probe_pct_ = 0;
    size_t probe_cursor_ = 0;
    uint8_t* probe_level_ = nullptr;
    uint8_t* probe_skip_ = nullptr;
    Relaxed<uint8_t>* probed_ = nullptr;
    void probeMigration() {
        if (probe_pct_ == 0 || !restore_mark_) return;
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
            restore_mark_[i] = restoreMarkTicks();
            migBitSet(i);
            migrate_count_[i] = 0;
            probed_[i] = 1;
            ++opened;
        }
    }
    // Called when page i's migration cap is reached.
    void probeCapHit(size_t i) {
        if (!probed_ || !probed_[i]) return;
        probed_[i] = 0;
        if (probe_level_[i] < 6) ++probe_level_[i];
        probe_skip_[i] = static_cast<uint8_t>((1u << probe_level_[i]) - 1);
    }
    // SMASH_MAX_FAULT_RATE (safety.h HealthMonitor) scales the cold floor:
    // while refaults exceed the budget the multiplier doubles each tick, and
    // decays by 1/8 per tick once they are under half the budget.
    uint32_t effectiveColdFloor(uint32_t base) const {
        return safety::HealthMonitor::scaleFloor(base, health_.multX256());
    }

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
    // Saturating uint8_t — the bucket EMA captures values above ~6 anyway.
    Relaxed<uint8_t>* recompress_count_ = nullptr;

    // Per-page count of ratio-gate failures (compressPage attempts whose
    // output exceeded min_compress_ratio). Feeds the same exponential
    // effective-floor backoff as recompress_count_, but is reset ONLY by a
    // real access to the page — an idle incompressible page's contents
    // cannot change, so cold-streak decay must not re-arm eager retries.
    Relaxed<uint8_t>* compress_fail_count_ = nullptr;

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

    // ── Observe (dry-run) mode (SMASH_MODE=observe) ─────────────────────────
    // compressPage() snapshots and compresses exactly as a real run would,
    // but discards the blob: no PROT_NONE, no madvise, no data change. Each
    // "virtually compressed" page walks a shadow lifecycle that mirrors the
    // deferred-reclaim path:
    //   kObsShadow    snapshot taken at tick obs_tick_[i]. A real run holds
    //                 frame + blob here; a write before the Phase-B delay
    //                 elapses cancels it (kShadowDiscard, no fault).
    //   kObsReclaimed content still matched the snapshot hash after the
    //                 delay — a real run would have dropped the frame. Any
    //                 later access the tracker sees is a projected refault.
    // Stage transitions use atomic exchange/CAS: releaseCompressedPages()
    // clears pages lock-free from app threads, and exactly one side must
    // account the page's bytes out of the running totals.
    static constexpr uint8_t kObsNone = 0, kObsShadow = 1, kObsReclaimed = 2;
    static constexpr int kObsHistBins = 7;  // see obsHistBin()
    bool observe_ = false;
    std::atomic<uint8_t>* obs_stage_ = nullptr;
    uint16_t* obs_blob_ = nullptr;   // store cost of the discarded blob (0 = zero page)
    uint32_t* obs_hash_ = nullptr;   // hash of the (free-slot-zeroed) snapshot
    uint32_t* obs_tick_ = nullptr;   // tick the snapshot was taken
    struct ObserveStats {
        std::atomic<uint64_t> snapshots{0};      // pages virtually compressed
        std::atomic<uint64_t> rejected{0};       // failed the ratio gate
        std::atomic<uint64_t> zero{0};           // all-zero snapshots (no blob)
        std::atomic<uint64_t> discards{0};       // written inside the shadow window
        std::atomic<uint64_t> reclaims{0};       // reached kObsReclaimed
        std::atomic<uint64_t> refault_w{0};      // write seen after reclaim
        std::atomic<uint64_t> refault_r{0};      // read seen after reclaim (idle bit)
        std::atomic<uint64_t> freed{0};          // freed while virtually compressed
        std::atomic<int64_t> shadow_pages{0}, shadow_blob{0};
        std::atomic<int64_t> recl_pages{0}, recl_blob{0};
        std::atomic<uint64_t> hist[kObsHistBins] = {};
        // Coordinator-only tick samples (no atomics needed).
        uint64_t ticks = 0;
        uint64_t rss_kb = 0, peak_rss_kb = 0, min_proj_rss_kb = UINT64_MAX;
        uint64_t max_saving_kb = 0, managed_kb = 0;
        long double sum_rss_kb = 0, sum_proj_kb = 0;
        uint64_t first_sec = 0;
        // obsRefreshProjection() (coordinator, every tick).
        int64_t held_pages = 0, held_bytes = 0;  // would still be resident under refault backoff
        int64_t read_held_pages = 0, read_held_bytes = 0;  // reclaimed but read within the window
        int64_t obs_meta_bytes = 0;              // resident observe-only arrays (a real run lacks them)
        // obsReferencedTick(): per kObsRefSub-tick sub-window, the arena
        // bytes the kernel saw referenced minus the pages observe read itself
        // (snapshots, shadow re-reads: process_vm_readv sets the bits too);
        // ref_bytes = the largest of the sub-windows in the last cold-timeout
        // + 2 ticks (-1 = none yet).
        int64_t ref_bytes = -1;
        uint32_t ref_tick = 0;
        uint64_t ref_self_mark = 0;
        static constexpr int kRefRing = 32;
        int64_t ref_ring[kRefRing] = {};
        uint32_t ref_ring_tick[kRefRing] = {};
        int ref_ring_n = 0;
    } obs_;
    bool cfg_obs_referenced_ = true;             // SMASH_OBSERVE_REFERENCED=0: no clear_refs 1 read signal
    const char* cfg_observe_report_ = nullptr;   // SMASH_OBSERVE_REPORT=path (JSON)
    int cfg_observe_interval_ = 10;              // SMASH_OBSERVE_INTERVAL=seconds (0 = exit only)
    logsink::SnapshotClaim obs_claim_;           // SMASH_OBSERVE_REPORT path ownership
    std::atomic<bool> obs_final_done_{false};
    int obs_softdirty_ok_ = -1;                  // soft-dirty actually sets bit 55 (probed once)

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
    uint32_t* deferred_queue_tick_ = nullptr;

    uint32_t tick_counter_ = 0;
    int phase3_idle_ticks_ = 0;  // P2.1 selective Phase 3 skip

    // Page index of the C `environ` array within smash's contiguous arena, or
    // kNoEnvironPage if environ is not smash-managed. Refreshed each tick by
    // refreshEnvironExclusion(); phase2Range/phase3Range skip this page so a
    // fork+exec child's getenv() never hits a compressed (PROT_NONE) environ.
    static constexpr size_t kNoEnvironPage = ~size_t{0};
    size_t environ_page_idx_ = kNoEnvironPage;
    long vma_count_cached_ = 0;   // VMA-cap guard: refreshed every N ticks

    // Per-tick VMA budget for Phases 2 and 3 (see chargeVmaBudget). Set by the
    // coordinator before dispatch(2); charged by every worker before a
    // per-page protection change that can split a VMA. vma_budget_on_ is
    // false where there is no cap to respect (non-Linux).
    std::atomic<long> vma_budget_{0};
    bool vma_budget_on_ = false;
    std::atomic<uint64_t> vma_budget_skips_{0};     // pages/runs skipped for budget
    std::atomic<uint64_t> vma_cap_run_restores_{0};  // run / whole-VMA restores
    // Set when the VMA count is within the margin of the cap. Faults then
    // restore the faulting page's run up to its nearer end instead of the
    // page alone (see restoreNearCap), so fault traffic stops ratcheting the
    // count up to the cap. The tick-start guard sets it from a real count; between ticks the
    // fault path keeps vma_estimate_ (that count plus the splits faults have
    // made since) and sets the flag as soon as the estimate crosses
    // vma_near_at_. A burst of scattered faults (interpreter teardown) can
    // otherwise add the whole margin within one tick.
    std::atomic<bool> vma_near_cap_{false};
    std::atomic<long> vma_estimate_{0};
    std::atomic<long> vma_near_at_{0};  // max_map_count - margin (0: no cap)
    std::atomic<long> vma_max_{0};             // max_map_count (0: no cap)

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
    [[maybe_unused]] int pagemap_fd_ = -1;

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
    [[maybe_unused]] int kpageflags_fd_ = -1;    // /proc/kpageflags: THP head PFN (vm/page_idle.h)
    [[maybe_unused]] int idle_read_ok_ = -1;     // -1 unprobed, 0 unavailable, 1 active
    // Per page: idle bit set by armIdleRead() since the last access seen; only
    // these pages' bits mean anything (an unarmed page reads "accessed").
    [[maybe_unused]] uint8_t* idle_armed_ = nullptr;
    // smash-idled client (see include/smash/idled_protocol.h). Unprivileged
    // processes get the idle-bitmap read signal from a root daemon: arms are
    // queued and sent in batches as Phase 2 makes them; the read check is one
    // batched QUERY before Phase 1, results in idle_hit_.
    bool idled_ = false, idled_tried_ = false;
    int idled_fd_ = -1;
    pid_t idled_pid_ = 0;
    size_t idled_npages_ = 0;
    uint8_t* idle_hit_ = nullptr;     // 1 = accessed since armed (or unknown)
    uint32_t* idled_buf_ = nullptr;
    uint8_t* idled_out_ = nullptr;
    uint64_t idled_armed_ = 0, idled_queried_ = 0;
    // Arms are sent as Phase 2 makes them (every kArmQ), not at tick end:
    // Phase 2 can run >1 s, and a late arm shortens the read-check window
    // (measured: 3x the refaults of the in-process root path).
    static constexpr uint32_t kArmQ = 512;
    pthread_mutex_t idled_mu_ = PTHREAD_MUTEX_INITIALIZER;
    uint32_t idled_armq_[kArmQ];
    uint32_t idled_armn_ = 0;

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

    // Per-(arena, size_class) recompression-rate signal. Single shared
    // table (not per-worker) so the fault handler can update it without
    // first finding the right worker. Relaxed atomics; tearing on the EMA
    // is acceptable.  Indexed by `arena * kTotalBucketsPerArena + bucket`,
    // where bucket is in [0, kNumClasses) for slab pages or
    // [kNumClasses, kTotalBucketsPerArena) for large-alloc page-count buckets.
    std::atomic<uint16_t>* bucket_rc_ema_x256_ = nullptr;  // ×256 fixed-point
    std::atomic<uint8_t>*  bucket_rc_count_ = nullptr;     // sample count, capped 64
    // Rate-based bucket bias (config.h "Thrash classification"): decaying
    // counts of demand refaults and of the THRASH ones among them, per
    // (arena, bucket). Both halve every kBucketThrashHalfLifeTicks
    // (thrashTick). Demand refaults, not compressions: fault prefetch
    // restores neighbours that then recompress, which would dilute a
    // compression count with pages that were never touched.
    std::atomic<uint32_t>* bucket_refault_win_ = nullptr;
    std::atomic<uint32_t>* bucket_thrash_win_ = nullptr;
    // Per-page ticks spent COMPRESSED since the last reclaim (phase1 counts,
    // saturating; reset whenever phase1 sees the page in any other state).
    // Read at refault time to tell thrash (came back soon) from a cold page
    // that was touched once.
    Relaxed<uint8_t>* comp_age_ = nullptr;
    // Refaults within this many COMPRESSED ticks are thrash. 0 = every
    // refault is thrash (legacy / SMASH_THRASH_WINDOW_TICKS=0). Set per tick.
    std::atomic<uint32_t> thrash_window_{0};
    std::atomic<uint64_t> refaults_thrash_{0};   // refaults classified thrash
    std::atomic<uint64_t> refaults_benign_{0};   // refaults past the window

    // SMASH_RETENTION=breakeven (src/compress/retention.h): each page carries
    // the break-even window of its bucket, stamped when it is compressed, in
    // place of the shared thrash_window_. 0 = not stamped (use the shared one).
    retention::Config be_cfg_{};
    Relaxed<uint8_t>* be_win_ = nullptr;          // per page, ticks
    Relaxed<uint8_t>* be_bucket_win_ = nullptr;   // per (arena, bucket), ticks
    // Per-bucket sums since the last recompute (compressions, bytes saved,
    // codec microseconds), halved at each recompute so they follow the
    // bucket's recent pages. Slot kBucketTableLen collects pages with no
    // (arena, bucket): no span in the page map (e.g. large allocations kept
    // outside it).
    std::atomic<uint32_t>* be_n_ = nullptr;
    std::atomic<uint32_t>* be_saved_kb_ = nullptr;
    std::atomic<uint32_t>* be_codec_us_ = nullptr;
    uint64_t be_fault_ns_last_ = 0, be_faults_last_ = 0;
    double be_fault_us_ = 0;                       // EMA of fault service time
    std::atomic<uint32_t> be_win_mean_x16_{0};     // compression-weighted mean window
    // Break-even window of all buckets pooled: the stamp of a page whose
    // bucket has no window yet (a new allocation site). 0 until measured.
    std::atomic<uint32_t> be_global_win_{0};
    std::atomic<uint32_t> be_buckets_{0};          // buckets with a window
    std::atomic<uint64_t> be_updates_{0};          // window changes, all buckets
    std::atomic<uint64_t> be_stamped_{0};          // compressions given a window

    // A shared window of 0 (SMASH_THRASH_WINDOW_TICKS=0 or the legacy
    // back-off: every refault is thrash) overrides the stamps.
    uint32_t pageThrashWindow(size_t page_idx) const {
        const uint32_t shared = thrash_window_.load(std::memory_order_relaxed);
        if (be_win_ && shared) {
            const uint32_t w = be_win_[page_idx];
            if (w) return w;
        }
        return shared;
    }
    bool thrashRefault(size_t page_idx) const {
        const uint32_t w = pageThrashWindow(page_idx);
        return w == 0 || !comp_age_ || comp_age_[page_idx] < w;
    }
    // Compression path: stamp the page with its bucket's current window.
    // bidx: statsIndex, kBeNoBucket, or SIZE_MAX for a zero page (no blob:
    // nothing to measure; it takes the pooled window).
    void stampBreakEvenWindow(size_t page_idx, size_t bidx, size_t saved, uint32_t codec_us) {
        if (!be_win_) return;
        uint8_t w = static_cast<uint8_t>(be_global_win_.load(std::memory_order_relaxed));
        if (bidx < kBeSlots) {
            w = be_bucket_win_[bidx];
            if (!w) w = static_cast<uint8_t>(be_global_win_.load(std::memory_order_relaxed));
            be_n_[bidx].fetch_add(1, std::memory_order_relaxed);
            be_saved_kb_[bidx].fetch_add(static_cast<uint32_t>((saved + 512) >> 10),
                                         std::memory_order_relaxed);
            be_codec_us_[bidx].fetch_add(codec_us, std::memory_order_relaxed);
        }
        be_win_[page_idx] = w;
        if (w) be_stamped_.fetch_add(1, std::memory_order_relaxed);
    }
    // Coordinator, every kBucketThrashHalfLifeTicks: recompute each bucket's
    // break-even window from what its recent compressions saved and cost.
    void recomputeBreakEvenWindows(uint32_t base_w) {
        const uint64_t fns = rstats::g.fault_ns_sum.load(std::memory_order_relaxed);
        const uint64_t fn = rstats::g.decomp_faults.load(std::memory_order_relaxed);
        if (fn > be_faults_last_ + 64) {
            const double us = static_cast<double>(fns - be_fault_ns_last_) / 1000.0 /
                              static_cast<double>(fn - be_faults_last_);
            be_fault_us_ = be_fault_us_ > 0 ? (3 * be_fault_us_ + us) / 4 : us;
            be_fault_ns_last_ = fns;
            be_faults_last_ = fn;
        }
        const double fault_us = be_fault_us_ > 0 ? be_fault_us_ : be_cfg_.fault_us_default;
        const uint32_t wmin = be_cfg_.wmin_ticks ? be_cfg_.wmin_ticks : (base_w ? base_w : 1);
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
            uint32_t w = retention::breakEvenTicks(cost, saved, be_cfg_.price, tick_sec,
                                                   wmin, wmax);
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
            be_n_[b].store(n / 2, std::memory_order_relaxed);
            be_saved_kb_[b].store(kb / 2, std::memory_order_relaxed);
            be_codec_us_[b].store(cu / 2, std::memory_order_relaxed);
        }
        if (nsum) {
            be_win_mean_x16_.store(static_cast<uint32_t>(wsum * 16 / nsum),
                                   std::memory_order_relaxed);
            const double saved = static_cast<double>(kbsum) * 1024.0 / static_cast<double>(nsum);
            const double cost = static_cast<double>(cusum) / static_cast<double>(nsum) +
                                be_cfg_.fixed_us + fault_us;
            uint32_t g = retention::breakEvenTicks(cost, saved, be_cfg_.price, tick_sec, wmin, wmax);
            be_global_win_.store(g > 255 ? 255 : g, std::memory_order_relaxed);
        }
        be_buckets_.store(nb, std::memory_order_relaxed);
    }
    // Bucket bias under the rate rule: enough recent thrash refaults AND
    // they are a large enough share of the bucket's recent refaults.
    bool bucketThrashy(size_t bidx) const {
        const ROIConfig& cfg = ROIConfig::instance();
        const uint32_t t = bucket_thrash_win_[bidx].load(std::memory_order_relaxed);
        if (t < cfg.bucket_thrash_min) return false;
        const uint32_t c = bucket_refault_win_[bidx].load(std::memory_order_relaxed);
        return static_cast<uint64_t>(t) * 100 >=
               static_cast<uint64_t>(c) * cfg.bucket_thrash_pct;
    }
    // Once per tick (coordinator): refresh the thrash window and decay the
    // bucket counters so the bias reflects the bucket's RECENT rate.
    void thrashTick() {
        const ROIConfig& cfg = ROIConfig::instance();
        uint32_t w;
        if (cfg.thrash_backoff_legacy || cfg.thrash_window_ticks == 0) {
            w = 0;
        } else if (cfg.thrash_window_ticks > 0) {
            w = static_cast<uint32_t>(cfg.thrash_window_ticks);
        } else {
            const uint32_t f = effectiveColdFloor(cfg.cold_ticks_floor);
            w = f ? f : 1;
        }
        thrash_window_.store(w, std::memory_order_relaxed);
        if (be_win_ && w && (tick_counter_ % kBucketThrashHalfLifeTicks) == 0)
            recomputeBreakEvenWindows(w);
        if (!bucket_refault_win_ || (tick_counter_ % kBucketThrashHalfLifeTicks) != 0) return;
        for (size_t b = 0; b < kBucketTableLen; ++b) {
            uint32_t c = bucket_refault_win_[b].load(std::memory_order_relaxed);
            uint32_t t = bucket_thrash_win_[b].load(std::memory_order_relaxed);
            if (c) bucket_refault_win_[b].store(c / 2, std::memory_order_relaxed);
            if (t) bucket_thrash_win_[b].store(t / 2, std::memory_order_relaxed);
        }
    }
    static constexpr size_t kBucketTableLen = kNumArenas * kTotalBucketsPerArena;
    // SMASH_RETENTION=breakeven accumulator slots: the buckets plus one for
    // pages with no (arena, bucket).
    static constexpr size_t kBeNoBucket = kBucketTableLen;
    static constexpr size_t kBeSlots = kBucketTableLen + 1;
    // Per-bucket values the coordinator's budget recompute publishes for all
    // workers: the bucket's efficiency (bytes saved per µs ×256, persisted as
    // a warm-start hint) and the budget decision (SizeClassStats::BudgetHint)
    // phase 2 checks before locking a page. One shared table: copies in each
    // worker's sc_stats array were written for every bucket with signal, so
    // the arrays of all kMaxCompressorWorkers workers (created at start, most
    // of them idle) were resident (2.1 MiB under Redis).
    struct BucketPub {
        Relaxed<uint16_t> efficiency_x256;
        Relaxed<uint8_t> budget_decision_hint;
    };
    BucketPub* bucket_pub_ = nullptr;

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
    uint64_t* live_chunks_ = nullptr;
    size_t num_chunks_ = 0;

    // ── Fault handler slots ───────────────────────────────────────────────
    // Each slot has its own buffer and ZSTD DCtx to eliminate data races
    // between concurrent faulting threads and prefetch decompression.
    //
    // The DCtx is built in place on the slot's first use (slotDCtx), not at
    // init: ZSTD_createDCtx writes fields across the ~95 KB context, which
    // made every one of the 128 slots resident (measured 4.2 MB of bootstrap
    // on macOS) although only as many slots as there are concurrent faults
    // are ever used. dctx_mem is reserved (untouched, so not resident) at
    // init, and ZSTD_initStaticDCtx neither allocates nor locks, so the lazy
    // build is safe in the fault handler. The slot owner (acquireFaultSlot)
    // is the only thread that touches dctx; the next owner sees it through
    // the used flag's release/acquire.
    struct FaultSlot {
        void* buf = nullptr;
        void* dctx_mem = nullptr;
        ZSTD_DCtx* dctx = nullptr;
        std::atomic<bool> used{false};
    };
    static constexpr int kFaultSlotCount = 128;  // Enough for many concurrent faults + prefetch
    FaultSlot fault_slots_[kFaultSlotCount]{};

    // DCtx of a slot the caller owns (acquireFaultSlot), built on first use.
    ZSTD_DCtx* slotDCtx(int slot) {
        FaultSlot& fs = fault_slots_[slot];
        if (!fs.dctx && fs.dctx_mem) [[unlikely]]
            fs.dctx = ZSTD_initStaticDCtx(fs.dctx_mem, ZSTD_estimateDCtxSize());
        return fs.dctx;
    }

    int acquireFaultSlot() {
        for (int i = 0; i < kFaultSlotCount; ++i) {
            bool expected = false;
            if (fault_slots_[i].used.compare_exchange_strong(
                    expected, true, std::memory_order_acquire))
                return i;
        }
        return -1;
    }

    void releaseFaultSlot(int slot) {
        fault_slots_[slot].used.store(false, std::memory_order_release);
    }

    // Charge `n` potential new VMAs against this tick's Phase 2/3 budget.
    // Returns false (and charges nothing useful) once the budget is spent;
    // the caller must then skip the protection change. A single-page
    // mprotect in the middle of a VMA splits it in three (+2), so callers
    // charge 2 per page or per contiguous run.
    //
    // Why a mid-loop budget: the tick-start guard only stops Phases 2 and 3
    // when the count is ALREADY near the cap; within one tick they had no
    // bound (Phase B and the sweep already carry their own). On a hot/cold
    // interleaved heap, a run of single-page protection changes adds two
    // VMAs per page.
    bool chargeVmaBudget(long n) {
        if (!vma_budget_on_) return true;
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
            out->efficiency_x256 = 0;  // saveProfileFile fills it from bucket_pub_

            // v6: thrash rate and tier selection
            uint32_t cc = compress_count.load(std::memory_order_relaxed);
            uint32_t dc = decompress_count.load(std::memory_order_relaxed);
            // thrash_rate: fraction of compressions that got decompressed (0-255)
            out->thrash_rate = (cc > 0) ? static_cast<uint8_t>(
                std::min<uint32_t>(255, dc * 255 / cc)) : 0;
            // best_tier: pick tier with more pulls (has been explored more)
            // If one tier dominates (>2x pulls), use it; else unknown
            if (arm_pulls[0] > 2 * arm_pulls[1] + 4) {
                out->best_tier = 0;  // LZ4
            } else if (arm_pulls[1] > 2 * arm_pulls[0] + 4) {
                out->best_tier = 1;  // zstd
            } else {
                out->best_tier = 255;  // unknown
            }
            // stable_cold: thrash rate < 10% means pages stay cold
            out->stable_cold = (cc >= 8 && out->thrash_rate < 26) ? 1 : 0;
            out->pad = 0;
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
            // (in.efficiency_x256 goes to the shared bucket_pub_ table; see
            // loadProfileFile.)
            // v6: load stable_cold and best_tier for profile-driven optimization
            profile_stable_cold = in.stable_cold;
            profile_best_tier_p1 = (in.best_tier == 255) ? 0
                : static_cast<uint8_t>(in.best_tier + 1);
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
        // Persisted best tier + 1 (0 = unknown, 1 = LZ4, 2 = zstd), so the
        // all-zero state of a freshly mapped sc_stats array means unknown.
        uint8_t profile_best_tier_p1 = 0;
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
    struct CompressWorker {
        void* lz4_state = nullptr;
        ZSTD_CCtx* zstd_cctx = nullptr;
        void* page_buf = nullptr;
        void* compress_buf = nullptr;
        void* compress_buf2 = nullptr;  // second buffer for dict try-both experiment
        // ROI stats indexed by (arena_id, bucket).  Arena routing produces
        // structurally-homogeneous pages; aggregating stats across arenas
        // would wash out that homogeneity, so each arena gets its own
        // sliding window per bucket.  Bucket is the slab size_class for
        // small allocs or kNumClasses + log2(page_count) for large allocs;
        // index via statsIndex(arena, bucket).
        //
        // Lazily backed: points at zero-filled anonymous memory mapped in
        // init(), so only the (arena, bucket) entries a workload actually
        // uses become resident. As an inline array it made CompressorThread
        // 7 MB (8 workers x 128 arenas x 44 buckets x 160 B), all zeroed --
        // and so resident -- when the heap was constructed, the bulk of
        // smash's fixed per-process RSS.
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

    CompressWorker workers_[kMaxCompressorWorkers];
    size_t max_comp_size_ = 0;
    ZSTD_customMem zstd_custom_mem_{};

    static void initWorkerState(CompressWorker& worker, size_t max_comp,
                                ZSTD_customMem custom_mem) {
        worker.page_buf = BootstrapAlloc::instance().allocate(kPageSize, kPageSize, "worker_bufs");
        worker.compress_buf = BootstrapAlloc::instance().allocate(max_comp, 16, "worker_bufs");
        worker.compress_buf2 = BootstrapAlloc::instance().allocate(max_comp, 16, "worker_bufs");
        worker.lz4_state = BootstrapAlloc::instance().allocate(
            static_cast<size_t>(LZ4_sizeofState()), 16, "worker_lz4_state");
        worker.zstd_cctx = ZSTD_createCCtx_advanced(custom_mem);
    }

    void ensureWorkerState(int worker_id) {
        auto& w = workers_[worker_id];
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

    // fork() vs page transitions run on application threads (util/fork_gate.h):
    // the fault handler (and the prefetch it drives), the futex-wait pin, the
    // external-mapping detach and the shutdown drain enter it before taking a
    // page lock. Compressor threads never wait at it (the in_tick_ handshake
    // drains them, and one may fault while holding a page lock the uffd fork
    // scan needs); they are told apart by pthread_t, not by the
    // g_compressor_thread thread_local, which the macOS fault handler must
    // not touch.
    ForkGate fork_gate_;
    bool isCompressorThread() const {
        const pthread_t me = pthread_self();
        if (coord_thread_ != pthread_t{} && pthread_equal(me, coord_thread_)) return true;
        for (int i = 0; i < kMaxHelpers; ++i)
            if (helper_threads_[i] != pthread_t{} && pthread_equal(me, helper_threads_[i])) return true;
        return false;
    }
    int enterForkGate() { return fork_gate_.enter([this] { return isCompressorThread(); }); }
    // Try: never wait; ok() is false while a fork is pending. For restores
    // the coordinator runs that can be retried on a later tick (the
    // kill-switch drain, makeInert; the futex-waiter scan's pin settle): no
    // compressor thread ever waits at the gate, which is what lets
    // pauseForFork wait for the tick without a cap.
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
    // SmashHeap::lock() (fork prepare): wait out every in-flight gated
    // section, then keep new ones out until openForkGate() (SmashHeap::unlock,
    // parent and child).
    void closeForkGate() { fork_gate_.close(); }
    void openForkGate() { fork_gate_.open(); }
private:
    std::atomic<bool> running_{false};

    // Fork coordination. paused_ is set by the atfork prepare handler;
    // in_tick_ is set while the coordinator is mid-tick (holding page
    // locks etc.). prepare waits for in_tick_=0 before letting fork()
    // proceed, so the child never inherits a half-done tick.
    std::atomic<bool> paused_{false};
    std::atomic<bool> in_tick_{false};
    std::atomic<bool> fork_prepared_{false};  // pauseForFork done for this fork

public:
#ifdef SMASH_TEST_HOOKS
    // Fault injection for tests/compressor_shutdown_test.cpp. Compiled only
    // into test binaries that define SMASH_TEST_HOOKS; libsmash never sees it.
    //   hold_helpers:        helpers never ack a dispatch while running_ is
    //                        true (models a helper that wakes only after
    //                        stop() cleared running_, or one never scheduled)
    //   fail_helper_create:  start()'s helper pthread_create "fails" (EAGAIN)
    //   dispatch_waits:      dispatches that waited on at least one helper
    static inline std::atomic<bool> s_test_hold_helpers_{false};
    static inline std::atomic<bool> s_test_fail_helper_create_{false};
    static inline std::atomic<uint64_t> s_test_dispatch_waits_{0};
    // Fault injection for tests/uffd_restore_failsafe_test.cpp (uffd
    // reclaim, shadow-verify mismatch: the frame must go back to the page).
    //   shadow_mismatch:   the reclaim's shadow verify always reports a write
    //   restore_fail:      bitmask of restore steps that "fail" (ENOMEM):
    //                      1 = UFFDIO_MOVE back, 2 = UFFDIO_COPY,
    //                      4 = the non-uffd fallbacks (/proc/self/mem)
    //   no_rbatch:         reclaimBatch() takes the per-page uffdReclaim()
    //   mismatch_restores: mismatch restores attempted
    static inline std::atomic<bool> s_test_shadow_mismatch_{false};
    static inline std::atomic<int> s_test_restore_fail_{0};
    static inline std::atomic<bool> s_test_no_rbatch_{false};
    // SMASH_TEST_SNAP_DELAY_US: a sleep inside snapRead's guarded window.
    static inline long s_test_snap_delay_us_ = 0;
    static inline std::atomic<uint64_t> s_test_mismatch_restores_{0};
    //   selfmem_fail_n:    the next N /proc/self/mem restore writes "fail"
    //   round_cb:          called (page lock held) after every restore round
    //                      that did not put the data back, with the page
    static inline std::atomic<int> s_test_selfmem_fail_n_{0};
    static inline std::atomic<void (*)(void*)> s_test_round_cb_{nullptr};
    void testUffdInit() { uffdInit(); }
    bool testUffdMode() const { return uffd_mode_; }
    static inline std::atomic<uint64_t> s_test_ticks_{0};  // completed ticks
    // restore_gap_us (SMASH_TEST_RESTORE_GAP_US, read in init): sleep this
    // long inside restorePageContents' non-atomic window (tests/
    // restore_race_test.cpp); restore_gaps counts restores that took it.
    static inline std::atomic<uint32_t> s_test_restore_gap_us_{0};
    static inline std::atomic<uint64_t> s_test_restore_gaps_{0};
    // Force the rare restore/compress fallbacks (issue #157), read in init:
    //   no_self_mem (SMASH_TEST_NO_SELF_MEM):          never use /proc/self/mem
    //   fail_restore_mprotect (SMASH_TEST_FAIL_RESTORE_MPROTECT=N): the
    //       next N mprotect(PROT_RW)s after a /proc/self/mem write "fail" (ENOMEM)
    //   fail_protnone (SMASH_TEST_FAIL_PROTNONE):      compressPage's
    //       per-page PROT_NONE (and its remap fallback) "fail" (VMA cap)
    static inline std::atomic<bool> s_test_no_self_mem_{false};
    static inline std::atomic<int64_t> s_test_fail_restore_mprotect_{0};
    static inline std::atomic<bool> s_test_fail_protnone_{false};
    //   fail_store (SMASH_TEST_FAIL_STORE): CompressStore::store() "fails" (full)
    static inline std::atomic<bool> s_test_fail_store_{false};
    //   fail_resident (SMASH_TEST_FAIL_RESIDENT_MPROTECT=N): the next N
    //       makeResidentPageWritable mprotects "fail"
    static inline std::atomic<int64_t> s_test_fail_resident_{0};
    // tests/fork_restore_race_test.cpp: PageState of the smash page holding
    // `a` (-1: not a smash page).
    int testPageState(uintptr_t a) const {
        if (!vm_ || !states_ || !vm_->contains(a)) return -1;
        return static_cast<int>(states_->get(vm_->pageIndex(a)));
    }
#endif
#ifdef SMASH_TEST_HOOKS
    // Set by the test through the exported smash_test_set_gap_callback()
    // (smash_heap.cpp, hooks builds only): called at every testRestoreGap(),
    // so a test thread can store into `page` exactly inside the window. No
    // dlsym from smash: a lookup of a missing symbol mallocs (dlerror), which
    // hung every preloaded process at heap construction.
    static inline std::atomic<void (*)(void*)> s_test_gap_cb_{nullptr};
#endif
    // Called right after restore/compress code makes `page` accessible again
    // (test hook only; a no-op in libsmash). Sleeps SMASH_TEST_RESTORE_GAP_US
    // so a concurrent store from another thread is guaranteed to land here:
    // it must survive whatever the code does next.
    static void testRestoreGap(void* page) {
#ifdef SMASH_TEST_HOOKS
        if (const uint32_t gap = s_test_restore_gap_us_.load(std::memory_order_relaxed)) {
            s_test_restore_gaps_.fetch_add(1, std::memory_order_relaxed);
            if (auto cb = s_test_gap_cb_.load(std::memory_order_acquire)) cb(page);
            usleep(gap);
        }
#else
        (void)page;
#endif
    }
    // Same for a multi-page restore: every page of [base, base + n pages)
    // is offered to the callback, then one sleep.
    static void testRestoreGapRange(void* base, size_t n) {
#ifdef SMASH_TEST_HOOKS
        if (const uint32_t gap = s_test_restore_gap_us_.load(std::memory_order_relaxed)) {
            s_test_restore_gaps_.fetch_add(1, std::memory_order_relaxed);
            if (auto cb = s_test_gap_cb_.load(std::memory_order_acquire))
                for (size_t k = 0; k < n; ++k) cb(static_cast<char*>(base) + k * kPageSize);
            usleep(gap);
        }
#else
        (void)base; (void)n;
#endif
    }
    // Non-deferred compressPage hands the page back without compressing it
    // (ratio reject, store full, PROT_NONE refused at the VMA cap). The page
    // has been PROT_READ since the snapshot and was never decommitted, so its
    // bytes are already the newest (a later store faulted and waits on the
    // page lock): only give write access back. Copying the snapshot back,
    // as before, overwrote a store that landed between the mprotect and the
    // copy, and zeroed a slot allocated (span takeSlot, no page lock) after
    // zeroFreeSlots read the bitmap (#157). If the mprotect fails the page
    // stays PROT_READ; a store faults and handleFault's ACTIVE case retries.
    void handBackSnapshotPage(void* page_addr) {
        vm::protectPages(page_addr, kPageSize, true, true);
        testRestoreGap(page_addr);
    }
    static bool testFailProtNone() {
#ifdef SMASH_TEST_HOOKS
        return s_test_fail_protnone_.load(std::memory_order_relaxed);
#else
        return false;
#endif
    }
    // The next SMASH_TEST_FAIL_RESIDENT_MPROTECT calls of
    // makeResidentPageWritable "fail" their mprotect (callback first).
    static bool testFailResidentMprotect(void* page) {
#ifdef SMASH_TEST_HOOKS
        int64_t left = s_test_fail_resident_.load(std::memory_order_relaxed);
        while (left > 0) {
            if (s_test_fail_resident_.compare_exchange_weak(left, left - 1, std::memory_order_relaxed)) {
                s_test_restore_gaps_.fetch_add(1, std::memory_order_relaxed);
                if (auto cb = s_test_gap_cb_.load(std::memory_order_acquire)) cb(page);
                return true;
            }
        }
#endif
        (void)page;
        return false;
    }
    static bool testFailStore() {
#ifdef SMASH_TEST_HOOKS
        return s_test_fail_store_.load(std::memory_order_relaxed);
#else
        return false;
#endif
    }
    // Pause the coordinator (called from a pthread_atfork prepare handler in
    // the parent before fork()). Wait briefly for any in-flight tick to
    // finish. We cap the wait so a stuck tick can never deadlock fork().
    void pauseForFork() {
        // Runs on the forking thread: record its page-lock token for the
        // child's releaseForeignForFork (see there; macOS tokens change).
        if (locks_) locks_->noteForkPrepare();
        // Idempotent per fork: on Linux alloc8's pthread_atfork prepare (which
        // calls SmashHeap::lock()) runs BEFORE smash's own, so lock() calls
        // this first and smash's handler then finds it done.
        if (fork_prepared_.exchange(true, std::memory_order_acq_rel)) return;
        quiesceForFork();
        uffdPrepareFork();
    }

    // No tick runs once this returns, until resumeAfterFork / resetForFork.
    // Idempotent. Also called on its own, before any other library's fork
    // handlers: a tick may allocate from another malloc, so it must finish
    // before that allocator's prepare takes its locks.
    void quiesceForFork() {
        // seq_cst store + seq_cst load: the Dekker pairing with coordEntry's
        // in_tick_-then-paused_ sequence (see the comment there). Plain
        // release/acquire does NOT forbid the store-load reordering this
        // handshake relies on.
        paused_.store(true, std::memory_order_seq_cst);
        // External-page detaches (munmap/madvise/mprotect interposers) and
        // every other application-thread page transition are kept out of the
        // fork by the fork gate, which SmashHeap::lock() closes.
        // Wait for an in-flight tick to finish: every compressor-thread page
        // transition (including a restore of a page a compressor thread
        // faulted on: libc reading heap memory, e.g. localtime's tz state or
        // a setenv'd string) is then complete, and with paused_ set no new
        // tick starts. Phases poll paused_ per page, so this is short. It was
        // capped at 50 ms ("a stuck tick must not deadlock fork()"), but a
        // tick still running after the cap could restore a page across
        // fork() (the fork-restore race, via a compressor thread). No
        // compressor thread waits for this forking thread: the fork gate
        // never makes one wait (exempt, or tryEnter), and the prepare holds
        // no smash lock yet. A wait past 1 s is reported once.
        for (int i = 0; in_tick_.load(std::memory_order_seq_cst); ++i) {
            if (i == 1000) {
                static const char msg[] =
                    "[smash WARN] fork: waiting for the compressor's tick to finish (>1 s)\n";
                (void)!::write(2, msg, sizeof(msg) - 1);
            }
            usleep(1000);
        }
    }

    // Resume after fork() in the parent.
    void resumeAfterFork() {
        if (uffd_mode_) fork_unprotect_.store(true, std::memory_order_relaxed);
        fork_prepared_.store(false, std::memory_order_release);
        paused_.store(false, std::memory_order_release);
    }

    // Reset thread-management bookkeeping in a fork()'d child. The actual
    // pthreads themselves are already gone — Linux fork() only clones the
    // calling thread — but the parent's pthread_t handles are still in our
    // arrays and `running_`/`helpers_created_` still claim threads exist.
    // Without this, the singleton's startCompression() CAS fails (because
    // compression_started_ is true) and the child runs with no compressor.
    void resetForFork() {
        fork_unprotect_.store(false, std::memory_order_relaxed);  // the child keeps them
        fork_prepared_.store(false, std::memory_order_release);
        fork_gate_.resetInChild();
        // Page locks held by parent threads that don't exist here (a fault
        // mid-restore): release them, or the child's first touch of that page
        // spins forever. Observed: Valkey BGSAVE child at 100% CPU in
        // PageLockTable::lock under SMASH_TRACK_EXTERNAL=1 (2 of ~30 runs).
        if (locks_ && vm_) {
            const size_t bump = vm_->rawNextPage(), contig = vm_->contigPages();
            locks_->releaseForeignForFork(0, bump < contig ? bump : contig);
            if (vm_->committedPages() > contig)
                locks_->releaseForeignForFork(contig, vm_->committedPages());
        }
        // Child: the inherited uffd refers to the PARENT's mm; never use it.
        if (uffd_ >= 0) { close(uffd_); uffd_ = -1; }
        vm::g_uffd_fd.store(-1, std::memory_order_seq_cst);
        if (ext_uffd_ >= 0) { close(ext_uffd_); ext_uffd_ = -1; }
        vm::g_uffd_ext_fd.store(-1, std::memory_order_seq_cst);
        vm::g_uffd_ext_probe.store(0, std::memory_order_seq_cst);
        ext_remove_ = false;  // no reader here, and no registration (no EVENT_FORK)
        rm_joinable_ = false;  // the parent's reader thread does not exist here
        if (rm_wake_fd_ >= 0) { close(rm_wake_fd_); rm_wake_fd_ = -1; }
        ext_twin_ = nullptr;
        vm::g_uffd_off.store(true, std::memory_order_release);  // uffdInit never runs again here
        uffd_mode_ = false;
        wp_scan_ = false;  // child: no uffd-wp registration (soft-dirty again)
        vm::g_uffd_wp = false;
        running_.store(false, std::memory_order_release);
        paused_.store(false, std::memory_order_release);
        in_tick_.store(false, std::memory_order_release);
        coord_thread_ = pthread_t{};
        for (int i = 0; i < kMaxHelpers; ++i) {
            helper_threads_[i] = pthread_t{};
            helper_done_gen_[i].store(0, std::memory_order_relaxed);
        }
        helpers_created_ = 0;
        active_workers_ = kCompressorWorkers;
        // The child's SMASH_REPORT / metrics describe the child only.
        runStatsResetForFork();
        pressureAfterFork();
        work_gen_.store(0, std::memory_order_release);
        work_waker_.reinitAfterFork();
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
        if (clear_refs_fd_ >= 0) { close(clear_refs_fd_); clear_refs_fd_ = -1; }
        if (pagemap_fd_ >= 0)    { close(pagemap_fd_);    pagemap_fd_ = -1; }
        closeSelfMemFdsForFork();  // the pool (fds[0] may be self_mem_fd_)
        if (self_mem_fd_ >= 0)   { close(self_mem_fd_);   self_mem_fd_ = -1; }
        // Reopen it now, inside fork(), for the child. Opened lazily on the
        // first restore instead, a fork-server child (Firefox Nightly's
        // content processes) is already sandboxed: the open is denied, the
        // restore falls back to swapInPage's mremap, and the content
        // sandbox kills the process on mremap (SIGSYS, syscall 25).
        openSelfMemFds();
        // page_idle bitmap fd is process-global (not /proc/self), but re-probe
        // in the child since PFNs and privilege may differ; reset the cache.
        if (page_idle_fd_ >= 0)  { close(page_idle_fd_);  page_idle_fd_ = -1; }
        if (kpageflags_fd_ >= 0) { close(kpageflags_fd_); kpageflags_fd_ = -1; }
        idle_read_ok_ = -1;
        // The smash-idled socket is the parent's connection (registered for
        // the parent's pid): drop our copy and let the child connect afresh.
        if (idled_fd_ >= 0) { close(idled_fd_); idled_fd_ = -1; }
        idled_ = false;
        idled_tried_ = false;
        idled_armn_ = 0;
        pthread_mutex_init(&idled_mu_, nullptr);
        // Probe again now, inside fork(): Firefox's fork server children
        // install their seccomp sandbox right after fork returns.
        idledProbeEarly();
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
                    void* dst = store_->store(src, csz, &new_alloc, i);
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
        if (spill_fd_ >= 0) { close(spill_fd_); spill_fd_ = -1; }
        spill_map_size_ = 0;
        spill_meta_ = nullptr;
        spill_.reset();                // forget inherited parent spill, !ready
        spill_init_done_ = false;      // allow the child to re-init lazily
#endif
    }
private:

    // Work dispatch: the coordinator publishes one word per dispatch,
    // (sequence << 16) | (active workers << 8) | phase, and helpers compare it
    // against their last-seen word to detect new work. The active count and
    // phase travel in the same word as the sequence so a helper acts on the
    // values of the dispatch it observed. When they were separate plain fields
    // (active_workers_, current_phase_), a parked helper the coordinator was
    // not waiting for could wake late, read an active_workers_ that
    // adaptWorkerCount() had since raised to include it, and run a phase on
    // its range outside any dispatch: concurrently with the coordinator's
    // single-threaded steps (range partitioning, chunk-bitmap rebuild), or a
    // second time in the next dispatch (Phase 1 aging its pages twice).
    // ThreadSanitizer reported the active_workers_ read in helperEntry
    // racing with the write in adaptWorkerCount.
    std::atomic<uint64_t> work_gen_{0};
    static constexpr uint64_t kGenSeqShift = 16;
    static_assert(kMaxCompressorWorkers <= 255, "active count must fit dispatch word byte");
    static constexpr uint64_t dispatchWord(uint64_t seq, int nw, int phase) {
        return (seq << kGenSeqShift) | (static_cast<uint64_t>(nw) << 8) |
               static_cast<uint64_t>(phase);
    }
    Waker work_waker_;       // helpers park here between dispatches
    // Last dispatch word each helper finished, or kHelperExited once the
    // helper has left its loop for good.
    std::atomic<uint64_t> helper_done_gen_[kMaxHelpers]{};
    // Stored by an exiting helper. It compares >= every dispatch word, so a
    // dispatch() still waiting on that helper completes instead of spinning
    // forever. No real word reaches it: the 48-bit sequence would have to
    // wrap (2^48 dispatches; at 4 per 1 s tick, ~2 million years). The
    // helper stores it only after its last executePhase() returned, so the
    // coordinator never proceeds while that helper is still mid-phase.
    static constexpr uint64_t kHelperExited = UINT64_MAX;

    // ── Adaptive worker scaling (Little's Law) ─────────────────────────
    //
    // By Little's Law, the average number of items in a stable queueing
    // system is L = λ · W, where λ is the arrival rate and W is the mean
    // service time.  For the compression queue:
    //
    //   λ  = pages becoming eligible for compression per tick
    //   μ  = pages one worker compresses per tick  (service rate = 1/W)
    //
    // To keep the queue drained (L → 0), total service rate must meet
    // arrival rate: N · μ ≥ λ.  Solving for the minimum worker count:
    //
    //   N_needed = ⌈λ / μ⌉
    //
    // Both λ and μ are measured each tick and smoothed with EMAs.
    // Workers are pre-allocated up to kMaxCompressorWorkers; helper threads
    // are lazily created on first scale-up and parked when not needed.
    int active_workers_{kCompressorWorkers};  // current active count (runtime)
    int helpers_created_ = 0;  // how many helper threads have been pthread_create'd

    // Per-worker counters for the current tick (reset each tick)
    std::atomic<uint32_t> worker_pages_eligible_[kMaxCompressorWorkers]{};
    std::atomic<uint32_t> worker_pages_compressed_[kMaxCompressorWorkers]{};

    // Exponential moving averages (fixed-point: multiply by 256 to avoid float)
    // EMA update: ema = ema + (sample - ema) / 4   (α = 1/4, ~4-tick response)
    uint32_t lambda_ema_ = 0;  // pages eligible per tick (× 256)
    uint32_t mu_ema_ = 256;    // pages compressed per worker per tick (× 256, init=1 to avoid /0)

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
    bool lookupSpanInfo(size_t page_idx, uint8_t& arena_id, uint8_t& sc) {
        arena_id = 0; sc = 0;
        if (!page_map_) return false;
        void* addr = vm_->pageAddress(page_idx);
        Span* span = page_map_->get(reinterpret_cast<uintptr_t>(addr));
        if (!span) return false;
        arena_id = span->arena_id;
        if (span->is_large) {
            sc = largeSizeClass(span->page_count);
        } else {
            sc = span->size_class;
        }
        return true;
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
            workers_[0].sc_stats[bidx].recordRedirty(rewritten);
    }

    bool sameSpan(size_t page_a, size_t page_b) {
        if (!page_map_) return false;
        Span* sa = page_map_->get(reinterpret_cast<uintptr_t>(vm_->pageAddress(page_a)));
        Span* sb = page_map_->get(reinterpret_cast<uintptr_t>(vm_->pageAddress(page_b)));
        return sa && sb && sa == sb;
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
            if (!(span->bitmap[slot / 64] & (1ULL << (slot % 64)))) continue;

            // Overlap with this page
            size_t zero_start = (slot_start > page_off) ? slot_start : page_off;
            size_t zero_end = (slot_end < page_end_off) ? slot_end : page_end_off;
            if (zero_start >= zero_end) continue;

            size_t buf_offset = zero_start - page_off;
            ntZeroMemory(static_cast<char*>(page_buf) + buf_offset, zero_end - zero_start);
        }
    }

    // Cold streak a page restarts with after a fault restores it (see
    // g_refault_probation): 0 normally, the cooling threshold under TAP.
    static uint8_t refaultColdStart() {
        if (!g_refault_probation) return 0;
        const int t = getCoolingCloseTicks();
        return static_cast<uint8_t>(t > 0 && t < 255 ? t : 0);
    }

    // Shadow verification: the blob was compressed from a copy of the page
    // with its free slots zeroed (zeroFreeSlots), but the live page keeps
    // whatever stale bytes those slots held. Comparing the raw page against
    // the decompressed blob therefore failed on every page with a non-zero
    // free slot, so such pages were discarded and recompressed every tick and
    // never reclaimed (measured: a heap with holes from overwrites stayed
    // fully resident; SMASH_AGE_ORDER made it the common case). Compare with
    // the free slots zeroed the same way. A slot allocated or freed since
    // compression still shows up as a mismatch (conservative discard).
    // The compressor's read of a page through its address. An ext page a
    // raw mremap may move at any time (the kernel does not wait for smash;
    // see the remap note at ext_uffd_): a SIGSEGV on it lands back here
    // (vm::SnapGuard) and the page is skipped, instead of killing the
    // process from the compressor thread. (process_vm_readv does the same
    // at ~2.8 us per 4 KiB read on the x86-64 test host, vs 76 ns for the
    // memcpy: it doubled the compressor's CPU time on external pages.)
    bool snapRead(void* dst, const void* src, size_t i) {
#ifdef __linux__
        if (ext_twin_ && extGated(i)) {
            vm::SnapGuard& g = vm::snapGuard();
            // The thread's signal mask, read once per thread (smash's own
            // threads never change it): restored after a landing, instead of
            // sigsetjmp saving it with a syscall on every read.
            static thread_local sigset_t t_mask;
            static thread_local bool t_mask_ok = false;
            if (!t_mask_ok) t_mask_ok = pthread_sigmask(SIG_SETMASK, nullptr, &t_mask) == 0;
            sigjmp_buf jb;
            if (sigsetjmp(jb, t_mask_ok ? 0 : 1)) {  // a SIGSEGV in the copy: the page is gone
                if (t_mask_ok) pthread_sigmask(SIG_SETMASK, &t_mask, nullptr);
                snap_skips_.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            g.lo = reinterpret_cast<uintptr_t>(src);
            g.hi = g.lo + kPageSize;
            g.jb = &jb;
            std::atomic_signal_fence(std::memory_order_seq_cst);
            g.active = 1;
            std::atomic_signal_fence(std::memory_order_seq_cst);
#ifdef SMASH_TEST_HOOKS
            if (const long us = s_test_snap_delay_us_) {  // widen the window (raw_mremap_test)
                struct timespec ts{0, us * 1000};
                syscall(SYS_nanosleep, &ts, nullptr);
            }
#endif
            std::memcpy(dst, src, kPageSize);
            std::atomic_signal_fence(std::memory_order_seq_cst);
            g.active = 0;
            return true;
        }
#else
        (void)i;
#endif
        __builtin_memcpy(dst, src, kPageSize);
        return true;
    }
    bool shadowMatches(const void* page_addr, const void* decompressed, size_t page_idx) {
        alignas(64) unsigned char live[kPageSize];
        __builtin_memcpy(live, page_addr, kPageSize);
#ifndef SMASH_ABLATION_NO_ZERO_DEFERRED  // the blob then holds stale slots too
        zeroFreeSlots(live, page_idx);
#endif
        return __builtin_memcmp(live, decompressed, kPageSize) == 0;
    }

    // ── Observe-mode helpers (SMASH_MODE=observe) ─────────────────────────
    bool obs_vm_readv_ok_ = true;  // process_vm_readv usable (seccomp may deny it)

    // CompressStore::store() rounds a blob up to 16 B (minimum one FreeNode);
    // this is the byte cost a real run would charge to the store. Store
    // fragmentation and per-region slack are NOT modeled (see estimator.md).
    static uint32_t obsBlobCost(size_t comp_size) {
        size_t a = (comp_size + 15) & ~static_cast<size_t>(15);
        return static_cast<uint32_t>(a < 16 ? 16 : a);
    }
    // Ratio histogram bins: 0 = failed the ratio gate (kept uncompressed),
    // 1 = <2x, 2 = 2-4x, 3 = 4-8x, 4 = 8-16x, 5 = >=16x, 6 = all-zero page.
    static int obsHistBin(size_t comp_size, bool zero_page) {
        if (zero_page) return 6;
        if (comp_size > kPageSize / 2) return 1;
        if (comp_size > kPageSize / 4) return 2;
        if (comp_size > kPageSize / 8) return 3;
        if (comp_size > kPageSize / 16) return 4;
        return 5;
    }
    static uint32_t obsHash(const void* p) {
        const uint64_t* w = static_cast<const uint64_t*>(p);
        uint64_t h = 0x9E3779B97F4A7C15ULL;
        for (size_t k = 0; k < kPageSize / 8; ++k) {
            h ^= w[k];
            h *= 0xff51afd7ed558ccdULL;
            h ^= h >> 29;
        }
        return static_cast<uint32_t>(h ^ (h >> 32));
    }
    // Read a page into buf without risking a fatal fault (see compressPage).
    bool obsReadPage(void* buf, const void* page_addr) {
#ifdef __linux__
        if (obs_vm_readv_ok_) {
            struct iovec local_iov{buf, kPageSize};
            struct iovec remote_iov{const_cast<void*>(page_addr), kPageSize};
            ssize_t r = process_vm_readv(getpid(), &local_iov, 1, &remote_iov, 1, 0);
            if (r == static_cast<ssize_t>(kPageSize)) return true;
            if (r < 0 && (errno == ENOSYS || errno == EPERM)) obs_vm_readv_ok_ = false;
            else return false;
        }
#endif
        __builtin_memcpy(buf, page_addr, kPageSize);
        return true;
    }
    // compressPage (worker, page lock held): the blob was produced and
    // discarded; enter the shadow stage.
    void obsRecord(size_t i, const void* snapshot, size_t comp_size,
                   size_t alloc_size, bool zero_page) {
        const uint32_t blob = zero_page ? 0u : static_cast<uint32_t>(alloc_size);
        obs_blob_[i] = static_cast<uint16_t>(blob > 0xFFFF ? 0xFFFF : blob);
        obs_hash_[i] = obsHash(snapshot);
        obs_tick_[i] = tick_counter_;
        obs_.snapshots.fetch_add(1, std::memory_order_relaxed);
        if (zero_page) obs_.zero.fetch_add(1, std::memory_order_relaxed);
        obs_.hist[obsHistBin(comp_size, zero_page)].fetch_add(1, std::memory_order_relaxed);
        obs_.shadow_pages.fetch_add(1, std::memory_order_relaxed);
        obs_.shadow_blob.fetch_add(obs_blob_[i], std::memory_order_relaxed);
        obs_stage_[i].store(kObsShadow, std::memory_order_release);
    }
    // Leave the observe lifecycle. why: 0 = access, 1 = freed, 2 = content
    // changed inside the shadow window. Exactly one caller wins the exchange.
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
            if (why == 0)
                (was_write ? obs_.refault_w : obs_.refault_r).fetch_add(1, std::memory_order_relaxed);
        }
        if (why == 1) obs_.freed.fetch_add(1, std::memory_order_relaxed);
    }
    // Phase 1 (worker owning page i). `accessed` is the tracker's verdict for
    // this tick (write bit, plus the idle-bit read signal when available).
    // noinline: big stack buffers must not land in tick()'s frame (the
    // coordinator runs on a 128 KiB stack; sigusr1Handler is deep too).
    __attribute__((noinline, cold)) void obsPhase1(size_t i, bool accessed, bool written) {
        const uint8_t stg = obs_stage_[i].load(std::memory_order_acquire);
        if (stg == kObsNone) return;
        if (accessed) { obsClear(i, 0, written); return; }
        if (stg != kObsShadow) return;
        if (tick_counter_ - obs_tick_[i] < static_cast<uint32_t>(getDeferredReclaimDelay()))
            return;
        // Phase B's content compare: a real run drops the frame only if the
        // page still matches its blob (free slots zeroed on both sides).
        void* pa = vm_->pageAddress(i);
        alignas(64) unsigned char live[kPageSize];
        if (!pa || !obsReadPage(live, pa)) { obsClear(i, 1); return; }
#ifndef SMASH_ABLATION_NO_ZERO_DEFERRED
        zeroFreeSlots(live, i);
#endif
        if (obsHash(live) != obs_hash_[i]) { obsClear(i, 2); return; }
        uint8_t expect = kObsShadow;
        if (!obs_stage_[i].compare_exchange_strong(expect, kObsReclaimed,
                                                   std::memory_order_acq_rel))
            return;  // freed concurrently
        const int64_t blob = obs_blob_[i];
        obs_.shadow_pages.fetch_sub(1, std::memory_order_relaxed);
        obs_.shadow_blob.fetch_sub(blob, std::memory_order_relaxed);
        obs_.recl_pages.fetch_add(1, std::memory_order_relaxed);
        obs_.recl_blob.fetch_add(blob, std::memory_order_relaxed);
        obs_.reclaims.fetch_add(1, std::memory_order_relaxed);
#ifdef __linux__
        // A real run's reclaimed page faults on ANY access. Reads are only
        // visible through the idle bitmap; arm it so phase1's existing
        // idle-bit check reports a read as an access (fault-free).
        if (armIdleRead(i) && read_armed_) { read_armed_[i] = 1; arm_cc_[i] = cold_count_[i]; }
#endif
    }

    // ── Chunk bitmap management ───────────────────────────────────────────

    void rebuildChunkBitmap(size_t committed) {
        size_t nchunks = (committed + kChunkSize - 1) / kChunkSize;
        // With external pages tracked, committed spans the whole contiguous
        // reservation (externals sit above it). Pages in [bump, contig) were
        // never handed out and are EMPTY: skip those chunks instead of
        // reading millions of state bytes every tick.
        const size_t contig = vm_->contigPages();
        const size_t bump = vm_->rawNextPage();
        const size_t gap_lo = (bump + kChunkSize - 1) / kChunkSize;
        const size_t gap_hi = contig / kChunkSize;
        for (size_t c = 0; c < nchunks; ++c) {
            if (c >= gap_lo && c < gap_hi && committed > contig) {
                live_chunks_[c] = 0;
                c = gap_hi - 1;
                continue;
            }
            uint64_t mask = 0;
            size_t base = c * kChunkSize;
            size_t end = base + kChunkSize;
            if (end > committed) end = committed;
            for (size_t i = base; i < end; ++i) {
                if (states_->get(i) != PageState::EMPTY)
                    mask |= (1ULL << (i - base));
            }
            live_chunks_[c] = mask;
        }
    }

    // Iterate live pages in [start, end) and call fn(page_idx)
    template<typename Fn>
    void forEachLivePage(size_t start, size_t end, Fn&& fn) {
#ifdef SMASH_ABLATION_NO_CHUNK_BITMAP
        // Linear scan fallback (ablation: measure chunk bitmap contribution)
        for (size_t i = start; i < end; ++i) {
            if (states_->get(i) != PageState::EMPTY)
                fn(i);
        }
#else
        size_t start_chunk = start / kChunkSize;
        size_t end_chunk = (end + kChunkSize - 1) / kChunkSize;
        for (size_t c = start_chunk; c < end_chunk; ++c) {
            uint64_t mask = live_chunks_[c];
            if (mask == 0) continue;
            // Fork prepare / kill-switch request: stop at a page boundary;
            // every phase is resumable on the next tick.
            if ((c & 15) == 0 && tickAbortRequested()) [[unlikely]] return;
            size_t base = c * kChunkSize;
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
        size_t resident = 0;
        struct Flush {
            std::atomic<size_t>& acc; size_t& n;
            ~Flush() { acc.fetch_add(n, std::memory_order_relaxed); }
        } flush{p1_resident_acc_, resident};
        // Rebuild the migration pre-filter for [start, end): clear, then
        // re-set from the live pages below (EMPTY pages stay clear). Store
        // only into nonzero words: the range can cover the never-used part
        // of the arena reservation (with SMASH_TRACK_EXTERNAL the external
        // slots sit past it), and unconditional zero stores made the whole
        // 640 KiB bitmap resident (0.5 MiB under jemalloc+smash).
        if (mig_bits_) {
            for (size_t w = (start + 63) / 64; w < end / 64; ++w)
                if (mig_bits_[w].load(std::memory_order_relaxed))
                    mig_bits_[w].store(0, std::memory_order_relaxed);
        }
        forEachLivePage(start, end, [&](size_t i) {
            if (fill_mark_) eagerTrack(i);
            if (restore_mark_ && restore_mark_[i]) --restore_mark_[i];
            if (mig_bits_) {
                const PageState ms = states_->get(i);
                if ((restore_mark_ && restore_mark_[i]) || ms == PageState::COMPRESSED ||
                    ms == PageState::COMPRESSING || ms == PageState::COMPRESSED_SHADOW)
                    migBitSet(i);
            }
            PageState st = states_->get(i);
            if (comp_age_) {
                if (st == PageState::COMPRESSED) {
                    if (comp_age_[i] < 255) ++comp_age_[i];
                } else if (comp_age_[i]) {
                    comp_age_[i] = 0;
                }
            }
            if (obs_stage_ && st != PageState::ACTIVE && st != PageState::ACTIVE_MONITORING &&
                obs_stage_[i].load(std::memory_order_relaxed) != kObsNone)
                obsClear(i, 1);  // retired without passing through the release hook
            if (st == PageState::ACTIVE || st == PageState::ACTIVE_MONITORING) {
                ++resident;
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
                // Read detection via idle-page tracking: a page armed idle
                // (armIdleRead) whose idle bit was CLEARED has been read since
                // — count that as an access, fault-free. soft-dirty
                // (accessed_) only covers writes; this adds the read signal.
                // Only ARMED pages: an ACTIVE_MONITORING page is armed at the
                // base floor (escalateToDeepMonitoring); before that its bit
                // was never set and always read "accessed", which reset its
                // cold count every tick so it never reached the floor — with
                // PROT_READ write tracking (no soft-dirty: arm64) nothing was
                // ever compressed once idle tracking was on.
                if (!accessed && idle_read_ok_ == 1 && idle_armed_ && idle_armed_[i]) {
                    if (idled_) {
                        if (i < idled_npages_ && idle_hit_[i]) accessed = true;
                    } else {
                        uint64_t pfn = pfnForPage(i);
                        if (pfn && !isPageIdle(pfn)) accessed = true;  // read since armed
                    }
                }
#endif
                if (obs_stage_) obsPhase1(i, accessed, written);
                const uint8_t pfm = pf_mark_ ? static_cast<uint8_t>(pf_mark_[i]) : 0;
                if (pfm == kPfMarkFresh) pf_mark_[i] = kPfMarkArmed;  // skip the restore's own write
                if (accessed) {
#ifdef SMASH_RETENTION_TRACE
                    rtrace::onAccess(i, static_cast<uint8_t>(cold_count_[i]));
#endif
                    // Refault probation lasts the restore window: a write
                    // here is usually the burst that faulted the page in,
                    // and resetting to 0 would let its own frees refill
                    // the page's holes with hot objects (see v58 note).
                    cold_count_[i] = (restore_mark_ && restore_mark_[i]) ? refaultColdStart() : 0;
                    if (pfm == kPfMarkArmed) {  // a prefetch that paid off
                        pf_mark_[i] = 0;
                        rstats::g.pf_touched.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (read_armed_) read_armed_[i] = 0;
                    if (idle_armed_) idle_armed_[i] = 0;
                    // Access can change contents — the incompressibility
                    // verdict behind the ratio-gate backoff is stale.
                    compress_fail_count_[i] = 0;
                    accessed_[i].store(false, std::memory_order_relaxed);
                } else {
                    if (cold_count_[i] < 255) cold_count_[i]++;
                    // Under soft-dirty an unarmed ACTIVE page's quiet ticks say
                    // nothing about reads: don't let them erase its refault
                    // history (that made read-hot pages recompress on a cycle).
                    if (!(read_armed_ && softdirty_now_ && st == PageState::ACTIVE && !read_armed_[i]))
                        decayResidentRecompressCount(i);
                }
            } else if (st == PageState::COMPRESSED) {
                if (read_armed_) read_armed_[i] = 0;  // a restore re-arms from scratch
                if (idle_armed_) idle_armed_[i] = 0;
                // Keep counting for compressed pages so zstd upgrade can trigger
                if (cold_count_[i] < 255) cold_count_[i]++;
                decayCompressedRecompressCount(i);
            }
            // A fresh block was handed out on this page (settleAllocPage) or a
            // thread cache holds a slot on it (holdCachedRange): one tick of
            // the hold is used up, and the page restarts its cold streak as an
            // allocation would. After the streak update above, so it ends at 0.
            if (alloc_hold_) {
                uint8_t h = alloc_hold_[i].load(std::memory_order_relaxed);
                if (h) {
                    while (h && !alloc_hold_[i].compare_exchange_weak(
                                    h, static_cast<uint8_t>(h - 1), std::memory_order_relaxed)) {}
                    cold_count_[i] = 0;
                }
            }
            if (g_tag_temperature || (g_tag_density && page_map_)) {
                // Temperature: frees on a cooling or compressed page must not
                // be cached (TAP, and every order unless SMASH_COLD_FREE=0:
                // a cached block on a compressed page is handed out by the
                // lean malloc with no settle).
                bool keep = false;
                if (g_tag_temperature) {
                    const PageState s2 = states_->get(i);
                    keep = s2 == PageState::COMPRESSED || s2 == PageState::COMPRESSING ||
                           s2 == PageState::COMPRESSED_SHADOW ||
                           cold_count_[i] >= static_cast<uint8_t>(getCoolingCloseTicks());
                }
                // Density mode: frees on a dense page of an aged span must not
                // be cached either. Approximate (bitmap read without the slab
                // lock; a stale bit costs one cached or one slow free).
                if (!keep && g_tag_density && page_map_) {
                    if (void* pa = vm_->pageAddress(i)) {
                        Span* sp = page_map_->get(reinterpret_cast<uintptr_t>(pa));
                        if (sp && !sp->is_large && sp->object_size && sp->bitmap && sp->aged) {
                            const size_t po = reinterpret_cast<uintptr_t>(pa) -
                                              reinterpret_cast<uintptr_t>(sp->base);
                            keep = sp->pageLiveBytes(po) >= Span::dense_bytes_;
                        }
                    }
                }
                vm_->markPageCold(i, keep);
            }
        });
    }

    // Slowly decay the per-page recompression count once a page settles into
    // a long cold streak. We trigger one decrement every kRcDecayColdTicks
    // ticks of inactivity (edge-detect on cold_count_), and a hard reset
    // when cold_count_ saturates — by that point the page has been quiet
    // for ~255 ticks and any prior thrash history is stale.
    // Rate rule (default): a RESIDENT page's quiet ticks do not erase its
    // thrash history; only surviving compression does (below). Quiet ticks
    // shorter than the backed-off floor are exactly what a thrashing page
    // shows between touches: with the old 8-tick edge decay below a 10-tick
    // cold floor, rc=1 decayed before the page could reach its doubled
    // floor, so per-page back-off was a no-op and only the latching bucket
    // bias protected thrashing pages. External pages keep the edge decay:
    // phase2 skips any external page with rc > 0 outright, so for them the
    // edge decay is the only way back. Saturated cold streak still resets.
    inline void decayResidentRecompressCount(size_t i) {
        if (ROIConfig::instance().thrash_backoff_legacy || i >= vm_->contigPages()) {
            decayRecompressCount(i);
        } else if (cold_count_[i] == 255) {
            recompress_count_[i] = 0;
        }
    }
    // A COMPRESSED page earns back one unit of back-off once it has stayed
    // compressed for half the backed-off cold wait that admitted it
    // (window << rc, window = half the base floor), and one more every
    // kRcDecayColdTicks after that. Scaling with rc matters where reads are
    // invisible (uffd-wp without the idle bitmap: refaults are the only read
    // signal): a read-periodic page then compresses at its backed-off floor
    // and comes back a fixed time later, and a fixed survival threshold
    // decayed it right back into the thrash.
    inline void decayCompressedRecompressCount(size_t i) {
        const uint32_t w = pageThrashWindow(i);
        if (ROIConfig::instance().thrash_backoff_legacy || !comp_age_) {
            decayRecompressCount(i);
            return;
        }
        if (cold_count_[i] == 255) { recompress_count_[i] = 0; return; }
        const uint32_t rc = recompress_count_[i];
        if (rc == 0) return;
        const uint32_t base = w ? w : kRcDecayColdTicks;
        uint32_t start = base << (rc < 8 ? rc : 8);
        if (start > kMaxEffectiveFloorTicks / 2) start = kMaxEffectiveFloorTicks / 2;
        const uint32_t a = comp_age_[i];
        if (a >= start && (a - start) % kRcDecayColdTicks == 0)
            recompress_count_[i] = static_cast<uint8_t>(rc - 1);
    }
    inline void decayRecompressCount(size_t i) {
        uint8_t cc = cold_count_[i];
        if (cc == 255) {
            recompress_count_[i] = 0;
        } else if (cc >= kRcDecayColdTicks
                   && cc % kRcDecayColdTicks == 0
                   && recompress_count_[i] > 0) {
            recompress_count_[i]--;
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
    __attribute__((cold)) void phase2Range(int worker_id, size_t start, size_t end) {
        arm_run_end_[worker_id] = SIZE_MAX;
        compress_run_end_[worker_id] = SIZE_MAX;
        const ROIConfig& cfg = ROIConfig::instance();
        uint32_t floor = effectiveColdFloor(cfg.cold_ticks_floor);
        // SMASH_CGROUP: near the container's memory limit, compress sooner
        // (see cgroupTick). Decided once per tick before phases dispatch.
        const cgroup::Decision cg_dec = cg_dec_;
        if (cg_dec.cold_floor && cg_dec.cold_floor < floor) floor = cg_dec.cold_floor;
        bool backoff_enabled = cfg.recompress_backoff;

        // No CPU-pressure multiplier and no per-tick compression budget.
        // The right signal for "don't compress this page yet" isn't
        // CPU saturation — it's "the program is still allocating into
        // this page." Span::allocate() resets cold_count_ for the page
        // it just handed out a chunk on, so a page being filled simply
        // never reaches the floor. Recompression-thrash is handled
        // independently by the per-page rc backoff below.
        const bool eager_tick = eager_on_;
        forEachLivePage(start, end, [&](size_t i) {
            // Eager fill: a page first committed during a fill and quiet for
            // one full tick is compressed at floor 1 instead of the cold
            // floor (once per page; see eagerTrack()).
            const bool eager = eager_tick && fill_mark_[i] == kFillPage;
            if (cold_count_[i] < (eager ? 1u : floor)) return;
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
            // Observe mode: already virtually compressed — a real run would
            // hold it COMPRESSED until an access, so don't re-snapshot it.
            if (obs_stage_ && obs_stage_[i].load(std::memory_order_relaxed) != kObsNone) return;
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
                    if (recompressPage(i, workers_[worker_id], target,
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
            // A futex waiter is blocked on this page (pinWaitPage).
            if (waitPinned(i)) return;
            // A fresh block or a thread-cached slot is on it (settleAllocPage).
            if (allocHeld(i)) return;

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
                Span* sp_p = page_map_->get(reinterpret_cast<uintptr_t>(page_addr_p));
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
                            auto& bs = workers_[worker_id].sc_stats[bidx_p];
                            if (bucket_pub_[bidx_p].budget_decision_hint == SizeClassStats::kBudgetSkip) {
                                return;
                            }
                            if (bs.persist_hint == 1) {
                                return;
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
                    if (external_pages_hot_from_profile_) return;
                    // Once burned, twice shy: if page thrashed THIS run, skip it.
                    if (recompress_count_[i] > 0) return;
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
            uint32_t profile_floor = floor;
            // Productive refault: page i gave up hot objects to migration
            // (smash_migrate_hint) since it was restored, so what stays is
            // colder than before. Its fault was not thrash: skip the
            // profile, recompression and bucket backoffs below and let it
            // compress again at the base floor.
            //
            // Prefetched-but-untouched page (SMASH_PREFETCH_FAST_RECOMPRESS):
            // same treatment. Prefetch restored it on a guess, nothing has
            // accessed it since, so it has no thrash history of its own and
            // must not wait out its bucket's back-off.
            const bool migrated_off = (migrate_count_ && migrate_count_[i] != 0) ||
                (pf_fast_recompress_ && pf_mark_ && pf_mark_[i] != 0);
            if (page_map_ && !migrated_off) {
                void* page_addr_pf = vm_->pageAddress(i);
                Span* sp_pf = page_map_->get(reinterpret_cast<uintptr_t>(page_addr_pf));
                if (sp_pf) {
                    uint8_t sc_pf = sp_pf->is_large
                        ? largeSizeClass(sp_pf->page_count)
                        : sp_pf->size_class;
                    if (sc_pf < kTotalBucketsPerArena) {
                        size_t bidx_pf = statsIndex(sp_pf->arena_id, sc_pf);
                        if (bidx_pf < kBucketTableLen) {
                            const auto& pf = workers_[worker_id].sc_stats[bidx_pf];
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
            // from the per-bucket EMA — fresh pages from a known-thrashy
            // call site inherit the wait without needing their own history.
            if (eager) profile_floor = 0;  // compress at cold_count_ >= 1
            uint32_t eff_floor = profile_floor;
            if (backoff_enabled && !migrated_off) {
                uint8_t rc = recompress_count_[i];
                uint8_t bucket_bias = 0;
                if (page_map_) {
                    void* page_addr = vm_->pageAddress(i);
                    Span* sp = page_map_->get(reinterpret_cast<uintptr_t>(page_addr));
                    if (sp) {
                        uint8_t sc_b = sp->is_large
                            ? largeSizeClass(sp->page_count)
                            : sp->size_class;
                        if (sc_b < kTotalBucketsPerArena) {
                            size_t bidx = statsIndex(sp->arena_id, sc_b);
                            if (bidx < kBucketTableLen) {
                                // Bucket bias: fresh pages from a thrashing
                                // (arena, bucket) get a longer initial cold
                                // window without needing to thrash themselves
                                // first.
                                //
                                // Default: a rate, not an event (bucketThrashy):
                                // the bucket's recent thrash refaults must be a
                                // large share of its recent compressions. The
                                // legacy EMA only ever rose, so one refault
                                // latched bias=1 for the whole bucket forever.
                                if (cfg.thrash_backoff_legacy) {
                                    uint16_t ema = bucket_rc_ema_x256_[bidx].load(
                                        std::memory_order_relaxed);
                                    if (ema >= kBucketRcBiasThreshold_x256) bucket_bias = 1;
                                } else if (bucketThrashy(bidx)) {
                                    bucket_bias = 1;
                                }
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
                // Eager pages back off from a 1-tick base like any other.
                uint64_t wide_floor = static_cast<uint64_t>(eager ? 1u : profile_floor) << shift32;
                if (wide_floor > kMaxEffectiveFloorTicks)
                    wide_floor = kMaxEffectiveFloorTicks;
                eff_floor = static_cast<uint32_t>(wide_floor);
            }

            if (cold_count_[i] >= profile_floor && st == PageState::ACTIVE &&
                read_armed_ && softdirty_now_ && !read_armed_[i] && !readCheckOff()) {
                // Soft-dirty saw no WRITE for profile_floor ticks; check for
                // reads before compressing (see read_check_). >= not ==: an
                // arm skipped for VMA budget retries on the next tick.
                armReadCheck(i, worker_id);
            } else if (cold_count_[i] == profile_floor && st == PageState::ACTIVE_MONITORING) {
                // Always escalate to deep monitoring at the BASE floor —
                // this just changes protection, not compression. It gives
                // the compressor more accurate access info for thrashy
                // pages (which we won't compress anyway until eff_floor).
                escalateToDeepMonitoring(i);  // charges the VMA budget itself
            } else if (cold_count_[i] > profile_floor && cold_count_[i] >= eff_floor &&
                       (!read_armed_ || !softdirty_now_ || readCheckOff() || readCheckPassed(i) ||
                        (st == PageState::ACTIVE_MONITORING && !read_armed_[i]))) {
                // Page is eligible for compression — count it
                worker_pages_eligible_[worker_id].fetch_add(1, std::memory_order_relaxed);
                // compressPage changes this page's protection: PROT_READ for
                // the snapshot in standard mode; PROT_RW in deferred mode,
                // which splits a VMA only if the page is not already RW
                // (monitored). A deferred-mode ACTIVE page costs nothing, and
                // neither does one that extends this worker's run (the read
                // check arms whole cold runs PROT_NONE; charging each page as
                // it flips back made SQLite's cold wave wait on the budget).
                // Shadow cap: a shadow page holds its blob AND its frame, so
                // the bytes in flight are a transient RSS increase above the
                // pre-compression level. Stop shadowing once this tick's
                // budget is spent; Phase B frees room as it reclaims.
                if (shadow_cap_on_ &&
                    (shadow_budget_.load(std::memory_order_relaxed) <= 0 ||
                     (guard_on_ && guard_budget_.load(std::memory_order_relaxed) <= 0)))
                    return;
                // SMASH_CGROUP: the kernel already swapped this page out of
                // the capped cgroup. Snapshotting it would swap it back in
                // (charging the cgroup, forcing more reclaim) to build a blob
                // no smaller than the swap/zswap copy. Leave it to the kernel.
                if (cg_dec.skip_nonresident && !pageResident(i, worker_id)) {
                    cg_skipped_nonresident_.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                size_t& crun = compress_run_end_[worker_id];
                if ((st == PageState::ACTIVE_MONITORING || !isDeferredReclaimMode()) &&
                    crun != i && !chargeVmaBudget(2))
                    return;  // VMA budget spent this tick
                const bool compressed_ok = compressPage(i, workers_[worker_id], eager);
                crun = compressed_ok ? i + 1 : SIZE_MAX;
                if (compressed_ok) {
                    worker_pages_compressed_[worker_id].fetch_add(1, std::memory_order_relaxed);
                    if (eager) {
                        fill_mark_[i] = kFillEagerDone;
                        eager_compressed_.fetch_add(1, std::memory_order_relaxed);
                    }
                    // Periodic mid-range flush so the pending list
                    // doesn't get too long and so the cap is never hit
                    // inside a hot inner loop.
                    if (workers_[worker_id].pending_pn_count >=
                        CompressWorker::kPendingProtCap / 2) {
                        flushPhase2PendingProt(worker_id);
                    }
                }
            }
        });
        // End-of-range flush.
        flushPhase2PendingProt(worker_id);
    }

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
    void flushPhase2PendingProt(int worker_id) {
        auto& w = workers_[worker_id];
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
        // A page whose PFN vanished (swapped/migrated) falls through to PROT_NONE.
        if (armIdleRead(page_idx)) return;
#endif
        // Observe mode: deep monitoring is a PROT_NONE arm — never applied.
        // Read-hot pages stay invisible unless the idle bitmap is usable.
        if (observe_) return;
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
        if (waitPinned(page_idx) || allocHeld(page_idx)) return;  // futex waiter / fresh block: never PROT_NONE
        if (!chargeVmaBudget(2)) return;  // VMA budget spent: stay PROT_READ
        locks_->lock(page_idx);
        if (states_->get(page_idx) == PageState::ACTIVE_MONITORING && !waitPinned(page_idx) &&
            !allocHeld(page_idx)) {
            void* page_addr = vm_->pageAddress(page_idx);
            vm::protectPages(page_addr, kPageSize, false, false);  // PROT_NONE
            notePageProtNone(page_idx);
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
    // Chunk cap (kProtectChunkPages) is the max pages per mprotect call.
    // Larger = fewer VMAs but more lock contention. 64 is a good default:
    // 64 × 4 KiB = 256 KiB per chunk, ~16K chunks for 1M pages, well
    // under the VMA cap.
    //
    // Syscalls touching a transiently PROT_READ page get EFAULT instead of
    // a SIGSEGV; the wrapper's retryWithDecompress loop catches that, walks
    // the buffer pages (which DOES go through the fault handler), and
    // retries. The bounded retry budget (8) outlasts a compressor tick.
    // Maximum pages per chunked mprotect call. Larger = fewer TLB-shootdown
    // IPIs and VMA splits, but longer per-chunk lock-hold (more contention
    // with handleFault). Default 16 (= 64 KiB). Runtime-tunable via
    // SMASH_PROTECT_CHUNK_PAGES so the IPI/lock-hold tradeoff can be swept
    // without a rebuild; clamped to [1, kPendingProtCap].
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
    static constexpr size_t kProtectChunkPagesDefault = 16;
    static constexpr size_t kProtectChunkPages = 16;  // legacy alias (escalate path)

    // Apply mprotect(PROT_READ) to pages that successfully CAS'd to
    // ACTIVE_MONITORING. Unlock before mprotect to avoid deadlock:
    // mprotect(PROT_READ) can trigger a write-fault on an app thread that
    // then blocks in handleFault on the same per-page lock.
    void flushPhase3Run(size_t run_start, size_t run_end) {
        if (run_end <= run_start) return;
        // One contiguous run mprotect'd page by page still nets at most two
        // new VMA boundaries (the pages merge with each other). Out of budget:
        // undo the ACTIVE -> ACTIVE_MONITORING CAS so the pages stay plain RW.
        if (!chargeVmaBudget(2)) {
            for (size_t k = run_start; k < run_end; ++k) {
                locks_->lock(k);
                if (states_->get(k) == PageState::ACTIVE_MONITORING)
                    states_->set(k, PageState::ACTIVE);
                locks_->unlock(k);
            }
            return;
        }
        bool any_ok = false;
        // Orders the run's ACTIVE -> ACTIVE_MONITORING CASes (phase3Range)
        // before the alloc-hold loads below: the compressor half of the
        // settleAllocPage handshake.
        if (alloc_hold_) std::atomic_thread_fence(std::memory_order_seq_cst);
        for (size_t k = run_start; k < run_end; ++k) {
            locks_->lock(k);
            if (states_->get(k) != PageState::ACTIVE_MONITORING) {
                locks_->unlock(k);
                continue;
            }
            // Futex / kernel-write pin (pinWaitPage), or a fresh block /
            // thread-cached slot (settleAllocPage): leave it RW.
            if (waitPinned(k) || allocHeld(k)) {
                states_->set(k, PageState::ACTIVE);
                locks_->unlock(k);
                continue;
            }
            // mprotect under the page lock, as armReadCheck and
            // escalateToDeepMonitoring do for PROT_NONE. Dropping the lock
            // first let a pin (pinWaitPage) settle the page writable in the
            // gap and then this PROT_READ land on the pinned page: a kernel
            // write into it (a mach_msg receive, a kevent event list) fails
            // and loses the message. A thread that write-faults on page k
            // meanwhile waits for the lock in handleFault and then sees
            // ACTIVE_MONITORING and restores PROT_RW, as before.
            void* page_addr = vm_->pageAddress(k);
            if (!page_addr || !vm::protectPages(page_addr, kPageSize, true, false)) {
                // mprotect failed — revert state
                states_->set(k, PageState::ACTIVE);
            } else {
                any_ok = true;
            }
            locks_->unlock(k);
        }
        if (any_ok) protReadBarrier();
    }

    void phase3Range(size_t start, size_t end) {
        // Use forEachLivePage to skip empty pages. For each live page,
        // CAS to ACTIVE_MONITORING; accumulate a run of consecutive
        // successes and flush via a single mprotect when the run breaks
        // (non-contiguous page index, CAS failure, or chunk size cap).
        size_t run_start = ~size_t{0};
        size_t run_end = 0;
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

            if (!states_->transition(i, PageState::ACTIVE,
                                        PageState::ACTIVE_MONITORING)) {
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
                       (run_end - run_start) < kProtectChunkPages) {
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
    }

    // ── Compress one page using worker's contexts ─────────────────────────

    __attribute__((cold)) bool compressPage(size_t page_idx, CompressWorker& worker,
                                            bool eager = false) {
        // Observe mode takes the deferred-mode lock discipline (tryLock) and
        // skips every non-deferred restore path below; its snapshot branch
        // never touches protection.
        const bool observe = observe_;
        const bool deferred = isDeferredReclaimMode() || observe;

        if (deferred) {
            if (!locks_->tryLock(page_idx)) return false;
        } else {
            locks_->lock(page_idx);
        }
        // An ext page a raw discard may still zap stays out of smash's
        // custody until its PTE is seen empty (see ext_uffd_).
        if (!custodyAllowedLocked(page_idx)) {
            locks_->unlock(page_idx);
            return false;
        }

        // Verify still eligible and claim the page. A CAS, not get+set:
        // releaseCompressedPages() retires untouched ACTIVE pages lock-free
        // with a CAS ACTIVE -> EMPTY, so the transition out of ACTIVE must
        // be atomic for exactly one side to win.
        PageState st = states_->get(page_idx);
        // A futex waiter pinned the page (see pinWaitPage): never compress it.
        if (waitPinned(page_idx) ||
            !((st == PageState::ACTIVE || st == PageState::ACTIVE_MONITORING) &&
              states_->transition(page_idx, st, PageState::COMPRESSING))) {
            locks_->unlock(page_idx);
            return false;
        }
        // An allocation settled a fresh block on this page after phase 2
        // looked at it (settleAllocPage: hold store, fence, state load). The
        // CAS above and this load are ordered by the fence, so either the
        // allocator sees COMPRESSING and settles the page again under its
        // lock, or this sees the hold and backs off before any protection
        // change (model/SmashAllocSettle.tla, NoKernelEfault).
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (allocHeld(page_idx)) {
            states_->set(page_idx, st);
            locks_->unlock(page_idx);
            return false;
        }
        if (pstats::g_stamp) [[unlikely]] states_->set(page_idx, PageState::COMPRESSING);
        // State to return the page to when it is NOT compressed. Observe mode
        // never changes protection, so a PROT_READ-monitored page must stay
        // ACTIVE_MONITORING; the other modes restore PROT_RW and say ACTIVE.
        const PageState restore_st = observe ? st : PageState::ACTIVE;
        migBitSet(page_idx);

        // ROI-based compression decision (replaces fixed shouldSkip + selectAlgorithm).
        // Stats are per (arena_id, size_class) so the ROI model sees the
        // per-origin compression ratio, consistent with the arena design.
        uint8_t arena_id = 0, sc = 0;
        bool have_span = lookupSpanInfo(page_idx, arena_id, sc);
        size_t stats_idx = statsIndex(arena_id, sc);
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

        // An eager fill page is judged as if it had reached the cold floor:
        // the ratio/ROI gates still apply, only the wait is waived.
        uint8_t roi_cold = roiColdCount(page_idx);
        if (eager && roi_cold < ROIConfig::instance().cold_ticks_floor)
            roi_cold = static_cast<uint8_t>(std::min<uint32_t>(255, ROIConfig::instance().cold_ticks_floor));
        if (!CompressionROI::shouldCompress(roi_cold,
                                             stats_count, stats_sum,
                                             redirty_discount_x256)) {
            states_->set(page_idx, restore_st);
            locks_->unlock(page_idx);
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
            const uint8_t p1 = worker.sc_stats[stats_idx].profile_best_tier_p1;
            profile_best_tier = p1 ? static_cast<uint8_t>(p1 - 1) : 255;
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
                eligible[i] = (roi_cold >= cfg.profiles[i].min_cold_ticks);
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
                roi_cold, stats_count, stats_sum,
                observed_costs_us);
            if (profile) {
                // Map back to a tier index (0=fast, 1=deep) so reward
                // attribution lines up with the UCB path even when UCB is off.
                chosen_tier = (profile == &cfg.profiles[0]) ? 0 : 1;
            }
        }
        if (!profile) {
            states_->set(page_idx, restore_st);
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
        // External pages may have been untracked between state check and here
        if (!page_addr) {
            states_->set(page_idx, PageState::EMPTY);
            locks_->unlock(page_idx);
            return false;
        }

        if (observe) {
            // Observe mode: read the page as-is. It is PROT_RW or PROT_READ
            // (Phase 3) — observe mode never arms PROT_NONE — so no mprotect.
            // A racing app write can tear the snapshot; that only perturbs
            // the estimate, and the shadow-window hash check below treats a
            // changed page as written (as Phase B's content compare does).
            // Linux reads through process_vm_readv so an unexpectedly
            // unreadable page is an EFAULT, not a fatal worker SIGSEGV.
            bool got = false;
#ifdef __linux__
            if (obs_vm_readv_ok_) {
                struct iovec local_iov{worker.page_buf, kPageSize};
                struct iovec remote_iov{page_addr, kPageSize};
                ssize_t r = process_vm_readv(getpid(), &local_iov, 1, &remote_iov, 1, 0);
                if (r == static_cast<ssize_t>(kPageSize)) {
                    got = true;
                } else if (r < 0 && (errno == ENOSYS || errno == EPERM)) {
                    obs_vm_readv_ok_ = false;  // seccomp'd: plain reads from now on
                } else {
                    states_->set(page_idx, restore_st);
                    locks_->unlock(page_idx);
                    return false;
                }
            }
#endif
            if (!got) __builtin_memcpy(worker.page_buf, page_addr, kPageSize);
#ifndef SMASH_ABLATION_NO_ZERO_DEFERRED
            zeroFreeSlots(worker.page_buf, page_idx);
#endif
        } else if (deferred) {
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
            // uffd + soft-dirty: nothing makes an ACTIVE page non-RW except
            // a classic-path drop, which prot_none_ flags (conservatively, it
            // survives frees). Skip the mprotect otherwise: even a no-op one
            // takes mmap_lock for WRITE, ~300/s under Redis, each able to
            // stall an app page fault for milliseconds.
            if (!(uffdPage(page_idx) && softdirty_now_ && !prot_none_[page_idx])) {
                vm::protectPages(page_addr, kPageSize, true, true);  // PROT_RW
                if (uffdPage(page_idx)) prot_none_[page_idx] = 0;
            }
            if (!snapRead(worker.page_buf, page_addr, page_idx)) {
                states_->set(page_idx, restore_st);
                locks_->unlock(page_idx);
                return false;
            }
            // Snapshot verification for deferred mode. Without PROT_READ
            // protection during the snapshot, a concurrent write can land
            // between our memcpy and the eventual PROT_NONE — the blob
            // would be stale and decompress-on-fault would silently revert
            // the writer's update. Re-read and compare; abort on mismatch.
            if (fixavEnabled()) {
                alignas(64) uint8_t verify_buf[kPageSize];
                if (!snapRead(verify_buf, page_addr, page_idx) ||
                    __builtin_memcmp(verify_buf, worker.page_buf, kPageSize) != 0) {
                    snapshot_verify_fails_.fetch_add(1, std::memory_order_relaxed);
                    states_->set(page_idx, restore_st);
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
            vm::protectPages(page_addr, kPageSize, true, false);  // PROT_READ
            locks_->lock(page_idx);
            if (states_->get(page_idx) != PageState::COMPRESSING) {
                // State changed while unlocked — abort
                vm::protectPages(page_addr, kPageSize, true, true);  // restore PROT_RW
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
                    states_->set(page_idx, restore_st);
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
                    states_->set(page_idx, restore_st);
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
        // num_profiles == 1: SMASH_VERY_COLD_TICKS=9999 turned the deep tier off.
        if (!zero_page && kDeepTierEnabled && ROIConfig::instance().num_profiles > 1 && is_fast_tier &&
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

        if (!zero_page &&
            (comp_size == 0 || comp_size > static_cast<size_t>(kPageSize * min_ratio))) {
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
            if (observe) {
                obs_.rejected.fetch_add(1, std::memory_order_relaxed);
                obs_.hist[0].fetch_add(1, std::memory_order_relaxed);
            }
            if (compress_fail_count_ && compress_fail_count_[page_idx] < 255)
                compress_fail_count_[page_idx]++;
            rstats::g.ratio_rejects.fetch_add(1, std::memory_order_relaxed);
            cold_count_[page_idx] = 0;
            states_->set(page_idx, restore_st);
            locks_->unlock(page_idx);
            return false;
        }

        // Store compressed data (sharded by page_idx). Zero pages store
        // nothing — the sentinel recorded below carries all the information.
        size_t alloc_size = 0;
        void* stored = nullptr;
        bool cg_spilled = false;
        if (!zero_page && observe) {
            alloc_size = obsBlobCost(comp_size);  // what store() would charge; blob discarded
        } else if (!zero_page) {
            // SMASH_CGROUP_SPILL=1 (opt-in): at the critical pressure level,
            // put new blobs in the file-backed spill store. Once written back
            // they are clean page cache, which the kernel drops under the
            // cgroup limit without swap; an anonymous CompressStore page is
            // swapped instead. Falls back to the anonymous store on any miss.
            if (cfg_cgroup_spill_ && cg_dec_.level == cgroup::Pressure::kCritical &&
                page_tier_ && ensureSpillReady()) {
                stored = spill_.store(worker.compress_buf, comp_size, &alloc_size, page_idx);
                cg_spilled = stored != nullptr;
            }
            if (!stored && !testFailStore())
                stored = store_->store(worker.compress_buf, comp_size, &alloc_size, page_idx);
            if (!stored) {
                if (!deferred) handBackSnapshotPage(page_addr);
                states_->set(page_idx, restore_st);
                locks_->unlock(page_idx);
                return false;
            }
        }

        // Record successful compression ratio and observed cost in the
        // per-(arena, bucket) bucket so future ROI decisions use real data.
        // Zero pages are excluded: they say nothing about the codec's
        // behavior on this bucket's live data and would skew the ROI model.
        if (!zero_page && have_span && sc < kTotalBucketsPerArena) {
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

        if (observe) {
            obsRecord(page_idx, worker.page_buf, comp_size, alloc_size, zero_page);
            states_->set(page_idx, restore_st);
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
        rstats::noteCompressed(kPageSize, zero_page ? 0 : alloc_size);
        if (be_win_) {
            const bool bucketed = have_span && sc < kTotalBucketsPerArena && stats_idx < kBucketTableLen;
            stampBreakEvenWindow(page_idx, zero_page ? SIZE_MAX : bucketed ? stats_idx : kBeNoBucket,
                                 comp_size < kPageSize ? kPageSize - comp_size : 0,
                                 static_cast<uint32_t>(comp_elapsed_us));
        }
#ifdef SMASH_RETENTION_TRACE
        rtrace::onCompress(page_idx, static_cast<uint8_t>(cold_count_[page_idx]),
                           have_span && sc < kTotalBucketsPerArena
                               ? static_cast<uint16_t>(arena_id * 128 + sc) : uint16_t{0xffff},
                           static_cast<uint32_t>(zero_page ? 0 : alloc_size),
                           worker.page_buf, kPageSize, static_cast<uint32_t>(comp_elapsed_us));
#endif
        if (pf_mark_ && pf_mark_[page_idx]) {  // prefetched, never seen accessed
            pf_mark_[page_idx] = 0;
            rstats::g.pf_wasted.fetch_add(1, std::memory_order_relaxed);
        }
        if (page_tier_) {
            page_tier_[page_idx] = is_fast_tier ? kTierFast : kTierDeep;
            if (cg_spilled) {
                page_tier_[page_idx] = kTierSpilled;
                spilled_count_.fetch_add(1, std::memory_order_relaxed);
            }
        }
        // v6 profile: track compression count for thrash rate calculation
        if (!zero_page && have_span && sc < kTotalBucketsPerArena) {
            worker.sc_stats[stats_idx].compress_count.fetch_add(1, std::memory_order_relaxed);
        }

        if (deferred) {
            // The custody commit and its zpend_ check in one shared section:
            // a discard read since the check above aborts it (see ext_uffd_).
            GateGuard cg(this, extGated(page_idx));
            if (cg.on && zpendFlag(page_idx)) {
                releaseBlob(page_idx);
                compressed_[page_idx] = {};
                if (page_tier_) page_tier_[page_idx] = kTierNone;
                rm_refused_.fetch_add(1, std::memory_order_relaxed);
                states_->set(page_idx, restore_st);
                locks_->unlock(page_idx);
                return false;
            }
            if (shadow_cap_on_) {
                shadow_budget_.fetch_sub(static_cast<int64_t>(compressed_[page_idx].alloc_size),
                                         std::memory_order_relaxed);
                if (guard_on_)
                    guard_budget_.fetch_sub(static_cast<int64_t>(compressed_[page_idx].alloc_size),
                                            std::memory_order_relaxed);
                shadow_made_.store(true, std::memory_order_relaxed);
            }
            shadow_tick_[page_idx] = tick_counter_;
            // Writes after the snapshot reach accessed_ via the next write
            // scan; Phase 1 leaves shadow pages' bits alone, so at reclaim
            // accessed_ means "written since the snapshot".
            accessed_[page_idx].store(false, std::memory_order_relaxed);
            states_->set(page_idx, PageState::COMPRESSED_SHADOW);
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
            static const bool p2_chunk = []{
                const char* v = std::getenv("SMASH_P2_CHUNK");
                return !v || v[0] != '0';
            }();
            if (p2_chunk) {
                states_->set(page_idx, PageState::COMPRESSED);
                if (worker.pending_pn_count < CompressWorker::kPendingProtCap) {
                    worker.pending_pn_pages[worker.pending_pn_count++] = page_idx;
                } else {
                    // PROT_NONE first: decommitting a still-readable page let
                    // readers see zeros until the mprotect (#157). If neither
                    // the mprotect nor the remap takes, the page stays
                    // PROT_READ with its data (a read is correct, a store
                    // faults into the COMPRESSED restore): don't decommit it.
                    if (testFailProtNone() || !vm::protectPages(page_addr, kPageSize, false, false)) {
                        if (!testFailProtNone() && vm::remapPages(page_addr, kPageSize, false, false))
                            vm::decommitPages(page_addr, kPageSize);
                    } else {
                        vm::decommitPages(page_addr, kPageSize);
                    }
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
                        // Neither took (VMA cap): the page is still PROT_READ
                        // and never decommitted, so it holds its data. Hand
                        // it back; no copy (#157). Drop the blob stored above
                        // (it used to leak, compressed_[] still pointing at it).
                        handBackSnapshotPage(page_addr);
                        releaseBlob(page_idx);
                        compressed_[page_idx] = {};
                        if (page_tier_) page_tier_[page_idx] = kTierNone;
                        states_->set(page_idx, restore_st);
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
                // mprotect under the page lock (the pin was checked at entry
                // under this lock, so no pin can be taken until it is
                // dropped). This used to unlock first, check the state
                // unlocked, mprotect, then repair a pinned page afterwards: a
                // pin between the check and the mprotect left the pinned page
                // PROT_NONE until the repair, and a kernel write into it in
                // that window failed (model/SmashKernelPin.tla,
                // defermadvise_buggy). A thread faulting on the page spins on
                // the lock in user mode, where the TLB-shootdown IPI is still
                // serviced: no deadlock (armReadCheck and the sweeper already
                // mprotect under page locks).
                states_->set(page_idx, PageState::COMPRESSED);
                deferMadvise(page_idx);
                if (!vm::protectPages(page_addr, kPageSize, false, false)) {
                    vm::remapPages(page_addr, kPageSize, false, false);
                }
                locks_->unlock(page_idx);
                if (compressed_fn_ && page_map_) {
                    Span* sp = page_map_->get(reinterpret_cast<uintptr_t>(page_addr));
                    if (sp && !sp->is_large && sp->size_class < kNumClasses) {
                        compressed_fn_(page_idx, sp->arena_id, sp->size_class,
                                       compressed_ctx_);
                    }
                }
                return true;
            } else {
                // PROT_NONE before decommit (#157): decommitting first let a
                // reader of the still-PROT_READ page see zeros.
                if (testFailProtNone() || !vm::protectPages(page_addr, kPageSize, false, false)) {
                    if (testFailProtNone() || !vm::remapPages(page_addr, kPageSize, false, false)) {
                        handBackSnapshotPage(page_addr);  // intact; no copy
                        releaseBlob(page_idx);
                        compressed_[page_idx] = {};
                        if (page_tier_) page_tier_[page_idx] = kTierNone;
                        states_->set(page_idx, restore_st);
                        locks_->unlock(page_idx);
                        return false;
                    }
                }
                vm::decommitPages(page_addr, kPageSize);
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
        bool have_span = lookupSpanInfo(page_idx, arena_id, sc);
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
        if (cfg_spill_ && ensureSpillReady()) {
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
            new_data = store_->store(worker.compress_buf, new_comp_size,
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
        compressed_[page_idx].set(new_data, new_comp_size, new_alloc_size,
                                  target_algo);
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
        store_->release(old_data, old_alloc_size, page_idx);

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
                    BootstrapAlloc::instance().allocate(buf_size, kPageSize, "dict_samples"));
                dt.sample_sizes = bootstrapArray<size_t>(target_samples, "dict_samples");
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

    // ── Fault prefetch ────────────────────────────────────────────────────

    // Window for a decompress fault at page_idx: pages to prefetch backward
    // (*back) and forward (*fwd). Async-signal-safe: no allocation, only a
    // tryLock'd table in this object.
    // Returns true if the fault joined a stream (adaptive mode). `bucket` /
    // `probe`: the fault's pfBucketOf() and whether it is a probe (see
    // pf_adj_); a probe that starts a stream is charged a miss now and
    // credited if the next fault to join the stream is from its bucket
    // (speculation prefetches only within the span).
    bool prefetchWindow(size_t page_idx, int* back, int* fwd,
                        size_t bucket = SIZE_MAX, bool probe = false) {
        *back = *fwd = 0;
        switch (pf_mode_) {
        case PrefetchMode::kOff: return false;
        case PrefetchMode::kFixed: *back = *fwd = kPrefetchWindow; return false;
        case PrefetchMode::kAdaptive: break;
        }
        if (!pf_lock_.tryLock()) return false;
        const uint32_t now = ++pf_clock_ ? pf_clock_ : ++pf_clock_;  // skip 0 (= empty)
        const size_t p = page_idx;
        int hit = -1, victim = 0;
        uint32_t oldest = UINT32_MAX;
        for (int k = 0; k < kPrefetchStreams; ++k) {
            const PfStream& s = pf_streams_[k];
            if (s.stamp == 0) { if (oldest) { victim = k; oldest = 0; } continue; }
            // Reach: the pages the stream's last fault could have prefetched
            // plus two (one gap of pages that were not compressed).
            const size_t reach = static_cast<size_t>(adaptiveWindow(s.depth)) + 2;
            const size_t lo = s.lo > reach ? s.lo - reach : 0;
            if (p >= lo && p <= s.hi + reach && !(p == s.lo && p == s.hi)) {
                hit = k;
                break;
            }
            if (s.stamp < oldest) { victim = k; oldest = s.stamp; }
        }
        int fwd_n = 0, back_n = 0;
        if (hit >= 0) {
            PfStream& s = pf_streams_[hit];
            // A page without a bucket (the interior of a large block) matches any.
            const bool same_bucket = bucket == SIZE_MAX || s.bucket == UINT32_MAX || s.bucket == bucket;
            const bool pair = s.depth == 0 && !same_bucket;
            if (s.probe) {  // the probe fault was followed by an adjacent one
                s.probe = 0;
                if (same_bucket && pf_adj_ && s.bucket < kBucketTableLen) {
                    const int a = pf_adj_[s.bucket].load(std::memory_order_relaxed);
                    pf_adj_[s.bucket].store(static_cast<uint8_t>(a + 16 > 255 ? 255 : a + 16),
                                            std::memory_order_relaxed);
                }
            }
            if (s.depth < 30) ++s.depth;
            if (p > s.hi) { s.hi = p; s.last_dir = 1; if (s.trend < 3) ++s.trend; }
            else if (p < s.lo) { s.lo = p; s.last_dir = -1; if (s.trend > -3) --s.trend; }
            s.stamp = now;
            const int w = adaptiveWindow(s.depth);
            const int dir = s.trend > 0 ? 1 : s.trend < 0 ? -1 : s.last_dir;
            // Keep the range local: at most w + 2 pages behind the front.
            const size_t span = static_cast<size_t>(w) + 2;
            if (dir >= 0) { if (s.hi - s.lo > span) s.lo = s.hi - span; }
            else if (s.hi - s.lo > span) s.hi = s.lo + span;
            // w pages ahead of the fault in the stream's direction, plus the
            // still-compressed holes behind it inside the stream's range
            // (pages a locally permuted scan has not reached yet).
            const size_t behind = dir >= 0 ? p - s.lo : s.hi - p;
            const int holes = static_cast<int>(behind < static_cast<size_t>(w) ? behind : static_cast<size_t>(w));
            if (dir >= 0) { fwd_n = w; back_n = holes; }
            else { back_n = w; fwd_n = holes; }
            if (pair) { fwd_n = back_n = 0; hit = -1; }
        } else {
            const bool counted = probe && pf_adj_ && bucket < kBucketTableLen;
            pf_streams_[victim] = PfStream{p, p, now, 0, 0, 0, static_cast<uint8_t>(counted),
                                           bucket == SIZE_MAX ? UINT32_MAX : static_cast<uint32_t>(bucket)};
            if (counted) {  // charge a miss; a later adjacent fault credits it back
                const int a = pf_adj_[bucket].load(std::memory_order_relaxed);
                pf_adj_[bucket].store(static_cast<uint8_t>(a - a / 16), std::memory_order_relaxed);
                const uint8_t n = pf_adj_n_[bucket].load(std::memory_order_relaxed);
                if (n < 255) pf_adj_n_[bucket].store(static_cast<uint8_t>(n + 1), std::memory_order_relaxed);
            }
        }
        pf_lock_.unlock();
        if (hit >= 0) rstats::g.pf_stream_hits.fetch_add(1, std::memory_order_relaxed);
        *fwd = fwd_n;
        *back = back_n;
        return hit >= 0;
    }

    // (arena, size-class bucket) of a span, or SIZE_MAX.
    static size_t pfBucketOf(const Span* sp) {
        if (!sp) return SIZE_MAX;
        const uint8_t sc_b = sp->is_large ? largeSizeClass(sp->page_count) : sp->size_class;
        if (sc_b >= kTotalBucketsPerArena) return SIZE_MAX;
        const size_t b = statsIndex(sp->arena_id, sc_b);
        return b < kBucketTableLen ? b : SIZE_MAX;
    }


    // Adaptive window after `depth` confirmed stream steps: 0, 2, 4, 8, ...
    // capped at SMASH_PREFETCH_MAX.
    int adaptiveWindow(uint8_t depth) const {
        if (depth == 0) return 0;
        const int w = depth >= 7 ? 128 : (1 << depth);
        return w < pf_max_ ? w : pf_max_;
    }

    void initPrefetchPolicy(size_t max_pages) {
        pf_mode_ = kPrefetchWindow > 0 ? PrefetchMode::kAdaptive : PrefetchMode::kOff;
        if (const char* e = std::getenv("SMASH_PREFETCH")) {
            if (std::strcmp(e, "fixed") == 0) pf_mode_ = PrefetchMode::kFixed;
            else if (std::strcmp(e, "off") == 0 || std::strcmp(e, "0") == 0) pf_mode_ = PrefetchMode::kOff;
            else if (std::strcmp(e, "adaptive") == 0) {}
            else {
                char b[160];
                int n = smash::safe_snprintf(b, sizeof(b),
                    "[smash] SMASH_PREFETCH=%s is not adaptive|fixed|off; using adaptive\n", e);
                if (n > 0) (void)!write(2, b, (size_t)n);
            }
            if (kPrefetchWindow <= 0) pf_mode_ = PrefetchMode::kOff;
        }
        pf_max_ = kPrefetchMaxWindowDefault;
        pf_fast_recompress_ = true;
        pf_cross_span_ = true;
        if (const char* e = std::getenv("SMASH_PREFETCH_MAX")) {
            const int v = std::atoi(e);
            pf_max_ = v < 1 ? 1 : v > kPrefetchMaxWindowCap ? kPrefetchMaxWindowCap : v;
        }
        if (const char* e = std::getenv("SMASH_PREFETCH_FAST_RECOMPRESS")) pf_fast_recompress_ = std::atoi(e) != 0;
        if (const char* e = std::getenv("SMASH_PREFETCH_SPAN_ONLY")) pf_cross_span_ = std::atoi(e) == 0;
        pf_speculate_ = true;
        if (const char* e = std::getenv("SMASH_PREFETCH_SPECULATE")) pf_speculate_ = std::atoi(e) != 0;
        pf_probe_ctr_.store(1, std::memory_order_relaxed);
        if (pf_mode_ == PrefetchMode::kAdaptive && pf_speculate_ && !pf_adj_) {
            pf_adj_ = bootstrapArray<std::atomic<uint8_t>>(kBucketTableLen, "prefetch_adj");
            pf_adj_n_ = bootstrapArray<std::atomic<uint8_t>>(kBucketTableLen, "prefetch_adj");
        }
        for (auto& st : pf_streams_) st = PfStream{};
        pf_clock_ = 0;
        if (pf_mode_ != PrefetchMode::kOff && !pf_mark_)
            pf_mark_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "pp_pf_mark");
    }

    const char* prefetchModeName() const {
        switch (pf_mode_) {
        case PrefetchMode::kOff: return "off";
        case PrefetchMode::kFixed: return "fixed";
        case PrefetchMode::kAdaptive: return "adaptive";
        }
        return "?";
    }

    // Returns whether the fault joined a sequential stream (adaptive mode).
    bool prefetchAfterFault(size_t page_idx) {
        if (pf_mode_ == PrefetchMode::kOff || !page_map_) return false;
        // External (SMASH_TRACK_EXTERNAL) pages never prefetch.
        const size_t contig = vm_->contigPages();
        if (page_idx >= contig) return false;
        // Null for an interior page of a large allocation: LargeAlloc
        // registers only a span's first page in the page map.
        const Span* span = page_map_->get(reinterpret_cast<uintptr_t>(vm_->pageAddress(page_idx)));
        // Speculation: is this fault's bucket one whose faults are usually
        // followed by an adjacent fault (pf_adj_)? Probe faults prefetch
        // nothing and keep measuring that.
        size_t b = SIZE_MAX;
        bool speculating = false, probe = false;
        if (span && pf_mode_ == PrefetchMode::kAdaptive) {
            b = pfBucketOf(span);
            if (b != SIZE_MAX && pf_adj_) {
                speculating = pf_adj_n_[b].load(std::memory_order_relaxed) >= kPfMinProbes &&
                              pf_adj_[b].load(std::memory_order_relaxed) >= kPfAdjOn;
                probe = !speculating ||
                        (pf_probe_ctr_.fetch_add(1, std::memory_order_relaxed) & 7) == 0;
            }
        }
        int back = 0, fwd = 0;
        const bool stream = prefetchWindow(page_idx, &back, &fwd, b, probe);
        if (!stream && speculating && !probe) {
            back = fwd = kPrefetchWindow;
            rstats::g.pf_speculative.fetch_add(1, std::memory_order_relaxed);
        }
        if (back == 0 && fwd == 0) return stream;
        // Fixed mode and speculative prefetch: only pages of the faulting
        // page's span (same allocation, likely related data), and none
        // without a span (as before: the interior of a large allocation
        // never prefetched). A stream follows the scan through any
        // smash-managed pages, large interiors and neighbouring spans
        // included, unless SMASH_PREFETCH_SPAN_ONLY=1.
        const bool any = stream && pf_cross_span_;
        if (!any && !span) return stream;
        if (any) span = nullptr;
        const size_t committed = vm_->committedPages() < contig ? vm_->committedPages() : contig;
        uint64_t n = 0;
        // Nearest first, forward then backward.
        for (int k = 1; k <= fwd; ++k) {
            const size_t adj = page_idx + static_cast<size_t>(k);
            if (adj >= committed) break;
            const int r = prefetchPage(adj, span);
            if (r < 0) break;
            n += static_cast<uint64_t>(r);
        }
        for (int k = 1; k <= back; ++k) {
            if (static_cast<size_t>(k) > page_idx) break;
            const int r = prefetchPage(page_idx - static_cast<size_t>(k), span);
            if (r < 0) break;
            n += static_cast<uint64_t>(r);
        }
        if (n) {
            rstats::g.pf_faults.fetch_add(1, std::memory_order_relaxed);
            rstats::g.pf_pages.fetch_add(n, std::memory_order_relaxed);
        }
        return stream;
    }

    // Decompress one neighbour if it is COMPRESSED and in `span` (null: any
    // smash-managed page; the caller bounds adj below contigPages()).
    // Returns 1 if the page was restored, -1 once past the span (spans are
    // contiguous, so the caller stops scanning that direction).
    int prefetchPage(size_t adj, const Span* span) {
        if (span && page_map_->get(reinterpret_cast<uintptr_t>(vm_->pageAddress(adj))) != span) return -1;

        // Non-blocking lock to avoid deadlock
        if (!locks_->tryLock(adj)) return 0;

        int restored_n = 0;
        if (zapPendingLocked(adj)) {  // discarded meanwhile: settled to zero
            locks_->unlock(adj);
            return 0;
        }
        if (states_->get(adj) == PageState::COMPRESSED && compressed_[adj].data) {
            void* adj_addr = vm_->pageAddress(adj);
            CompressAlgo algo = compressed_[adj].algorithm();
            uint8_t sc = lookupSizeClass(adj);

            // Try to acquire a fault slot. If none available, skip this prefetch
            // (it's just an optimization - the page will be decompressed on demand).
            int slot = acquireFaultSlot();
            if (slot < 0) {
                locks_->unlock(adj);
                return 0;
            }

            if (engine_->decompressWithDCtx(
                    slotDCtx(slot),
                    compressed_[adj].data, fault_slots_[slot].buf,
                    compressed_[adj].compressedSize(), kPageSize,
                    algo, sc) != kPageSize) [[unlikely]]
                h_decomp_fail_.fetch_add(1, std::memory_order_relaxed);
            // Populate backing before the page becomes readable so a
            // concurrent app load never sees a readable-but-empty page.
            const bool restored = restorePageContents(adj_addr, fault_slots_[slot].buf, adj);
            releaseFaultSlot(slot);
            if (!restored) {  // VMA cap: prefetch is optional, keep it compressed
                locks_->unlock(adj);
                return 0;
            }

#ifdef SMASH_TEST_HOOKS
            testNoteRestored(reinterpret_cast<uintptr_t>(adj_addr));
            testStall(kWherePrefetch, kPointRestored, reinterpret_cast<uintptr_t>(adj_addr));
#endif
            // Release compressed blob (sharded by page index)
            releaseBlob(adj);
            compressed_[adj] = {};
#ifdef SMASH_TEST_HOOKS
            testStall(kWherePrefetch, kPointReleased, reinterpret_cast<uintptr_t>(adj_addr));
#endif

            // Restore to active
            pstats::onExit(adj, pstats::kPrefetch);
            states_->set(adj, PageState::ACTIVE);
            cold_count_[adj] = refaultColdStart();
            if (restore_mark_) { restore_mark_[adj] = restoreMarkTicks(); migBitSet(adj); migrate_count_[adj] = 0; if (probed_) probed_[adj] = 0; }
            if (pf_mark_) pf_mark_[adj] = kPfMarkFresh;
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
        // If helpers are not running (e.g., compressTick() called directly
        // in tests), fall back to single-threaded execution.
        int nw = active_workers_;
        bool helpers_active = running_.load(std::memory_order_relaxed) && nw > 1;
        if (helpers_active) {
            // Only this thread writes work_gen_, so load + store is the
            // increment. Phase 1-4 fits the low byte.
            const uint64_t target = dispatchWord(
                (work_gen_.load(std::memory_order_relaxed) >> kGenSeqShift) + 1, nw, phase);
            work_gen_.store(target, std::memory_order_release);
            work_waker_.notifyAll();

            // Coordinator does worker 0's range
            executePhase(phase, 0);

#ifdef SMASH_TEST_HOOKS
            s_test_dispatch_waits_.fetch_add(1, std::memory_order_relaxed);
#endif
            // Wait for active helpers only (helpers with id >= nw-1 are parked)
            for (int i = 0; i < nw - 1; ++i) {
                while (helper_done_gen_[i].load(std::memory_order_acquire) < target) {
                    // spin
                }
            }
        } else {
            // Single-threaded: execute all work on worker 0
            executePhase(phase, 0);
        }
    }

    void executePhase(int phase, int worker_id) {
        const bool timed = pstats::enabled();
        uint64_t cpu0 = 0, wall0 = 0;
        if (timed) [[unlikely]] { cpu0 = pstats::threadCpuNs(); wall0 = pstats::monoNs(); }
        auto& w = workers_[worker_id];
        if (phase == 1) phase1Range(w.range_start, w.range_end);
        else if (phase == 2) phase2Range(worker_id, w.range_start, w.range_end);
        else if (phase == 3) phase3Range(w.range_start, w.range_end);
        else if (phase == 4) reclaimShadowRange(w.range_start, w.range_end);
        if (timed) [[unlikely]] {
            uint64_t cpu = pstats::threadCpuNs() - cpu0;
            pstats::g.phase_cpu_ns.fetch_add(cpu, std::memory_order_relaxed);
            pstats::g.phase_wall_ns.fetch_add(pstats::monoNs() - wall0,
                                              std::memory_order_relaxed);
            if (worker_id != 0)
                pstats::g.helper_cpu_ns.fetch_add(cpu, std::memory_order_relaxed);
        }
    }

    // ── Phase B: reclaim shadow pages ────────────────────────────────────
    // For pages in COMPRESSED_SHADOW, verify content hasn't changed since
    // Phase A, then reclaim physical memory (decommit + PROT_NONE).

    // UFFDIO_MOVE refuses (EBUSY) a page that is not PageAnonExclusive.
    // After a fork every page resident at that moment stays non-exclusive in
    // the parent until it is written, even once the child has exited, so a
    // page that went cold after a fork could never be reclaimed again (in
    // Valkey: everything resident at a BGSAVE). If pagemap says this process
    // is the only one mapping it (bit 56: the child is gone), a write fault
    // that changes no data (MADV_POPULATE_WRITE) reuses the frame and marks
    // it exclusive, and the MOVE can be retried. While a child still maps it
    // unsharing would copy the page and cost memory, so the caller discards
    // the shadow instead (noteMoveRefused). A pinned page is exclusive
    // already: the populate is a no-op and MOVE refuses again. Page lock
    // held; never while a fork is pending.
    std::atomic<uint64_t> uffd_unshare_{0};
    bool unshareForMove(void* page_addr) {
#ifdef __linux__
        if (pagemap_fd_ < 0 || forkPending()) return false;
        uint64_t e = 0;
        const off_t off = static_cast<off_t>(reinterpret_cast<uintptr_t>(page_addr) / kPageSize * sizeof(e));
        if (pread(pagemap_fd_, &e, sizeof(e), off) != static_cast<ssize_t>(sizeof(e))) return false;
        if (!((e >> 63) & 1) || !((e >> 56) & 1)) return false;  // not present / still shared
        if (syscall(SYS_madvise, page_addr, kPageSize, 23 /* MADV_POPULATE_WRITE */) != 0) return false;
        uffd_unshare_.fetch_add(1, std::memory_order_relaxed);
        if (wp_scan_) uffdWp(page_addr, false);  // the write fault resolved it; keep MOVE's precondition
        errno = EBUSY;
        return true;
#else
        (void)page_addr;
        return false;
#endif
    }

    // uffd reclaim of a verified-idle COMPRESSED_SHADOW page; called with
    // the page lock held, releases it. Returns false (lock still held, page
    // untouched) if the MOVE is refused, so the caller can fall back.
    bool uffdReclaim(size_t i, void* page_addr) {
        // A fork is pending: don't create a MISSING page uffdPrepareFork may
        // already have passed (see forkPending()). Retry next tick.
        if (forkPending()) { locks_->unlock(i); return true; }
        int slot = acquireFaultSlot();
        if (slot < 0) { locks_->unlock(i); return true; }  // busy: retry next tick
        void* scratch = reclaimScratch(scratchPage(slot), i);
        // MOVE refuses a uffd-wp'd PTE (EBUSY); the page is cold, clear it.
        if (wp_scan_) uffdWp(page_addr, false);
        bool moved = uffdMove(scratch, page_addr, 0, i);
        if (!moved && errno == EBUSY && unshareForMove(page_addr)) moved = uffdMove(scratch, page_addr, 0, i);
        if (!moved && errno == ECANCELED) {  // a discard may zap it: drop the shadow
            noteMoveRefused(i);
            releaseFaultSlot(slot);
            return false;
        }
        if (!moved) {
            if (uffd_move_fail_.fetch_add(1, std::memory_order_relaxed) == 0) {
                char b[96];
                int n = smash::safe_snprintf(b, sizeof(b), "[smash] uffd MOVE refused (errno %d); shadow discarded\n", errno);
                if (n > 0) (void)!write(2, b, (size_t)n);
            }
            noteMoveRefused(i);
            releaseFaultSlot(slot);
            return false;
        }
        uffd_move_ok_.fetch_add(1, std::memory_order_relaxed);
        if (removedFlag(i)) {
            // A discard covered the page: the frame holds pre-discard
            // contents. Drop it; the page stays MISSING (reads zero).
            dropScratch(scratch);
            discardRemovedReclaimLocked(i);
            releaseFaultSlot(slot);
            locks_->unlock(i);
            return true;
        }
        // The arena page is MISSING now: a concurrent access faults into
        // handleFault and waits for this page's lock.
        CompressAlgo algo = compressed_[i].algorithm();
        uint8_t sc = lookupSizeClass(i);
        engine_->decompressWithDCtx(slotDCtx(slot), compressed_[i].data,
                                    fault_slots_[slot].buf, compressed_[i].compressedSize(),
                                    kPageSize, algo, sc);
        if (reclaimVerify(scratch, fault_slots_[slot].buf, i)) {
            dropScratch(scratch);
            shadow_tick_[i] = 0;
            states_->set(i, PageState::COMPRESSED);
        } else {
            // Written since the snapshot: put the frame back, keep it live.
            // Returns only once the data is back (copied: drop the scratch).
            if (!restoreScratchLocked(i, page_addr, scratch)) dropScratch(scratch);
            releaseBlob(i);
            compressed_[i] = {};
            shadow_tick_[i] = 0;
            if (page_tier_) page_tier_[i] = kTierNone;
            cold_count_[i] = 0;
            compress_fail_count_[i] = 0;
            pstats::onExit(i, pstats::kShadowDiscard);
            states_->set(i, PageState::ACTIVE);
        }
        releaseFaultSlot(slot);
        locks_->unlock(i);
        return true;
    }

    // Reclaim MOVEd out a page a discard (read after the MOVE) covered: forget
    // the shadow, keep the page ACTIVE and MISSING (zero on the next access).
    // Custody ends: removed_ cleared (zpend_ stays until a fault zero-fills).
    void discardRemovedReclaimLocked(size_t i) {
        removed_[i].store(0, std::memory_order_seq_cst);
        releaseBlob(i);
        compressed_[i] = {};
        shadow_tick_[i] = 0;
        if (page_tier_) page_tier_[i] = kTierNone;
        cold_count_[i] = 0;
        pstats::onExit(i, pstats::kShadowDiscard);
        states_->set(i, PageState::ACTIVE);
        rm_reclaim_drop_.fetch_add(1, std::memory_order_relaxed);
    }

    // Batched uffd reclaim of verified-idle shadow pages (all locked by the
    // caller; every lock is released here). Per page: MOVE out, verify,
    // keep COMPRESSED (frame left in the batch scratch) or MOVE back.
    void reclaimBatch(const size_t* rb, int n) {
#ifdef __linux__
        bool expect = false;
        bool per_page = false;
#ifdef SMASH_TEST_HOOKS
        per_page = s_test_no_rbatch_.load(std::memory_order_relaxed);
#endif
        if (per_page || !uffd_rbatch_ ||
            !rbatch_busy_.compare_exchange_strong(expect, true, std::memory_order_acquire)) {
            for (int k = 0; k < n; ++k)
                if (!uffdReclaim(rb[k], vm_->pageAddress(rb[k]))) locks_->unlock(rb[k]);
            return;
        }
        const int slot = acquireFaultSlot();
        if (slot < 0) {  // busy: retry next tick
            for (int k = 0; k < n; ++k) locks_->unlock(rb[k]);
            rbatch_busy_.store(false, std::memory_order_release);
            return;
        }
        if (wp_scan_) {  // MOVE refuses a uffd-wp'd PTE; the pages are cold
            for (int k = 0; k < n;) {
                int e = k + 1;
                // Index AND address contiguous: consecutive external slots
                // need not be adjacent pages.
                while (e < n && rb[e] == rb[e - 1] + 1 &&
                       static_cast<char*>(vm_->pageAddress(rb[e])) ==
                           static_cast<char*>(vm_->pageAddress(rb[e - 1])) + kPageSize)
                    ++e;
                uffdWp(vm_->pageAddress(rb[k]), false, static_cast<size_t>(e - k) * kPageSize);
                k = e;
            }
        }
        int used = 0, used_twin = 0;
        for (int k = 0; k < n; ++k) {
            const size_t i = rb[k];
            void* page_addr = vm_->pageAddress(i);
            void* scratch = reclaimScratch(uffd_rbatch_ + static_cast<size_t>(k) * kPageSize, i);
            if (scratch != uffd_rbatch_ + static_cast<size_t>(k) * kPageSize) used_twin = k + 1;
            if (forkPending()) {  // see forkPending(): stays SHADOW for now
                if (wp_scan_) uffdWp(page_addr, true);
                locks_->unlock(i);
                continue;
            }
            bool moved = uffdMove(scratch, page_addr, 0, i);
            if (!moved && errno == EBUSY && unshareForMove(page_addr)) moved = uffdMove(scratch, page_addr, 0, i);
            if (!moved && errno == ECANCELED) {  // a discard may zap it: drop the shadow
                noteMoveRefused(i);
                if (wp_scan_) uffdWp(page_addr, true);
                locks_->unlock(i);
                continue;
            }
            if (!moved) {
                if (uffd_move_fail_.fetch_add(1, std::memory_order_relaxed) == 0) {
                    char b[96];
                    int m = smash::safe_snprintf(b, sizeof(b), "[smash] uffd MOVE refused (errno %d); shadow discarded\n", errno);
                    if (m > 0) (void)!write(2, b, (size_t)m);
                }
                noteMoveRefused(i);  // now ACTIVE again
                if (wp_scan_) uffdWp(page_addr, true);  // keep tracking writes
                locks_->unlock(i);
                continue;
            }
            used = k + 1;
            uffd_move_ok_.fetch_add(1, std::memory_order_relaxed);
            if (removedFlag(i)) {  // see uffdReclaim; the batch madvise drops the frame
                discardRemovedReclaimLocked(i);
                locks_->unlock(i);
                continue;
            }
            engine_->decompressWithDCtx(slotDCtx(slot), compressed_[i].data,
                                        fault_slots_[slot].buf, compressed_[i].compressedSize(),
                                        kPageSize, compressed_[i].algorithm(), lookupSizeClass(i));
            if (reclaimVerify(scratch, fault_slots_[slot].buf, i)) {
                shadow_tick_[i] = 0;
                states_->set(i, PageState::COMPRESSED);
            } else {
                // Returns only once the data is back in the page, so the
                // batch madvise below never drops the last copy.
                (void)restoreScratchLocked(i, page_addr, scratch);
                releaseBlob(i);
                compressed_[i] = {};
                shadow_tick_[i] = 0;
                if (page_tier_) page_tier_[i] = kTierNone;
                cold_count_[i] = 0;
                compress_fail_count_[i] = 0;
                pstats::onExit(i, pstats::kShadowDiscard);
                states_->set(i, PageState::ACTIVE);
            }
            locks_->unlock(i);
        }
        releaseFaultSlot(slot);
        if (used) syscall(SYS_madvise, uffd_rbatch_, static_cast<size_t>(used) * kPageSize, MADV_DONTNEED);
        if (used_twin)  // the ext pages' frames, without an event (see dropTwin)
            dropTwin(extTwin(uffd_rbatch_), static_cast<size_t>(used_twin) * kPageSize);
        rbatch_busy_.store(false, std::memory_order_release);
#else
        for (int k = 0; k < n; ++k) locks_->unlock(rb[k]);
#endif
    }

    // ── Shadow cap ────────────────────────────────────────────────────────
    // Deferred reclaim keeps a compressed page's frame resident for
    // getDeferredReclaimDelay() ticks next to its blob, so every byte of blob
    // in COMPRESSED_SHADOW is RSS above what the process held before
    // compression. Unbounded, a cold wave shadowed the whole heap at once and
    // RSS overshot the end-of-fill level by up to 27% (Redis 280 -> 355 MB)
    // before Phase B brought it down. Cap the blob bytes in shadow at
    // 1/SMASH_SHADOW_CAP_DIV of the committed heap (default 8, 0 = off),
    // never below kMinShadowCap so small heaps are not slowed. With the
    // 1-tick reclaim delay this bounds the overshoot to ~6% (Redis 280 ->
    // 298 MB) while reaching the idle floor within ~1 s of uncapped;
    // 1/16 with a 2-tick delay left SQLite's cool phase half-compressed.
    static constexpr int64_t kMinShadowCap = int64_t{4} << 20;
    std::atomic<int64_t> shadow_budget_{0};
    bool shadow_cap_on_ = false;
    int64_t shadow_out_last_ = 0;           // shadow blob bytes at last scan
    std::atomic<bool> shadow_made_{false};  // Phase 2 shadowed a page since

    static int shadowCapDiv() {
        static const int d = [] {
            const char* v = std::getenv("SMASH_SHADOW_CAP_DIV");
            return (v && v[0]) ? std::atoi(v) : 8;
        }();
        return d;
    }

    // ── Eager fill compression (SMASH_EAGER_FILL=1) ───────────────────────
    // A bulk load writes each page once and moves on, so the whole fill sits
    // uncompressed until the cold floor (10 ticks by default) elapses after
    // the last write, and the process peaks at the full uncompressed fill.
    // While the heap is growing fast (a fill), pages first committed during
    // the growth are marked fill pages; one that then stays unwritten for a
    // whole tick is compressed at floor 1. Each page gets this at most once
    // (a refault or a write during shadow returns it to the normal policy),
    // the usual rc/bucket backoff still applies, and if more than a quarter
    // of eager compressions come back the mechanism switches itself off.
    enum : uint8_t { kFillUnseen = 0, kFillSeen = 1, kFillPage = 2, kFillEagerDone = 3 };
    bool cfg_eager_fill_ = false;
    uint32_t cfg_eager_tail_ticks_ = 1;  // SMASH_EAGER_FILL_TAIL: eager ticks after growth stops
    Relaxed<uint8_t>* fill_mark_ = nullptr;
    bool growth_active_ = false;
    bool eager_on_ = false;
    uint32_t growth_quiet_ticks_ = 0;
    size_t growth_prev_committed_ = 0;
    std::atomic<uint64_t> eager_compressed_{0};
    std::atomic<uint64_t> eager_refaulted_{0};
    static constexpr size_t kGrowthMinPages = 1024;  // 4 MiB per tick
    static constexpr uint64_t kEagerSelfCheckMin = 256;

    // Phase 1 (per page, range-disjoint across workers).
    void eagerTrack(size_t i) {
        const PageState st = states_->get(i);
        Relaxed<uint8_t>& m = fill_mark_[i];
        if (st == PageState::EMPTY) { m = kFillUnseen; return; }
        if (m == kFillUnseen) {
            m = growth_active_ ? kFillPage : kFillSeen;
        } else if (m == kFillEagerDone &&
                   (st == PageState::ACTIVE || st == PageState::ACTIVE_MONITORING)) {
            // Back to resident after an eager compression: refaulted, or
            // written while in shadow. Either way it was not write-once.
            eager_refaulted_.fetch_add(1, std::memory_order_relaxed);
            m = kFillSeen;
        } else if (m == kFillPage && !growth_active_ && !eager_on_) {
            m = kFillSeen;  // the fill is over; normal policy from here
        }
    }

    // Coordinator, before Phase 1: is the heap in a fill?
    void updateGrowth(size_t committed) {
        const size_t prev = growth_prev_committed_;
        growth_prev_committed_ = committed;
        const size_t need = std::max(kGrowthMinPages, prev / 64);
        growth_active_ = committed > prev && committed - prev >= need;
        if (!cfg_eager_fill_) return;
        growth_quiet_ticks_ = growth_active_ ? 0 : growth_quiet_ticks_ + 1;
        const uint64_t done = eager_compressed_.load(std::memory_order_relaxed);
        const uint64_t back = eager_refaulted_.load(std::memory_order_relaxed);
        const bool thrashing = done >= kEagerSelfCheckMin && back * 4 > done;
        eager_on_ = !thrashing && growth_quiet_ticks_ <= cfg_eager_tail_ticks_;
    }

    // ── Peak guard (SMASH_PEAK_GUARD=1) ───────────────────────────────────
    // A cold wave must not lift RSS above the process's own high-water mark:
    // every compression into shadow additionally draws on a budget of
    // (VmHWM - RSS) blob bytes per tick, never below kMinShadowCap. Reclaimed
    // frames raise the headroom, so the wave ramps up geometrically (by about
    // the compression ratio per tick) instead of overshooting the peak.
    // Eager fill pages are guarded too: with them exempt (always, or only
    // while the heap grew) SQLite 1M rows at 1 s peaked at 807 MB vs 762 MB
    // guard-only; shadow blobs made during a fill are often discarded.
    bool cfg_peak_guard_ = false;
    bool guard_on_ = false;
    std::atomic<int64_t> guard_budget_{0};
    static uint64_t hwmKb() {
#if defined(__linux__)
        int fd = open("/proc/self/status", O_RDONLY | O_CLOEXEC);
        if (fd < 0) return 0;
        char buf[4096];
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n <= 0) return 0;
        buf[n] = 0;
        const char* p = std::strstr(buf, "VmHWM:");
        return p ? std::strtoull(p + 6, nullptr, 10) : 0;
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

    // Contiguous-arena pages at or above the bump pointer were never handed
    // out and are EMPTY. With external pages tracked, committedPages() spans
    // them (external slots sit above the arena reservation: 4M pages, 16 GiB,
    // on Linux x86-64), so a plain [0, committed) walk reads millions of
    // state bytes for nothing. Calls fn(i) for every other index below n.
    template <class Fn>
    void forEachAllocatedIndex(size_t n, Fn&& fn) const {
        const size_t contig = vm_->contigPages();
        size_t lo = vm_->rawNextPage();
        if (lo > contig) lo = contig;  // the bump may overshoot transiently
        const size_t a = lo < n ? lo : n;
        for (size_t i = 0; i < a; ++i) fn(i);
        for (size_t i = contig > a ? contig : a; i < n; ++i) fn(i);
    }

    void armShadowBudget(bool defer_phases) {
        shadow_cap_on_ = false;
        const int div = shadowCapDiv();
        if (defer_phases || div <= 0 || !isDeferredReclaimMode()) return;
        const size_t committed = vm_->committedPages();
        // Shadow pages are only created by Phase 2 and leave within a few
        // ticks, so the scan is needed only while some exist or were just
        // made; an idle heap pays nothing.
        int64_t out = 0;
        if (shadow_made_.exchange(false, std::memory_order_relaxed) || shadow_out_last_ > 0) {
            forEachAllocatedIndex(committed, [&](size_t i) {
                if (states_->get(i) == PageState::COMPRESSED_SHADOW)
                    out += compressed_[i].alloc_size;
            });
        }
        shadow_out_last_ = out;
        int64_t cap = static_cast<int64_t>(committed * kPageSize) / div;
        if (cap < kMinShadowCap) cap = kMinShadowCap;
        shadow_budget_.store(cap - out, std::memory_order_relaxed);
        guard_on_ = cfg_peak_guard_;
        if (guard_on_) {
            const uint64_t hwm = hwmKb(), rss = residentKb();
            int64_t head = hwm > rss ? static_cast<int64_t>((hwm - rss) * 1024) : 0;
            if (head < kMinShadowCap) head = kMinShadowCap;
            guard_budget_.store(head, std::memory_order_relaxed);
        }
        shadow_cap_on_ = true;
    }

    void reclaimShadowRange(size_t start, size_t end) {
        if (!shadow_tick_) return;
        const int delay = getDeferredReclaimDelay();
        const size_t num_chunks_range = (end - start + kChunkSize - 1) / kChunkSize;
        size_t chunk_base = start / kChunkSize;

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
        long vma_now = vmaCountNow();
        const long vma_cap = vmaMaxMapCount() - cfg_vma_margin_;
        long reclaimed_since_resync = 0;
        constexpr long kVmaResyncReclaims = 256;
        size_t rb[kReclaimBatch];
        int rbn = 0;
        struct FlushBatch {
            CompressorThread* t; size_t* rb; int& n;
            ~FlushBatch() { if (n) t->reclaimBatch(rb, n); n = 0; }
        } flush_batch{this, rb, rbn};

        for (size_t c = 0; c < num_chunks_range; ++c) {
            if (vma_cap > 0 && vma_now >= vma_cap) break;  // VMA budget exhausted
            size_t ci = chunk_base + c;
            if (ci >= num_chunks_) break;
            uint64_t mask = live_chunks_[ci];
            if (!mask) continue;
            size_t page_base = ci * kChunkSize;

            while (mask) {
                if (vma_cap > 0 && vma_now >= vma_cap) break;  // VMA budget
                int bit = __builtin_ctzll(mask);
                mask &= mask - 1;
                size_t i = page_base + bit;
                if (i >= end) break;

                if (states_->get(i) != PageState::COMPRESSED_SHADOW) continue;
                uint32_t age = tick_counter_ - shadow_tick_[i];
                if (age < static_cast<uint32_t>(delay)) continue;

                if (!locks_->tryLock(i)) continue;
                if (states_->get(i) != PageState::COMPRESSED_SHADOW) {
                    locks_->unlock(i);
                    continue;
                }
                // A futex waiter pinned it after the snapshot (pinWaitPage
                // normally discards the shadow itself): never reclaim.
                if (waitPinned(i)) {
                    void* pa = vm_->pageAddress(i);
                    if (!pa || (uffdPage(i) && !prot_none_[i]) || makeResidentPageWritable(i, pa))
                        discardShadowLocked(i);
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
                    states_->set(i, PageState::EMPTY);
                    locks_->unlock(i);
                    continue;
                }
                if (uffdPage(i) && !prot_none_[i]) {
                    if (wp_scan_ && accessed_[i].load(std::memory_order_relaxed)) {
                        // Written since the snapshot (Redis: every GET writes
                        // the object's LRU field): the verify would fail, so
                        // discard without the MOVE out and back. Two MOVEs
                        // (each a TLB flush, the page MISSING in between) per
                        // page over a whole-heap shadow batch doubled Redis
                        // p50 for ~1.3 s after an idle period.
                        releaseBlob(i);
                        compressed_[i] = {};
                        shadow_tick_[i] = 0;
                        if (page_tier_) page_tier_[i] = kTierNone;
                        cold_count_[i] = 0;
                        compress_fail_count_[i] = 0;
                        pstats::onExit(i, pstats::kShadowDiscard);
                        states_->set(i, PageState::ACTIVE);
                        locks_->unlock(i);
                        continue;
                    }
                    // Lock held; reclaimBatch() releases it.
                    rb[rbn++] = i;
                    if (rbn == kReclaimBatch) { reclaimBatch(rb, rbn); rbn = 0; }
                    continue;
                }
                if (ext_remove_ && extMiss(i)) {
                    // smash must never madvise a page on ext_uffd_ (its REMOVE
                    // event would read as an app discard): no classic drop.
                    removed_[i].store(0, std::memory_order_seq_cst);  // custody ends
                    releaseBlob(i);
                    compressed_[i] = {};
                    shadow_tick_[i] = 0;
                    if (page_tier_) page_tier_[i] = kTierNone;
                    cold_count_[i] = 0;
                    pstats::onExit(i, pstats::kShadowDiscard);
                    states_->set(i, PageState::ACTIVE);
                    locks_->unlock(i);
                    continue;
                }
                const bool uf = false;
                vm::protectPages(page_addr, kPageSize, true, false);  // PROT_READ

                // If the state was changed by a concurrent fault handler
                // (write came in right as we set PROT_READ), abort.
                if (states_->get(i) != PageState::COMPRESSED_SHADOW) {
                    vm::protectPages(page_addr, kPageSize, true, true);
                    locks_->unlock(i);
                    continue;
                }

                // Verify page content matches the compressed blob.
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

                // shadowMatches masks free slots the way compressPage made
                // the blob (zeroFreeSlots), see #97.
                bool content_matches =
                    shadowMatches(page_addr, fault_slots_[slot].buf, i);
                releaseFaultSlot(slot);

                if (!content_matches) {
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
                (void)uf;
                // PROT_NONE first and CHECK it: if the mprotect fails (VMA
                // cap, ENOMEM) the page is still readable, and decommitting
                // it would hand the app a zero page. Keep the data instead.
                if (!vm::protectPages(page_addr, kPageSize, false, false)) {  // PROT_NONE
                    releaseBlob(i);
                    compressed_[i] = {};
                    shadow_tick_[i] = 0;
                    if (page_tier_) page_tier_[i] = kTierNone;
                    vm::protectPages(page_addr, kPageSize, true, true);
                    states_->set(i, PageState::ACTIVE);
                    locks_->unlock(i);
                    continue;
                }
                if (uffdPage(i)) prot_none_[i] = 1;  // classic drop
                shadow_tick_[i] = 0;
                states_->set(i, PageState::COMPRESSED);
                // FixAv: PROT_NONE → membarrier → madvise so a remote reader
                // can never observe a DROPPED+RO page (the mprotect IPI shoots
                // down the TLB; any post-madvise access faults visibly and the
                // handler decompresses).
                if (fixavEnabled()) membarrierSyncCore();
                vm::decommitPages(page_addr, kPageSize);
                locks_->unlock(i);
                // Charge this reclaim against the VMA budget. The PROT_NONE
                // above splits ~1 VMA; resync to the real count periodically
                // to absorb merges from concurrent fault-driven decompression.
                ++vma_now;
                if (++reclaimed_since_resync >= kVmaResyncReclaims) {
                    vma_now = vmaCountNow();
                    reclaimed_since_resync = 0;
                }
            }
        }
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
        if (pagemap_fd_ < 0) {
            pagemap_fd_ = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
            if (pagemap_fd_ < 0) return false;
        }
        return true;
#else
        return false;
#endif
    }

    // Probe for usable idle-page read tracking. Requires (1) the sysfs bitmap
    // openable O_RDWR (kernel built with CONFIG_IDLE_PAGE_TRACKING + root), and
    // (2) /proc/self/pagemap exposing a real PFN (non-zero) for a resident page
    // — redacted to 0 without CAP_SYS_ADMIN. Cached: idle_read_ok_ in {0,1}.
    // SMASH_IDLE_READ_TRACK: unset/AUTO ⇒ use iff probe passes; 0 ⇒ force off;
    // 1 ⇒ force on (still requires probe; warns to stderr if it can't).
#ifdef __linux__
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
                if (adv >= mh.msg_iov[0].iov_len) { adv -= mh.msg_iov[0].iov_len; ++mh.msg_iov; --mh.msg_iovlen; }
                else { mh.msg_iov[0].iov_base = static_cast<char*>(mh.msg_iov[0].iov_base) + adv; mh.msg_iov[0].iov_len -= adv; adv = 0; }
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
            c += r; n -= static_cast<size_t>(r);
        }
        return true;
    }
    // Daemon gone or misbehaving: read tracking off for this process (the
    // unprivileged behaviour); never retried.
    void idledDrop() {
        if (idled_fd_ >= 0) close(idled_fd_);
        idled_fd_ = -1;
        idled_ = false;
        idle_read_ok_ = 0;
        uffdLog("[smash] smash-idled connection lost; read tracking off\n");
    }
    bool idledLive() {
        if (!idled_) return false;
        if (getpid() != idled_pid_) {  // fork child: the socket is the parent's
            idled_fd_ = -1; idled_ = false; idle_read_ok_ = 0;
            return false;
        }
        return true;
    }
    // Before the process can have sandboxed itself: start() (the library
    // constructor, before main) and resetForFork() (the fork child handler,
    // inside fork() before the child's own code runs). Only syscalls a fresh
    // process may make: open() of /proc and /sys files, then the daemon's
    // socket when in-process read tracking is unavailable.
    void idledProbeEarly() {
        if (idled_tried_) return;
        if (ensureIdleReadFds()) { idled_tried_ = true; return; }
        idledConnect();
    }
    void idledConnect() {
        using namespace smash::idled;
        idled_tried_ = true;
        const char* t = std::getenv("SMASH_IDLE_READ_TRACK");
        if (t && t[0] == '0') return;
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
        if (send(fd, &q, sizeof(q), MSG_NOSIGNAL) != sizeof(q) || send(fd, a, sizeof(a), MSG_NOSIGNAL) != sizeof(a)) { close(fd); return; }
        idled_fd_ = fd;
        if (!idledRecv(&r, sizeof(r)) || r.status != 0) {
            close(fd);
            idled_fd_ = -1;
            if (r.status == -EPERM)
                uffdLog("[smash] smash-idled refused this process (not its launcher's descendant); no read tracking\n");
            return;
        }
        if (np > idled_npages_ || !idle_hit_) idle_hit_ = bootstrapArray<uint8_t>(np, "idled");
        if (!idled_buf_) idled_buf_ = bootstrapArray<uint32_t>(kMaxBatch, "idled");
        if (!idled_out_) idled_out_ = bootstrapArray<uint8_t>(kMaxBatch, "idled");
        if (!idle_armed_) idle_armed_ = bootstrapArray<uint8_t>(vm_->totalPages(), "pp_idle_armed");
        if (!idle_hit_ || !idled_buf_ || !idled_out_ || !idle_armed_) { close(fd); idled_fd_ = -1; return; }
        idled_npages_ = np;
        idled_pid_ = getpid();
        idled_ = true;
        idle_read_ok_ = 1;
        uffdLog("[smash] read tracking via smash-idled\n");
    }
    // Caller holds idled_mu_.
    void idledArmSendLocked() {
        const uint32_t n = idled_armn_;
        idled_armn_ = 0;
        if (!n || !idled_ || idled_fd_ < 0) return;
        smash::idled::Resp r{};
        if (!idledSend(smash::idled::kOpArm, n, idled_armq_) || !idledRecv(&r, sizeof(r))) { idledDrop(); return; }
        idled_armed_ += r.n;
    }
    void idledArm(size_t i) {
        pthread_mutex_lock(&idled_mu_);
        idled_armq_[idled_armn_++] = static_cast<uint32_t>(i);
        if (idled_armn_ == kArmQ) idledArmSendLocked();
        pthread_mutex_unlock(&idled_mu_);
    }
    bool idledQueryBatch(uint32_t n) {
        smash::idled::Resp r{};
        if (!idledSend(smash::idled::kOpQuery, n, idled_buf_) || !idledRecv(&r, sizeof(r)) || r.n != n ||
            !idledRecv(idled_out_, n)) { idledDrop(); return false; }
        // 1 = accessed or not eligible (hot); 0 idle; 2 not present, which the
        // in-process path also counts as not accessed.
        for (uint32_t k = 0; k < n; ++k) idle_hit_[idled_buf_[k]] = idled_out_[k] == 1;
        idled_queried_ += n;
        return true;
    }
    // After Phase 2 and after tick(): send the arms still queued.
    void idledFlushArms() {
        if (!idledLive()) return;
        pthread_mutex_lock(&idled_mu_);
        idledArmSendLocked();
        pthread_mutex_unlock(&idled_mu_);
    }
    // Before Phase 1: the read check for every armed page, in one pass.
    void idledQuery(size_t committed) {
        if (!idledLive()) return;
        const size_t end = committed < idled_npages_ ? committed : idled_npages_;
        uint32_t n = 0;
        for (size_t i = 0; i < end; ++i) {
            idle_hit_[i] = 1;
            if (!idle_armed_ || !idle_armed_[i]) continue;
            idled_buf_[n++] = static_cast<uint32_t>(i);
            if (n == smash::idled::kMaxBatch) { if (!idledQueryBatch(n)) return; n = 0; }
        }
        if (n) idledQueryBatch(n);
    }
#else
    void idledFlushArms() {}
#endif

    bool ensureIdleReadFds() {
#ifdef __linux__
        if (idle_read_ok_ >= 0) return idle_read_ok_ == 1;
        idle_read_ok_ = 0;  // assume unavailable until proven otherwise

        static const int mode = []{
            const char* v = std::getenv("SMASH_IDLE_READ_TRACK");
            if (!v) return 0;                  // AUTO
            if (v[0] == '0') return -1;        // force off
            return 1;                          // force on
        }();
        if (mode == -1) return false;
        if (!ensureSoftDirtyFds()) return false;  // need pagemap for PFNs

        // (2) Can we read a real PFN? Probe a page that is certainly present
        // (a just-written stack byte): only then does pfn == 0 mean the kernel
        // redacted it. Probing VmRegion page 0 (as before) misread a page that
        // was not yet faulted in, or already reclaimed, as "redacted" and
        // disabled read tracking for good even under root.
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
        // (1) Open the idle bitmap O_RDWR.
        page_idle_fd_ = open("/sys/kernel/mm/page_idle/bitmap", O_RDWR | O_CLOEXEC);
        if (page_idle_fd_ < 0) {
            if (mode == 1) {
                const char m[] = "[smash] SMASH_IDLE_READ_TRACK=1 but /sys/kernel/mm/page_idle/bitmap unavailable; falling back\n";
                (void)!::write(2, m, sizeof(m) - 1);
            }
            return false;
        }
        // Readable whenever PFNs are (same privilege). Without it a page of a
        // transparent huge page is armed by its tail PFN, which the bitmap
        // ignores, and always reads as accessed (never read-cold).
        kpageflags_fd_ = open("/proc/kpageflags", O_RDONLY | O_CLOEXEC);
        if (!idle_armed_) idle_armed_ = bootstrapArray<uint8_t>(vm_->totalPages(), "pp_idle_armed");
        if (!idle_armed_) { close(page_idle_fd_); page_idle_fd_ = -1; return false; }
        idle_read_ok_ = 1;
        return true;
#else
        return false;
#endif
    }

#ifdef __linux__
    // The idle-bitmap PFN for a smash page index (0 if absent/redacted): the
    // page's own PFN, or its folio's head PFN if it is part of a THP.
    uint64_t pfnForPage(size_t page_idx) {
        if (pagemap_fd_ < 0 || !vm_) return 0;
        void* pa = vm_->pageAddress(page_idx);
        if (!pa) return 0;
        uint64_t off = (reinterpret_cast<uintptr_t>(pa) / kPageSize) * sizeof(uint64_t);
        uint64_t e = 0;
        if (pread(pagemap_fd_, &e, sizeof(e), off) != (ssize_t)sizeof(e)) return 0;
        if (!((e >> 63) & 1)) return 0;  // not present
        return vm::folioHeadPfn(kpageflags_fd_, e & ((1ULL << 55) - 1));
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

    // Arm page i's idle-bit read check (in-process bitmap or smash-idled).
    // False if idle tracking is off or the page has no PFN (not present).
    bool armIdleRead(size_t i) {
        if (idle_read_ok_ != 1 || !idle_armed_ || i >= vm_->totalPages()) return false;
        if (idled_) {
            if (i >= idled_npages_) return false;
            idledArm(i);
        } else {
            const uint64_t pfn = pfnForPage(i);
            if (!pfn) return false;
            markPageIdle(pfn);
        }
        idle_armed_[i] = 1;
        return true;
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
    // Returns false if the page could not be made accessible (VMA cap): the
    // caller must then leave the page COMPRESSED with its blob intact.
    // `idx`: the page's index when the caller has it (an ext page's address
    // may change under a raw mremap; the uffd copy then targets the index).
    bool restorePageContents(void* page_addr, const void* src, size_t idx = 0) {
        if (!page_addr || !vm_->contains(reinterpret_cast<uintptr_t>(page_addr))) {
            return true;  // not ours: nothing to restore
        }
        if (uffd_mode_) {
            const size_t pi = idx ? idx : vm_->pageIndex(reinterpret_cast<uintptr_t>(page_addr));
            if (uffdPage(pi)) {
                // Dropped page (MISSING): install the bytes atomically.
                // A page protected PROT_NONE for an earlier fork: copy first,
                // while it is still PROT_NONE (UFFDIO_COPY installs into an
                // inaccessible VMA), and only then make it RW. Unprotecting
                // first left it RW and MISSING until the copy; a fork() by
                // another thread in that window gave the child (no uffd) a
                // zero page: arm64 6.8 VM, fork_stress under load, 9/20 runs
                // with a whole zero page in the child. EEXIST: an earlier
                // attempt already copied it and only the mprotect failed (or
                // a classic drop's decommit is still deferred): the bytes in
                // place are the blob's.
                if (prot_none_[pi]) {
                    if (!uffdCopy(page_addr, src, /*exist_ok=*/true, pi)) return false;
                    if (extGated(pi)) page_addr = vm_->pageAddress(pi);
                    if (!page_addr || !vm::protectPages(page_addr, kPageSize, true, true)) return false;
                    prot_none_[pi] = 0;
                    testRestoreGap(page_addr);
                    return true;
                }
                if (!uffdCopy(page_addr, src, false, pi)) return false;
                testRestoreGap(page_addr);
                return true;
            }
        }
#ifdef __linux__
        if (self_mem_fd_ < 0) {
            // Raw openat: this runs in the fault handler, and libsmash's
            // exported open() wrapper (path-argument EFAULT guard) must not be
            // entered from signal context.
            self_mem_fd_ = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/mem",
                                                    O_RDWR | O_CLOEXEC));
        }
#ifdef SMASH_TEST_HOOKS
        const bool test_no_self_mem = s_test_no_self_mem_.load(std::memory_order_relaxed);
#else
        constexpr bool test_no_self_mem = false;
#endif
        if (self_mem_fd_ >= 0 && !test_no_self_mem) {
            // Populate backing while PROT_NONE. pwrite handles partial writes
            // by looping; a page is small enough that one call almost always
            // suffices, but loop to be safe.
            const char* p = static_cast<const char*>(src);
            size_t remaining = kPageSize;
            off_t off = static_cast<off_t>(reinterpret_cast<uintptr_t>(page_addr));
            bool ok = true;
            while (remaining > 0) {
                // Direct syscall: the fault handler cannot use PLT-bound
                // pwrite() because lazy PLT resolution itself accesses
                // the dynamic linker's hash tables, which may live on
                // smash-compressed pages — causing infinite SIGSEGV recursion.
                ssize_t w = selfMemPwrite(p, remaining, off);
                if (w <= 0) { ok = false; break; }
                p += w; off += w; remaining -= static_cast<size_t>(w);
            }
            if (ok) {
                // Data is in place; now make it readable. Use mprotect; if the
                // VMA-count cap makes that fail, remapPages can't help here
                // (it would discard the bytes we just wrote), so fall through
                // only on the rare mprotect failure.
#ifdef SMASH_TEST_HOOKS
                bool test_fail = false;
                for (int64_t left = s_test_fail_restore_mprotect_.load(std::memory_order_relaxed);
                     left > 0 && !test_fail;)
                    test_fail = s_test_fail_restore_mprotect_.compare_exchange_weak(left, left - 1);
#else
                constexpr bool test_fail = false;
#endif
                if (!test_fail && vm::protectPages(page_addr, kPageSize, true, true)) {
                    testRestoreGap(page_addr);
                    return true;
                }
                // mprotect(PROT_RW) failed (ENOMEM at vm.max_map_count). The
                // data is in place and the page is still inaccessible: report
                // failure so the caller tries the whole-VMA restore (no split)
                // or leaves the page COMPRESSED to re-fault. Never fall
                // through to commit-then-copy: that made the page accessible
                // before the copy, and its remapPages step exposed a ZERO
                // page first (#157).
                return false;
            }
        }
        // No /proc/self/mem (or the write failed): build the page in a
        // private scratch mapping and mremap it over the target in one step.
        // Faulting threads wait on mmap_lock and then see the finished page.
        // (Only reached without /proc/self/mem; a sandbox may kill on this
        // mremap, which is why the fd is opened before any can exist.)
        if (vm::swapInPage(page_addr, src, kPageSize)) {
            testRestoreGap(page_addr);
            return true;
        }
        {
            static std::atomic<uint64_t> swap_warned{0};
            if (swap_warned.fetch_add(1, std::memory_order_relaxed) == 0) {
                static const char msg[] =
                    "[smash WARN] restorePageContents: neither /proc/self/mem nor mremap "
                    "could restore a page; it stays compressed and the access re-faults\n";
                (void)!::write(2, msg, sizeof(msg) - 1);
            }
        }
        return false;
#endif
#if defined(__APPLE__)
        // macOS: same ordering as the Linux fast path. Write the bytes through
        // a temporary writable alias of the page while the page itself stays
        // PROT_NONE, then flip it. Commit-then-copy (below) let any thread
        // that was not itself faulting on this page (a slab neighbour, the
        // owner while the kill-switch drain or a prefetch restores it) store
        // into the page between the mprotect and the copy, and the copy then
        // overwrote that store: tests/restore_race_test.cpp lost 36 of 36
        // such writes (fault, drain and prefetch restorers) with the window
        // widened. If the mprotect fails (should not happen on macOS) the
        // page stays inaccessible with its contents already in place; report
        // failure so the caller leaves it COMPRESSED and the access re-faults.
        if (vm::writeViaAlias(page_addr, src, kPageSize)) {
            if (!vm::protectPages(page_addr, kPageSize, true, true)) return false;
            testRestoreGap(page_addr);
            return true;
        }
        {
            // No unsafe fallback (#157): the page stays COMPRESSED with its
            // blob and the access re-faults.
            static std::atomic<uint64_t> alias_warned{0};
            if (alias_warned.fetch_add(1, std::memory_order_relaxed) == 0) {
                static const char msg[] =
                    "[smash WARN] restorePageContents: mach_vm_remap alias failed; "
                    "page stays compressed and the access re-faults\n";
                (void)!::write(2, msg, sizeof(msg) - 1);
            }
        }
        return false;
#endif
        // Fallback: legacy commit-then-copy (has a small readable-but-empty
        // window; only reached off the Linux fast path).
        //
        // SAFETY: the memcpy below stores directly into page_addr, so the page
        // MUST be writable first. Under VMA exhaustion (vm.max_map_count hit by
        // per-page mprotect on a heavily hot/cold-interleaved workload, e.g.
        // large in-memory SQLite) BOTH commitPages (mprotect) and remapPages
        // (mmap) fail with ENOMEM. Memcpy-ing into a still-PROT_NONE page is a
        // wild store → SIGSEGV. Verify writability and bail on failure: leave
        // the page PROT_NONE / COMPRESSED so the access simply re-faults (the
        // caller keeps the per-page lock; the data is still recoverable from the
        // blob). Degrade, don't crash.
        if (!vm::commitPages(page_addr, kPageSize) &&
            !vm::remapPages(page_addr, kPageSize, true, true)) {
            static std::atomic<uint64_t> warned{0};
            if (warned.fetch_add(1, std::memory_order_relaxed) == 0) {
                char buf[224];
                int n = smash::safe_snprintf(buf, sizeof(buf),
                    "[smash WARN] restorePageContents: cannot make page %p "
                    "writable (mprotect/mmap ENOMEM, likely vm.max_map_count "
                    "exhausted); page stays compressed, trying whole-VMA restore\n",
                    page_addr);
                // snprintf returns the untruncated length; never write past buf.
                if (n > static_cast<int>(sizeof(buf)) - 1) n = static_cast<int>(sizeof(buf)) - 1;
                if (n > 0) (void)!::write(2, buf, (size_t)n);
            }
            return false;  // caller keeps the page COMPRESSED; access re-faults
        }
        testRestoreGap(page_addr);
        __builtin_memcpy(page_addr, src, kPageSize);
        return true;
    }

    // ── Whole-VMA restore at the VMA cap ───────────────────────────────────
    //
    // At vm.max_map_count, making ONE page of a multi-page VMA accessible
    // needs a split (+1 or +2 VMAs), so mprotect fails with ENOMEM and the
    // faulting access can never complete: the process livelocks re-faulting
    // (measured: Python heap on Graviton, pinned at 65531 maps). Changing the
    // protection of an ENTIRE VMA needs no split and merges with RW
    // neighbors, so it succeeds at the cap and lowers the count.
    //
    // restoreWholeVma finds the VMA holding `page_idx` and restores all of
    // it: it populates every compressed page in it through /proc/self/mem
    // while it is still inaccessible, then flips the range to PROT_RW with
    // one mprotect. The range is clamped to kMaxVmaRunPages around the page
    // (a clamped range may still need a split; the mprotect then fails and
    // we abort).
    //
    // Near the cap, restoreNearCap avoids the split before the cap is
    // reached. It restores the run of inaccessible pages from the faulting
    // page to the run's nearer end instead of the page alone: the restored
    // piece merges with the RW neighbor on that side, so the VMA count stays
    // flat (or drops by 2 if the whole run goes) instead of rising by 2.
    // Interpreter teardown walks large cold runs page by page from one end
    // (measured: a 29K-page run, faults 1-4 pages apart); single-page
    // restores there leave a trail of 1-3 page PROT_NONE fragments, two VMAs
    // per fault. The run is found from page states, not /proc/self/maps, so
    // it costs no syscall; a run end that is not a real VMA boundary only
    // makes the restore less effective, never incorrect. The extra pages
    // restored are bounded by nearCapVmaLimit(), which starts small (a large
    // restore throws away compression savings) and grows as headroom shrinks.
    //
    // Both: the caller holds page_idx's lock. `data` is page_idx's
    // decompressed contents, or nullptr if its backing is already correct.
    // Every other page in the range is tryLock'ed; a busy lock, a page
    // mid-compression or an EMPTY page aborts with nothing changed (the
    // access re-faults and retries). Neighbors are finalized (blob released,
    // state ACTIVE) only after the mprotect succeeds, so an abort at any
    // point leaves every page consistent with its state. The caller
    // finalizes page_idx.
    //
    // Linux only. Signal-safe: raw syscalls, no allocation, no libc calls.
    static constexpr size_t kMaxVmaRunPages = size_t{1} << 16;  // 256 MiB of 4K pages
    // Extra pages restoreNearCap may restore, by headroom below the cap.
    static constexpr size_t kNearCapVmaPages = 64;      // headroom > margin/2
    static constexpr size_t kNearCapVmaPagesMid = 512;  // headroom > margin/4
    static constexpr size_t kNearCapVmaPagesMax = 4096; // closer than that

    size_t nearCapVmaLimit() const {
        const long headroom = vma_max_.load(std::memory_order_relaxed) -
                              vma_estimate_.load(std::memory_order_relaxed);
        if (headroom > cfg_vma_margin_ / 2) return kNearCapVmaPages;
        if (headroom > cfg_vma_margin_ / 4) return kNearCapVmaPagesMid;
        return kNearCapVmaPagesMax;
    }

    // Number of page_idx's neighbors that may share an inaccessible VMA with
    // it. Restoring page_idx alone splits that VMA: +2 if both neighbors are
    // in it, about +1 if one is, and 0 or fewer (a merge) if neither is.
    int inaccessibleNeighbors(size_t page_idx) const {
        auto maybeSameVma = [&](size_t j) {
            PageState s = states_->get(j);
            return s == PageState::COMPRESSED || s == PageState::ACTIVE_MONITORING;
        };
        int n = 0;
        if (page_idx > 0 && maybeSameVma(page_idx - 1)) ++n;
        if (page_idx + 1 < vm_->committedPages() && maybeSameVma(page_idx + 1)) ++n;
        return n;
    }

    // Fault path: record `n` VMAs a single-page restore just created, and
    // enter near-cap mode as soon as the running estimate crosses the margin.
    void noteFaultSplits(long n) {
        if (n <= 0) return;
        const long at = vma_near_at_.load(std::memory_order_relaxed);
        if (at <= 0) return;
        if (vma_estimate_.fetch_add(n, std::memory_order_relaxed) + n >= at)
            vma_near_cap_.store(true, std::memory_order_relaxed);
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

    bool restoreWholeVma(size_t page_idx, const void* data) {
#ifdef __linux__
        if (self_mem_fd_ < 0) return false;
        const size_t contig = vm_->contigPages();
        if (page_idx >= contig) return restoreWholeVmaExternal(page_idx, data);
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
        (void)page_idx; (void)data;
        return false;
#endif
    }

    bool restoreNearCap(size_t page_idx, const void* data) {
#ifdef __linux__
        if (self_mem_fd_ < 0) return false;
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
        (void)page_idx; (void)data;
        return false;
#endif
    }

#ifdef __linux__
    // Shared body of restoreWholeVma / restoreNearCap: restore [lo, hi),
    // which contains page_idx. See the comment above restoreWholeVma.
    // restoreWholeVma for an EXTERNAL page (SMASH_TRACK_EXTERNAL). External
    // indices are not address-ordered, so the VMA is walked by address and
    // each page mapped back to its index. Without this a compressed external
    // page at vm.max_map_count could never be restored: the single-page
    // mprotect fails with ENOMEM, and the fault re-raised forever — a Valkey
    // BGSAVE child (inherits ~57K VMAs, has no compressor to back off) spun
    // at 100% CPU. Every page of the restored range must be a tracked
    // external page (an app's own PROT_NONE region merged into the VMA must
    // keep its protection); if the VMA is larger than kMaxVmaRunPages, the
    // piece toward its nearer end is restored instead, which needs no split.
    bool restoreWholeVmaExternal(size_t page_idx, const void* data) {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(vm_->pageAddress(page_idx));
        if (!addr) return false;
        uintptr_t vlo = 0, vhi = 0;
        if (!findVma(addr, &vlo, &vhi)) return false;
        const uintptr_t span = kMaxVmaRunPages * kPageSize;
        if (vhi - vlo > span) {
            if (addr - vlo <= vhi - addr) vhi = addr + kPageSize;   // left piece
            else vlo = addr;                                          // right piece
            if (vhi - vlo > span) return false;
        }
        const size_t contig = vm_->contigPages();
        auto idxOf = [&](uintptr_t a) -> size_t {
            const size_t k = vm_->pageIndex(a);
            return k >= contig ? k : 0;
        };
        auto unlockUpTo = [&](uintptr_t end) {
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
        if (a < vhi) { unlockUpTo(a); return false; }

        auto populate = [&](uintptr_t at, const void* src) -> bool {
            const char* p = static_cast<const char*>(src);
            size_t remaining = kPageSize;
            off_t off = static_cast<off_t>(at);
            while (remaining > 0) {
                ssize_t w = selfMemPwrite(p, remaining, off);
                if (w <= 0) return false;
                p += w; off += w; remaining -= static_cast<size_t>(w);
            }
            return true;
        };
        bool ok = !data || populate(addr, data);
        int slot = -1;
        for (a = vlo; ok && a < vhi; a += kPageSize) {
            if (a == addr) continue;
            const size_t k = idxOf(a);
            if (states_->get(k) != PageState::COMPRESSED) continue;
            if (slot < 0 && (slot = acquireFaultSlot()) < 0) { ok = false; break; }
            engine_->decompressWithDCtx(
                slotDCtx(slot),
                compressed_[k].data, fault_slots_[slot].buf,
                compressed_[k].compressedSize(), kPageSize,
                compressed_[k].algorithm(), lookupSizeClass(k));
            ok = populate(a, fault_slots_[slot].buf);
        }
        if (slot >= 0) releaseFaultSlot(slot);
        if (ok) ok = vm::protectPages(reinterpret_cast<void*>(vlo), vhi - vlo, true, true);
        if (!ok) { unlockUpTo(vhi); return false; }
        for (a = vlo; a < vhi; a += kPageSize) {
            if (a == addr) continue;
            const size_t k = idxOf(a);
            const PageState st = states_->get(k);
            if (st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW) {
                if (deferred_pending_)
                    deferred_pending_[k].store(false, std::memory_order_release);
                releaseBlob(k);
                compressed_[k] = {};
                if (page_tier_) page_tier_[k] = kTierNone;
                states_->set(k, PageState::ACTIVE);
                cold_count_[k] = refaultColdStart();
            } else if (st == PageState::ACTIVE_MONITORING) {
                states_->set(k, PageState::ACTIVE);
            }
            locks_->unlock(k);
        }
        if (vma_cap_run_restores_.fetch_add(1, std::memory_order_relaxed) == 0) {
            char buf[192];
            int n = smash::safe_snprintf(buf, sizeof(buf),
                "[smash WARN] near vm.max_map_count: restored %zu external pages "
                "around %p instead of splitting a VMA\n",
                static_cast<size_t>((vhi - vlo) / kPageSize), reinterpret_cast<void*>(addr));
            if (n > static_cast<int>(sizeof(buf)) - 1) n = static_cast<int>(sizeof(buf)) - 1;
            if (n > 0) (void)!::write(2, buf, (size_t)n);
        }
        return true;
    }

    bool restoreRange(size_t page_idx, const void* data, size_t lo, size_t hi,
                      bool whole_vma) {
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
            if (sj == PageState::COMPRESSING || sj == PageState::EMPTY) {
                locks_->unlock(j);
                break;
            }
        }
        if (j < hi) {
            unlockOthers(j);
            return false;
        }

        auto populate = [&](size_t k, const void* src) -> bool {
            const char* p = static_cast<const char*>(src);
            size_t remaining = kPageSize;
            off_t off = static_cast<off_t>(base + k * kPageSize);
            while (remaining > 0) {
                ssize_t w = selfMemPwrite(p, remaining, off);
                if (w <= 0) return false;
                p += w; off += w; remaining -= static_cast<size_t>(w);
            }
            return true;
        };
        bool ok = !data || populate(page_idx, data);
        int slot = -1;
        for (size_t k = lo; ok && k < hi; ++k) {
            if (k == page_idx || states_->get(k) != PageState::COMPRESSED) continue;
            if (slot < 0 && (slot = acquireFaultSlot()) < 0) { ok = false; break; }
            if (engine_->decompressWithDCtx(
                    slotDCtx(slot),
                    compressed_[k].data, fault_slots_[slot].buf,
                    compressed_[k].compressedSize(), kPageSize,
                    compressed_[k].algorithm(), lookupSizeClass(k)) != kPageSize) [[unlikely]]
                h_decomp_fail_.fetch_add(1, std::memory_order_relaxed);
            ok = populate(k, fault_slots_[slot].buf);
        }
        if (slot >= 0) releaseFaultSlot(slot);
        if (ok) {
            ok = vm::protectPages(reinterpret_cast<void*>(base + lo * kPageSize),
                                  (hi - lo) * kPageSize, true, true);
        }
        if (!ok) {
            unlockOthers(hi);
            return false;
        }
        testRestoreGapRange(reinterpret_cast<void*>(base + lo * kPageSize), hi - lo);

        // Every page in [lo, hi) is now PROT_RW with correct contents.
        for (size_t k = lo; k < hi; ++k) {
            if (k == page_idx) continue;
            PageState st = states_->get(k);
            if (st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW) {
                // A shadow's blob is only valid while writes fault; the page
                // is writable now, so the shadow is dropped too.
                if (deferred_pending_)
                    deferred_pending_[k].store(false, std::memory_order_release);
                releaseBlob(k);
                compressed_[k] = {};
                if (page_tier_) page_tier_[k] = kTierNone;
                states_->set(k, PageState::ACTIVE);
                cold_count_[k] = refaultColdStart();
                if (restore_mark_) { restore_mark_[k] = restoreMarkTicks(); migBitSet(k); migrate_count_[k] = 0; if (probed_) probed_[k] = 0; }
            } else if (st == PageState::ACTIVE_MONITORING) {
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
    // At the VMA cap (ENOMEM) the remapPages fallback is wrong twice over: it
    // fails too (MAP_FIXED over part of a VMA also splits it), and if it ever
    // succeeded it would replace the live page with zeros. Restore the whole
    // VMA instead. Returns false if the page is still inaccessible.
    // Near the cap it tries restoreNearCap first, as handleFault does for
    // compressed pages.
    //
    // Never remapPages a resident page: the fresh mapping is a ZERO page, so
    // the remap fallback this had (for any non-ENOMEM mprotect failure, and
    // for every failure on macOS) replaced live data with zeros (#157). On
    // failure the page stays inaccessible and the access re-faults.
    bool makeResidentPageWritable(size_t page_idx, void* page_addr) {
        if (testFailResidentMprotect(page_addr)) return false;
#ifdef __linux__
        const int split = page_idx < vm_->contigPages() ? inaccessibleNeighbors(page_idx) : 0;
        if (split > 0 && vma_near_cap_.load(std::memory_order_relaxed) &&
            restoreNearCap(page_idx, nullptr))
            return true;
        if (vm::protectPages(page_addr, kPageSize, true, true)) {
            noteFaultSplits(split);
            return true;
        }
        if (errno == ENOMEM) return restoreWholeVma(page_idx, nullptr);
        return false;
#else
        (void)page_idx;
        return vm::protectPages(page_addr, kPageSize, true, true);
#endif
    }

    // Read pagemap entries for the smash region [start, end) and OR the
    // soft-dirty bit (PTE bit 55, exposed in pagemap bit 55) into
    // accessed_[i]. Reads in a single bulk pread; no syscall per page.
    // uffd-wp write tracking: written arena pages since the last call →
    // accessed_, and re-protect them (PM_SCAN_WP_MATCHING). Returns false if
    // the scan failed (caller falls back to soft-dirty for this tick).
    bool scanWrittenPages(size_t committed) {
#ifdef __linux__
        if (!wp_scan_ || pagemap_fd_ < 0) return false;
        // With external pages tracked, committed spans the whole reservation;
        // the arena part in use ends at the bump pointer.
        const size_t contig = committed <= vm_->contigPages() ? committed
            : (vm_->rawNextPage() < vm_->contigPages() ? vm_->rawNextPage() : vm_->contigPages());
        const uint64_t base = reinterpret_cast<uintptr_t>(vm_->base());
        constexpr size_t kVec = 512;
        struct page_region vec[kVec];
        uint64_t start = base;
        const uint64_t end = base + contig * kPageSize;
        // Walk in 16 MiB chunks: each ioctl holds mmap_lock READ for its walk,
        // and a whole-heap walk (~1 ms on 400 MB) convoys a writer and every
        // reader queued behind it (an app page fault included).
        constexpr uint64_t kChunk = 16ull << 20;
        while (start < end) {
            struct pm_scan_arg a{};
            a.size = sizeof(a);
            a.flags = PM_SCAN_WP_MATCHING | PM_SCAN_CHECK_WPASYNC;
            a.start = start;
            a.end = start + kChunk < end ? start + kChunk : end;
            a.vec = reinterpret_cast<uintptr_t>(vec);
            a.vec_len = kVec;
            a.category_mask = PAGE_IS_WRITTEN;
            a.return_mask = PAGE_IS_WRITTEN;
            const long n = ioctlRaw(pagemap_fd_, PAGEMAP_SCAN, &a);
            if (n < 0) {
                static std::atomic<int> warned{0};
                if (warned.fetch_add(1) == 0) {
                    char b[96];
                    int m = smash::safe_snprintf(b, sizeof(b), "[smash] PAGEMAP_SCAN failed (errno %d); soft-dirty\n", errno);
                    if (m > 0) (void)!write(2, b, (size_t)m);
                }
                wp_scan_ = false;
                return false;
            }
            for (long r = 0; r < n; ++r) {
                const size_t lo = (vec[r].start - base) / kPageSize, hi = (vec[r].end - base) / kPageSize;
                for (size_t k = lo; k < hi && k < contig; ++k)
                    accessed_[k].store(true, std::memory_order_relaxed);
            }
            if (a.walk_end <= start) break;
            start = a.walk_end;
        }
        if (committed > vm_->contigPages()) scanExternalWritten(committed);
        return true;
#else
        (void)committed;
        return false;
#endif
    }

    // External (SMASH_TRACK_EXTERNAL) pages and smash's userfaultfd.
    //
    // Reclaim. External pages used to take the classic path (PROT_NONE +
    // MADV_DONTNEED), which splits a VMA at every compressed/accessible
    // boundary: Valkey with a bundled jemalloc parked at the
    // vm.max_map_count guard (~57K VMAs) with most of its cold heap
    // uncompressed. Now each run of address-contiguous tracked pages is
    // registered with smash's uffd for MISSING faults (plus async WP on
    // kernels that have it) on first sight, and its pages are reclaimed with
    // UFFDIO_MOVE and restored with UFFDIO_COPY exactly like the arena: no
    // protection change, no VMA split. Registration first maps every
    // never-touched page of the run to the zero page (no RSS; the first write
    // is an ordinary kernel CoW fault): a MISSING PTE in a registered range
    // turns a kernel-mode access (read() into it) into EFAULT. For the same
    // reason a discard madvise of such pages is followed by a refill
    // (refillExternalRange), MADV_FREE on them becomes MADV_DONTNEED, and a
    // page that leaves tracking while its range stays mapped is unregistered
    // (detachExternalRange). SMASH_EXT_UFFD=0 keeps the classic path.
    //
    // Fallbacks: a range another uffd already owns (EBUSY: the app's own
    // userfaultfd) is never compressed (kExtForeign); any other registration
    // failure keeps the classic path (uffd-wp only where available, as
    // before). Registration does not survive fork (no EVENT_FORK: the child
    // runs classic, and uffdPrepareFork protects every MISSING page first) or
    // mremap (the wrapper restores, unregisters and re-tracks; a raw mremap:
    // the remap note at ext_uffd_).
    //
    // Write tracking (wp mode, x86-64 6.7+): PAGEMAP_SCAN each tick like the
    // arena. Never-touched pages (not present, or the zero page) count as
    // written: there is nothing to save.
    static constexpr uint8_t kExtWp = 1;       // registered for async uffd-wp
    static constexpr uint8_t kExtMiss = 2;     // registered MISSING: uffd reclaim
    static constexpr uint8_t kExtForeign = 4;  // another uffd owns it: never compress
    static constexpr uint8_t kExtClassic = 8;  // MISSING registration failed: classic reclaim
    uint8_t* ext_wp_ = nullptr;  // per page idx: kExt* flags
    std::atomic<size_t> ext_uffd_pages_{0};  // tracked pages with kExtMiss
    uint8_t ext_uffd_ever_ = 0;  // a MISSING registration was ever made (stray-fault check)
    bool cfg_ext_uffd_ = true;   // SMASH_EXT_UFFD (default 1)
    std::atomic<uint64_t> ext_reg_ok_{0}, ext_reg_busy_{0}, ext_reg_fail_{0};

    // Contiguous run [i, j) of tracked external pages starting at a0 whose
    // registration state is still undecided (ext_wp_ == 0). Registers it and
    // returns the flags now set (0: registration failed, or the run changed
    // under us; retried next tick).
    uint8_t registerExternalRun(size_t i, size_t j, uintptr_t a0) {
#ifdef __linux__
        const uint64_t len = static_cast<uint64_t>(j - i) * kPageSize;
        uint8_t f = 0;
        if (cfg_ext_uffd_) {
            // Under the track lock no page of the run can be untracked (and
            // its index recycled) between this check and the REGISTER; a
            // detach after it reads the flags and unregisters. Only a run of
            // ACTIVE pages switches: a page compressed the classic way (e.g.
            // before a fork) must keep the classic restore.
            vm_->lockTracking();
            bool ok = true;
            for (size_t k = i; k < j && ok; ++k)
                ok = vm_->pageIndex(a0 + (k - i) * kPageSize) == k && ext_wp_[k] == 0 &&
                     states_->get(k) == PageState::ACTIVE;
            if (!ok) { vm_->unlockTracking(); return 0; }
            ext_uffd_ever_ = 1;
            // Flag first: a MISSING fault on a never-touched page between the
            // REGISTER and the zero-fill below resolves in handleFault.
            for (size_t k = i; k < j; ++k) ext_wp_[k] = kExtMiss;
            struct uffdio_register reg{};
            reg.range.start = a0;
            reg.range.len = len;
            reg.mode = UFFDIO_REGISTER_MODE_MISSING | (wp_scan_ ? UFFDIO_REGISTER_MODE_WP : 0);
            const int rfd = ext_uffd_ >= 0 ? ext_uffd_ : uffd_;
            const bool reg_ok = syscall(SYS_ioctl, rfd, UFFDIO_REGISTER, &reg) == 0;
            const int err = errno;
            if (reg_ok) {
                f = kExtMiss | (wp_scan_ ? kExtWp : 0);
                for (size_t k = i; k < j; ++k) ext_wp_[k] = f;
                ext_uffd_pages_.fetch_add(j - i, std::memory_order_relaxed);
                ext_reg_ok_.fetch_add(1, std::memory_order_relaxed);
            } else {
                // EBUSY: another uffd owns it. Otherwise, without uffd-wp to
                // fall back on, settle on the classic path for good.
                // A Go runtime page must not fall back to classic reclaim
                // (its raw discards would go unseen): never compress it.
                const uint8_t g = (err == EBUSY || vm::g_go_tracked.load(std::memory_order_relaxed))
                                      ? kExtForeign : (wp_scan_ ? 0 : kExtClassic);
                for (size_t k = i; k < j; ++k) ext_wp_[k] = g;
            }
            vm_->unlockTracking();
            if (reg_ok) {
                zeroFillExternal(a0, a0 + len);
                return f;
            }
            if (err == EBUSY) {
                ext_reg_busy_.fetch_add(1, std::memory_order_relaxed);
                return kExtForeign;
            }
            ext_reg_fail_.fetch_add(1, std::memory_order_relaxed);
            if (vm::g_go_tracked.load(std::memory_order_relaxed)) return kExtForeign;  // see above
        }
        // Classic reclaim; uffd-wp write tracking only (as before).
        if (wp_scan_) {
            struct uffdio_register reg{};
            reg.range.start = a0;
            reg.range.len = len;
            reg.mode = UFFDIO_REGISTER_MODE_WP;
            if (syscall(SYS_ioctl, uffd_, UFFDIO_REGISTER, &reg) == 0) {
                for (size_t k = i; k < j; ++k) ext_wp_[k] = kExtWp;
                return kExtWp;
            }
            if (errno == EBUSY) {
                for (size_t k = i; k < j; ++k) ext_wp_[k] = kExtForeign;
                ext_reg_busy_.fetch_add(1, std::memory_order_relaxed);
                return kExtForeign;
            }
        }
        return f;
#else
        (void)i; (void)j; (void)a0;
        return 0;
#endif
    }

    // Map the never-touched (not present, not swapped) pages of a freshly
    // registered range to the zero page. PAGEMAP_SCAN finds the holes, so a
    // fully resident range costs one ioctl, not one EEXIST per page.
    void zeroFillExternal(uintptr_t lo, uintptr_t hi) {
#ifdef __linux__
        const int zfd = ext_uffd_ >= 0 ? ext_uffd_ : uffd_;
        if (pagemap_fd_ < 0) { vm::uffdZeroFillRange(lo, hi, zfd); return; }
        constexpr size_t kVec = 128;
        struct page_region vec[kVec];
        uint64_t start = lo;
        while (start < hi) {
            struct pm_scan_arg a{};
            a.size = sizeof(a);
            a.start = start;
            a.end = hi;
            a.vec = reinterpret_cast<uintptr_t>(vec);
            a.vec_len = kVec;
            a.category_inverted = PAGE_IS_PRESENT | PAGE_IS_SWAPPED;
            a.category_mask = PAGE_IS_PRESENT | PAGE_IS_SWAPPED;
            a.return_mask = PAGE_IS_PRESENT | PAGE_IS_SWAPPED;
            const long n = ioctlRaw(pagemap_fd_, PAGEMAP_SCAN, &a);
            if (n < 0) { vm::uffdZeroFillRange(start, hi, zfd); return; }
            for (long r = 0; r < n; ++r) vm::uffdZeroFillRange(vec[r].start, vec[r].end, zfd);
            if (a.walk_end <= start) break;
            start = a.walk_end;
        }
#else
        (void)lo; (void)hi;
#endif
    }

    // Walk the external pages in runs of address-contiguous tracked pages
    // with the same registration state; register undecided runs.
    // fn(i, j, a0, flags) is called for every decided run.
    template <class Fn>
    void forExternalRuns(size_t committed, Fn&& fn) {
        constexpr size_t kMaxRun = 4096;  // 16 MiB per ioctl (mmap_lock hold)
        size_t i = vm_->contigPages();
        while (i < committed) {
            const uintptr_t a0 = reinterpret_cast<uintptr_t>(vm_->pageAddress(i));
            if (!a0 || states_->get(i) == PageState::EMPTY) { ++i; continue; }
            const bool decided = ext_wp_[i] != 0;
            size_t j = i + 1;
            while (j < committed && j - i < kMaxRun &&
                   reinterpret_cast<uintptr_t>(vm_->pageAddress(j)) == a0 + (j - i) * kPageSize &&
                   states_->get(j) != PageState::EMPTY && (ext_wp_[j] != 0) == decided)
                ++j;
            const uint8_t f = decided ? ext_wp_[i] : registerExternalRun(i, j, a0);
            fn(i, j, a0, f, !decided);
            i = j;
        }
    }

    // Soft-dirty mode (no async uffd-wp, e.g. arm64 6.8) with uffd on:
    // register external runs for MISSING faults only. Write tracking stays
    // soft-dirty (readSoftDirty); runs another uffd owns count as written.
    void registerExternalNoWp(size_t committed) {
#ifdef __linux__
        if (!ext_wp_ || !uffd_mode_ || committed <= vm_->contigPages()) return;
        forExternalRuns(committed, [&](size_t i, size_t j, uintptr_t, uint8_t f, bool fresh) {
            if (fresh || (f & kExtForeign))
                for (size_t k = i; k < j; ++k) accessed_[k].store(true, std::memory_order_relaxed);
        });
#else
        (void)committed;
#endif
    }

    void scanExternalWritten(size_t committed) {
#ifdef __linux__
        if (!ext_wp_) return;
        constexpr size_t kVec = 256;
        struct page_region vec[kVec];
        auto markAll = [&](size_t lo, size_t hi) {
            for (size_t k = lo; k < hi; ++k) accessed_[k].store(true, std::memory_order_relaxed);
        };
        forExternalRuns(committed, [&](size_t i, size_t j, uintptr_t a0, uint8_t f, bool fresh) {
            // Just registered, failed, or owned by another uffd: unknown
            // write history this tick / never compress.
            if (fresh || !(f & kExtWp)) { markAll(i, j); return; }
            const uint64_t end = a0 + static_cast<uint64_t>(j - i) * kPageSize;
            // Two passes. (1) Written pages, re-protected (WP_MATCHING) as
            // in the arena scan. Only present pages may match: for a matched
            // empty PTE the kernel installs a uffd-wp marker, so a reclaimed
            // (MISSING) page would no longer be a plain empty PTE. (2) No
            // write-protect: pages not present or mapping the zero page. A
            // never-touched page of a big reservation (mimalloc maps 1 GiB
            // arenas MAP_NORESERVE; registration maps the untouched part to
            // the zero page) holds nothing to save. Both count as not-cold.
            for (int pass = 0; pass < 2; ++pass) {
                uint64_t start = a0;
                while (start < end) {
                    struct pm_scan_arg a{};
                    a.size = sizeof(a);
                    a.start = start;
                    a.end = end;
                    a.vec = reinterpret_cast<uintptr_t>(vec);
                    a.vec_len = kVec;
                    if (pass == 0) {
                        a.flags = PM_SCAN_WP_MATCHING | PM_SCAN_CHECK_WPASYNC;
                        a.category_mask = PAGE_IS_WRITTEN | PAGE_IS_PRESENT;
                        a.return_mask = PAGE_IS_WRITTEN;
                    } else {
                        a.category_inverted = PAGE_IS_PRESENT;
                        a.category_anyof_mask = PAGE_IS_PRESENT | PAGE_IS_PFNZERO;
                        a.return_mask = PAGE_IS_PRESENT | PAGE_IS_PFNZERO;
                    }
                    const long n = ioctlRaw(pagemap_fd_, PAGEMAP_SCAN, &a);
                    if (n < 0) {
                        // Range unmapped / remapped under us: count as written
                        // now; the interposer's detach settles the pages.
                        markAll(i, j);
                        return;
                    }
                    for (long r = 0; r < n; ++r) {
                        const size_t lo = i + (vec[r].start - a0) / kPageSize;
                        const size_t hi = i + (vec[r].end - a0) / kPageSize;
                        markAll(lo, hi < j ? hi : j);
                    }
                    if (a.walk_end <= start) break;
                    start = a.walk_end;
                }
            }
        });
#else
        (void)committed;
#endif
    }

#ifndef __linux__
    // macOS: no pagemap. Count never-touched external pages (untouched parts
    // of a MAP_NORESERVE / mach_vm reservation) as "accessed" so they never
    // age into monitoring or compression: there is nothing to save, and
    // protecting them would turn the app's first touch into a fault. One
    // mincore per run of address-contiguous tracked pages.
    void markNonResidentExternal(size_t committed) {
        constexpr size_t kMaxRun = 1024;
        unsigned char vec[kMaxRun];
        size_t i = vm_->contigPages();
        while (i < committed) {
            const uintptr_t a0 = reinterpret_cast<uintptr_t>(vm_->pageAddress(i));
            const PageState st0 = states_->get(i);
            if (!a0 || (st0 != PageState::ACTIVE && st0 != PageState::ACTIVE_MONITORING)) { ++i; continue; }
            size_t j = i + 1;
            while (j < committed && j - i < kMaxRun &&
                   reinterpret_cast<uintptr_t>(vm_->pageAddress(j)) == a0 + (j - i) * kPageSize)
                ++j;
            if (mincore(reinterpret_cast<void*>(a0), (j - i) * kPageSize,
                        reinterpret_cast<char*>(vec)) == 0) {
                for (size_t k = i; k < j; ++k)
                    if (!(vec[k - i] & 1)) accessed_[k].store(true, std::memory_order_relaxed);
            }
            i = j;
        }
    }
#endif

    void readSoftDirty(size_t start, size_t end) {
#ifdef __linux__
        if (pagemap_fd_ < 0 || end <= start) return;
        if (!vm_) return;
        const size_t contig_pages = vm_->contigPages();
        constexpr size_t kBatchPages = 4096;  // 32 KiB pagemap reads
        uint64_t buf[kBatchPages];

        // Phase 1: Contiguous arena pages (can read in bulk), up to the bump
        // pointer: with external pages tracked, `end` spans the whole arena
        // reservation, and pages above the bump were never handed out.
        size_t contig_end = (end < contig_pages) ? end : contig_pages;
        if (end > contig_pages && vm_->rawNextPage() < contig_end) contig_end = vm_->rawNextPage();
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
                if (buf[k] & (1ULL << 55)) {
                    accessed_[i + k].store(true, std::memory_order_relaxed);
                }
            }
            i += got_pages;
            if (got_pages < batch) break;
        }

        // Phase 2: External pages, at indices [contig_pages, end). A
        // registered mapping takes consecutive slots, so slots with
        // consecutive addresses form runs read with one pread each (was one
        // pread per page: the per-page pattern cost rssBreakdown 165 ms per
        // 96K pages on the x86-64 test host).
        //
        // Skip if profile says external pages are hot — we won't compress them
        // anyway, so there's no point reading 130K pagemap entries per tick.
        if (external_pages_hot_from_profile_) {
            // Mark all external pages as accessed so phase2 skips them
            for (i = contig_pages; i < end; ++i) {
                accessed_[i].store(true, std::memory_order_relaxed);
            }
        } else {
            if (start < contig_pages) start = contig_pages;
            i = start;
            while (i < end) {
                const uintptr_t a0 = reinterpret_cast<uintptr_t>(vm_->pageAddress(i));
                if (!a0) { ++i; continue; }
                size_t j = i + 1;
                while (j < end && j - i < kBatchPages &&
                       reinterpret_cast<uintptr_t>(vm_->pageAddress(j)) == a0 + (j - i) * kPageSize)
                    ++j;
                const ssize_t got = pread(pagemap_fd_, buf, (j - i) * sizeof(uint64_t),
                                          static_cast<off_t>((a0 / kPageSize) * sizeof(uint64_t)));
                const size_t n = got > 0 ? static_cast<size_t>(got) / sizeof(uint64_t) : 0;
                for (size_t k = i; k < i + n; ++k) {
                    const uint64_t entry = buf[k - i];
                    // Written (soft-dirty, bit 55) or neither present (63) nor
                    // swapped (62): a never-touched page of a reservation has
                    // nothing to compress (see scanExternalWritten).
                    // A uffd-registered page that is present but not exclusively
                    // mapped (bit 56) is the zero page registration mapped in,
                    // or shared copy-on-write with a fork child, which
                    // UFFDIO_MOVE refuses: nothing to reclaim either way.
                    const bool shared_uffd = ext_wp_ && (ext_wp_[k] & kExtMiss) &&
                                             (entry & (1ULL << 63)) && !(entry & (1ULL << 56));
                    if ((entry & (1ULL << 55)) || !(entry & (3ULL << 62)) || shared_uffd)
                        accessed_[k].store(true, std::memory_order_relaxed);
                }
                i = j;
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
    // Cost: O(B log B) where B = kNumArenas * kTotalBucketsPerArena ≤ ~5600
    // (kMaxArenas=128 × (kNumClasses=36 + kNumLargeClasses=8)). With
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
        // kTotalBucketsPerArena = 128 * 44 = 5632 entries × 32 B = 176 KB
        // — too big for stack. Use a static-thread-local heap-bootstrapped
        // buffer since this only runs on the coordinator thread.
        // Only buckets with any signal get an entry (n_aggs of them): an
        // entry per bucket wrote the whole 240 KB table every recompute. A
        // bucket with no entry has count 0, efficiency 0 and hint EXPLORE —
        // counts never fall back to 0 — so leaving it out changes nothing.
        static BucketAgg* aggs = nullptr;
        if (!aggs) {
            aggs = bootstrapArray<BucketAgg>(total, "bucket_agg");
        }
        size_t n_aggs = 0;

        for (size_t i = 0; i < total; ++i) {
            uint32_t cnt = 0;
            uint64_t bs = 0, tc = 0;
            for (int w = 0; w < kMaxCompressorWorkers; ++w) {
                auto& s = workers_[w].sc_stats[i];
                cnt += s.count;
                bs += s.bytes_saved_total.load(std::memory_order_relaxed);
                tc += s.time_cost_total_us.load(std::memory_order_relaxed);
            }
            if (cnt == 0 && bs == 0 && tc == 0) continue;
            uint32_t eff_x256 = 0;
            // Treat zero time_cost as "no signal" — let exploration keep going.
            if (tc > 0) {
                uint64_t e = (bs * 256ULL) / tc;
                eff_x256 = (e > 0xFFFFu) ? 0xFFFFu : static_cast<uint32_t>(e);
            }
            aggs[n_aggs++] = BucketAgg{static_cast<uint32_t>(i), cnt, bs, tc, eff_x256};
        }

        // Publish efficiency (persisted by saveProfileFile as a warm-start
        // hint) to the shared per-bucket table; store only on change.
        for (size_t k = 0; k < n_aggs; ++k) {
            const auto eff = static_cast<uint16_t>(aggs[k].efficiency_x256);
            auto& p = bucket_pub_[aggs[k].bidx];
            if (p.efficiency_x256.load() != eff) p.efficiency_x256 = eff;
        }

        // Default decision when budget knob is unset: COMPRESS for every
        // bucket past exploration. Keeps behavior unchanged from legacy.
        auto setHint = [&](size_t i, uint8_t hint) {
            auto& p = bucket_pub_[i];
            if (p.budget_decision_hint.load() != hint) p.budget_decision_hint = hint;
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
                if (workers_[0].sc_stats[i].count >= 8) ++n_rank_lg;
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
        deferred_pending_[page_idx].store(true, std::memory_order_release);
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
            FILE* f = fopen("/proc/sys/vm/max_map_count", "r");
            if (!f) return 65530L;
            long n = 65530;
            if (fscanf(f, "%ld", &n) != 1) n = 65530;
            fclose(f);
            return n;
        }();
        return cap;
    }

    // Current VMA count for this process (lines in /proc/self/maps). Linux
    // only; returns 0 elsewhere so callers treat the budget as unbounded.
    //
    // Raw syscalls, no stdio. The stdio version read 0 on Graviton whenever
    // the count was high (pyheap teardown at 60K+ maps), which silently
    // disabled every guard that uses it.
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
        if (!cfg_spill_ && !cfg_cgroup_spill_) return false;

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
            meta_bytes, alignof(SpillStore::Region), "spill_meta");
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
        if (!ensureSpillReady()) return;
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
        store_->release(old_data, old_alloc, page_idx);
    }

    void releaseBlob(size_t page_idx) {
        // Zero-page sentinel: no blob was ever stored.
        if (!compressed_[page_idx].data) return;
        if (page_tier_ && page_tier_[page_idx] == kTierSpilled) {
            spill_.release(compressed_[page_idx].data,
                           compressed_[page_idx].alloc_size, page_idx);
            spilled_count_.fetch_sub(1, std::memory_order_relaxed);
        } else {
            store_->release(compressed_[page_idx].data,
                            compressed_[page_idx].alloc_size, page_idx);
        }
    }

    void sweepDeferredMadvise() {
        if (!deferMadviseEnabled() || !deferred_pending_) return;
        const uint32_t now = tick_counter_;
        const uint32_t ttl = deferMadviseTicks();
        const size_t total = vm_->committedPages();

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
        long vma_now = vmaCountNow();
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
                    deferred_pending_[j].store(false, std::memory_order_release);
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
                deferred_pending_[run[k]].store(false, std::memory_order_release);
            void* base = vm_->pageAddress(run[0]);
            if (base) {
                size_t bytes = n * kPageSize;
                // Decommit only once the run is inaccessible: a decommitted
                // PROT_READ page reads as zeros (#157). If neither the
                // mprotect nor the remap takes (VMA cap), the run keeps its
                // data and stays pending for a later sweep.
                if (vm::protectPages(base, bytes, false, false) ||
                    vm::remapPages(base, bytes, false, false)) {
                    vm::decommitPages(base, bytes);
                } else {
                    for (size_t k = 0; k < n; ++k)
                        deferred_pending_[run[k]].store(true, std::memory_order_release);
                }
                // One contiguous PROT_NONE run splits at most ~2 VMAs (a slice
                // out of the middle of a larger RW region). Charge 2 to stay
                // conservative; resync to the real count periodically.
                vma_now += 2;
                if (++applied_since_resync >= kVmaResyncRuns) {
                    vma_now = vmaCountNow();
                    applied_since_resync = 0;
                }
            }
            for (size_t k = 0; k < n; ++k)
                locks_->unlock(run[k]);

            i = j;  // resume after the run (j == run[n-1]+1, or the break point)
        }
    }

    // ── Fail-open kill switch, watchdog, SLO controller (safety.h) ───────
    // Disabled = no Phase 1/2/3/B, no deferred-madvise sweep, no uffd-wp
    // scan; the first disabled ticks restore every compressed page and undo
    // every protection smash applied (makeInert), after which smash induces no
    // faults. The allocator keeps running (it owns the live objects). All of
    // this runs on the coordinator between phases, under the same in_tick_ /
    // paused_ fork handshake as a normal tick, and touches each page only
    // under its per-page lock, one page at a time (the fault handler's own
    // restore pattern; no multi-page lock is ever held across an mprotect).
public:
    struct SafetyStatus {
        bool disabled = false, inert = false;
        uint64_t compressed = 0;      // COMPRESSED + COMPRESSED_SHADOW pages now
        uint64_t reclaimed = 0;       // of which COMPRESSED (frame dropped)
        uint64_t faults = 0;          // smash fault-handler invocations served
        uint64_t decomp_faults = 0;   // of which decompressed a page
        uint64_t decomp_failures = 0; // decompressions that returned a short page
        uint64_t trips = 0;           // watchdog trips
        uint32_t cold_floor = 0;      // effective cold threshold (ticks) now
        uint32_t slo_mult_x256 = 256; // SLO controller multiplier
        uint64_t fault_rate = 0;      // decompress faults/s, last tick
        uint64_t p99_us = 0;          // fault-service p99 (us), last tick (0 = untimed)
        const char* reason = "";      // last disable reason
    };
    SafetyStatus safetyStatus() const {
        SafetyStatus s;
        s.disabled = ks_disabled_.load(std::memory_order_acquire);
        s.inert = ks_inert_.load(std::memory_order_acquire);
        if (states_ && vm_) {
            forEachAllocatedIndex(vm_->committedPages(), [&](size_t i) {
                const PageState st = states_->get(i);
                if (st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW) ++s.compressed;
                if (st == PageState::COMPRESSED) ++s.reclaimed;
            });
        }
        s.faults = h_faults_.load(std::memory_order_relaxed);
        s.decomp_faults = h_decomp_faults_.load(std::memory_order_relaxed);
        s.decomp_failures = h_decomp_fail_.load(std::memory_order_relaxed);
        s.trips = ks_trips_.load(std::memory_order_relaxed);
        s.cold_floor = effectiveColdFloor(ROIConfig::instance().cold_ticks_floor);
        s.slo_mult_x256 = health_.multX256();
        s.fault_rate = h_last_rate_.load(std::memory_order_relaxed);
        s.p99_us = h_last_p99_.load(std::memory_order_relaxed);
        s.reason = ks_reason_;
        return s;
    }
    bool killSwitchDisabled() const { return ks_disabled_.load(std::memory_order_acquire); }
    bool killSwitchInert() const { return ks_inert_.load(std::memory_order_acquire); }
    bool coordinatorRunning() const { return running_.load(std::memory_order_acquire); }
    // Before start() (or with no compressor at all) nothing can be compressed:
    // mark the switch so a later start() begins disabled, and report inert.
    void disableBeforeStart(int reason) {
        if (running_.load(std::memory_order_acquire)) return;
        if (g_any_page_compressed.load(std::memory_order_relaxed)) return;
        if (!ks_disabled_.exchange(true)) setReason(reason, nullptr);
        ks_inert_.store(true, std::memory_order_release);
    }
    void enableBeforeStart() {
        if (running_.load(std::memory_order_acquire)) return;
        ks_disabled_.store(false, std::memory_order_release);
        ks_inert_.store(false, std::memory_order_release);
    }

private:
    std::atomic<bool> ks_disabled_{false};
    std::atomic<bool> ks_inert_{false};
    std::atomic<uint64_t> ks_trips_{0};
    char ks_reason_[128] = "";
    uint64_t ks_disable_ns_ = 0;     // when the current disable began (drain timing)
    uint64_t ks_drained_ = 0;        // pages restored by the current disable
    bool ks_logged_inert_ = false;
    // Health counters (fault path: relaxed atomics only).
    std::atomic<uint64_t> h_faults_{0}, h_decomp_faults_{0}, h_decomp_fail_{0};
    std::atomic<uint64_t> h_last_rate_{0}, h_last_p99_{0};
    uint64_t h_prev_decomp_ = 0, h_prev_ns_ = 0;
    safety::LatencyHist h_lat_;
    safety::HealthMonitor health_;
    bool cfg_fault_timing_ = false;   // time faults (SMASH_WATCHDOG_P99_US set)
    bool cfg_health_on_ = false;      // watchdog or controller configured
    int cfg_disable_signal_ = 0;      // SMASH_DISABLE_SIGNAL
    int cfg_enable_signal_ = 0;       // SMASH_ENABLE_SIGNAL
    bool cfg_start_disabled_ = false; // SMASH_START_DISABLED
    const char* cfg_control_file_ = nullptr;  // SMASH_CONTROL_FILE
    char ctl_last_[16] = "";          // last control-file command acted on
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
        cfg_health_on_ = hc.watchdogOn() || hc.max_fault_rate != 0;
        cfg_disable_signal_ = safety::parseSignal(std::getenv("SMASH_DISABLE_SIGNAL"));
        cfg_enable_signal_ = safety::parseSignal(std::getenv("SMASH_ENABLE_SIGNAL"));
        // Never share the stats signal (or each other): that would make one
        // signal do two things.
        if (statsSignalEnabled()) {
            if (cfg_disable_signal_ == SIGUSR2) cfg_disable_signal_ = 0;
            if (cfg_enable_signal_ == SIGUSR2) cfg_enable_signal_ = 0;
        }
        if (cfg_enable_signal_ == cfg_disable_signal_) cfg_enable_signal_ = 0;
        v = std::getenv("SMASH_START_DISABLED");
        cfg_start_disabled_ = v && v[0] == '1';
        cfg_control_file_ = bootstrapEnv("SMASH_CONTROL_FILE");
    }

    static void ksDisableSignalHandler(int) { safety::post(safety::kDisable, safety::kReasonSignal); }
    static void ksEnableSignalHandler(int) { safety::post(safety::kEnable, safety::kReasonSignal); }
    // Install (and, each tick, re-claim like the stats signal) the opt-in
    // kill-switch signals. Off unless SMASH_DISABLE_SIGNAL/ENABLE_SIGNAL set.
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

    void setReason(int reason, const char* detail) {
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

    // SMASH_CONTROL_FILE: edge-triggered on the file's first word. Acting only
    // on a change means a file left saying "enable" cannot undo a watchdog
    // trip; write the word again (after something else) to re-assert it.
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

    // Once per tick: fold the fault counters into a HealthSample, run the
    // controller and (while enabled) the watchdog.
    void healthTick() {
        const uint64_t now = pstats::monoNs();
        if (h_prev_ns_ == 0) {  // first tick: baseline only
            h_prev_ns_ = now;
            h_prev_decomp_ = h_decomp_faults_.load(std::memory_order_relaxed);
            uint64_t p; (void)h_lat_.drain(&p);
            health_.resetWatchdog(h_decomp_fail_.load(std::memory_order_relaxed));
            return;
        }
        safety::HealthSample s;
        s.dt_ns = now - h_prev_ns_;
        const uint64_t d = h_decomp_faults_.load(std::memory_order_relaxed);
        s.decomp_faults = d - h_prev_decomp_;
        s.latency_samples = h_lat_.drain(&s.p99_us);
        s.decomp_fail_total = h_decomp_fail_.load(std::memory_order_relaxed);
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
            setReason(safety::kReasonWatchdog, why);
            // Applied below in this same tick (no mailbox race with a user
            // request: the explicit reason was recorded already).
            beginDisable(safety::kReasonWatchdog, /*reason_set=*/true);
        }
        h_last_rate_.store(health_.lastRate(), std::memory_order_relaxed);
        h_last_p99_.store(health_.lastP99Us(), std::memory_order_relaxed);
    }

    void beginDisable(int reason, bool reason_set) {
        if (ks_disabled_.load(std::memory_order_relaxed)) return;
        if (!reason_set) setReason(reason, nullptr);
        ks_inert_.store(false, std::memory_order_release);
        ks_disabled_.store(true, std::memory_order_release);
        ks_disable_ns_ = pstats::monoNs();
        ks_drained_ = 0;
        ks_logged_inert_ = false;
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
        // Pages kept their cold streaks while the switch was off; start every
        // page fresh so re-enabling is not an instant whole-heap compression.
        if (cold_count_ && vm_) {
            const size_t n = vm_->committedPages();
            for (size_t i = 0; i < n; ++i) cold_count_[i] = 0;
        }
        health_.resetWatchdog(h_decomp_fail_.load(std::memory_order_relaxed));
        ks_inert_.store(false, std::memory_order_release);
        ks_disabled_.store(false, std::memory_order_release);
        char line[160];
        smash::safe_snprintf(line, sizeof(line), "kill switch: compression re-enabled (%s)",
                             safety::reasonName(reason));
        safetyLog(line);
    }

    // Returns true if the rest of tick() must be skipped (switch is off).
    bool killSwitchTick() {
        claimKillSwitchSignals();
        pollControlFile();
        if (cfg_health_on_) healthTick();
        const int req = safety::takeRequest();
        if ((req & 0xf) == safety::kDisable) beginDisable(req >> 4, false);
        else if ((req & 0xf) == safety::kEnable) beginEnable(req >> 4);
        if (!ks_disabled_.load(std::memory_order_relaxed)) return false;
        if (!ks_inert_.load(std::memory_order_relaxed)) {
            const size_t left = makeInert();
            if (left == 0) {
                ks_inert_.store(true, std::memory_order_release);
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
        }
        return true;
    }

    // Decompress one COMPRESSED page in place (lock held). False: could not
    // make it accessible (VMA cap / busy neighbor); it stays COMPRESSED.
    bool restoreCompressedLocked(size_t i, void* page_addr) {
        if (zapPendingLocked(i)) return true;  // discarded: zero, not the blob
        CompressAlgo algo = compressed_[i].algorithm();
        uint8_t sc = lookupSizeClass(i);
        int slot;
        while ((slot = acquireFaultSlot()) < 0) {
#if defined(__x86_64__)
            __builtin_ia32_pause();
#elif defined(__aarch64__)
            asm volatile("yield");
#endif
        }
        const size_t got = engine_->decompressWithDCtx(
            slotDCtx(slot), compressed_[i].data, fault_slots_[slot].buf,
            compressed_[i].compressedSize(), kPageSize, algo, sc);
        if (got != kPageSize) h_decomp_fail_.fetch_add(1, std::memory_order_relaxed);
        bool restored = restorePageContents(page_addr, fault_slots_[slot].buf, i) ||
                        restoreWholeVma(i, fault_slots_[slot].buf);
        releaseFaultSlot(slot);
        if (!restored) return false;
        if (deferred_pending_) deferred_pending_[i].store(false, std::memory_order_release);
        releaseBlob(i);
        compressed_[i] = {};
        if (page_tier_) page_tier_[i] = kTierNone;
        cold_count_[i] = 0;
        states_->set(i, PageState::ACTIVE);
        return true;
    }

    // Drive every page to plain RW memory. Returns the number of pages that
    // still need work (busy lock, VMA cap); the caller retries next tick.
    size_t makeInert() {
        if (!vm_ || !states_ || !locks_ || !engine_ || !store_) return 0;
        size_t left = 0;
        const size_t committed = vm_->committedPages();
        for (size_t i = 0; i < committed; ++i) {
            const PageState st0 = states_->get(i);
            if (st0 == PageState::ACTIVE || st0 == PageState::EMPTY) continue;
            if (paused_.load(std::memory_order_relaxed)) return left + 1;  // fork: finish later
            ForkGateScope gate(this, Try{});  // restores below: not across a fork()
            if (!gate.ok()) return left + 1;  // fork pending: finish later
            if (!locks_->tryLock(i)) { ++left; continue; }
            const PageState st = states_->get(i);
            void* page_addr = vm_->pageAddress(i);
            if (st == PageState::COMPRESSED_SHADOW) {
                // The page itself is still mapped and authoritative (writes
                // may postdate the blob): drop the blob, never restore it.
                bool ok = uffdPage(i) || makeResidentPageWritable(i, page_addr);
                if (ok) {
                    if (deferred_pending_) deferred_pending_[i].store(false, std::memory_order_release);
                    releaseBlob(i);
                    compressed_[i] = {};
                    if (shadow_tick_) shadow_tick_[i] = 0;
                    if (page_tier_) page_tier_[i] = kTierNone;
                    cold_count_[i] = 0;
                    states_->set(i, PageState::ACTIVE);
                    ++ks_drained_;
                } else {
                    ++left;
                }
            } else if (st == PageState::COMPRESSED) {
                if (restoreCompressedLocked(i, page_addr)) ++ks_drained_;
                else ++left;
            } else if (st == PageState::ACTIVE_MONITORING) {
                if (uffdPage(i) || makeResidentPageWritable(i, page_addr))
                    states_->set(i, PageState::ACTIVE);
                else
                    ++left;
            } else if (st == PageState::COMPRESSING) {
                ++left;  // a worker owns it (cannot happen between ticks)
            }
            locks_->unlock(i);
        }
#ifdef __linux__
        // uffd-wp: clear write protection on the whole registered range (the
        // per-tick PAGEMAP_SCAN that re-arms it is not run while disabled).
        if (uffd_mode_ && wp_scan_) {
            const size_t n = committed < vm_->contigPages() ? committed : vm_->contigPages();
            if (n) (void)uffdWp(vm_->base(), false, n * kPageSize);
        }
#endif
        left += sweepProtectedActive(committed);
        if (left == 0) unregisterAllExternal(committed);
        return left;
    }

    // Inert: drop every external uffd registration (all pages are plain
    // resident memory by now), so smash's uffd no longer covers any app page.
    // Re-enabling registers the runs again on first sight.
    void unregisterAllExternal(size_t committed) {
        if (!ext_wp_ || committed <= vm_->contigPages()) return;
        UnregRun ur{this};
        for (size_t i = vm_->contigPages(); i < committed; ++i) {
            const uint8_t f = ext_wp_[i];
            if (!f) continue;
            const uintptr_t a = reinterpret_cast<uintptr_t>(vm_->pageAddress(i));
            if (a && (f & (kExtMiss | kExtWp))) ur.add(a);
            if (f & kExtMiss) ext_uffd_pages_.fetch_sub(1, std::memory_order_relaxed);
            ext_wp_[i] = 0;
        }
    }

    // A batched Phase 3 mprotect(PROT_READ) can land on a page a concurrent
    // fault just restored, leaving it ACTIVE but read-only (handleFault's
    // ACTIVE case repairs that on the next write — a fault the inert state
    // must not induce). Find such pages from the kernel's view of the arena
    // and make them writable. EMPTY pages are left alone: the decommit
    // thread restores PROT_RW on freed ranges before they are reused.
    size_t sweepProtectedActive(size_t committed) {
        const size_t contig = committed < vm_->contigPages() ? committed : vm_->contigPages();
        if (contig == 0) return 0;
        const uintptr_t lo = reinterpret_cast<uintptr_t>(vm_->base());
        const uintptr_t hi = lo + contig * kPageSize;
        size_t left = 0;
        forEachNonRwRange(lo, hi, [&](uintptr_t a, uintptr_t b) {
            for (uintptr_t p = a; p < b; p += kPageSize) {
                const size_t i = (p - lo) / kPageSize;
                const PageState st0 = states_->get(i);
                if (st0 == PageState::EMPTY) continue;
                if (!locks_->tryLock(i)) { ++left; continue; }
                const PageState st = states_->get(i);
                if (st == PageState::ACTIVE || st == PageState::ACTIVE_MONITORING) {
                    if (makeResidentPageWritable(i, reinterpret_cast<void*>(p)))
                        states_->set(i, PageState::ACTIVE);
                    else
                        ++left;
                } else if (st != PageState::EMPTY) {
                    ++left;  // compressed again? (cannot happen while disabled)
                }
                locks_->unlock(i);
            }
        });
        return left;
    }

    // Calls fn(a, b) for each maximal [a, b) within [lo, hi) the kernel maps
    // with less than PROT_READ|PROT_WRITE. Allocation-free.
    template <class Fn>
    static void forEachNonRwRange(uintptr_t lo, uintptr_t hi, Fn&& fn) {
#if defined(__linux__)
        int fd = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/maps",
                                          O_RDONLY | O_CLOEXEC));
        if (fd < 0) return;
        // Collect first, act after closing: acting changes the maps file
        // under the reader (mprotect merges VMAs).
        constexpr int kMax = 256;
        uintptr_t ra[kMax], rb[kMax];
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
                        if (!rw && e > lo && nr < kMax) {
                            ra[nr] = s < lo ? lo : s;
                            rb[nr] = e > hi ? hi : e;
                            ++nr;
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

    // Phases poll this at chunk granularity so a fork() prepare or a disable
    // request is not held up by a long Phase 2.
    bool tickAbortRequested() const {
        return paused_.load(std::memory_order_relaxed) || safety::disablePending();
    }

    void recordFaultLatency(uint64_t t0) {
        if (t0) h_lat_.record(pstats::monoNs() - t0);
    }

    // ── Tick ──────────────────────────────────────────────────────────────

    __attribute__((cold)) void tick() {
#ifdef SMASH_RETENTION_TRACE
        rtrace::dump(false);
#endif
        ++tick_counter_;
        resident_pages_last_ = p1_resident_acc_.exchange(0, std::memory_order_relaxed);
        if (pre_tick_fn_) pre_tick_fn_(pre_tick_ctx_);
        if (fault_handler_) fault_handler_->ensureInstalled();
        // Kill switch / watchdog / SLO controller. While the switch is off
        // nothing below runs: no access tracking, no compression, no
        // monitoring, no deferred madvise — only the store trim, so blobs
        // released by the drain go back to the OS.
        if (killSwitchTick()) {
            if (store_) store_->trim();
            return;
        }
        if (fork_unprotect_.load(std::memory_order_relaxed)) unprotectAfterFork();
        // Time-budget recompute is cheap (~144-4600 buckets sorted) and only
        // runs every kBudgetRecomputeEveryTicks ticks. When the budget knob
        // is unset this still runs but the inner loop short-circuits to the
        // legacy "all buckets COMPRESS" branch — so cost stays negligible.
        if ((tick_counter_ % kBudgetRecomputeEveryTicks) == 0) {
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
        vma_count_cached_ = vmaCountNow();
        // Re-anchor the fault path's estimate to the real count. Faults that
        // race with this store lose their increments; the next tick fixes it.
        const bool have_cap = max_map_count > 0 && vma_count_cached_ > 0;
        vma_max_.store(have_cap ? max_map_count : 0, std::memory_order_relaxed);
        vma_estimate_.store(vma_count_cached_, std::memory_order_relaxed);
        vma_near_at_.store(have_cap ? max_map_count - kVmaSafetyMargin : 0,
                           std::memory_order_relaxed);
        vma_near_cap_.store(have_cap &&
                                vma_count_cached_ + kVmaSafetyMargin >= max_map_count,
                            std::memory_order_relaxed);
        if (vma_count_cached_ + kVmaSafetyMargin >= max_map_count) {
            // Can't safely fragment more VMAs — defer compression for
            // the remainder of this tick. Phase 1 (access tracking)
            // still runs so when VMA budget recovers (via in-flight
            // fault handlers reclaiming pages) we resume.
            defer_phases = true;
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

        // SMASH_CGROUP: sample the container's memory limit / PSI and pick
        // this tick's pressure policy before phase 2 dispatches.
        cgroupTick();
        thrashTick();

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
        rebuildChunkBitmap(committed);

        // Reset per-worker tick counters
        int nw = active_workers_;
        for (int w = 0; w < nw; ++w) {
            worker_pages_eligible_[w].store(0, std::memory_order_relaxed);
            worker_pages_compressed_[w].store(0, std::memory_order_relaxed);
        }

        // Partition page range across active workers.
        // If helpers are not running, worker 0 gets the entire range.
        bool helpers_active = running_.load(std::memory_order_relaxed) && nw > 1;
        if (helpers_active) {
            size_t per_worker = committed / nw;
            for (int w = 0; w < nw; ++w) {
                workers_[w].range_start = w * per_worker;
                workers_[w].range_end = (w == nw - 1)
                    ? committed : (w + 1) * per_worker;
            }
        } else {
            workers_[0].range_start = 0;
            workers_[0].range_end = committed;
        }

        // Soft-dirty: bulk-read kernel-tracked write bits into accessed_
        // BEFORE Phase 1 consumes them, then clear for the next tick.
        bool softdirty = isSoftDirtyEnabled() && ensureSoftDirtyFds() &&
                         (!observe_ || obsSoftDirtyWorks());
        softdirty_now_ = softdirty;
        bool scanned = false;
        if (softdirty) {
            scanned = scanWrittenPages(committed);
            if (!scanned) readSoftDirty(0, committed);
            if (!scanned) registerExternalNoWp(committed);
        }
#ifndef __linux__
        if (committed > vm_->contigPages()) markNonResidentExternal(committed);
#endif
#ifdef __linux__
        // Probe idle-page read tracking once (cached). No-op + fallback when the
        // kernel lacks CONFIG_IDLE_PAGE_TRACKING or we lack CAP_SYS_ADMIN (the
        // common unprivileged/LD_PRELOAD case). When active, phase1 reads the
        // idle bit for ACTIVE_MONITORING pages as the fault-free read signal.
        // The smash-idled probe (a socket(AF_UNIX) + connect) runs once, in
        // start() and in the fork child (idledProbeEarly), never here: by the
        // first tick a sandboxed process may already have a seccomp filter
        // that kills on socket() (Firefox's utility process, forked from the
        // fork server, died with SIGSYS on this call).
        (void)ensureIdleReadFds();
        if (idled_) idledQuery(committed);
#endif

        if (cfg_eager_fill_) updateGrowth(vm_->committedPages());
        dispatch(1);  // Phase 1: access tracking
        probeMigration();
        scanFutexWaiters();  // pin blocked futex words / held robust mutexes
        // Hold the pages under thread-cached slots (settleAllocPage). From
        // the first tick that can protect a page on, refills settle too.
        scanThreadCaches();
        if (!defer_phases && alloc_hold_ && !g_alloc_settle_armed.load(std::memory_order_relaxed))
            g_alloc_settle_armed.store(true, std::memory_order_relaxed);

        if (!defer_phases && isDeferredReclaimMode())
            dispatch(4);  // Phase B: reclaim confirmed-cold shadow pages
        armShadowBudget(defer_phases);

        // Arm the Phase 2/3 VMA budget from a fresh count: Phase B above
        // creates VMAs too (its own mid-loop budget reads the live count), so
        // the tick-start count is stale whenever Phase B ran.
        vma_budget_on_ = false;
        if (!defer_phases && max_map_count > 0 && vma_count_cached_ > 0) {
            const long vma_now = isDeferredReclaimMode() ? vmaCountNow()
                                                         : vma_count_cached_;
            vma_budget_.store(max_map_count - kVmaSafetyMargin - vma_now,
                              std::memory_order_relaxed);
            vma_budget_on_ = true;
        }

        if (!defer_phases) dispatch(2);  // Phase 2: compression
        idledFlushArms();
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
        if (softdirty && !scanned) {
            // End-of-tick clear so app writes during the next tick get
            // freshly tracked. One syscall, no per-page cost.
            clearSoftDirty();
        }

        // ── Adaptive worker scaling ──────────────────────────────────────
        // Measure this tick's workload and throughput, update EMAs, and
        // compute the number of workers needed for next tick.
        adaptWorkerCount(nw);

        if constexpr (kMeasureCohorts) tallyCohorts(committed);

        trainDictionaries();

        // Drain any deferred-madvise queue entries whose TTL has elapsed.
        // Runs after all phase work so the sweeper observes the freshly
        // queued pages from this tick at full TTL on the next pass.
        sweepDeferredMadvise();

        // Return CompressStore pages whose blobs were all released (refaults,
        // frees) this tick. Without it a region keeps every freed byte
        // resident until its last blob goes: after a mass refault the few
        // survivors pin all regions, and RSS ends above the no-compression
        // baseline (Redis hot-set run: ~34 MB stranded).
        if (store_) store_->trim();

        if (observe_) observeTickSample();
    }

    // Adapt active worker count using Little's Law (see class comment above).
    // CPU-pressure cap on compressor workers. Returns the maximum number of
    // workers we should run given current system load and our own process's
    // thread count, or 0 to mean "no cap."
    //
    // The compressor is background work: every worker that runs competes
    // with the application for cores. The right answer depends on what the
    // application is doing — a single-threaded app on an 8-core box can
    // afford many compressor workers; a 16-threaded app on a 4-core box
    // cannot afford any.
    //
    // Method: read the live thread count for *our process* (/proc/self/stat
    // num_threads field, or task-dir count on macOS), subtract our known
    // compressor workers to get an estimate of app threads, and reserve
    // enough cores for them. Then add a safety floor based on system-wide
    // 1-minute load average to back off when *other* processes are also
    // saturating the box.
    //
    //   app_threads = max(1, process_threads - (helpers_created_ + 1))
    //   sys_pressure = max(0, ceil(loadavg) - app_threads)  // outside contention
    //   cap = max(1, nproc - app_threads - sys_pressure)
    //
    // Cheap, cached: re-evaluated at most every kCpuPressureSampleTicks
    // ticks. Behind SMASH_CPU_PRESSURE_CAP=0 to allow ablation.
    int cpuPressureWorkerCap() {
        static const bool enabled = []{
            const char* v = std::getenv("SMASH_CPU_PRESSURE_CAP");
            return !(v && v[0] == '0');
        }();
        if (!enabled) return 0;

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

        // Live thread count of our own process. /proc/self/stat field 20 is
        // num_threads, but stat parsing is finicky (the comm field can
        // contain spaces); easier to count entries in /proc/self/task.
        // On macOS, /proc isn't available → fall back to process-info.
        int proc_threads = countOwnThreads();
        if (proc_threads <= 0) {
            cpu_pressure_cached_cap_ = 0;  // can't read → no cap
            return 0;
        }

        // App threads = total minus our own compressor workers.
        int our_workers = helpers_created_ + 1;  // helpers + coordinator
        int app_threads = proc_threads - our_workers;
        if (app_threads < 1) app_threads = 1;

        // System-wide pressure not attributable to our own app.
        double loads[3] = {0.0, 0.0, 0.0};
        int sys_pressure = 0;
        int load_int = 0;
        if (getloadavg(loads, 1) >= 1) {
            load_int = static_cast<int>(loads[0] + 0.5);
            sys_pressure = load_int - app_threads;
            if (sys_pressure < 0) sys_pressure = 0;
        }

        int cap = static_cast<int>(nproc_cached) - app_threads - sys_pressure;
        if (cap < 1) cap = 1;
        cpu_pressure_cached_cap_ = cap;
        return cap;
    }

    // /proc/self/task/ entry count (Linux) or task_threads() (macOS).
    // Returns -1 on error.
    int countOwnThreads() {
#if defined(__linux__)
        DIR* d = opendir("/proc/self/task");
        if (!d) return -1;
        int count = 0;
        while (struct dirent* e = readdir(d)) {
            if (e->d_name[0] != '.') count++;
        }
        closedir(d);
        return count > 0 ? count : -1;
#elif defined(__APPLE__)
        thread_array_t threads;
        mach_msg_type_number_t n = 0;
        if (task_threads(mach_task_self(), &threads, &n) != KERN_SUCCESS)
            return -1;
        // Free the port rights we just received.
        for (mach_msg_type_number_t i = 0; i < n; ++i)
            mach_port_deallocate(mach_task_self(), threads[i]);
        vm_deallocate(mach_task_self(),
                      reinterpret_cast<vm_address_t>(threads),
                      n * sizeof(thread_t));
        return static_cast<int>(n);
#else
        return -1;
#endif
    }

    int cpu_pressure_cached_cap_ = 0;
    int cpu_pressure_sample_age_ = 1000;  // force resample on first call

    // Measures λ (cold arrival rate) and μ (per-worker service rate) each
    // tick, smooths with EMA (α = 1/4), and sets N = ⌈λ_ema / μ_ema⌉.
    void adaptWorkerCount(int nw) {
        // Sum per-worker counters
        uint32_t total_eligible = 0;
        uint32_t total_compressed = 0;
        for (int w = 0; w < nw; ++w) {
            total_eligible += worker_pages_eligible_[w].load(std::memory_order_relaxed);
            total_compressed += worker_pages_compressed_[w].load(std::memory_order_relaxed);
        }

        // Per-worker throughput (avoid division by zero)
        uint32_t mu_sample = nw > 0 ? (total_compressed + nw - 1) / nw : 0;

        // Update EMAs: ema += (sample - ema) / 4  (in fixed-point ×256)
        uint32_t lambda_sample_fp = total_eligible << 8;
        uint32_t mu_sample_fp = mu_sample << 8;

        lambda_ema_ += (static_cast<int32_t>(lambda_sample_fp) - static_cast<int32_t>(lambda_ema_)) / 4;
        // Only update μ when we have compression work (avoid decaying μ to 0
        // during idle periods, which would cause spurious scale-up)
        if (total_compressed > 0) {
            mu_ema_ += (static_cast<int32_t>(mu_sample_fp) - static_cast<int32_t>(mu_ema_)) / 4;
            if (mu_ema_ == 0) mu_ema_ = 1;  // floor to prevent division by zero
        }

        // N_needed = ⌈λ / μ⌉ (both in same fixed-point scale, so they cancel)
        int n_needed;
        if (lambda_ema_ == 0) {
            n_needed = 1;  // no work → 1 worker is enough
        } else {
            n_needed = static_cast<int>((lambda_ema_ + mu_ema_ - 1) / mu_ema_);
        }

        // Clamp to valid range
        if (n_needed < 1) n_needed = 1;
        if (n_needed > kMaxCompressorWorkers) n_needed = kMaxCompressorWorkers;

        // CPU-pressure cap. The compressor's worker threads compete with
        // application threads for cores; on a saturated machine, scaling up
        // adds context-switch latency to the very fault handlers we depend on
        // for forward progress. Cap workers at (nproc − 1) when 1-minute load
        // average ≥ nproc. This leaves at least one core for the application
        // and prevents the worst-case scenario where every core is running
        // compressor work and the app times out waiting on a fault.
        int cap = cpuPressureWorkerCap();
        if (cap > 0 && n_needed > cap) n_needed = cap;

        // Ensure worker state + helper threads exist for the new count
        // (lazily allocated on first scale-up, never destroyed)
        for (int w = 0; w < n_needed; ++w)
            ensureWorkerState(w);
        while (helpers_created_ < n_needed - 1) {
            int helper_id = helpers_created_;
            auto* ha = static_cast<HelperArg*>(
                BootstrapAlloc::instance().allocate(sizeof(HelperArg), alignof(HelperArg), "helper_arg"));
            ha->self = this;
            ha->id = helper_id;
            // EAGAIN under thread exhaustion: stop scaling up rather than
            // counting a helper that does not exist (dispatch would wait
            // forever for its generation ack; stop() would join garbage).
            if (pthread_create(&helper_threads_[helper_id], nullptr, helperEntry, ha) != 0)
                break;
            helpers_created_++;
        }
        // Never claim more active workers than threads that actually exist
        // (coordinator + created helpers).
        if (n_needed > helpers_created_ + 1) n_needed = helpers_created_ + 1;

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

    // SMASH_COMPRESSOR_IDLE=1: compressor threads run SCHED_IDLE, so they
    // only use otherwise-idle CPU and never preempt the application (perf on
    // Redis: the main thread's residual tail was timer preemption).
    static void maybeIdleSched() {
#ifdef __linux__
        static const bool idle = [] {
            const char* e = envOrProfile("SMASH_COMPRESSOR_IDLE");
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
        markCompressorThread();
        blockAsyncSignalsOnSelf();
        maybeIdleSched();
        auto* self = static_cast<CompressorThread*>(arg);
        while (self->running_.load(std::memory_order_relaxed)) {
            // Sleep in 10ms intervals, checking running_ flag each time.
            // This keeps the tick interval at kCompressIntervalMs (1 second)
            // while allowing fast shutdown response (~10ms worst case).
            // The interval is measured on the monotonic clock, not by
            // counting sleeps: macOS coalesces short timers for background
            // threads, and 100 x usleep(10 ms) took ~5 s per tick on a
            // loaded macOS CI runner (5 ticks in 25.95 s vs 5.04 s on Linux).
            constexpr int kSleepIntervalMs = 10;
            const uint64_t tick_deadline_ns =
                pstats::monoNs() + static_cast<uint64_t>(kCompressIntervalMs) * 1000000ull;
            while (self->running_.load(std::memory_order_relaxed) &&
                   pstats::monoNs() < tick_deadline_ns) {
                usleep(kSleepIntervalMs * 1000);
                self->maybePromptTrim();
                self->maybeSubTickWarm();
                // Kill-switch request: act now, not at the next 1 s boundary.
                if (safety::g_request.load(std::memory_order_relaxed)) [[unlikely]] break;
            }
            if (!self->running_.load(std::memory_order_relaxed)) break;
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
            if (pstats::enabled()) [[unlikely]] {
                uint64_t c0 = pstats::threadCpuNs();
                self->tick();
                self->idledFlushArms();
                self->pressure_.coord_cpu_ns += pstats::threadCpuNs() - c0;
                self->pressureSample();
            } else {
                self->tick();
                self->idledFlushArms();
            }
            self->runStatsTick();
            self->in_tick_.store(false, std::memory_order_release);
#ifdef SMASH_TEST_HOOKS
            s_test_ticks_.fetch_add(1, std::memory_order_relaxed);
#endif
        }
        return nullptr;
    }

    // A burst of refaults (an application reading back or tearing down its
    // cold data: SQLite's close reads every page header) releases blobs far
    // faster than the once-a-tick trim() returns their store pages, so the
    // decompressed page and its dead blob are both resident for up to a
    // second: SQLite's close peaks ~100 MB above the uncompressed heap.
    // SMASH_PROMPT_TRIM_MB=N: between ticks the coordinator trims as soon as
    // N MB of store pages has died. Off by default: at 1 and 8 MB it cut
    // SQLite's close peak from ~620 to ~520 MB, but memcached's serve phase
    // (steady refaults) then trimmed often enough that 1 run in 4 lost ~40%
    // throughput. Same fork fence as a tick (see coordEntry).
    static size_t promptTrimBytes() {
        static const size_t b = [] {
            const char* e = envOrProfile("SMASH_PROMPT_TRIM_MB");
            const long mb = e ? std::atol(e) : kPromptTrimDefaultMb;
            return mb > 0 ? static_cast<size_t>(mb) << 20 : SIZE_MAX;
        }();
        return b;
    }
    static constexpr long kPromptTrimDefaultMb = 0;
    void maybePromptTrim() {
        if (!store_ || store_->deadBytesSinceTrim() < promptTrimBytes()) [[likely]] return;
        in_tick_.store(true, std::memory_order_seq_cst);
        if (!paused_.load(std::memory_order_seq_cst)) store_->trim();
        in_tick_.store(false, std::memory_order_release);
    }

    // SMASH_CGROUP_WARM_MS=N: under cgroup pressure, repeat keepWarm every
    // N ms between ticks. A tight cgroup's reclaimer can cycle the whole
    // anon LRU in well under a second, so a once-a-tick young bit does not
    // keep a blob page off the inactive tail. Resident pages only, no
    // read-back (that stays on the tick, budgeted). Same fork fence as a
    // tick.
    void maybeSubTickWarm() {
        if (cfg_cgroup_warm_ms_ == 0 || !cg_active_ || !store_) [[likely]] return;
        if (!cg_dec_.warm_between_ticks) return;
        const uint64_t now = pstats::monoNs();
        if (now - cg_warm_last_ns_ < static_cast<uint64_t>(cfg_cgroup_warm_ms_) * 1000000ull) return;
        cg_warm_last_ns_ = now;
        in_tick_.store(true, std::memory_order_seq_cst);
        if (!paused_.load(std::memory_order_seq_cst))
            cg_warm_pages_.fetch_add(store_->keepWarm(0, nullptr), std::memory_order_relaxed);
        in_tick_.store(false, std::memory_order_release);
    }

    struct HelperArg {
        CompressorThread* self;
        int id;  // 0-based helper index (worker index = id + 1)
    };

    __attribute__((cold)) static void* helperEntry(void* arg) {
        markCompressorThread();
        blockAsyncSignalsOnSelf();
        maybeIdleSched();
        auto* ha = static_cast<HelperArg*>(arg);
        auto* self = ha->self;
        int helper_id = ha->id;
        int worker_id = helper_id + 1;
        uint64_t last_gen = 0;

        while (self->running_.load(std::memory_order_relaxed)) {
#ifdef SMASH_TEST_HOOKS
            if (s_test_hold_helpers_.load(std::memory_order_relaxed)) {
                while (self->running_.load(std::memory_order_relaxed)) usleep(1000);
                continue;  // running_ is false: leave the loop without acking
            }
#endif
            uint64_t gen = self->work_gen_.load(std::memory_order_acquire);
            if (gen == last_gen) {
                // Park until dispatch() bumps work_gen_ or stop() clears
                // running_ (was: usleep(100) polling; see util/waker.h).
                self->work_waker_.waitUntil([&] {
                    return self->work_gen_.load(std::memory_order_acquire) != last_gen ||
                           !self->running_.load(std::memory_order_relaxed);
                }, 100);
                continue;
            }
            last_gen = gen;

            // Only execute if this worker is active in the dispatch that
            // published `gen`; otherwise just ACK so the coordinator's
            // dispatch() doesn't block on parked helpers.
            if (worker_id < static_cast<int>((gen >> 8) & 0xff)) {
                self->executePhase(static_cast<int>(gen & 0xff), worker_id);
                rstats::publishThreadCpu(worker_id);
            }
            self->helper_done_gen_[helper_id].store(gen, std::memory_order_release);
        }
        // running_ went false. A dispatch() that read running_ == true just
        // before stop() cleared it may have published a generation this
        // helper never ran: it woke, re-checked running_ and fell out of the
        // loop. Without this store the coordinator spun in dispatch()
        // forever and stop()'s pthread_join hung the process at exit (once
        // in ~550 valkey runs; tests/compressor_shutdown_test.cpp).
        self->helper_done_gen_[helper_id].store(kHelperExited, std::memory_order_release);
        return nullptr;
    }

public:
    // Pointer to the per-page cold-tick counter array, valid after init().
    // Slab::allocate exposes this to Span so freshly-allocated chunks reset
    // the cold counter for their containing page — pages still receiving
    // allocations should never be eligible for compression.
    Relaxed<uint8_t>* coldCounts() const { return cold_count_; }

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
        pressureInit(states->numPages());

        // An all-zero SizeClassStats is its default state, so zero pages
        // from the bootstrap mapping need no construction.
        static_assert(std::is_trivially_destructible_v<SizeClassStats>);
        for (auto& w : workers_)
            if (!w.sc_stats)
                w.sc_stats = bootstrapArray<SizeClassStats>(
                    static_cast<size_t>(kNumArenas) * kTotalBucketsPerArena, "sc_stats");

        size_t max_pages = vm->totalPages();
        compressed_ = bootstrapArray<CompressedPageInfo>(max_pages, "pp_compressed");
        accessed_ = bootstrapArray<std::atomic<bool>>(max_pages, "pp_accessed");
        cold_count_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "pp_cold_count");
        restore_mark_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "pp_restore_mark");
        if (const char* e = std::getenv("SMASH_READ_CHECK")) read_check_ = std::atoi(e) != 0;
        if (const char* e = std::getenv("SMASH_READ_CHECK_TICKS")) {
            const int v = std::atoi(e);
            read_check_ticks_ = static_cast<uint32_t>(v < 1 ? 1 : v > 60 ? 60 : v);
        }
        if (read_check_) {
            read_armed_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "pp_read_armed");
            arm_cc_ = bootstrapArray<uint8_t>(max_pages, "pp_arm_cc");
        }
        if (const char* e = std::getenv("SMASH_MIGRATE_PROBE_PCT")) {
            const int v = std::atoi(e);
            probe_pct_ = static_cast<unsigned>(v < 0 ? 0 : v > 100 ? 100 : v);
        }
        if (probe_pct_) {
            probe_level_ = bootstrapArray<uint8_t>(max_pages, "pp_probe_level");
            probe_skip_ = bootstrapArray<uint8_t>(max_pages, "pp_probe_skip");
            probed_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "pp_probed");
        }
#ifdef SMASH_TEST_HOOKS
        if (const char* e = std::getenv("SMASH_TEST_RESTORE_GAP_US"))
            s_test_restore_gap_us_.store(static_cast<uint32_t>(std::atoi(e)), std::memory_order_relaxed);
        if (const char* e = std::getenv("SMASH_TEST_NO_SELF_MEM")) s_test_no_self_mem_.store(e[0] == '1');
        if (const char* e = std::getenv("SMASH_TEST_FAIL_RESTORE_MPROTECT"))
            s_test_fail_restore_mprotect_.store(std::atoll(e));
        if (const char* e = std::getenv("SMASH_TEST_FAIL_PROTNONE")) s_test_fail_protnone_.store(e[0] == '1');
        if (const char* e = std::getenv("SMASH_TEST_FAIL_STORE")) s_test_fail_store_.store(e[0] == '1');
        if (const char* e = std::getenv("SMASH_TEST_FAIL_RESIDENT_MPROTECT"))
            s_test_fail_resident_.store(std::atoll(e));
#endif
        if (const char* e = std::getenv("SMASH_RESTORE_MARK_TICKS")) {
            const int v = std::atoi(e);
            restore_mark_ticks_ = static_cast<uint8_t>(v < 1 ? 1 : v > 255 ? 255 : v);
        }
        initPrefetchPolicy(max_pages);
        migrate_count_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "pp_migrate_count");
        mig_bits_ = bootstrapArray<std::atomic<uint64_t>>((max_pages + 63) / 64, "pp_mig_bits");
        recompress_count_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "pp_recompress_count");
#ifdef SMASH_RETENTION_TRACE
        rtrace::init(max_pages);
#endif
        compress_fail_count_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "pp_compress_fail_count");
        // Soft-dirty ROI per-page arrays: only allocate when the gate is on
        // (~2 bytes/page = ~32 MiB at full VM otherwise wasted). Read the env
        // directly here — ROIConfig::init() runs later in this function, so the
        // singleton flag isn't set yet at allocation time.
        if (const char* sr = std::getenv("SMASH_SOFTDIRTY_ROI"); sr && std::atoi(sr) != 0) {
            write_clean_streak_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "pp_write_clean_streak");
        }
        if (isDeferredReclaimMode())
            shadow_tick_ = bootstrapArray<Relaxed<uint32_t>>(max_pages, "pp_shadow_tick");
        observe_ = isObserveMode();
        if (observe_) {
            obs_stage_ = bootstrapArray<std::atomic<uint8_t>>(max_pages, "pp_obs_stage");
            obs_blob_ = bootstrapArray<uint16_t>(max_pages, "pp_obs_blob");
            obs_hash_ = bootstrapArray<uint32_t>(max_pages, "pp_obs_hash");
            obs_tick_ = bootstrapArray<uint32_t>(max_pages, "pp_obs_tick");
            cfg_observe_report_ = bootstrapEnv("SMASH_OBSERVE_REPORT");
            if (logsink::refuseShared("SMASH_OBSERVE_REPORT", cfg_observe_report_))
                cfg_observe_report_ = nullptr;
            if (const char* e = std::getenv("SMASH_OBSERVE_INTERVAL")) {
                const int v = std::atoi(e);
                cfg_observe_interval_ = v < 0 ? 0 : v;
            }
            if (const char* e = std::getenv("SMASH_OBSERVE_REFERENCED")) cfg_obs_referenced_ = std::atoi(e) != 0;
        }
        if (const char* e = std::getenv("SMASH_EAGER_FILL")) cfg_eager_fill_ = std::atoi(e) != 0;
        if (const char* e = std::getenv("SMASH_EAGER_FILL_TAIL")) {
            const int v = std::atoi(e);
            cfg_eager_tail_ticks_ = static_cast<uint32_t>(v < 0 ? 0 : v > 60 ? 60 : v);
        }
        if (cfg_eager_fill_) fill_mark_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "pp_fill_mark");
        if (const char* e = std::getenv("SMASH_PEAK_GUARD")) cfg_peak_guard_ = std::atoi(e) != 0;
        page_tier_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "pp_page_tier");
        // Always allocate; sweeper short-circuits on the env knob anyway,
        // and unconditional init keeps pointer-null checks out of fault path.
        deferred_pending_ = bootstrapArray<std::atomic<bool>>(max_pages, "pp_deferred_pending");
        wait_pins_ = bootstrapArray<std::atomic<uint16_t>>(max_pages, "pp_wait_pins");  // futex-wait pins
        // Fresh-block holds (settleAllocPage); demand-zero. SMASH_ALLOC_SETTLE=0:
        // none, so neither refills nor the cached-slot scan settle anything.
        if (const char* e = std::getenv("SMASH_ALLOC_SETTLE"); !(e && e[0] == '0'))
            alloc_hold_ = bootstrapArray<std::atomic<uint8_t>>(max_pages, "pp_alloc_hold");
        ext_wp_ = bootstrapArray<uint8_t>(max_pages, "pp_ext_wp");  // demand-zero; external pages only
        if (const char* e = std::getenv("SMASH_EXT_UFFD")) cfg_ext_uffd_ = e[0] != '0';
        deferred_queue_tick_ = bootstrapArray<uint32_t>(max_pages, "pp_deferred_queue_tick");

        // Per-bucket recompression EMA table (kNumArenas × kNumClasses entries).
        bucket_rc_ema_x256_ = bootstrapArray<std::atomic<uint16_t>>(kBucketTableLen, "bucket_rc");
        bucket_rc_count_    = bootstrapArray<std::atomic<uint8_t>>(kBucketTableLen, "bucket_rc");
        bucket_refault_win_    = bootstrapArray<std::atomic<uint32_t>>(kBucketTableLen, "bucket_thrash");
        bucket_thrash_win_  = bootstrapArray<std::atomic<uint32_t>>(kBucketTableLen, "bucket_thrash");
        comp_age_           = bootstrapArray<Relaxed<uint8_t>>(max_pages, "pp_comp_age");
        be_cfg_ = retention::Config::fromEnv();
        if (be_cfg_.on) {
            be_win_ = bootstrapArray<Relaxed<uint8_t>>(max_pages, "pp_be_win");
            be_bucket_win_ = bootstrapArray<Relaxed<uint8_t>>(kBeSlots, "bucket_be");
            be_n_ = bootstrapArray<std::atomic<uint32_t>>(kBeSlots, "bucket_be");
            be_saved_kb_ = bootstrapArray<std::atomic<uint32_t>>(kBeSlots, "bucket_be");
            be_codec_us_ = bootstrapArray<std::atomic<uint32_t>>(kBeSlots, "bucket_be");
        }
        bucket_pub_ = bootstrapArray<BucketPub>(kBucketTableLen, "bucket_pub");

        // Chunk bitmap
        num_chunks_ = (max_pages + kChunkSize - 1) / kChunkSize;
        live_chunks_ = bootstrapArray<uint64_t>(num_chunks_, "live_chunks");

        // Pre-allocate per-worker state
        size_t max_comp = CompressEngine::maxCompressedSizeAny(kPageSize);
        // opaque = the SMASH_DEBUG_STATS item name of the context.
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
        for (int w = 0; w < kCompressorWorkers; ++w) {
            initWorkerState(workers_[w], max_comp, custom_mem);
        }
        max_comp_size_ = max_comp;
        zstd_custom_mem_ = custom_mem;

        // Pre-allocate fault handler slots with per-slot DCtx
        for (int i = 0; i < kFaultSlotCount; ++i) {
            fault_slots_[i].buf = BootstrapAlloc::instance().allocate(kPageSize, kPageSize, "fault_slot_buf");
            fault_slots_[i].dctx_mem = BootstrapAlloc::instance().allocate(
                ZSTD_estimateDCtxSize(), 64, "zstd_dctx_fault_slot");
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
    // kTotalBucketsPerArena (≈ 44), so 255 is a safe out-of-band marker.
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
        static const char* p = []() -> const char* {
            const char* v = getenv("SMASH_PROFILE_FILE");
            if (!v || !v[0]) return nullptr;
            // Saved by temp + rename: refuse a path another sink appends to.
            if (logsink::refuseShared("SMASH_PROFILE_FILE", v)) return nullptr;
            return v;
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
            for (int w = 0; w < kMaxCompressorWorkers; ++w) {
                workers_[w].sc_stats[i].deserialize(rec);
                workers_[w].sc_stats[i].persist_hint = rec.decision_hint;
            }
            // Carry budget efficiency across runs as a warm-start hint;
            // recomputeMarginalEfficiency overwrites it once the bucket has
            // fresh signal. Old v1 files store 0 here (= cold start).
            if (bucket_pub_ && i < kBucketTableLen) bucket_pub_[i].efficiency_x256 = rec.efficiency_x256;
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
        // across workers: highest sample count wins per bucket).
        SizeClassStats::Persist* mine = bootstrapArray<SizeClassStats::Persist>(total, "profile_persist");
        for (size_t i = 0; i < total; ++i) {
            int best = 0;
            for (int w = 1; w < kMaxCompressorWorkers; ++w) {
                if (workers_[w].sc_stats[i].count >
                    workers_[best].sc_stats[i].count) best = w;
            }
            workers_[best].sc_stats[i].serialize(&mine[i]);
            mine[i].efficiency_x256 = bucket_pub_ ? bucket_pub_[i].efficiency_x256.load() : 0;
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

    // ── SMASH_CGROUP: container memory-limit awareness ─────────────────────
    // cgroupInit() (start(), compressor not yet running) locates the cgroup
    // v2 chain and decides whether the process is capped; cgroupTick() samples
    // it once per tick (raw syscalls, stack buffers — see cgroup_monitor.h)
    // and publishes cg_dec_, which phase 2 reads. No-op when not capped.
    cgroup::Monitor cg_mon_;
    bool cg_active_ = false;
    cgroup::Sample cg_last_{};
    cgroup::Decision cg_dec_{};
    cgroup::Pressure cg_level_ = cgroup::Pressure::kNone;
    uint32_t cg_hold_ = 0;
    std::atomic<uint64_t> cg_skipped_nonresident_{0};
    std::atomic<uint64_t> cg_pressure_ticks_{0};
    std::atomic<uint64_t> cg_warm_pages_{0};
    std::atomic<uint64_t> cg_swapin_pages_{0};
    // Per-worker mincore cache: residency of one kResChunk-page window.
    static constexpr size_t kResChunk = 64;
    size_t res_base_[kMaxCompressorWorkers]{};
    uint64_t res_tick_[kMaxCompressorWorkers]{};
    unsigned char res_vec_[kMaxCompressorWorkers][kResChunk]{};

    void cgroupInit() {
        cg_active_ = false;
        if (cfg_cgroup_ == 0) return;
        cg_active_ = cg_mon_.init(cfg_cgroup_root_);
        if (cfg_cgroup_ == 1 || debug_enabled_) {
            cgroup::Sample s = cg_active_ ? cg_mon_.sample() : cgroup::Sample{};
            char b[kPathMaxLog];
            int n = smash::safe_snprintf(b, sizeof(b),
                "[smash] cgroup: %s dir=%s limit=%lld current=%lld depth=%d\n",
                cg_active_ ? "capped, pressure policy on" : "no memory limit found, policy off",
                cg_mon_.leafDir(), (long long)s.limit, (long long)s.current,
                s.binding_depth);
            if (n > 0) (void)!write(2, b, (size_t)n);
        }
    }
    static constexpr size_t kPathMaxLog = cgroup::kPathMax + 128;

    void cgroupTick() {
        if (!cg_active_) return;
        cg_last_ = cg_mon_.sample();
        const uint32_t base = ROIConfig::instance().cold_ticks_floor;
        cgroup::Decision d = cgroup::decide(cg_last_, cg_params_, cg_level_, &cg_hold_,
                                            base, kCgroupMinTicks);
        if (!cfg_cgroup_warm_) d.keep_warm = d.warm_between_ticks = false;
        if (!cfg_cgroup_early_) d.cold_floor = 0;
        cg_level_ = d.level;
        cg_dec_ = d;
        if (d.level != cgroup::Pressure::kNone)
            cg_pressure_ticks_.fetch_add(1, std::memory_order_relaxed);
        // Keep the blob store out of the kernel's reclaim (see
        // CompressStore::keepWarm for why a blob page is the worst page to
        // evict under zswap). Once per tick, resident pages only.
        if (d.keep_warm && cfg_cgroup_warm_ && store_) {
            // Spare room above the warm threshold may be spent reading back
            // store pages the kernel swapped out earlier (half of it, so
            // the read-back itself cannot push the cgroup into pressure).
            size_t budget = 0;
            if (cfg_cgroup_swapin_ && d.level == cgroup::Pressure::kNone) {
                const int64_t warm_at = cg_last_.limit / 100 *
                                        static_cast<int64_t>(cg_params_.warm_pct);
                const int64_t spare = cg_last_.headroom - warm_at / 2;
                if (spare > 0) budget = static_cast<size_t>(spare / 2) / kPageSize;
            }
            size_t issued = 0;
            cg_warm_pages_.fetch_add(store_->keepWarm(budget, &issued),
                                     std::memory_order_relaxed);
            cg_swapin_pages_.fetch_add(issued, std::memory_order_relaxed);
        }
    }

    // Cold count presented to the ROI gates (shouldCompress / selectProfile
    // compare it against the configured cold-tick floor). Under a cgroup
    // pressure floor the page has been idle long enough relative to the
    // LOWERED floor, so scale it as if the configured floor had elapsed.
    uint8_t roiColdCount(size_t page_idx) const {
        const uint32_t cc = cold_count_[page_idx];
        const uint32_t pf = cg_dec_.cold_floor;
        const uint32_t base = ROIConfig::instance().cold_ticks_floor;
        if (pf == 0 || pf >= base || cc < pf) return static_cast<uint8_t>(cc);
        const uint32_t scaled = cc * base / pf;
        return static_cast<uint8_t>(scaled > 255 ? 255 : scaled);
    }

    // mincore() residency of page i, cached per worker over a kResChunk-page
    // window of the contiguous arena (one syscall per window per tick).
    // Non-contiguous (external) pages are queried one by one. A failed
    // mincore reports "resident" so the policy can only ever skip pages the
    // kernel positively said are not in RAM.
    bool pageResident(size_t i, int worker_id) {
#if defined(__linux__)
        const size_t contig = vm_->contigPages();
        if (i >= contig) {
            unsigned char v = 1;
            void* a = vm_->pageAddress(i);
            if (!a || mincore(a, kPageSize, &v) != 0) return true;
            return (v & 1) != 0;
        }
        const size_t base = i - (i % kResChunk);
        if (res_tick_[worker_id] != tick_counter_ || res_base_[worker_id] != base) {
            size_t n = contig - base < kResChunk ? contig - base : kResChunk;
            if (mincore(vm_->pageAddress(base), n * kPageSize, res_vec_[worker_id]) != 0) {
                for (size_t k = 0; k < kResChunk; ++k) res_vec_[worker_id][k] = 1;
            }
            res_base_[worker_id] = base;
            res_tick_[worker_id] = tick_counter_;
        }
        return (res_vec_[worker_id][i - base] & 1) != 0;
#else
        (void)i; (void)worker_id;
        return true;
#endif
    }

    // Env-var cache: read once at init time, stored as member variables.
    // Avoids function-local statics with getenv() that could first-init
    // inside the signal handler on the compressor thread → crash.
    bool cfg_safe_memcpy_ = false;
    bool cfg_snapshot_verify_ = false;
    bool cfg_no_monitor_ = false;
    int cfg_phase3_skip_thresh_ = 20;
    int cfg_defer_phases_ms_ = 0;
    long cfg_vma_margin_ = 8192;   // SMASH_VMA_MARGIN; see VMA-cap guard in tick()
    bool cfg_spill_ = false;       // SMASH_SPILL: file-back very-cold blobs
    bool cfg_spill_pageout_ = false; // SMASH_SPILL_PAGEOUT: MADV_PAGEOUT accelerant
    long cfg_spill_max_mb_ = 1024; // SMASH_SPILL_MAX_MB: spill file size cap (default 1 GiB)
    const char* cfg_spill_dir_ = nullptr;  // SMASH_SPILL_DIR (else /var/tmp, cwd)
    int cfg_cgroup_ = -1;          // SMASH_CGROUP: -1 auto (on when capped), 0 off, 1 on + log
    const char* cfg_cgroup_root_ = nullptr;  // SMASH_CGROUP_ROOT: own cgroup dir (tests)
    bool cfg_cgroup_early_ = false;          // SMASH_CGROUP_EARLY=1 opts in (hurt redis)
    bool cfg_cgroup_spill_ = false;          // SMASH_CGROUP_SPILL=1: spill new blobs when critical
    bool cfg_cgroup_warm_ = true;            // SMASH_CGROUP_WARM=0 ablates store keep-warm
    bool cfg_cgroup_swapin_ = true;          // SMASH_CGROUP_SWAPIN=0 ablates store read-back
    uint32_t cfg_cgroup_warm_ms_ = 0;        // SMASH_CGROUP_WARM_MS=N: also keep warm every N ms between ticks
    uint64_t cg_warm_last_ns_ = 0;
    cgroup::PolicyParams cg_params_{};       // SMASH_CGROUP_HEADROOM_PCT / _PSI_PCT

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
        v = std::getenv("SMASH_VMA_MARGIN");
        cfg_vma_margin_ = v ? std::atol(v) : 8192L;
        v = std::getenv("SMASH_SPILL");
        cfg_spill_ = v && v[0] == '1';
        v = std::getenv("SMASH_SPILL_PAGEOUT");
        cfg_spill_pageout_ = v && v[0] == '1';
        v = std::getenv("SMASH_SPILL_MAX_MB");
        cfg_spill_max_mb_ = v ? std::atol(v) : 1024L;
        cfg_spill_dir_ = bootstrapEnv("SMASH_SPILL_DIR");  // may be null
        readSafetyConfig();
        v = std::getenv("SMASH_CGROUP");
        cfg_cgroup_ = !v ? -1 : (v[0] == '0' ? 0 : 1);
        cfg_cgroup_root_ = bootstrapEnv("SMASH_CGROUP_ROOT");  // may be null
        v = std::getenv("SMASH_CGROUP_SKIP_SWAPPED");   // 0 / 1 (pressure) / 2 (always)
        if (v && v[0] >= '0' && v[0] <= '2') cg_params_.skip_swapped = static_cast<uint8_t>(v[0] - '0');
        v = std::getenv("SMASH_CGROUP_EARLY");
        cfg_cgroup_early_ = v && v[0] == '1';
        v = std::getenv("SMASH_CGROUP_SPILL");
        cfg_cgroup_spill_ = v && v[0] == '1';
        v = std::getenv("SMASH_CGROUP_WARM");
        cfg_cgroup_warm_ = !(v && v[0] == '0');
        v = std::getenv("SMASH_CGROUP_SWAPIN");
        cfg_cgroup_swapin_ = !(v && v[0] == '0');
        v = std::getenv("SMASH_CGROUP_WARM_MS");
        // Default 20 ms (only acts under cgroup pressure); SMASH_CGROUP_WARM_MS=0 turns it off.
        cfg_cgroup_warm_ms_ = v ? static_cast<uint32_t>(std::atoi(v) > 0 ? std::atoi(v) : 0) : 20;
        v = std::getenv("SMASH_CGROUP_HEADROOM_PCT");
        if (v && std::atoi(v) > 0 && std::atoi(v) < 100) {
            cg_params_.elevated_pct = static_cast<uint32_t>(std::atoi(v));
            cg_params_.critical_pct = cg_params_.elevated_pct * 3 / 10;
        }
        v = std::getenv("SMASH_CGROUP_PSI_PCT");
        if (v && std::atoi(v) > 0) cg_params_.psi_critical_x100 = static_cast<uint32_t>(std::atoi(v)) * 100;
        // Touch remaining statics to force their initialization:
        (void)std::getenv("SMASH_PROTECT_CHUNK_PAGES");
        (void)std::getenv("SMASH_P2_CHUNK");
        (void)std::getenv("SMASH_SOFTDIRTY");
        (void)std::getenv("SMASH_IDLE_READ_TRACK");
        (void)std::getenv("SMASH_CPU_PRESSURE_CAP");
    }

    void start() {
        if (observe_) {
            const char msg[] = "[smash observe] dry-run mode: pages are snapshotted and "
                               "compressed, blobs discarded; nothing is reclaimed\n";
            (void)!write(2, msg, sizeof(msg) - 1);
        }
        uffdInit();
        // Go runtime mappings were tracked on the expectation of REMOVE
        // events (external_track.h trackCaller), which did not materialize:
        // their raw discards would go unseen. Untrack every external page
        // (restoring none: nothing was compressed yet) and track no more of
        // them.
        if (vm::g_go_tracked.load(std::memory_order_acquire) && !ext_remove_) {
            vm::g_go_unsafe.store(true, std::memory_order_release);
            (void)detachAllExternal();
        }
        // Auto-enabled external tracking stays on if uffd init failed after
        // the probe succeeded (pages may already be tracked; the classic path
        // handles them as with SMASH_TRACK_EXTERNAL=1); record why.
        if (!uffd_mode_ && vm::g_te_why.load(std::memory_order_acquire) == vm::kTeAutoUffd)
            vm::g_te_why.store(vm::kTeAutoUffdFailed, std::memory_order_release);
        if (cfg_start_disabled_ && !ks_disabled_.load(std::memory_order_relaxed)) {
            setReason(safety::kReasonStartup, nullptr);
            ks_disabled_.store(true, std::memory_order_release);
            ks_inert_.store(!g_any_page_compressed.load(std::memory_order_relaxed),
                            std::memory_order_release);
            ks_disable_ns_ = pstats::monoNs();
        }
        claimKillSwitchSignals();
        cgroupInit();
#ifdef __linux__
        idledProbeEarly();  // before main, so before any sandbox (see tick)
#endif
        running_.store(true, std::memory_order_release);
        start_steady_time_ = std::chrono::steady_clock::now();

        // P3: load persisted bucket stats before any tick fires.
        loadProfileFile();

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

        // SMASH_REPORT: registered before the stop() handler so that, atexit
        // being LIFO, the report runs after the compressor threads are
        // joined. Registered once: a fork child inherits the registration.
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
        // Use a small stack (128 KiB) since helpers only run compressTick
        // which uses BootstrapAlloc-backed buffers, not stack allocations.
        pthread_attr_t helper_attr;
        pthread_attr_init(&helper_attr);
        pthread_attr_setstacksize(&helper_attr, 128 * 1024);

        for (int w = 0; w < kMaxCompressorWorkers; ++w) ensureWorkerState(w);
        // No helper or coordinator is alive here. Clear the dispatch words so
        // a restarted compressor never inherits kHelperExited acks from a
        // previous stop() (resetForFork does the same for a fork child).
        work_gen_.store(0, std::memory_order_relaxed);
        for (int i = 0; i < kMaxHelpers; ++i)
            helper_done_gen_[i].store(0, std::memory_order_relaxed);
        int created = 0;
        for (int i = 0; i < kMaxHelpers; ++i) {
            auto* ha = static_cast<HelperArg*>(
                BootstrapAlloc::instance().allocate(sizeof(HelperArg), alignof(HelperArg), "helper_arg"));
            ha->self = this;
            ha->id = i;
            // Under thread/memory exhaustion pthread_create returns EAGAIN.
            // Record only the helpers that actually exist: helpers_created_
            // drives both the adaptive worker cap and stop()'s joins, and
            // joining a never-created pthread_t{} is undefined behavior.
            bool fail = false;
#ifdef SMASH_TEST_HOOKS
            fail = s_test_fail_helper_create_.load(std::memory_order_relaxed);
#endif
            if (fail || pthread_create(&helper_threads_[i], &helper_attr, helperEntry, ha) != 0)
                break;
            ++created;
        }
        helpers_created_ = created;
        // The first tick dispatches before adaptWorkerCount() clamps the
        // worker count to the helpers that exist. If a helper pthread_create
        // failed, an unclamped active_workers_ made that first dispatch(1)
        // wait forever for an ack from a helper that was never created.
        if (active_workers_ > created + 1) active_workers_ = created + 1;

        // Start coordinator thread (same small stack). Without it nothing
        // ever ticks: roll back running_ so the helpers (which loop on it)
        // exit, stop() early-returns instead of joining a never-created
        // handle, and the library degrades to a plain allocator instead of
        // crashing at shutdown.
        if (pthread_create(&coord_thread_, &helper_attr, coordEntry, this) != 0) {
            running_.store(false, std::memory_order_release);
            work_waker_.notifyAll();
            char buf[128];
            int n = smash::safe_snprintf(buf, sizeof(buf),
                "[smash WARN] pthread_create(coordinator) failed; "
                "compression disabled\n");
            if (n > 0) (void)!write(2, buf, (size_t)n);
        }
        pthread_attr_destroy(&helper_attr);
    }

    static inline CompressorThread* s_stats_instance_ = nullptr;
    static inline CompressorThread* s_stop_instance_ = nullptr;
    // SMASH_DEBUG=1, read in start(). Per instance (was a static): a test that
    // runs a second CompressorThread beside the process singleton must not
    // rewrite a field the singleton's coordinator is reading.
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

    static void sigusr1Handler(int) {
        auto* self = s_stats_instance_;
        if (!self || !self->states_ || !self->vm_) return;
        size_t empty = 0, active = 0, monitor = 0, compressing = 0,
               compressed = 0, shadow = 0, total = self->vm_->committedPages();
        size_t raw_bump = self->vm_->rawNextPage();
        for (size_t i = 0; i < total; ++i) {
            switch (self->states_->get(i)) {
            case PageState::EMPTY: ++empty; break;
            case PageState::ACTIVE: ++active; break;
            case PageState::ACTIVE_MONITORING: ++monitor; break;
            case PageState::COMPRESSING: ++compressing; break;
            case PageState::COMPRESSED: ++compressed; break;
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
        char buf[800];
        int n = smash::safe_snprintf(buf, sizeof(buf),
            "[smash stats] [%s] pid=%d committed=%zu  active=%zu  monitor=%zu"
            "  compressing=%zu  compressed=%zu  shadow=%zu  empty=%zu"
            "  tier_up=%llu/%llu  spilled=%zu  zero=%llu  bump=%zu"
            "  reheat=%llu  cold_floor=%u  slo_x256=%u  fault_rate=%llu"
            "  fault_p99_us=%llu  faults=%llu  decomp_fail=%llu  disabled=%d"
            "  inert=%d  trips=%llu  refault_thrash=%llu/%llu"
            "  cg=%d/%lld/%llu/%llu/%llu/%llu  retention_w=%u/%llu\n",
            ts, (int)getpid(), total, active, monitor, compressing, compressed,
            shadow, empty,
            (unsigned long long)tier_success,
            (unsigned long long)tier_attempts,
            spilled,
            (unsigned long long)self->zero_pages_.load(std::memory_order_relaxed),
            raw_bump,
            (unsigned long long)g_reheat_events.load(std::memory_order_relaxed),
            self->effectiveColdFloor(ROIConfig::instance().cold_ticks_floor),
            self->health_.multX256(),
            (unsigned long long)self->h_last_rate_.load(std::memory_order_relaxed),
            (unsigned long long)self->h_last_p99_.load(std::memory_order_relaxed),
            (unsigned long long)self->h_faults_.load(std::memory_order_relaxed),
            (unsigned long long)self->h_decomp_fail_.load(std::memory_order_relaxed),
            self->ks_disabled_.load(std::memory_order_relaxed) ? 1 : 0,
            self->ks_inert_.load(std::memory_order_relaxed) ? 1 : 0,
            (unsigned long long)self->ks_trips_.load(std::memory_order_relaxed),
            // Refaults classified thrash / all decompress refaults.
            (unsigned long long)self->refaults_thrash_.load(std::memory_order_relaxed),
            (unsigned long long)(self->refaults_thrash_.load(std::memory_order_relaxed) +
                                 self->refaults_benign_.load(std::memory_order_relaxed)),
            // cgroup policy: level / headroom MiB / pressure ticks / skipped
            // non-resident pages / store pages kept warm / store pages read
            // back from swap (level -1 = inactive).
            self->cg_active_ ? static_cast<int>(self->cg_level_) : -1,
            (long long)(self->cg_last_.headroom >> 20),
            (unsigned long long)self->cg_pressure_ticks_.load(std::memory_order_relaxed),
            (unsigned long long)self->cg_skipped_nonresident_.load(std::memory_order_relaxed),
            (unsigned long long)self->cg_warm_pages_.load(std::memory_order_relaxed),
            (unsigned long long)self->cg_swapin_pages_.load(std::memory_order_relaxed),
            // SMASH_RETENTION=breakeven: mean break-even window, ticks (0 = off).
            self->be_win_mean_x16_.load(std::memory_order_relaxed) / 16,
            (unsigned long long)self->be_stamped_.load(std::memory_order_relaxed));
        // Cast to void to silence -Wunused-result on glibc (write is
        // marked __wur there). We're inside a signal handler — there's
        // no useful recovery if write() short-returns.
        if (n > 0) (void)!write(2, buf, (size_t)n);
#ifdef __linux__
        // Futex-waiter scan (#147): scans run, mean cost, pages it pins now.
        n = smash::safe_snprintf(buf, sizeof(buf), "[smash stats] waitscan scans=%llu avg_us=%llu pins=%d\n",
                                 (unsigned long long)self->scans_,
                                 (unsigned long long)(self->scans_ ? self->scan_ns_total_ / self->scans_ / 1000 : 0),
                                 self->scan_pin_n_);
        if (n > 0) (void)!write(2, buf, (size_t)n);
        if (self->uffd_mode_) {
            // uffd reclaim: MOVEs out ok / refused, UFFDIO_COPY failures,
            // shadow-mismatch MOVE-backs that failed and how many of those
            // were restored by a fallback (UFFDIO_COPY, /proc/self/mem).
            n = smash::safe_snprintf(buf, sizeof(buf),
                                     "[smash stats] uffd move_ok=%llu move_fail=%llu copy_fail=%llu "
                                     "moveback_fail=%llu restore_fallback=%llu\n",
                                     (unsigned long long)self->uffd_move_ok_.load(std::memory_order_relaxed),
                                     (unsigned long long)self->uffd_move_fail_.load(std::memory_order_relaxed),
                                     (unsigned long long)self->uffd_copy_fail_.load(std::memory_order_relaxed),
                                     (unsigned long long)self->uffd_moveback_fail_.load(std::memory_order_relaxed),
                                     (unsigned long long)self->uffd_restore_fallback_.load(std::memory_order_relaxed));
            if (n > 0) (void)!write(2, buf, (size_t)n);
            // Discards smash did not interpose (UFFD_EVENT_REMOVE): events,
            // pages flagged, compressed pages zeroed instead of restored,
            // settles skipped (page busy), frames dropped after a MOVE,
            // zap-pending flags cleared on an empty PTE, custody refused.
            n = smash::safe_snprintf(buf, sizeof(buf),
                                     "[smash stats] remove_events %s events=%llu pages=%llu zeroed=%llu deferred=%llu "
                                     "reclaim_drop=%llu cleared=%llu refused=%llu\n",
                                     self->ext_remove_ ? "on" : "off",
                                     (unsigned long long)self->rm_events_.load(std::memory_order_relaxed),
                                     (unsigned long long)self->rm_pages_.load(std::memory_order_relaxed),
                                     (unsigned long long)self->rm_zeroed_.load(std::memory_order_relaxed),
                                     (unsigned long long)self->rm_deferred_.load(std::memory_order_relaxed),
                                     (unsigned long long)self->rm_reclaim_drop_.load(std::memory_order_relaxed),
                                     (unsigned long long)self->rm_cleared_.load(std::memory_order_relaxed),
                                     (unsigned long long)self->rm_refused_.load(std::memory_order_relaxed));
            if (n > 0) (void)!write(2, buf, (size_t)n);
            // Raw mremaps of registered ranges (UFFD_EVENT_REMAP): events,
            // pages re-keyed, pages of a replaced mapping dropped.
            n = smash::safe_snprintf(buf, sizeof(buf),
                                     "[smash stats] remap_events %s events=%llu pages=%llu unmaps=%llu stale=%llu stale_busy=%llu snap_skips=%llu\n",
                                     self->ext_twin_ ? "on" : "off",
                                     (unsigned long long)self->rm_remaps_.load(std::memory_order_relaxed),
                                     (unsigned long long)self->rm_remap_pages_.load(std::memory_order_relaxed),
                                     (unsigned long long)self->rm_unmaps_.load(std::memory_order_relaxed),
                                     (unsigned long long)self->rm_remap_stale_.load(std::memory_order_relaxed),
                                     (unsigned long long)self->rm_stale_busy_.load(std::memory_order_relaxed),
                                     (unsigned long long)self->snap_skips_.load(std::memory_order_relaxed));
            if (n > 0) (void)!write(2, buf, (size_t)n);
            // Twin-scratch drops (dropTwin): drops, time in them, failed
            // re-registers, REMOVE events they generated, and EAGAINs on
            // ext_uffd_ ioctls (an unread event of any kind).
            n = smash::safe_snprintf(buf, sizeof(buf),
                                     "[smash stats] twin_drops unreg=%s drops=%llu drop_us=%llu reg_fail=%llu "
                                     "twin_events=%llu ext_eagain=%llu\n",
                                     self->twin_unreg_ ? "on" : "off",
                                     (unsigned long long)self->twin_drops_.load(std::memory_order_relaxed),
                                     (unsigned long long)(self->twin_drop_ns_.load(std::memory_order_relaxed) / 1000),
                                     (unsigned long long)self->twin_reg_fail_.load(std::memory_order_relaxed),
                                     (unsigned long long)self->rm_twin_events_.load(std::memory_order_relaxed),
                                     (unsigned long long)self->ext_eagain_.load(std::memory_order_relaxed));
            if (n > 0) (void)!write(2, buf, (size_t)n);
        }
#endif
        {
            // External (SMASH_TRACK_EXTERNAL) pages: live tracked pages,
            // how many are compressed now, slot high-water.
            const size_t contig = self->vm_->contigPages();
            size_t ext_c = 0;
            for (size_t i = contig; i < total; ++i)
                if (self->states_->get(i) == PageState::COMPRESSED) ++ext_c;
            // uffd = tracked pages reclaimed through userfaultfd (no VMA
            // splits); busy = runs another uffd owns (never compressed);
            // vmas = /proc/self/maps lines now.
            n = smash::safe_snprintf(buf, sizeof(buf),
                "[smash stats] external %s live=%zu cpages=%zu slots_hw=%zu uffd=%zu busy=%llu "
                "regfail=%llu unshare=%llu vmas=%ld\n",
                vm::teReason(),
                self->vm_->externalLivePages(), ext_c,
                total > contig ? total - contig : size_t{0},
                self->ext_uffd_pages_.load(std::memory_order_relaxed),
                (unsigned long long)self->ext_reg_busy_.load(std::memory_order_relaxed),
                (unsigned long long)self->ext_reg_fail_.load(std::memory_order_relaxed),
                (unsigned long long)self->uffd_unshare_.load(std::memory_order_relaxed),
                readVmaCount());
            if (n > 0) (void)!write(2, buf, (size_t)n);
        }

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
                // Find worker with most samples
                int best_w = 0;
                for (int w = 1; w < kMaxCompressorWorkers; ++w) {
                    if (self->workers_[w].sc_stats[idx].count >
                        self->workers_[best_w].sc_stats[idx].count) {
                        best_w = w;
                    }
                }
                const auto& s = self->workers_[best_w].sc_stats[idx];
                if (s.count == 0) continue;  // skip empty buckets

                // Sum compress/decompress across all workers
                uint32_t cc = 0, dc = 0;
                for (int w = 0; w < kMaxCompressorWorkers; ++w) {
                    cc += self->workers_[w].sc_stats[idx].compress_count
                              .load(std::memory_order_relaxed);
                    dc += self->workers_[w].sc_stats[idx].decompress_count
                              .load(std::memory_order_relaxed);
                }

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
    void drainAllForShutdown() {
        if (!vm_ || !states_ || !locks_ || !engine_ || !store_) return;
        size_t committed = vm_->committedPages();
        for (size_t i = 0; i < committed; ++i) {
            // Nothing to do for these (the locked re-check below would find
            // the same); skip them without the fork gate's cost.
            const PageState st0 = states_->get(i);
            if (st0 == PageState::ACTIVE || st0 == PageState::EMPTY) continue;
            // The exiting thread restores pages: not across a fork().
            ForkGateScope gate(this);
            // tryLock to skip pages held by an in-flight tick we just
            // told to stop; the coordinator will exit and we'll re-walk
            // those after the join.
            if (!locks_->tryLock(i)) continue;
            if (zapPendingLocked(i)) { locks_->unlock(i); continue; }  // discarded: zero
            PageState st = states_->get(i);
            void* page_addr = vm_->pageAddress(i);
            if (st == PageState::COMPRESSED_SHADOW && uffdPage(i)) {
                // uffd shadow: the frame is still mapped (writes are only
                // tracked by async WP, not blocked), so the live bytes may be
                // NEWER than the blob. Just drop the blob. Restoring here hit
                // UFFDIO_COPY EEXIST on the mapped page every shutdown.
                if (deferred_pending_)
                    deferred_pending_[i].store(false, std::memory_order_release);
                releaseBlob(i);
                compressed_[i] = {};
                if (shadow_tick_) shadow_tick_[i] = 0;
                if (page_tier_) page_tier_[i] = kTierNone;
                states_->set(i, PageState::ACTIVE);
            } else if (st == PageState::COMPRESSED ||
                st == PageState::COMPRESSED_SHADOW) {
                CompressAlgo algo = compressed_[i].algorithm();
                uint8_t sc = lookupSizeClass(i);
                int slot = -1;
                while ((slot = acquireFaultSlot()) < 0) {
#if defined(__x86_64__)
                    __builtin_ia32_pause();
#elif defined(__aarch64__)
                    asm volatile("yield");
#endif
                }
                engine_->decompressWithDCtx(
                    slotDCtx(slot),
                    compressed_[i].data, fault_slots_[slot].buf,
                    compressed_[i].compressedSize(), kPageSize, algo, sc);
                bool restored = restorePageContents(page_addr, fault_slots_[slot].buf, i) ||
                                restoreWholeVma(i, fault_slots_[slot].buf);
                releaseFaultSlot(slot);
                // On failure (VMA cap) the page stays COMPRESSED with its
                // blob, still served by the fault handler.
                if (restored) {
                    if (deferred_pending_)
                        deferred_pending_[i].store(false, std::memory_order_release);
                    releaseBlob(i);
                    compressed_[i] = {};
                    if (page_tier_) page_tier_[i] = kTierNone;
                    states_->set(i, PageState::ACTIVE);
                }
            } else if (st == PageState::ACTIVE_MONITORING) {
                if (makeResidentPageWritable(i, page_addr))
                    states_->set(i, PageState::ACTIVE);
            }
            locks_->unlock(i);
        }
    }


    // ── SMASH_PRESSURE_LOG: time/space accounting (util/pressure_stats.h) ──
    // Measurement only. One "tick" line per compressor tick (deltas since the
    // previous line) plus "hist" lines at exit. Read by
    // scripts/pressure_report.py.
    struct PressureState {
        int fd = -1;
        bool dumped = false;
        const char* path = nullptr;  // bootstrap copy of SMASH_PRESSURE_LOG
        uint64_t coord_cpu_ns = 0;  // coordinator CPU across tick()
        uint64_t last_ns = 0, last_proc_cpu_ns = 0, last_entries = 0;
        uint64_t last_exits[pstats::kNumExits] = {};
        uint64_t last_fault_ns = 0, last_decomp_ns = 0;
        uint64_t last_phase_cpu = 0, last_phase_wall = 0;
        uint64_t last_helper_cpu = 0, last_coord_cpu = 0;
        uint64_t last_psi_some = 0, last_psi_full = 0;
        uint32_t samples = 0;
    } pressure_;

    // Every kOccEvery samples: resident small-object pages by slot occupancy
    // (deciles of live bytes / page) split hot (cold streak below the
    // cooling-close telemetry threshold) vs cold, plus the free bytes sitting
    // on hot pages — the memory a Mesh-style merge or hot-hole reuse could
    // recover (cold pages' holes compress away). Approximate: span bitmaps are
    // read without the slab lock, and objects parked in thread caches count
    // as live. Spans under a per-page cap (capped bits read as allocated) are
    // skipped.
    static constexpr uint32_t kOccEvery = 5;
    void pressureOccupancy(uint64_t t_ms) {
        if (!page_map_) return;
        const size_t committed = vm_->committedPages();
        const int hot_ticks = coolingCloseDefaultTicks();
        uint64_t hot[10] = {}, cold[10] = {};
        uint64_t hot_free_kb = 0, hot_sparse = 0, skipped = 0;
        // Resident pages by object size (where does uncompressed RSS live?).
        constexpr int kCls = 48;
        uint32_t cls_sz[kCls] = {}; uint64_t cls_pg[kCls] = {}, cls_live[kCls] = {};
        uint64_t no_span = 0, large_pg = 0, at_floor = 0, failed = 0, rc_pos = 0, rc_sum = 0;
        const uint32_t floor_now = effectiveColdFloor(ROIConfig::instance().cold_ticks_floor);
        auto clsIdx = [&](uint32_t sz) {
            for (int k = 0; k < kCls; ++k) {
                if (cls_sz[k] == sz) return k;
                if (cls_sz[k] == 0) { cls_sz[k] = sz; return k; }
            }
            return kCls - 1;
        };
        uint64_t cls_cpg[kCls] = {}, cls_rc[kCls] = {};
        for (size_t i = 0; i < committed; ++i) {
            PageState st = states_->get(i);
            if (st != PageState::ACTIVE && st != PageState::ACTIVE_MONITORING) {
                // Compressed pages and every page's refault count, by class.
                if (st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW) {
                    void* cpa = vm_->pageAddress(i);
                    Span* csp = cpa ? page_map_->get(reinterpret_cast<uintptr_t>(cpa)) : nullptr;
                    if (csp && !csp->is_large && csp->object_size) {
                        const int ck = clsIdx(csp->object_size);
                        ++cls_cpg[ck];
                        if (recompress_count_) cls_rc[ck] += recompress_count_[i];
                    }
                }
                continue;
            }
            void* pa = vm_->pageAddress(i);
            if (!pa) continue;
            Span* span = page_map_->get(reinterpret_cast<uintptr_t>(pa));
            if (!span) { ++no_span; continue; }
            if (span->is_large || span->object_size == 0 || !span->bitmap) { ++large_pg; continue; }
            const int ck = clsIdx(span->object_size);
            ++cls_pg[ck];
            if (recompress_count_) cls_rc[ck] += recompress_count_[i];
            if (span->current_cap_per_page != 0) { ++skipped; continue; }
            const size_t obj = span->object_size;
            const size_t page_off = reinterpret_cast<uintptr_t>(pa) -
                                    reinterpret_cast<uintptr_t>(span->base);
            const size_t page_end = page_off + kPageSize;
            size_t live = 0;
            for (size_t slot = page_off / obj; slot < span->object_count; ++slot) {
                const size_t a = slot * obj;
                if (a >= page_end) break;
                if (span->bitmap[slot / 64] & (1ULL << (slot % 64))) continue;  // free
                const size_t lo = a > page_off ? a : page_off;
                const size_t hi = a + obj < page_end ? a + obj : page_end;
                live += hi - lo;
            }
            cls_live[ck] += live;
            if (cold_count_[i] >= floor_now) ++at_floor;
            if (compress_fail_count_ && compress_fail_count_[i]) ++failed;
            if (recompress_count_ && recompress_count_[i]) { ++rc_pos; rc_sum += recompress_count_[i]; }
            int d = static_cast<int>(live * 10 / kPageSize);
            if (d > 9) d = 9;
            const bool is_hot = cold_count_[i] < hot_ticks;
            if (is_hot) {
                ++hot[d];
                hot_free_kb += (kPageSize - live) / 1024;
                if (live * 2 < kPageSize) ++hot_sparse;
            } else {
                ++cold[d];
            }
        }
        char buf[512];
        int n = smash::safe_snprintf(buf, sizeof(buf),
            "occ pid=%d t_ms=%llu hot=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu"
            " cold=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu"
            " hot_sparse=%llu hot_free_kb=%llu capped_skipped=%llu\n",
            (int)getpid(), (unsigned long long)t_ms,
            (unsigned long long)hot[0], (unsigned long long)hot[1], (unsigned long long)hot[2],
            (unsigned long long)hot[3], (unsigned long long)hot[4], (unsigned long long)hot[5],
            (unsigned long long)hot[6], (unsigned long long)hot[7], (unsigned long long)hot[8],
            (unsigned long long)hot[9],
            (unsigned long long)cold[0], (unsigned long long)cold[1], (unsigned long long)cold[2],
            (unsigned long long)cold[3], (unsigned long long)cold[4], (unsigned long long)cold[5],
            (unsigned long long)cold[6], (unsigned long long)cold[7], (unsigned long long)cold[8],
            (unsigned long long)cold[9],
            (unsigned long long)hot_sparse, (unsigned long long)hot_free_kb,
            (unsigned long long)skipped);
        if (n > 0) (void)!write(pressure_.fd, buf, (size_t)n);
        // cls line: size:resident_pages:live_kb for classes with >= 64 pages.
        char cb[2048];
        int m = smash::safe_snprintf(cb, sizeof(cb),
                                     "cls pid=%d t_ms=%llu mv_ok=%llu mv_fail=%llu floor=%u at_floor=%llu failed=%llu rc_pos=%llu rc_sum=%llu no_span=%llu large=%llu",
                                     (int)getpid(), (unsigned long long)t_ms,
                                     (unsigned long long)uffd_move_ok_.load(std::memory_order_relaxed),
                                     (unsigned long long)uffd_move_fail_.load(std::memory_order_relaxed), floor_now,
                                     (unsigned long long)at_floor, (unsigned long long)failed,
                                     (unsigned long long)rc_pos, (unsigned long long)rc_sum,
                                     (unsigned long long)no_span, (unsigned long long)large_pg);
        for (int k = 0; k < kCls && cls_sz[k] && m > 0 && m < (int)sizeof(cb) - 48; ++k) {
            if (cls_pg[k] + cls_cpg[k] < 64) continue;
            // size:resident_pages:live_kb:compressed_pages:refault_count_sum
            m += smash::safe_snprintf(cb + m, sizeof(cb) - m, " %u:%llu:%llu:%llu:%llu", cls_sz[k],
                                      (unsigned long long)cls_pg[k],
                                      (unsigned long long)(cls_live[k] / 1024),
                                      (unsigned long long)cls_cpg[k], (unsigned long long)cls_rc[k]);
        }
        if (m > 0 && m < (int)sizeof(cb) - 1) { cb[m++] = '\n'; (void)!write(pressure_.fd, cb, (size_t)m); }
    }

    // Append sink (util/log_sink.h): O_APPEND, one write(2) per pid-tagged
    // line, "%p" expands to the pid. Failures are reported on stderr, not
    // swallowed: the log was once silently empty under LD_PRELOAD because
    // the stamp mmap below went through libsmash's own mmap interposer,
    // which returns MAP_FAILED without a syscall while the heap is being
    // constructed (real mmap not yet resolved) -- see rawMmap.
    void pressureInit(size_t num_pages) {
        const char* path = bootstrapEnv("SMASH_PRESSURE_LOG");
        if (!path) return;
        pressure_.path = path;
        const int fd = pressureOpen();
        if (fd < 0) return;
        const size_t bytes = num_pages * sizeof(uint32_t);
        void* m = vm::rawMmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANON | MAP_NORESERVE);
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
        int fd = open(p, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd < 0) pressureWarn("cannot open the log", errno);
        return fd;
    }

    static void pressureWarn(const char* what, int err) {
        char b[200];
        int n = smash::safe_snprintf(b, sizeof(b), "[smash] SMASH_PRESSURE_LOG: %s (errno %d); no log\n",
                                     what, err);
        if (n > 0) (void)!write(2, b, static_cast<size_t>(n) < sizeof(b) ? static_cast<size_t>(n) : sizeof(b) - 1);
    }

    void pressureMeta() {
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
        if (n > 0) (void)!write(pressure_.fd, buf, (size_t)n);
    }

    // fork() child (atfork handler: raw syscalls only). The inherited fd is
    // the parent's O_APPEND description, so sharing it can't overwrite the
    // parent's lines; with "%p" in the path the child switches to its own
    // file. Either way the child announces itself with a meta line.
    void pressureAfterFork() {
        if (pressure_.fd < 0 || !pressure_.path) return;
        if (pressure_.fd != 2 && std::strstr(pressure_.path, "%p")) {
            close(pressure_.fd);
            pressure_.fd = pressureOpen();
            if (pressure_.fd < 0) return;
        }
        pressureMeta();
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

    // ── Observe-mode sampling and report ─────────────────────────────────
    // Soft-dirty is compiled in on every Linux arch but only x86-64 (and a
    // few others) set PTE bit 55; arm64 6.8 never does, so a "working"
    // pagemap read reports no writes at all and every page looks cold.
    // Observe mode must not trust that: probe once with a scratch page and
    // fall back to Phase 3 PROT_READ write tracking when the bit never sets.
    bool obsSoftDirtyWorks() {
        if (obs_softdirty_ok_ >= 0) return obs_softdirty_ok_ == 1;
        obs_softdirty_ok_ = 0;
#ifdef __linux__
        if (clear_refs_fd_ < 0 || pagemap_fd_ < 0) return false;
        void* p = vm::rawMmap(nullptr, kPageSize, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS);
        if (!p || p == MAP_FAILED) return false;
        *static_cast<volatile char*>(p) = 1;
        if (pwrite(clear_refs_fd_, "4", 1, 0) == 1) {
            *static_cast<volatile char*>(p) = 2;
            uint64_t e = 0;
            const off_t off = static_cast<off_t>(reinterpret_cast<uintptr_t>(p) / kPageSize * 8);
            if (pread(pagemap_fd_, &e, sizeof(e), off) == static_cast<ssize_t>(sizeof(e)) &&
                (e & (1ULL << 55)))
                obs_softdirty_ok_ = 1;
        }
        munmap(p, kPageSize);
#endif
        if (obs_softdirty_ok_ != 1) {
            const char msg[] = "[smash observe] soft-dirty bit unsupported by this kernel/arch; "
                               "using PROT_READ write monitoring\n";
            (void)!write(2, msg, sizeof(msg) - 1);
        }
        return obs_softdirty_ok_ == 1;
    }

    static uint64_t obsPeakRssKb() {
        struct rusage ru{};
        if (getrusage(RUSAGE_SELF, &ru) != 0) return 0;
#if defined(__APPLE__)
        return static_cast<uint64_t>(ru.ru_maxrss) / 1024;  // bytes on macOS
#else
        return static_cast<uint64_t>(ru.ru_maxrss);         // KiB on Linux
#endif
    }

    // Per-page bookkeeping a real run writes for each compressed or shadow
    // page and observe mode never touches: CompressedPageInfo, the deferred
    // madvise tick + pending flag, the shadow tick, the tier byte and the
    // PROT_NONE byte (measured: 24.6 B/page more metadata RSS in a real
    // bench_sqlite run than in observe mode, excluding the observe arrays).
    static constexpr int64_t kRunMetaPerPage =
        static_cast<int64_t>(sizeof(CompressedPageInfo) + 2 * sizeof(uint32_t) + 3);

    // Projected saving without refault backoff: reclaimed pages give back
    // their frame but keep their blob; shadow pages hold frame AND blob (a
    // real run's transient overhead); every virtually compressed page costs
    // the real run kRunMetaPerPage of metadata; the observe-only arrays are
    // RSS a real run does not have.
    int64_t obsSavingNoBackoff() const {
        const int64_t recl = obs_.recl_pages.load(std::memory_order_relaxed);
        const int64_t shadow = obs_.shadow_pages.load(std::memory_order_relaxed);
        return recl * static_cast<int64_t>(kPageSize)
             - obs_.recl_blob.load(std::memory_order_relaxed)
             - obs_.shadow_blob.load(std::memory_order_relaxed)
             - (recl + shadow) * kRunMetaPerPage
             + obs_.obs_meta_bytes;
    }
    // Whether observe mode can see reads per page (the idle bitmap).
    bool obsReadBlind() const {
#ifdef __linux__
        return idle_read_ok_ != 1;
#else
        return true;
#endif
    }
    // Whether the projection assumes refault backoff. A real run doubles the
    // cold wait of a page, and of fresh pages from the same (arena, size
    // class), once it (or enough of the bucket's pages) refault soon after
    // reclaim (config.h "Thrash classification"; before that rule, once ANY
    // page of the bucket refaulted, which is what this hold was fitted to —
    // it is now a pessimistic bound). Observe mode
    // does not simulate that; it assumes the backoff once a refault is
    // projected, and always when it cannot see reads, the usual trigger
    // (bench_sqlite: ~600 read refaults right after the first cold wave, no
    // write refaults in those buckets): pages idle for less than twice the
    // cold floor are then counted as still resident (obsRefreshProjection).
    bool obsAssumesBackoff() const {
        return obsReadBlind() || obs_.refault_w.load(std::memory_order_relaxed) +
                                 obs_.refault_r.load(std::memory_order_relaxed) > 0;
    }
    int64_t obsSavingBytes() const {
        int64_t s = obsSavingNoBackoff();
        if (obsAssumesBackoff()) s -= obs_.held_bytes;
        if (obsReadBlind()) s -= obs_.read_held_bytes;
        return s;
    }

    // Read signal without the idle bitmap (Linux): the kernel's referenced
    // bits, per mapping. Every kObsRefSub ticks sum smaps Referenced over the
    // arena's VMAs, then clear the bits (clear_refs 1: young bits only; no
    // data or protection changes, though pages look older to the kernel's
    // LRU). Pages the program touches within a real run's compression age
    // (cold timeout + 2 ticks) stay resident there (the pre-compression read
    // check, or a refault right after). Per page they are invisible, but at
    // least max(0, referenced - non-reclaimed resident) of them must be among
    // the reclaimed pages, and the projection keeps those resident. The
    // referenced count of a sub-window excludes the pages observe read itself
    // in it, and the largest sub-window of the last cold-timeout + 2 ticks
    // stands for the window (a lower bound of their union: a page read less
    // often than every kObsRefSub ticks may be missed). bench_kv_store
    // (hash-chain walks read cold pages): observe projected 448 MiB
    // reclaimed, the arena saw 124 MiB referenced in 12 s with only 54 MiB
    // not reclaimed, and the real run compressed 366 MiB.
    static constexpr uint32_t kObsRefSub = 2;
    __attribute__((noinline, cold)) void obsReferencedTick() {
#ifdef __linux__
        if (!cfg_obs_referenced_ || !obsReadBlind() || !vm_ || vm_->contigPages() == 0) return;
        auto& o = obs_;
        if (o.ref_tick != 0 && tick_counter_ - o.ref_tick < kObsRefSub) return;
        const uint64_t self_mark = o.snapshots.load(std::memory_order_relaxed) +
                                   o.reclaims.load(std::memory_order_relaxed) +
                                   o.discards.load(std::memory_order_relaxed);
        if (o.ref_tick != 0) {
            const uintptr_t lo = reinterpret_cast<uintptr_t>(vm_->base());
            const int64_t r = selfReferencedBytes(lo, lo + vm_->contigPages() * kPageSize);
            if (r >= 0) {
                int64_t app = r - static_cast<int64_t>(self_mark - o.ref_self_mark) * static_cast<int64_t>(kPageSize);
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
        o.ref_self_mark = self_mark;
        const int fd = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/clear_refs",
                                                O_WRONLY | O_CLOEXEC));
        if (fd < 0) { cfg_obs_referenced_ = false; return; }
        const bool ok = syscall(SYS_write, fd, "1", 1) == 1;
        syscall(SYS_close, fd);
        if (!ok) { cfg_obs_referenced_ = false; return; }
        o.ref_tick = tick_counter_ ? tick_counter_ : 1;
#endif
    }

#ifdef __linux__
    // Sum of smaps "Referenced:" over the VMAs overlapping [lo, hi). Raw syscalls
    // and a stack buffer: no allocation. -1 if smaps is unreadable.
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
                // VMA header: "start-end perms ..."; field lines start with a capital letter.
                if ((l[0] >= '0' && l[0] <= '9') || (l[0] >= 'a' && l[0] <= 'f')) {
                    char* e = nullptr;
                    const uintptr_t s = static_cast<uintptr_t>(strtoull(l, &e, 16));
                    const uintptr_t t = (e && *e == '-') ? static_cast<uintptr_t>(strtoull(e + 1, nullptr, 16)) : 0;
                    // Overlap, not containment: the arena's first VMA can
                    // start below base (merged with an adjacent anonymous
                    // mapping), measured on the x86-64 test host.
                    in = s < hi && t > lo;
                } else if (in && strncmp(l, "Referenced:", 11) == 0) {
                    total += static_cast<int64_t>(strtoull(l + 11, nullptr, 10)) * 1024;
                }
            }
            if (pos == 0 && have >= sizeof(buf) - 1) have = 0;  // over-long line: drop it
            else { memmove(buf, buf + pos, have - pos); have -= pos; }
            if (n <= 0) break;
        }
        syscall(SYS_close, fd);
        return total;
    }
#endif
    // Coordinator, every tick (one pass over the page arrays, like Phase 1).
    // held_*: reclaimed pages whose idle streak is below twice the base cold
    // floor plus the deferred-reclaim delay (a backed-off page is compressed
    // at 2x the floor and its frame dropped that many ticks later) -- their
    // frame, minus their blob and metadata -- plus the blob of such shadow
    // pages: what a run whose buckets all backed off would not have released
    // yet.
    __attribute__((noinline, cold)) void obsRefreshProjection() {
        const uint32_t held_floor = 2u * static_cast<uint32_t>(getColdTicks()) +
                                    static_cast<uint32_t>(getDeferredReclaimDelay());
        int64_t held_pages = 0, held_blob = 0, held_shadow = 0, held_shadow_blob = 0;
        forEachAllocatedIndex(vm_->committedPages(), [&](size_t i) {
            const uint8_t stg = obs_stage_[i].load(std::memory_order_relaxed);
            if (stg == kObsNone || cold_count_[i] >= held_floor) return;
            // Workers own obs_blob_[i]; the coordinator only samples it.
            const int64_t blob = __atomic_load_n(&obs_blob_[i], __ATOMIC_RELAXED);
            if (stg == kObsReclaimed) { ++held_pages; held_blob += blob; }
            else { ++held_shadow; held_shadow_blob += blob; }
        });
        obs_.held_pages = held_pages;
        obs_.held_bytes = held_pages * static_cast<int64_t>(kPageSize) - held_blob - held_shadow_blob
                        - (held_pages + held_shadow) * kRunMetaPerPage;
        // Read-hot pages hidden among the reclaimed ones (obsReferencedTick).
        obs_.read_held_pages = obs_.read_held_bytes = 0;
        const int64_t recl = obs_.recl_pages.load(std::memory_order_relaxed);
        if (obs_.ref_bytes >= 0 && recl > held_pages) {
            const int64_t ref_pages = obs_.ref_bytes / static_cast<int64_t>(kPageSize);
            const int64_t not_recl = static_cast<int64_t>(resident_pages_last_) - recl;
            int64_t x = ref_pages - (not_recl > 0 ? not_recl : 0);
            if (x > recl - held_pages) x = recl - held_pages;
            if (x > 0) {
                const int64_t avg_blob = obs_.recl_blob.load(std::memory_order_relaxed) / recl;
                obs_.read_held_pages = x;
                obs_.read_held_bytes = x * (static_cast<int64_t>(kPageSize) - avg_blob - kRunMetaPerPage);
            }
        }
        const size_t max_pages = vm_->totalPages();
        vm::ResidentScan rs;
        obs_.obs_meta_bytes = static_cast<int64_t>(
            rs.residentBytes(obs_stage_, max_pages * sizeof(obs_stage_[0])) +
            rs.residentBytes(obs_blob_, max_pages * sizeof(obs_blob_[0])) +
            rs.residentBytes(obs_hash_, max_pages * sizeof(obs_hash_[0])) +
            rs.residentBytes(obs_tick_, max_pages * sizeof(obs_tick_[0])));
    }

    // Coordinator, end of every tick.
    // noinline: big stack buffers must not land in tick()'s frame (the
    // coordinator runs on a 128 KiB stack; sigusr1Handler is deep too).
    __attribute__((noinline, cold)) void observeTickSample() {
        auto& o = obs_;
        obsReferencedTick();
        obsRefreshProjection();
        const uint64_t rss = residentKb();
        const int64_t sav_b = obsSavingBytes();
        const uint64_t sav = sav_b > 0 ? static_cast<uint64_t>(sav_b) / 1024 : 0;
        const uint64_t proj = rss > sav ? rss - sav : 0;
        o.rss_kb = rss;
        o.managed_kb = static_cast<uint64_t>(resident_pages_last_) * kPageSize / 1024;
        if (rss > o.peak_rss_kb) o.peak_rss_kb = rss;
        if (sav > o.max_saving_kb) o.max_saving_kb = sav;
        if (proj < o.min_proj_rss_kb) o.min_proj_rss_kb = proj;
        o.sum_rss_kb += rss;
        o.sum_proj_kb += proj;
        ++o.ticks;
        const uint64_t el = elapsedSec();
        if (cfg_observe_interval_ > 0 && el >= o.first_sec + static_cast<uint64_t>(cfg_observe_interval_)) {
            o.first_sec = el;
            observeReport(false);
        }
    }

    uint64_t elapsedSec() const {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - start_steady_time_).count());
    }

    // pct in tenths of a percent, clamped to [-1000, 1000].
    static long obsPct10(long double num, long double den) {
        if (den <= 0) return 0;
        long double v = num * 1000.0L / den;
        if (v > 1000) v = 1000;
        if (v < -1000) v = -1000;
        return static_cast<long>(v + (v >= 0 ? 0.5L : -0.5L));
    }

    // One stderr summary line; with SMASH_OBSERVE_REPORT=path also a JSON
    // file (rewritten on every report, so a killed process leaves the last
    // periodic one). Allocation-free: safe_snprintf + raw write().
    // noinline: big stack buffers must not land in tick()'s frame (the
    // coordinator runs on a 128 KiB stack; sigusr1Handler is deep too).
    __attribute__((noinline, cold)) void observeReport(bool final) {
        if (!observe_) return;
        auto& o = obs_;
        const uint64_t rss_kb = final ? residentKb() : o.rss_kb;
        uint64_t peak_kb = obsPeakRssKb();
        if (o.peak_rss_kb > peak_kb) peak_kb = o.peak_rss_kb;
        if (final) obsRefreshProjection();
        const int64_t sav_b = obsSavingBytes();
        const int64_t sav_nb = obsSavingNoBackoff();
        const int64_t run_meta = (o.recl_pages.load(std::memory_order_relaxed) +
                                  o.shadow_pages.load(std::memory_order_relaxed)) * kRunMetaPerPage;
        const uint64_t rss_b = rss_kb * 1024;
        const int64_t proj_b = static_cast<int64_t>(rss_b) - (sav_b > 0 ? sav_b : 0);
        const uint64_t n = o.ticks ? o.ticks : 1;
        const long double avg_rss = o.sum_rss_kb * 1024.0L / n;
        const long double avg_proj = o.sum_proj_kb * 1024.0L / n;
        const uint64_t reclaims = o.reclaims.load(std::memory_order_relaxed);
        const uint64_t rw = o.refault_w.load(std::memory_order_relaxed);
        const uint64_t rr = o.refault_r.load(std::memory_order_relaxed);
        const uint64_t minp = o.min_proj_rss_kb == UINT64_MAX ? rss_kb : o.min_proj_rss_kb;
        const long red = obsPct10(static_cast<long double>(sav_b > 0 ? sav_b : 0), rss_b);
        const long avg_red = obsPct10(avg_rss - avg_proj, avg_rss);
        const long peak_red = obsPct10(static_cast<long double>(peak_kb) - minp, peak_kb);
        const long rf = obsPct10(rw + rr, reclaims);
        const char* wt = softdirty_now_ ? "soft-dirty" : (cfg_no_monitor_ ? "none" : "prot-read");
#ifdef __linux__
        const char* rt = idle_read_ok_ == 1 ? (idled_ ? "smash-idled" : "page_idle") : "none";
#else
        const char* rt = "none";
#endif
        uint64_t h[kObsHistBins];
        for (int k = 0; k < kObsHistBins; ++k) h[k] = o.hist[k].load(std::memory_order_relaxed);
        const auto MiB = [](long double b) { return static_cast<long>(b / (1024.0L * 1024.0L) + 0.5L); };
        const auto sgn = [](long v) { return v < 0 ? "-" : ""; };
        const auto ab = [](long v) { return v < 0 ? -v : v; };

        char buf[896];
        int len = smash::safe_snprintf(buf, sizeof(buf),
            "[smash observe] %s pid=%d t=%llus mode=%s write_track=%s read_track=%s"
            " rss=%ldMiB peak_rss=%ldMiB managed=%ldMiB would_compress=%ldMiB blob=%ldMiB"
            " projected_saving=%ldMiB projected_rss=%ldMiB reduction=%s%ld.%ld%%"
            " no_backoff_saving=%ldMiB backoff=%s"
            " avg_reduction=%s%ld.%ld%% peak_relative=%s%ld.%ld%% refaults=%llu(w=%llu,r=%llu)"
            " refault_rate=%ld.%ld%% discards=%llu rejected=%llu"
            " hist[rej,<2,2-4,4-8,8-16,16+,zero]=%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
            final ? "final" : "interval", static_cast<int>(getpid()),
            static_cast<unsigned long long>(elapsedSec()),
            isLargeOnlyMode() ? "large_only" : "full", wt, rt,
            MiB(rss_b), MiB(peak_kb * 1024.0L), MiB(o.managed_kb * 1024.0L),
            MiB(o.recl_pages.load(std::memory_order_relaxed) * static_cast<long double>(kPageSize)),
            MiB(static_cast<long double>(o.recl_blob.load(std::memory_order_relaxed) +
                                         o.shadow_blob.load(std::memory_order_relaxed))),
            MiB(static_cast<long double>(sav_b)), MiB(static_cast<long double>(proj_b)),
            sgn(red), ab(red) / 10, ab(red) % 10,
            MiB(static_cast<long double>(sav_nb)), obsAssumesBackoff() ? "assumed" : "none",
            sgn(avg_red), ab(avg_red) / 10, ab(avg_red) % 10,
            sgn(peak_red), ab(peak_red) / 10, ab(peak_red) % 10,
            static_cast<unsigned long long>(rw + rr), static_cast<unsigned long long>(rw),
            static_cast<unsigned long long>(rr), rf / 10, rf % 10,
            static_cast<unsigned long long>(o.discards.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(o.rejected.load(std::memory_order_relaxed)),
            (unsigned long long)h[0], (unsigned long long)h[1], (unsigned long long)h[2],
            (unsigned long long)h[3], (unsigned long long)h[4], (unsigned long long)h[5],
            (unsigned long long)h[6]);
        if (len > 0) (void)!write(2, buf, static_cast<size_t>(len) < sizeof(buf) ? static_cast<size_t>(len) : sizeof(buf) - 1);

        if (!cfg_observe_report_ || !cfg_observe_report_[0]) return;
        // Snapshot sink (util/log_sink.h): the first process to write a
        // plain path owns it; fork children and other processes sharing the
        // configuration write <path>.<pid>.
        char path[512];
        if (!logsink::snapshotPath(cfg_observe_report_, obs_claim_, path, sizeof(path))) return;
        const RssBreakdown rb = rssBreakdown();
        char js[3072];
        int jl = smash::safe_snprintf(js, sizeof(js),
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
            " \"projected_saving_no_backoff_bytes\": %lld, \"backoff_held_bytes\": %lld,"
            " \"read_held_bytes\": %lld, \"referenced_bytes\": %lld,"
            " \"assumes_backoff\": %s, \"observe_metadata_bytes\": %lld, \"run_metadata_bytes\": %lld,\n"
            " \"rss_parts\": {\"data_live\": %llu, \"data_shadow\": %llu, \"data_empty\": %llu,"
            " \"store\": %llu, \"metadata\": %llu, \"other\": %llu},\n"
            " \"ratio_hist\": {\"rejected\": %llu, \"lt2x\": %llu, \"2_4x\": %llu, \"4_8x\": %llu,"
            " \"8_16x\": %llu, \"ge16x\": %llu, \"zero\": %llu}}\n",
            static_cast<int>(getpid()), final ? "true" : "false",
            static_cast<unsigned long long>(elapsedSec()), static_cast<unsigned long long>(o.ticks),
            isLargeOnlyMode() ? "large_only" : "full", wt, rt,
            (unsigned long long)rss_b, (unsigned long long)(peak_kb * 1024),
            (unsigned long long)(o.managed_kb * 1024),
            (long long)(o.recl_pages.load(std::memory_order_relaxed) * static_cast<int64_t>(kPageSize)),
            (long long)(o.shadow_pages.load(std::memory_order_relaxed) * static_cast<int64_t>(kPageSize)),
            (long long)(o.recl_blob.load(std::memory_order_relaxed) + o.shadow_blob.load(std::memory_order_relaxed)),
            (long long)sav_b, (long long)proj_b, sgn(red), ab(red) / 10, ab(red) % 10,
            (unsigned long long)avg_rss, (unsigned long long)avg_proj,
            sgn(avg_red), ab(avg_red) / 10, ab(avg_red) % 10,
            (unsigned long long)(o.max_saving_kb * 1024), (unsigned long long)(minp * 1024),
            sgn(peak_red), ab(peak_red) / 10, ab(peak_red) % 10,
            (unsigned long long)o.snapshots.load(std::memory_order_relaxed),
            (unsigned long long)o.rejected.load(std::memory_order_relaxed),
            (unsigned long long)o.zero.load(std::memory_order_relaxed),
            (unsigned long long)o.discards.load(std::memory_order_relaxed),
            (unsigned long long)reclaims, (unsigned long long)rw, (unsigned long long)rr,
            rf / 10, rf % 10, (unsigned long long)o.freed.load(std::memory_order_relaxed),
            (long long)sav_nb, (long long)(obsAssumesBackoff() ? o.held_bytes : 0),
            (long long)(obsReadBlind() ? o.read_held_bytes : 0), (long long)o.ref_bytes,
            obsAssumesBackoff() ? "true" : "false", (long long)o.obs_meta_bytes, (long long)run_meta,
            (unsigned long long)rb.data_live, (unsigned long long)rb.data_shadow,
            (unsigned long long)rb.data_empty, (unsigned long long)(rb.store_header + rb.store_data),
            (unsigned long long)rb.metadata, (unsigned long long)rb.other,
            (unsigned long long)h[0], (unsigned long long)h[1], (unsigned long long)h[2],
            (unsigned long long)h[3], (unsigned long long)h[4], (unsigned long long)h[5],
            (unsigned long long)h[6]);
        if (jl <= 0 || static_cast<size_t>(jl) >= sizeof(js)) return;
        // Temp file + rename, so a reader polling the report (it is rewritten
        // every SMASH_OBSERVE_INTERVAL) never sees it truncated or half written.
        char tmp[540];
        int tl = smash::safe_snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, static_cast<int>(getpid()));
        if (tl <= 0 || static_cast<size_t>(tl) >= sizeof(tmp)) return;
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0) return;
        const bool ok = write(fd, js, static_cast<size_t>(jl)) == jl;
        close(fd);
        if (!ok || rename(tmp, path) != 0) unlink(tmp);
    }

    // Coordinator thread, after each tick (including paused/deferred ones).
    void pressureSample() {
        auto& ps = pressure_;
        if (ps.fd < 0 || ps.dumped) return;
        uint64_t now = pstats::monoNs();
        size_t committed = vm_->committedPages();
        size_t L = 0, shadow = 0;
        uint64_t blob = 0;
        forEachAllocatedIndex(committed, [&](size_t i) {
            PageState st = states_->get(i);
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
            " cap=%d workers=%d trim_pg=%zu eager=%llu eager_back=%llu\n",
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
            active_workers_, store_ ? store_->trimmedPages() : size_t{0},
            (unsigned long long)eager_compressed_.load(std::memory_order_relaxed),
            (unsigned long long)eager_refaulted_.load(std::memory_order_relaxed));
        if (n > 0) (void)!write(ps.fd, buf, (size_t)n);
        if (++ps.samples % kOccEvery == 0)
            pressureOccupancy((now - pstats::g_base_ns) / 1000000);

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
        size_t committed = vm_->committedPages();
        for (size_t i = 0; i < committed; ++i) {
            PageState st = states_->get(i);
            if (st != PageState::COMPRESSED && st != PageState::COMPRESSED_SHADOW) continue;
            uint32_t s = pstats::g_stamp[i];
            if (!s) continue;
            uint32_t age = now > s ? now - s : 0;
            ++censored[pstats::ageBucket(age)];
            ++censored_n; censored_age += age;
        }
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
            if (n > 0 && n < (int)sizeof(buf) - 1) { buf[n++] = '\n'; }
            if (n > 0) (void)!write(ps.fd, buf, (size_t)n);
        }
    }

    // ── SMASH_REPORT / SMASH_METRICS_FILE (util/run_stats.h) ──────────────
    // SMASH_REPORT=1 (stderr) or =path: a human-readable summary at normal
    // exit. SMASH_METRICS_FILE=path: Prometheus text exposition, rewritten
    // atomically (temp + rename) every SMASH_METRICS_INTERVAL_SEC (default
    // 10) by the coordinator thread, for node_exporter's textfile collector.
    // In both paths "%p" expands to the pid. No network listener on purpose.
    const char* cfg_report_ = nullptr;        // SMASH_REPORT
    const char* cfg_metrics_path_ = nullptr;  // SMASH_METRICS_FILE
    logsink::SnapshotClaim metrics_claim_;    // its path ownership (util/log_sink.h)
    bool run_stats_cfg_read_ = false;         // config read once; a fork child keeps it
    uint64_t cfg_metrics_interval_ns_ = 10ull * 1000000000ull;
    // SMASH_METRICS_RSS_PARTS=1: also export smash_rss_part_bytes (a pagemap
    // entry per arena page below the bump and per tracked external page,
    // 512 per read, every interval; off by default for big heaps).
    bool cfg_metrics_rss_parts_ = false;
    uint64_t metrics_last_ns_ = 0;
    char* metrics_buf_ = nullptr;             // BootstrapAlloc, kMetricsBufSize
    static constexpr size_t kMetricsBufSize = SMASH_DEBUG_STATS ? 262144 : 16384;
    static inline CompressorThread* s_report_instance_ = nullptr;
    static inline bool s_report_registered_ = false;

    void runStatsInit() {
        // Copies, not getenv pointers: the app may overwrite its original
        // environment block (setproctitle) before these are used. Read once:
        // start() runs again in a fork child, whose environment block may
        // already have been overwritten.
        if (!run_stats_cfg_read_) {
            run_stats_cfg_read_ = true;
            const char* r = bootstrapEnv("SMASH_REPORT");
            cfg_report_ = (r && std::strcmp(r, "0") != 0) ? r : nullptr;
            cfg_metrics_path_ = bootstrapEnv("SMASH_METRICS_FILE");
            if (logsink::refuseShared("SMASH_METRICS_FILE", cfg_metrics_path_))
                cfg_metrics_path_ = nullptr;
        }
        if (const char* rp = std::getenv("SMASH_METRICS_RSS_PARTS")) cfg_metrics_rss_parts_ = std::atoi(rp) != 0;
        if (const char* iv = std::getenv("SMASH_METRICS_INTERVAL_SEC")) {
            double sec = std::atof(iv);
            if (sec < 1) sec = 1;
            cfg_metrics_interval_ns_ = static_cast<uint64_t>(sec * 1e9);
        }
        if (cfg_metrics_path_ && !metrics_buf_)
            metrics_buf_ = static_cast<char*>(
                BootstrapAlloc::instance().allocate(kMetricsBufSize, 64, "metrics_buf"));
        if (rstats::g.start_ns.load(std::memory_order_relaxed) == 0)
            rstats::g.start_ns.store(rstats::monoNs(), std::memory_order_relaxed);
        const char* prof = std::getenv("SMASH_PROFILE");
        if (prof && std::strcmp(prof, "balanced") != 0 &&
            getSmashProfile() == SmashProfile::Balanced) {
            char b[160];
            int n = smash::safe_snprintf(b, sizeof(b),
                "[smash] SMASH_PROFILE=%s is not latency|balanced|memory; using balanced\n", prof);
            if (n > 0) (void)!write(2, b, (size_t)n);
        }
    }

    void runStatsResetForFork() {
        auto& g = rstats::g;
        for (auto& h : g.fault_hist) h.store(0, std::memory_order_relaxed);
        for (auto& c : g.thread_cpu_ns) c.store(0, std::memory_order_relaxed);
        g.fault_ns_sum.store(0, std::memory_order_relaxed);
        g.decomp_faults.store(0, std::memory_order_relaxed);
        g.tracking_faults.store(0, std::memory_order_relaxed);
        g.compressions.store(0, std::memory_order_relaxed);
        g.comp_in_bytes.store(0, std::memory_order_relaxed);
        g.comp_out_bytes.store(0, std::memory_order_relaxed);
        g.ratio_rejects.store(0, std::memory_order_relaxed);
        g.pf_faults.store(0, std::memory_order_relaxed);
        g.pf_pages.store(0, std::memory_order_relaxed);
        g.pf_stream_hits.store(0, std::memory_order_relaxed);
        g.pf_touched.store(0, std::memory_order_relaxed);
        g.pf_wasted.store(0, std::memory_order_relaxed);
        g.pf_speculative.store(0, std::memory_order_relaxed);
        g.rss_peak_kb.store(0, std::memory_order_relaxed);
        g.rss_drop_kb.store(0, std::memory_order_relaxed);
        g.rss_drop_peak_kb.store(0, std::memory_order_relaxed);
        g.rss_last_kb.store(0, std::memory_order_relaxed);
        g.start_ns.store(rstats::monoNs(), std::memory_order_relaxed);
        metrics_last_ns_ = 0;
    }

    // Coordinator thread, once per tick.
    void runStatsTick() {
        rstats::publishThreadCpu(0);
        rstats::sampleRss(residentKb());
        if (cfg_metrics_path_ && metrics_buf_) {
            const uint64_t now = rstats::monoNs();
            if (metrics_last_ns_ == 0 || now - metrics_last_ns_ >= cfg_metrics_interval_ns_) {
                metrics_last_ns_ = now;
                writeMetricsFile();
            }
        }
    }

    // ── Public hint / stats API (include/smash/smash.h) ─────────────────────
    // smash_hint_cold: pages lying wholly inside [lo, hi) jump to the cold
    // floor, so the next Phase 2 may compress them. The ratio/ROI gates and
    // the read check still apply (never 255, which would skip the read check).
    // smash_hint_hot: every page overlapping [lo, hi) is marked written, so
    // Phase 1 resets its cold streak; compressed ones are faulted back now by
    // a read. Relaxed stores, like the app-side writers of these arrays.
    void hintRange(uintptr_t lo, uintptr_t hi, bool cold) {
        if (!vm_ || !states_ || !cold_count_ || !accessed_ || hi <= lo) return;
        const uintptr_t first = cold ? (lo + kPageSize - 1) & ~(uintptr_t)(kPageSize - 1)
                                     : lo & ~(uintptr_t)(kPageSize - 1);
        const uintptr_t floor = static_cast<uintptr_t>(ROIConfig::instance().cold_ticks_floor);
        const uint8_t to = static_cast<uint8_t>(floor < 1 ? 1 : floor > 254 ? 254 : floor);
        const size_t committed = vm_->committedPages();
        for (uintptr_t a = first; cold ? a + kPageSize <= hi : a < hi; a += kPageSize) {
            if (!vm_->contains(a)) continue;
            const size_t i = vm_->pageIndex(a);
            if (i >= committed || states_->get(i) == PageState::EMPTY) continue;
            if (cold) {
                if (cold_count_[i].load() < to)
                    cold_count_[i].store(to);
            } else {
                accessed_[i].store(true, std::memory_order_relaxed);
                const PageState st = states_->get(i);
                if (st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW)
                    (void)*reinterpret_cast<volatile const char*>(a);
            }
        }
    }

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
        a.compressions = rstats::g.compressions.load(std::memory_order_relaxed);
        a.decompress_faults = rstats::g.decomp_faults.load(std::memory_order_relaxed);
        return a;
    }

    struct PageSnapshot {
        size_t committed = 0, managed = 0, compressed = 0, shadow = 0;
        uint64_t stored_bytes = 0;  // blob bytes for COMPRESSED + SHADOW pages
    };
    PageSnapshot snapshotPages() const {
        PageSnapshot s;
        if (!states_ || !vm_) return s;
        s.committed = vm_->committedPages();
        forEachAllocatedIndex(s.committed, [&](size_t i) {
            const PageState st = states_->get(i);
            if (st == PageState::EMPTY) return;
            ++s.managed;
            if (st == PageState::COMPRESSED) {
                ++s.compressed; s.stored_bytes += compressed_[i].alloc_size;
            } else if (st == PageState::COMPRESSED_SHADOW) {
                ++s.shadow; s.stored_bytes += compressed_[i].alloc_size;
            }
        });
        return s;
    }

    // Where the process's resident memory is, by smash's own accounting
    // (mincore): data pages of the VmRegion split by page state, the
    // CompressStore (header pages, blob pages, live blob bytes) and the
    // bootstrap metadata. `other` = RSS minus all of these (program image,
    // libraries, stacks, system-malloc memory, smash's other mappings).
    // Used to decompose estimator error (bench/validate_estimator.py); cost
    // is one mincore per 4096 data pages plus one per store region, so it
    // is computed only for the metrics file and the observe JSON.
    struct RssBreakdown {
        uint64_t rss = 0;
        uint64_t data_live = 0;      // ACTIVE / ACTIVE_MONITORING / COMPRESSING
        uint64_t data_shadow = 0;    // COMPRESSED_SHADOW: frame + blob held
        uint64_t data_pending = 0;   // COMPRESSED, deferred madvise not yet run
        uint64_t data_compressed_resident = 0;  // COMPRESSED, not pending, still resident
        uint64_t data_empty = 0;     // EMPTY (freed) pages still holding a frame
        uint64_t store_header = 0, store_data = 0, store_live = 0, store_regions = 0;
        uint64_t metadata = 0;       // BootstrapAlloc regions + direct maps
        uint64_t other = 0;
        uint64_t data_external = 0;  // of the data_* parts: external (TRACK_EXTERNAL) pages
        // Cost of this breakdown: pages examined in the arena and in the
        // external slots (non-EMPTY only), and wall time of the whole call.
        uint64_t scan_arena_pages = 0, scan_external_pages = 0, scan_external_runs = 0, scan_ns = 0;
        uint64_t scan_calls = 0;  // pagemap preads / mincore calls for the data pages
        uint64_t arena_ns = 0, external_ns = 0, store_ns = 0, metadata_ns = 0;
    };
    // Cumulative cost of rssBreakdown() (smash_rss_parts_scan_seconds_total).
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
            // Contiguous arena [0, min(bump, contig)). In tracking mode
            // (compress_only) contig is 0 and every page is external.
            size_t contig_end = gap_lo < total ? gap_lo : total;
            if (contig_end > gap_hi) contig_end = gap_hi;
            const uint64_t ta = rstats::monoNs();
            if (contig_end && kPageSize == rs.pageSize()) {
                rs.scan(vm_->pageAddress(0), contig_end, bucket);
                b.scan_arena_pages = contig_end;
            }
            const uint64_t te = rstats::monoNs();
            b.arena_ns = te - ta;
            const uint64_t before_ext = b.data_live + b.data_shadow + b.data_pending +
                                        b.data_compressed_resident + b.data_empty;
            // External pages (SMASH_TRACK_EXTERNAL): arbitrary addresses, but
            // a registered mapping takes consecutive slots, so slots whose
            // addresses are consecutive form runs that one scan covers (one
            // pagemap read per 512 pages instead of one per page; measured
            // on the x86-64 test host redis+jemalloc: see smash_rss_parts_scan_*). Same
            // pages, same result as a per-page read.
            size_t i = gap_hi > contig_end ? gap_hi : contig_end;
            while (i < total) {
                const uintptr_t a0 = reinterpret_cast<uintptr_t>(vm_->pageAddress(i));
                if (!a0 || states_->get(i) == PageState::EMPTY) { ++i; continue; }
                size_t j = i + 1;
                while (j < total && reinterpret_cast<uintptr_t>(vm_->pageAddress(j)) == a0 + (j - i) * kPageSize)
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
                for (size_t k = i; k < j; ++k) b.scan_external_pages += states_->get(k) != PageState::EMPTY;
                i = j;
            }
            b.scan_calls = rs.calls();
            b.data_external = b.data_live + b.data_shadow + b.data_pending +
                              b.data_compressed_resident + b.data_empty - before_ext;
            b.external_ns = rstats::monoNs() - te;
        }
        const uint64_t ts = rstats::monoNs();
        if (store_) {
            const auto r = store_->resident();
            b.store_header = r.header; b.store_data = r.data;
            b.store_live = r.live; b.store_regions = r.regions;
        }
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
        if (isCompressOnlyMode()) return "compress_only";
        if (observe_) return isLargeOnlyMode() ? "observe+large_only" : "observe";
        return isLargeOnlyMode() ? "large_only" : "full";
    }
    const char* trackingName() const {
        if (uffd_mode_) return wp_scan_ ? "uffd-wp" : "uffd";
        return "mprotect";
    }
    static double coldTimeoutSec() {
        return static_cast<double>(ROIConfig::instance().cold_ticks_floor) *
               kCompressIntervalMs / 1000.0;
    }

    // Expand "%p" to the pid. Returns false if it does not fit.
    static bool expandPidPath(const char* in, char* out, size_t cap) {
        return logsink::expandPid(in, out, cap);
    }

    static void writeAll(int fd, const char* p, size_t n) {
        while (n > 0) {
            ssize_t w = write(fd, p, n);
            if (w <= 0) { if (w < 0 && errno == EINTR) continue; return; }
            p += w; n -= static_cast<size_t>(w);
        }
    }

    // Prometheus text exposition format 0.0.4. All values are read with
    // relaxed loads; a scrape may see counters from slightly different
    // instants, which Prometheus tolerates.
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
            trackingName(), (int)getpid());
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
                   "Resident bytes by owner (pagemap; mincore on macOS): data_* = smash data pages by state, store_* = "
                   "compressed-blob store, metadata = smash bookkeeping, other = the rest of RSS.");
            const struct { const char* k; uint64_t v; } parts[] = {
                {"data_live", rb.data_live}, {"data_shadow", rb.data_shadow},
                {"data_pending_madvise", rb.data_pending},
                {"data_compressed_resident", rb.data_compressed_resident},
                {"data_empty", rb.data_empty}, {"store_header", rb.store_header},
                {"store_data", rb.store_data}, {"metadata", rb.metadata}, {"other", rb.other}};
            for (const auto& p : parts)
                put("smash_rss_part_bytes{part=\"%s\"} %llu\n", p.k, (unsigned long long)p.v);
            metric("smash_store_live_bytes", "gauge", "Live blob bytes in the store (region accounting).");
            put("smash_store_live_bytes %llu\n", (unsigned long long)rb.store_live);
            metric("smash_store_regions", "gauge", "CompressStore regions mapped.");
            put("smash_store_regions %llu\n", (unsigned long long)rb.store_regions);
            metric("smash_rss_external_data_bytes", "gauge",
                   "Of the data_* parts: resident bytes of external (SMASH_TRACK_EXTERNAL) pages.");
            put("smash_rss_external_data_bytes %llu\n", (unsigned long long)rb.data_external);
            metric("smash_rss_parts_scan_pages", "gauge",
                   "Pages examined by the last RSS-by-owner scan (external: non-empty tracked slots).");
            put("smash_rss_parts_scan_pages{range=\"arena\"} %llu\n", (unsigned long long)rb.scan_arena_pages);
            put("smash_rss_parts_scan_pages{range=\"external\"} %llu\n", (unsigned long long)rb.scan_external_pages);
            metric("smash_rss_parts_scan_external_runs", "gauge",
                   "Address-contiguous runs of external slots read by the last RSS-by-owner scan.");
            put("smash_rss_parts_scan_external_runs %llu\n", (unsigned long long)rb.scan_external_runs);
            metric("smash_rss_parts_scan_calls", "gauge",
                   "pagemap reads (mincore calls on macOS) the last RSS-by-owner scan issued for data pages.");
            put("smash_rss_parts_scan_calls %llu\n", (unsigned long long)rb.scan_calls);
            metric("smash_rss_parts_scan_last_seconds", "gauge", "Wall time of the last RSS-by-owner scan.");
            put("smash_rss_parts_scan_last_seconds %.6f\n", rb.scan_ns / 1e9);
            put("smash_rss_parts_scan_last_seconds{component=\"arena\"} %.6f\n", rb.arena_ns / 1e9);
            put("smash_rss_parts_scan_last_seconds{component=\"external\"} %.6f\n", rb.external_ns / 1e9);
            put("smash_rss_parts_scan_last_seconds{component=\"store\"} %.6f\n", rb.store_ns / 1e9);
            put("smash_rss_parts_scan_last_seconds{component=\"metadata\"} %.6f\n", rb.metadata_ns / 1e9);
            metric("smash_rss_parts_scan_seconds_total", "counter", "Wall time spent in RSS-by-owner scans.");
            put("smash_rss_parts_scan_seconds_total %.6f\n",
                rss_scan_ns_total_.load(std::memory_order_relaxed) / 1e9);
            metric("smash_rss_parts_scans_total", "counter", "RSS-by-owner scans run.");
            put("smash_rss_parts_scans_total %llu\n",
                (unsigned long long)rss_scans_total_.load(std::memory_order_relaxed));
#if SMASH_DEBUG_STATS
            metric("smash_debug_meta_bytes", "gauge",
                   "SMASH_DEBUG_STATS build: smash metadata per item (stat=count is a count).");
            BootstrapAlloc::instance().forEachMetaStat(
                [&](const char* item, const char* where, const char* stat, size_t v) {
                    put("smash_debug_meta_bytes{item=\"%s\",where=\"%s\",stat=\"%s\"} %zu\n",
                        item, where, stat, v);
                });
            put("smash_debug_meta_bytes{item=\"sizeof_span\",where=\"type\",stat=\"bytes\"} %zu\n", sizeof(Span));
            put("smash_debug_meta_bytes{item=\"sizeof_compressed_page_info\",where=\"type\",stat=\"bytes\"} %zu\n",
                sizeof(CompressedPageInfo));
            put("smash_debug_meta_bytes{item=\"sizeof_size_class_stats\",where=\"type\",stat=\"bytes\"} %zu\n",
                sizeof(SizeClassStats));
            put("smash_debug_meta_bytes{item=\"vm_total_pages\",where=\"type\",stat=\"count\"} %zu\n",
                vm_ ? (size_t)vm_->totalPages() : (size_t)0);
            put("smash_debug_meta_bytes{item=\"vm_committed_pages\",where=\"type\",stat=\"count\"} %zu\n",
                vm_ ? (size_t)vm_->committedPages() : (size_t)0);
#endif
        }

        metric("smash_compressions_total", "counter", "Pages compressed and kept.");
        put("smash_compressions_total %llu\n", (unsigned long long)ld(g.compressions));
        metric("smash_compress_input_bytes_total", "counter", "Page bytes compressed and kept.");
        put("smash_compress_input_bytes_total %llu\n", (unsigned long long)ld(g.comp_in_bytes));
        metric("smash_compress_output_bytes_total", "counter", "Blob bytes produced by kept compressions.");
        put("smash_compress_output_bytes_total %llu\n", (unsigned long long)ld(g.comp_out_bytes));
        metric("smash_compress_rejected_total", "counter", "Pages compressed but discarded by the ratio gate.");
        put("smash_compress_rejected_total %llu\n", (unsigned long long)ld(g.ratio_rejects));
        metric("smash_tracking_faults_total", "counter", "Faults handled without decompression (tracking, first touch).");
        put("smash_tracking_faults_total %llu\n", (unsigned long long)ld(g.tracking_faults));
        metric("smash_prefetch_faults_total", "counter", "Decompression faults that prefetched at least one neighbour.");
        put("smash_prefetch_faults_total %llu\n", (unsigned long long)ld(g.pf_faults));
        metric("smash_prefetch_pages_total", "counter", "Pages decompressed by fault prefetch.");
        put("smash_prefetch_pages_total %llu\n", (unsigned long long)ld(g.pf_pages));
        metric("smash_prefetch_stream_hits_total", "counter", "Adaptive prefetch: faults that extended a sequential stream.");
        put("smash_prefetch_stream_hits_total %llu\n", (unsigned long long)ld(g.pf_stream_hits));
        metric("smash_prefetch_touched_total", "counter", "Prefetched pages later seen accessed (writes; reads only where read tracking is armed).");
        put("smash_prefetch_touched_total %llu\n", (unsigned long long)ld(g.pf_touched));
        metric("smash_prefetch_wasted_total", "counter", "Prefetched pages recompressed with no access seen.");
        put("smash_prefetch_wasted_total %llu\n", (unsigned long long)ld(g.pf_wasted));
        metric("smash_prefetch_speculative_total", "counter", "Adaptive prefetch: non-stream faults given the fixed window because their bucket's faults usually come in adjacent pairs.");
        put("smash_prefetch_speculative_total %llu\n", (unsigned long long)ld(g.pf_speculative));
        metric("smash_compressor_cpu_seconds_total", "counter", "CPU time of the compressor threads.");
        put("smash_compressor_cpu_seconds_total %.6f\n", rstats::compressorCpuNs() / 1e9);
        if (be_win_) {
            metric("smash_retention_window_seconds", "gauge",
                   "SMASH_RETENTION=breakeven: compression-weighted mean break-even thrash window.");
            put("smash_retention_window_seconds %.3f\n",
                be_win_mean_x16_.load(std::memory_order_relaxed) / 16.0 * kCompressIntervalMs / 1000.0);
            metric("smash_retention_buckets", "gauge", "Buckets with a break-even window.");
            put("smash_retention_buckets %u\n", be_buckets_.load(std::memory_order_relaxed));
            metric("smash_retention_window_updates_total", "counter",
                   "Bucket break-even window changes (convergence: flat once settled).");
            put("smash_retention_window_updates_total %llu\n",
                (unsigned long long)be_updates_.load(std::memory_order_relaxed));
            metric("smash_retention_stamped_total", "counter",
                   "Compressions that took a break-even window (the rest use the shared one).");
            put("smash_retention_stamped_total %llu\n",
                (unsigned long long)be_stamped_.load(std::memory_order_relaxed));
            metric("smash_retention_price", "gauge", "lambda, CPU-seconds per GiB-second (SMASH_RETENTION_PRICE).");
            put("smash_retention_price %.4f\n", be_cfg_.price);
        }

        metric("smash_fault_service_seconds", "histogram",
               "Time to service a fault on a compressed page (lock wait, decompress, restore, prefetch).");
        uint64_t acc = 0;
        for (int b = 0; b < rstats::kLatBounds; ++b) {
            acc += ld(g.fault_hist[b]);
            put("smash_fault_service_seconds_bucket{le=\"%s\"} %llu\n",
                rstats::kLatBoundsSec[b], (unsigned long long)acc);
        }
        acc += ld(g.fault_hist[rstats::kLatBounds]);
        put("smash_fault_service_seconds_bucket{le=\"+Inf\"} %llu\n", (unsigned long long)acc);
        put("smash_fault_service_seconds_sum %.9f\n", ld(g.fault_ns_sum) / 1e9);
        put("smash_fault_service_seconds_count %llu\n", (unsigned long long)acc);
        return n;
    }

    void writeMetricsFile() {
        if (!cfg_metrics_path_ || !metrics_buf_) return;
        // Snapshot sink (util/log_sink.h): a plain path belongs to the first
        // process that writes it; the rest write <path>.<pid>, so a fork
        // child or a preloaded helper never replaces the owner's metrics.
        char path[1024], tmp[1100];
        if (!logsink::snapshotPath(cfg_metrics_path_, metrics_claim_, path, sizeof(path))) return;
        if (smash::safe_snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid()) >= (int)sizeof(tmp))
            return;
        const size_t len = formatMetrics(metrics_buf_, kMetricsBufSize);
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0) return;
        writeAll(fd, metrics_buf_, len);
        close(fd);
        if (rename(tmp, path) != 0) unlink(tmp);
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
        const uint64_t peak_kb = peakRssKb();
        const uint64_t drop_kb = ld(g.rss_drop_kb), drop_peak_kb = ld(g.rss_drop_peak_kb);
        const uint64_t cur_kb = residentKb();
        const uint64_t ncomp = ld(g.compressions), in_b = ld(g.comp_in_bytes),
                       out_b = ld(g.comp_out_bytes), rej = ld(g.ratio_rejects);
        const uint64_t nfault = ld(g.decomp_faults);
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
            pid, ran, smashProfileName(getSmashProfile()), modeName(), trackingName(), cold);
        put("[smash report]   external mappings (SMASH_TRACK_EXTERNAL): %s\n", vm::teReason());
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
        if (nfault) {
            const uint32_t p50 = rstats::latQuantileUs(0.50), p99 = rstats::latQuantileUs(0.99);
            char p50s[24], p99s[24];
            if (p50 == UINT32_MAX) smash::safe_snprintf(p50s, sizeof(p50s), "> 1 s");
            else smash::safe_snprintf(p50s, sizeof(p50s), "<= %u us", p50);
            if (p99 == UINT32_MAX) smash::safe_snprintf(p99s, sizeof(p99s), "> 1 s");
            else smash::safe_snprintf(p99s, sizeof(p99s), "<= %u us", p99);
            put("[smash report]   decompression faults: %llu, service time p50 %s, p99 %s, mean %.1f us\n",
                (unsigned long long)nfault, p50s, p99s,
                ld(g.fault_ns_sum) / 1000.0 / static_cast<double>(nfault));
        } else {
            put("[smash report]   decompression faults: 0\n");
        }
        put("[smash report]   tracking faults (no decompression): %llu\n",
            (unsigned long long)ld(g.tracking_faults));
        {
            const sysguard::Stats sg = sysguard::stats();
            put("[smash report]   syscall guard: %llu described calls, %llu fallback; %llu page pins, "
                "%llu pins restored a compressed page (with futex pins); fd checks %llu, "
                "fd-specific variants skipped %llu\n",
                (unsigned long long)sg.calls, (unsigned long long)sg.fallback,
                (unsigned long long)sg.pinned_pages,
                (unsigned long long)pin_restores_.load(std::memory_order_relaxed),
                (unsigned long long)sg.fd_checks, (unsigned long long)sg.fd_skipped);
        }
        put("[smash report]   prefetch (%s, max %d): %llu pages on %llu faults; stream hits %llu, "
            "speculative %llu; seen accessed %llu, recompressed with no access seen %llu\n",
            prefetchModeName(), pf_mode_ == PrefetchMode::kFixed ? kPrefetchWindow : pf_max_,
            (unsigned long long)ld(g.pf_pages), (unsigned long long)ld(g.pf_faults),
            (unsigned long long)ld(g.pf_stream_hits), (unsigned long long)ld(g.pf_speculative),
            (unsigned long long)ld(g.pf_touched),
            (unsigned long long)ld(g.pf_wasted));
        put("[smash report]   compressor CPU: %.2f s\n", rstats::compressorCpuNs() / 1e9);

        // Why nothing was compressed, most specific cause first.
        if (observe_) {
            // Observe mode never keeps a blob, by design: the projection is in
            // the [smash observe] line / SMASH_OBSERVE_REPORT, not here.
            put("[smash report]   note: SMASH_MODE=observe compresses nothing by design; "
                "projected savings are in the [smash observe] report.\n");
        } else if (ncomp == 0) {
            if (ps.managed == 0 && isLargeOnlyMode()) {
                put("[smash report]   hint: nothing was compressed because smash managed no pages: with "
                    "SMASH_LARGE_ONLY=1 only allocations over %zu bytes go through smash, and this "
                    "program made none that stayed live. Run without SMASH_LARGE_ONLY to manage small objects too.\n",
                    largeOnlyThreshold());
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
            } else if (ps.managed * kPageSize < (size_t{1} << 20)) {
                put("[smash report]   hint: nothing was compressed; smash manages under 1 MiB in this "
                    "process, so there was little to compress.\n");
            } else {
                put("[smash report]   hint: nothing was compressed because no page stayed idle for %.0f s "
                    "(the working set stayed hot), or the cost model judged idle pages not worth it "
                    "(SMASH_ROI_THRESHOLD; SMASH_PROFILE=memory compresses sooner).\n", cold);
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
        if (observe_ && !obs_final_done_.exchange(true, std::memory_order_acq_rel))
            observeReport(true);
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
        // exchange, not load + store: of two concurrent callers (the
        // high-priority destructor and atexit run in sequence, but exit()
        // on two threads would not) only one may join the threads.
        if (!running_.exchange(false, std::memory_order_acq_rel)) {
            trace_msg("not running, returning early");
            return;
        }
        trace_msg("set running=false");
        work_waker_.notifyAll();
        trace_msg("joining coord_thread...");
        pthread_join(coord_thread_, nullptr);
        trace_msg("coord_thread joined");
        trace_msg("joining helper threads...");
        for (int i = 0; i < helpers_created_; ++i)
            pthread_join(helper_threads_[i], nullptr);
        trace_msg("all helpers joined");
        writeMetricsFile();  // final snapshot (threads joined, counters settled)
        // Compressed pages stay compressed at exit. Decompressing them all
        // here grew RSS to the uncompressed heap size plus the not-yet-
        // trimmed store (Redis: 40 -> 208 MB during a SIGTERM shutdown, an
        // OOM risk under a cgroup cap) and took ~250 ms, for memory the
        // process was about to free anyway. Instead the
        // fault handler stays installed: faults are served in the faulting
        // thread and need only state that lives until exit (the heap is
        // never destroyed), so late accesses (CPython __cxa_finalize, TLS
        // destructors, the SMASH_STATS walk) decompress on demand as they do
        // while running. SMASH_EXIT_DRAIN=1 restores the old full drain and
        // handler uninstall.
        static const bool exit_drain = [] {
            const char* v = std::getenv("SMASH_EXIT_DRAIN");
            return v && v[0] == '1';
        }();
        if (!exit_drain) {
            trace_msg("saving profile...");
            saveProfileFile();
            trace_msg("stop() complete (no drain; fault handler stays)");
            return;
        }
        trace_msg("draining compressed pages...");
        const uint64_t copy_fail_run = uffd_copy_fail_.load(std::memory_order_relaxed);
        drainAllForShutdown();
        trace_msg("drain complete");
        const uint64_t all = uffd_copy_fail_.load(std::memory_order_relaxed);
        // uffd is on by default, so stay quiet unless asked (SMASH_UFFD=1)
        // or something actually failed.
        if (uffd_mode_ && (uffd_verbose_ || all > 0)) {
            char b[128];
            int n = smash::safe_snprintf(b, sizeof(b), "[smash] UFFDIO_COPY failures: %llu while running, %llu in shutdown drain\n",
                                         (unsigned long long)copy_fail_run, (unsigned long long)(all - copy_fail_run));
            if (n > 0) (void)!write(2, b, (size_t)n);
        }
        const uint64_t mb = uffd_moveback_fail_.load(std::memory_order_relaxed);
        if (uffd_mode_ && mb > 0) {
            char b[128];
            int n = smash::safe_snprintf(b, sizeof(b),
                                         "[smash] uffd MOVE-back failures: %llu, restored by fallback: %llu\n",
                                         (unsigned long long)mb,
                                         (unsigned long long)uffd_restore_fallback_.load(std::memory_order_relaxed));
            if (n > 0) (void)!write(2, b, (size_t)n);
        }
        // P3: write the profile file so future runs benefit from this
        // run's per-bucket ratio + cost observations.
        trace_msg("saving profile...");
        saveProfileFile();
        trace_msg("profile saved");
        // Uninstall SIGSEGV/SIGBUS handlers; any further faults take the
        // original disposition (SIG_DFL → terminate, the right behaviour
        // for a real heap-use-after-free in the host application).
        trace_msg("stopping fault handler...");
        if (fault_handler_) fault_handler_->stop();
        // Release the spill mapping + fd. drainAllForShutdown() already
        // decompressed every spilled page back to RW and released its blob, so
        // nothing references the mapping now. The file was unlinked at creation,
        // so closing the fd frees its disk blocks. (BootstrapAlloc metadata is
        // never freed — bounded and process is exiting.)
        if (spill_map_) { munmap(spill_map_, spill_map_size_); spill_map_ = nullptr; }
        if (spill_fd_ >= 0) { close(spill_fd_); spill_fd_ = -1; }
        spill_.reset();
        trace_msg("stop() complete");
    }

    // Manually trigger one compression tick (for testing/manual control)
    void compressTick() { tick(); }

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
    // smash_migrate_hint(): 1 if page `i` is compressed (or being compressed /
    // shadowed) or was restored from compressed within kRestoreMarkTicks.
    // At most `cap` grants per page per restore (see migrate_count_).
    // Cheap pre-check for smash_migrate_hint (two byte loads): could page i
    // grant a hint at all? Most calls (hot pages) answer no here, before the
    // caller pays for the span lookup that sizes the cap.
    const std::atomic<uint64_t>* migBits() const { return mig_bits_; }
    bool migrateCandidate(size_t i) const {
        if (!mig_bits_ || i >= vm_->totalPages()) return false;
        return (mig_bits_[i >> 6].load(std::memory_order_relaxed) >> (i & 63)) & 1;
    }
    bool migrateHint(size_t i, unsigned cap) {
        if (!states_ || !migrate_count_ || i >= vm_->totalPages()) return false;
        if (migrate_count_[i] >= cap) { probeCapHit(i); return false; }
        const PageState st = states_->get(i);
        const bool cold = st == PageState::COMPRESSED || st == PageState::COMPRESSING ||
                          st == PageState::COMPRESSED_SHADOW || restore_mark_[i] != 0;
        if (cold) ++migrate_count_[i];
        return cold;
    }

    // A MISSING fault (SIGBUS) on a page that is no longer tracked but still
    // inside a range smash registered with its uffd: an app thread touched a
    // page in the short window between untracking (munmap / mprotect /
    // mremap / mlock detach) and UFFDIO_UNREGISTER, or between a discard
    // madvise and its zero-fill. The page holds nothing smash owns: map the
    // zero page, exactly what the kernel would have done unregistered.
    // ZEROPAGE fails (ENOENT) on memory not registered with smash's uffd, so
    // an app's own SIGBUS still reaches the app.
    bool strayExternalMissing(uintptr_t addr) {
#ifdef __linux__
        if (!uffd_mode_ || vm::faultSignal() != SIGBUS || ext_uffd_ever_ == 0) return false;
        // In a shared section, re-checked: a raw mremap's pages are untracked
        // at their new address until the reader re-keys them (see the remap
        // note at ext_uffd_); zero-filling one of them would lose it.
        GateGuard g(this, ext_twin_ != nullptr);
        if (g.on && vm_->contains(addr)) return true;  // re-keyed: retry the access
        void* page = reinterpret_cast<void*>(addr & ~(uintptr_t{kPageSize} - 1));
        struct uffdio_zeropage z{};
        z.range.start = reinterpret_cast<uintptr_t>(page);
        z.range.len = kPageSize;
        for (const int fd : {ext_uffd_, uffd_}) {
            if (fd < 0) continue;
            z.zeropage = 0;
            if (syscall(SYS_ioctl, fd, UFFDIO_ZEROPAGE, &z) == 0) return true;
            if (errno == EAGAIN) return true;  // retry the access
            if (errno == EEXIST && wp_scan_) {  // a wp marker left by a zap
                struct uffdio_writeprotect w{};
                w.range.start = reinterpret_cast<uintptr_t>(page);
                w.range.len = kPageSize;
                (void)syscall(SYS_ioctl, fd, UFFDIO_WRITEPROTECT, &w);
                z.zeropage = 0;
                return syscall(SYS_ioctl, fd, UFFDIO_ZEROPAGE, &z) == 0 || errno == EEXIST;
            }
            if (errno == EEXIST) return false;
        }
        return false;
#else
        (void)addr;
        return false;
#endif
    }

    // ── Futex-wait pins ──────────────────────────────────────────────────
    //
    // A thread blocked in futex_wait whose wait is interrupted (a handled
    // signal, a group stop, a ptrace attach/detach) has the wait restarted
    // by the KERNEL (ERESTARTSYS / restart_syscall), and the restart re-reads
    // the futex word with get_user() before blocking again. No user-mode
    // access happens, so the fault handler never runs: on a page smash made
    // inaccessible (uffd MISSING, where UFFD_FEATURE_SIGBUS and
    // UFFD_USER_MODE_ONLY turn the kernel-mode fault into VM_FAULT_SIGBUS, or
    // PROT_NONE in the classic path) the restart fails with EFAULT, which
    // glibc's futex wrappers treat as fatal ("The futex facility returned an
    // unexpected error code"). Valkey's idle bio threads died this way.
    //
    // The pthread / semaphore wait interposers (linux_syscall_wrappers.cpp)
    // pin the pages holding the sync object for the duration of the wait.
    // Pinning takes the page lock, makes the page plain resident memory
    // (settlePinnedLocked), and every path that makes a page inaccessible
    // (compressPage, the read-check / deep-monitoring PROT_NONE arms, the
    // shadow reclaim) checks the pin under that same lock, so once the pin
    // is set no compression or PROT_NONE arm can start on the page.
    std::atomic<uint16_t>* wait_pins_ = nullptr;
    bool waitPinned(size_t i) const {
        return wait_pins_ && wait_pins_[i].load(std::memory_order_relaxed) != 0;
    }
    // App thread, no smash lock held, not in a signal handler. Returns false
    // if addr is not a smash page (nothing to pin).
    bool pinWaitPage(uintptr_t addr, size_t& idx_out) {
        if (!wait_pins_ || !vm_ || !vm_->contains(addr)) return false;
        const size_t i = vm_->pageIndex(addr);
        // An application thread must get its pin (an unpinned futex wait on
        // a reclaimed page fails with EFAULT): wait out a pending fork here.
        ForkGateScope gate(this);
        if (!pinWaitIndexGated(i)) return false;
        idx_out = i;
        return true;
    }
    bool pinWaitIndex(size_t i) {
        if (!wait_pins_ || i >= vm_->totalPages()) return false;
        // settlePinnedLocked restores the page: not across a fork(). The
        // futex-waiter scan (coordinator) skips the page while a fork is
        // pending and pins it on a later scan.
        ForkGateScope gate(this, Try{});
        return gate.ok() && pinWaitIndexGated(i);
    }
    // The caller is inside the fork gate.
    bool pinWaitIndexGated(size_t i) {
        if (!wait_pins_ || i >= vm_->totalPages()) return false;
        locks_->lock(i);
        // Saturates rather than wrapping (65535 waiters on one page): the
        // page stays pinned by the others, this caller holds no pin.
        uint16_t v = wait_pins_[i].load(std::memory_order_relaxed);
        do {
            if (v == UINT16_MAX) { locks_->unlock(i); return false; }
        } while (!wait_pins_[i].compare_exchange_weak(v, static_cast<uint16_t>(v + 1),
                                                      std::memory_order_relaxed));
        settlePinnedLocked(i);
        locks_->unlock(i);
        return true;
    }
    // Pin pages [first, first + n) of the contiguous arena: all (true) or
    // none (false). *settled: every one is plain resident (ACTIVE) or free
    // (EMPTY), so the guard has nothing left to do (sysguard::Hooks::settled).
    // One fork-gate section: a pending fork waits for the whole run, so the
    // caller bounds n. Page locks are taken one at a time, as in pinWaitPage.
    bool pinWaitRun(size_t first, size_t n, bool* settled) {
        *settled = true;
        if (!wait_pins_ || !vm_ || first + n > vm_->totalPages()) return false;
        ForkGateScope gate(this);
        for (size_t k = 0; k < n; ++k) {
            if (!pinWaitIndexGated(first + k)) {
                while (k) unpinWaitPage(first + --k);
                return false;
            }
            const PageState st = states_->get(first + k);
            if (st != PageState::ACTIVE && st != PageState::EMPTY) *settled = false;
        }
        return true;
    }
    void unpinWaitPage(size_t i) {
        if (!wait_pins_ || i >= vm_->totalPages()) return;
        uint16_t v = wait_pins_[i].load(std::memory_order_relaxed);
        while (v && !wait_pins_[i].compare_exchange_weak(v, static_cast<uint16_t>(v - 1),
                                                         std::memory_order_relaxed)) {}
    }

    // The syscall guard's retry for a page it pinned whose settle failed (VMA
    // cap) and that a read did not settle either: a PROT_READ page
    // (ACTIVE_MONITORING, COMPRESSED_SHADOW). Before, the guard wrote one
    // byte of it so the fault handler would make it writable; when the page
    // was freed and decommitted between the guard's check and that write,
    // the write gave the zero page a private frame the allocator believes
    // released (model/SmashGuardTouch.tla, _readfirst_monitor_residual_buggy).
    // Here the decision and the settle are one step under the page lock, the
    // lock the free path's release hook takes for every non-ACTIVE page: a
    // page freed meanwhile is EMPTY and left alone, any other is settled
    // again; nothing is ever written. App thread, the caller holds the pin,
    // no smash lock held.
    enum : int { kResettleDone = 0, kResettleFree = 1, kResettleRetry = 2 };
    int resettlePinnedPage(uintptr_t addr) {
        if (!wait_pins_ || !vm_ || !vm_->contains(addr)) return kResettleDone;
        const size_t i = vm_->pageIndex(addr);
        if (i >= vm_->totalPages()) return kResettleDone;
        ForkGateScope gate(this);  // settlePinnedLocked restores: not across a fork()
        locks_->lock(i);
        int r = kResettleDone;
        if (states_->get(i) == PageState::EMPTY) {
            r = kResettleFree;
        } else {
            settlePinnedLocked(i);
            if (states_->get(i) != PageState::ACTIVE) r = kResettleRetry;
        }
        locks_->unlock(i);
        return r;
    }

    // ── Fresh blocks the kernel can write (#malloc-kernel-write) ─────────
    //
    // malloc could return a block on a page that is not plain resident RW
    // memory: a refill (Slab::allocateBatch) consumes a fallback slot on a
    // COMPRESSED or cooling page when its span has no warm one (and TAP's
    // sparse-page exception refills cold, nearly empty pages on purpose),
    // and a slot that sat in a thread cache while its page cooled is handed
    // out by the lean malloc with no check at all. The application's first
    // user-mode access faults and is served; a first write by the kernel
    // from inside libc (glibc's pthread_getattr_np: realloc(NULL, 32), then
    // an internal sched_getaffinity into it; every HotSpot thread start)
    // gets EFAULT. Measured on master: half of the fresh malloc(16..64) and
    // realloc(NULL, 16..64) blocks after the heap went cold, both modes.
    //
    // Two halves, neither adding an instruction to the lean malloc / free:
    //  * settleAllocPage (ThreadCache::refill, every page of the batch):
    //    set the page's alloc hold, write-touch one byte of the block in user
    //    mode (a fault restores the page as for any access), fence, and if
    //    the page is still not ACTIVE settle it under its lock and retry.
    //  * the cached-slot scan (coordinator, each tick after Phase 1;
    //    ThreadCache::markCachedLanes): every non-empty lane that is not
    //    stale is marked stale (kStaleBit) and its slots' pages are held for
    //    this tick (holdCachedRange; restored if not ACTIVE). The owner's
    //    next lean malloc or free on a stale lane fails its compare and takes
    //    the slow path, which settles the lane's slots (settleStaleLane) and
    //    clears the bit. A lane still stale a tick later is left alone: its
    //    pages may be compressed, since the owner settles them before it
    //    hands one out.
    // A held page is skipped by every transition that makes an ACTIVE page
    // inaccessible: compressPage (and hence the shadow and Phase B),
    // armReadCheck, escalateToDeepMonitoring and the Phase 3 PROT_READ arm.
    // Phase 1 uses up one tick of the hold and restarts the cold streak.
    // settleAllocPage returns only while at most one Phase 1 pass has used
    // the hold it stored (else it stores it again: the thread may have been
    // descheduled in between), so with 3 ticks a refilled block stays
    // kernel-writable until at least the second Phase 1 pass after malloc
    // returns, on every config; 2 is not enough under Phase 3, which arms
    // regardless of coldness (model/SmashAllocSettle.tla, model/README.md).
    // Residual windows of the cached-slot half: a slot freed into a lane
    // after the scan and popped before the next one is not settled
    // (compressed before the kernel write only at floor <= close + 1, i.e.
    // SMASH_COLD_TIMEOUT_SEC <= 2, or armed under Phase 3); and an owner
    // preempted for more than a tick between its load and its store of a
    // lane count can drop the bit. SMASH_ALLOC_SETTLE=0 turns both halves
    // off (negative control).
    static constexpr uint8_t kAllocHoldTicks = 3;
    static constexpr uint8_t kScanHoldTicks = 1;  // a lane just marked stale
    std::atomic<uint8_t>* alloc_hold_ = nullptr;
    bool allocSettleOn() const { return alloc_hold_ != nullptr; }
    bool allocHeld(size_t i) const {
        return alloc_hold_ && alloc_hold_[i].load(std::memory_order_relaxed) != 0;
    }
    std::atomic<uint64_t> alloc_settle_locked_{0};  // pages settled under the lock
    std::atomic<uint64_t> tc_hold_settled_{0};      // cached-slot pages restored by the scan
    // App thread, no smash lock held, not in a signal handler. `b` is a byte
    // of a block this thread was just handed (so writing it is the caller's
    // right; the fetch_or changes nothing).
    void settleAllocPage(uintptr_t b) {
        if (!alloc_hold_ || !vm_ || !vm_->contains(b)) return;
        const size_t i = vm_->pageIndex(b);
        if (i >= vm_->totalPages()) return;
        for (int attempt = 0;; ++attempt) {
            alloc_hold_[i].store(kAllocHoldTicks, std::memory_order_relaxed);
            // User-mode write: a PROT_NONE / PROT_READ / uffd-MISSING page
            // faults here and the handler makes it plain RW (as the first
            // application store would). seq_cst: also the fence that orders
            // the hold store before the state load (the allocator half of
            // the handshake in compressPage / armReadCheck / Phase 3).
            __atomic_fetch_or(reinterpret_cast<uint8_t*>(b), uint8_t{0}, __ATOMIC_SEQ_CST);
#if !defined(__x86_64__)
            std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
            const PageState st = states_->get(i);
            if (st == PageState::ACTIVE || st == PageState::EMPTY) {
                // At most one Phase 1 pass since the store: the hold covers
                // the next full tick. Else store it again.
                if (alloc_hold_[i].load(std::memory_order_relaxed) + 1 >= kAllocHoldTicks) return;
                continue;
            }
            // Still not plain RW: a uffd shadow page (writable, so the touch
            // did not fault, but Phase B would MOVE it away), a page in
            // COMPRESSING, or a protection the fault path did not undo.
            // Decide and settle under the page lock, as a pin does.
            {
                ForkGateScope gate(this);  // a restore: not across a fork()
                locks_->lock(i);
                settlePinnedLocked(i);
                locks_->unlock(i);
            }
            alloc_settle_locked_.fetch_add(1, std::memory_order_relaxed);
            if (attempt > 0) sched_yield();  // COMPRESSING: let it finish
        }
    }
    // Coordinator, after Phase 1 and before Phase B / Phase 2 / Phase 3.
    // [lo, hi) is a slot some thread's cache holds.
    void holdCachedRange(uintptr_t lo, uintptr_t hi) {
        for (uintptr_t pg = lo & ~(uintptr_t{kPageSize} - 1); pg < hi; pg += kPageSize) {
            const uintptr_t b = pg < lo ? lo : pg;
            if (!vm_->contains(b)) continue;
            const size_t i = vm_->pageIndex(b);
            if (i >= vm_->totalPages()) continue;
            // One tick (Phase 2 / 3 of this tick), never lowering a refill's hold.
            if (alloc_hold_[i].load(std::memory_order_relaxed) < kScanHoldTicks)
                alloc_hold_[i].store(kScanHoldTicks, std::memory_order_relaxed);
            const PageState st = states_->get(i);
            if (st == PageState::ACTIVE || st == PageState::EMPTY) continue;
            // Compressed (or monitored) while cached: restore it now, as the
            // futex-waiter scan does. Never wait at the fork gate or on a
            // page lock here; a busy page is retried on the next tick.
            ForkGateScope gate(this, Try{});
            if (!gate.ok() || !locks_->tryLock(i)) continue;
            settlePinnedLocked(i);
            locks_->unlock(i);
            tc_hold_settled_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    void scanThreadCaches() {
        if (!alloc_hold_) return;
        ThreadCache::markCachedLanes([this](uintptr_t p, size_t sz) { holdCachedRange(p, p + sz); });
    }
#ifdef SMASH_TEST_HOOKS
    // tests/guard_settle_retry_test.cpp: arm the page holding `a` PROT_READ /
    // ACTIVE_MONITORING the way Phase 3 does (under the page lock, only an
    // unpinned ACTIVE page). True if armed.
    bool testArmReadOnly(uintptr_t a) {
        if (!vm_ || !states_ || !locks_ || !vm_->contains(a)) return false;
        const size_t i = vm_->pageIndex(a);
        locks_->lock(i);
        bool ok = false;
        if (!waitPinned(i) && states_->get(i) == PageState::ACTIVE &&
            vm::protectPages(vm_->pageAddress(i), kPageSize, true, false)) {
            states_->set(i, PageState::ACTIVE_MONITORING);
            ok = true;
        }
        locks_->unlock(i);
        return ok;
    }
#endif

    // ── Futex-waiter scan (#147) ─────────────────────────────────────────
    //
    // The pthread / sem / syscall() interposers pin a futex word's page for
    // the duration of a wait, but a futex syscall issued inline (glibc's
    // internal lll_lock, e.g. a stdio FILE lock; statically linked code;
    // other runtimes) never passes through them, and glibc's internal lock
    // aborts on the EFAULT just like the pthread wrappers. And a ROBUST mutex
    // is touched by the kernel when its holder dies (handle_futex_death
    // get_user()s the word; on EFAULT it gives up, so the next locker waits
    // forever instead of getting EOWNERDEAD), long after the holder last
    // touched the page.
    //
    // Once per tick (spaced out when a scan is expensive, see below), after
    // Phase 1 and before Phase B / Phase 2 can reclaim anything, read every thread's /proc/self/task/<tid>/syscall (the
    // syscall and arguments of a thread blocked in one; "running" otherwise)
    // and its robust list (get_robust_list + process_vm_readv), and keep the
    // pages under any blocking futex word / held robust mutex pinned until a
    // later scan no longer finds them. pinWaitIndex restores a page that is
    // already compressed. Not race-free like the interposers: a thread that
    // blocks on a word whose page was already cold during the tick that
    // compresses it is uncovered until the next scan (one tick), but a
    // waiter normally writes the word just before blocking, which restarts
    // the page's cold streak, so the scan sees it long before it is
    // eligible again. SMASH_WAIT_SCAN=0 disables it.
#ifdef __linux__
    static constexpr int kScanPinMax = 4096;
    size_t* scan_pins_ = nullptr;  // sorted page indices pinned by the scan
    size_t* scan_new_ = nullptr;
    int scan_pin_n_ = 0;
    int cfg_wait_scan_ = -1;       // -1: not yet read
    uint64_t scan_ns_total_ = 0, scans_ = 0;
    uint32_t scan_skip_ = 0;       // ticks to skip before the next scan

    void scanAddWord(uintptr_t a, int& n) {
        if (!a || !vm_->contains(a) || n >= kScanPinMax) return;
        const size_t i = vm_->pageIndex(a);
        if (i < vm_->totalPages()) scan_new_[n++] = i;
    }
    static bool scanRead(void* dst, uintptr_t src, size_t len) {
        struct iovec l{dst, len}, r{reinterpret_cast<void*>(src), len};
        return syscall(SYS_process_vm_readv, getpid(), &l, 1, &r, 1, 0) == static_cast<long>(len);
    }
    // Words of a held robust mutex list. A node on a reclaimed page cannot
    // be read (process_vm_readv: EFAULT); that node's own word is already
    // added, so pin it now and re-read it once.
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
                if (!vm_->contains(e) || !pinWaitIndex(vm_->pageIndex(e))) return;
                const bool ok = scanRead(&next, e, sizeof(next));
                unpinWaitPage(vm_->pageIndex(e));  // the set below holds it
                if (!ok) return;
            }
            e = next;
        }
    }
    void scanFutexWaiters() {
        if (cfg_wait_scan_ < 0) {
            const char* v = std::getenv("SMASH_WAIT_SCAN");
            cfg_wait_scan_ = (v && v[0] == '0') ? 0 : 1;
        }
        if (!cfg_wait_scan_ || !wait_pins_) return;
        // Cost is ~19 us per thread on the x86-64 test host (12.5 of it the /proc read).
        // Keep it near 1% of a 1 s tick: a scan that took longer than 10 ms
        // spaces the next ones out, but never beyond half the cold floor,
        // so a waiter is still seen before its page can turn cold.
        if (scan_skip_ > 0) { --scan_skip_; return; }
        if (!scan_pins_) {
            scan_pins_ = bootstrapArray<size_t>(kScanPinMax, "futex_scan_pins");
            scan_new_ = bootstrapArray<size_t>(kScanPinMax, "futex_scan_pins");
        }
        const uint64_t t0 = pstats::monoNs();
        const int dfd = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/task",
                                                 O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (dfd < 0) return;
        const long self = syscall(SYS_gettid);
        int n = 0;
        alignas(8) char dents[4096];
        for (;;) {
            const long got = syscall(SYS_getdents64, dfd, dents, sizeof(dents));
            if (got <= 0) break;
            for (long off = 0; off < got;) {
                auto* d = reinterpret_cast<struct dirent64*>(dents + off);
                off += d->d_reclen;
                const long tid = std::atol(d->d_name);
                if (tid <= 0 || tid == self) continue;
                char path[48], buf[256];
                smash::safe_snprintf(path, sizeof(path), "%ld/syscall", tid);
                const int fd = static_cast<int>(syscall(SYS_openat, dfd, path, O_RDONLY | O_CLOEXEC));
                if (fd >= 0) {
                    const long r = syscall(SYS_read, fd, buf, sizeof(buf) - 1);
                    syscall(SYS_close, fd);
                    if (r > 0) {
                        buf[r] = 0;
                        // "<nr> 0x<a0> 0x<a1> ... 0x<sp> 0x<pc>", or "running" / "-1 ..."
                        char* q = buf;
                        const long nr = std::strtol(q, &q, 10);
                        unsigned long a[6] = {};
                        for (int k = 0; k < 6; ++k) a[k] = std::strtoul(q, &q, 16);
                        if (nr == SYS_futex) {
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
        std::sort(scan_new_, scan_new_ + n);
        n = static_cast<int>(std::unique(scan_new_, scan_new_ + n) - scan_new_);
        // Pin what is new, unpin what is gone (both lists sorted).
        int i = 0, j = 0;
        while (i < n || j < scan_pin_n_) {
            if (j >= scan_pin_n_ || (i < n && scan_new_[i] < scan_pins_[j])) {
                if (!pinWaitIndex(scan_new_[i])) scan_new_[i] = SIZE_MAX;  // saturated: not ours
                ++i;
            } else if (i >= n || scan_pins_[j] < scan_new_[i]) {
                unpinWaitPage(scan_pins_[j++]);
            } else {
                ++i; ++j;
            }
        }
        int m = 0;
        for (int k = 0; k < n; ++k)
            if (scan_new_[k] != SIZE_MAX) scan_pins_[m++] = scan_new_[k];
        scan_pin_n_ = m;
        const uint64_t dt = pstats::monoNs() - t0;
        scan_ns_total_ += dt;
        ++scans_;
        const uint64_t want = dt / (10ull * 1000 * 1000);  // extra ticks to skip
        const uint32_t floor = effectiveColdFloor(ROIConfig::instance().cold_ticks_floor);
        const uint64_t cap = floor >= 4 ? floor / 2 - 1 : 0;
        scan_skip_ = static_cast<uint32_t>(want < cap ? want : cap);
    }
#else
    void scanFutexWaiters() {}
#endif
private:
    // Page lock held, page pinned: leave it plain resident and readable by
    // the kernel. A restore that fails (VMA cap) leaves the page as it was;
    // the caller's touch after unlocking then faults it in the usual way.
    // Pins (syscall guard, futex waits) that restored a compressed page.
    std::atomic<uint64_t> pin_restores_{0};
    void settlePinnedLocked(size_t i) {
        void* a = vm_->pageAddress(i);
        if (!a) return;
        switch (states_->get(i)) {
        case PageState::COMPRESSED:
            if (restoreCompressedLocked(i, a)) pin_restores_.fetch_add(1, std::memory_order_relaxed);
            break;
        case PageState::COMPRESSED_SHADOW:
            // Still mapped and authoritative: drop the blob, keep the page.
            if (!uffdPage(i) || prot_none_[i]) {
                if (!makeResidentPageWritable(i, a)) break;
            }
            discardShadowLocked(i);
            break;
        case PageState::ACTIVE_MONITORING:
            // Armed PROT_READ / PROT_NONE (or idle-bit, where this is a
            // same-protection no-op).
            if (makeResidentPageWritable(i, a)) states_->set(i, PageState::ACTIVE);
            break;
        default:
            break;
        }
    }
    // Page lock held, COMPRESSED_SHADOW and accessible: back to ACTIVE.
    void discardShadowLocked(size_t i) {
        if (deferred_pending_) deferred_pending_[i].store(false, std::memory_order_release);
        releaseBlob(i);
        compressed_[i] = {};
        if (shadow_tick_) shadow_tick_[i] = 0;
        if (page_tier_) page_tier_[i] = kTierNone;
        cold_count_[i] = 0;
        pstats::onExit(i, pstats::kShadowDiscard);
        states_->set(i, PageState::ACTIVE);
    }
public:

    bool handleFault(uintptr_t addr) {
        // fork() must not land inside a restore (util/fork_gate.h). A fault
        // on a page this thread already holds locked (smash's own access)
        // never waits: it cannot be inside a restore of that page, and the
        // fork prepare's uffd scan could be waiting for that lock.
        if (vm_->contains(addr) && locks_->heldByThisThread(vm_->pageIndex(addr)))
            return handleFaultTimed(addr);
        ForkGateScope gate(this);
        return handleFaultTimed(addr);
    }
    bool handleFaultTimed(uintptr_t addr) {
        // Health accounting for the watchdog / SLO controller / kill-switch
        // status: relaxed counters, plus clock_gettime (async-signal-safe)
        // around the fault only when SMASH_WATCHDOG_P99_US asks for it.
        const uint64_t t0 = cfg_fault_timing_ ? pstats::monoNs() : 0;
        const bool handled = handleFaultImpl(addr);
        if (handled) {
            h_faults_.fetch_add(1, std::memory_order_relaxed);
            recordFaultLatency(t0);
        }
        return handled;
    }

    bool handleFaultImpl(uintptr_t addr) {
        if (!vm_->contains(addr)) return strayExternalMissing(addr);

        size_t page_idx = vm_->pageIndex(addr);

        // Reentrancy guard. compressPage / recompressPage hold the
        // per-page lock while doing memcpy after PROT_READ. If the
        // memcpy SIGSEGVs on the same thread (TLB inconsistency or an
        // underlying smash state-machine bug), the signal handler
        // runs on that same thread; calling locks_->lock(page_idx)
        // would self-deadlock on the non-recursive spinlock.  Detect
        // and bail so the SIGSEGV propagates with a real backtrace.
        if (locks_->heldByThisThread(page_idx)) {
            // uffd: smash itself touched a MISSING page it holds locked (not
            // a dropped one: those are COMPRESSED). Zero-fill and go on.
            if (uffdFault(page_idx) && states_->get(page_idx) != PageState::COMPRESSED) {
                uffdResolve(vm_->pageAddress(page_idx), page_idx);
                return true;
            }
            return false;
        }

        const uint64_t pst_t0 = pstats::enabled() ? pstats::monoNs() : 0;
        // Fault-service latency for SMASH_REPORT / SMASH_METRICS_FILE: from
        // here (lock wait included) to the end of prefetch. clock_gettime is
        // async-signal-safe and a vDSO call on Linux.
        const uint64_t rs_t0 = rstats::monoNs();
        locks_->lock(page_idx);

        // A discard the app made with a raw madvise (REMOVE event): zero,
        // never the old contents.
        if (zapPendingLocked(page_idx, uffdFault(page_idx))) {
            locks_->unlock(page_idx);
            return true;
        }
        PageState st = states_->get(page_idx);

        switch (st) {
        case PageState::COMPRESSED: {
            // Clear deferred-madvise pending BEFORE the state transitions
            // out of COMPRESSED. The per-page lock is held; the sweeper
            // tryLock+recheck will observe the cleared bit (or skip the
            // page entirely because state is no longer COMPRESSED).
            bool was_pending = false;
            if (deferred_pending_) {
                was_pending = deferred_pending_[page_idx].exchange(
                    false, std::memory_order_acq_rel);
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
            const size_t dec_got = engine_->decompressWithDCtx(
                slotDCtx(slot),
                compressed_[page_idx].data, fault_slots_[slot].buf,
                compressed_[page_idx].compressedSize(), kPageSize,
                algo, sc);
            // A short decompression is data loss; the watchdog fails open on
            // it when SMASH_WATCHDOG_DECOMP_FAIL=N is set (opt-in).
            if (dec_got != kPageSize) [[unlikely]]
                h_decomp_fail_.fetch_add(1, std::memory_order_relaxed);
            h_decomp_faults_.fetch_add(1, std::memory_order_relaxed);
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
            // VMA cap: restoring one page in the middle of an inaccessible
            // run splits its VMA (+2). Scattered faults (e.g. interpreter
            // teardown freeing every object) ratchet the count to
            // vm.max_map_count that way; past it the single-page mprotect
            // fails. Near the cap, restore the page's run up to its nearer
            // end (restoreNearCap: no net new VMA). At the cap, restore the
            // whole VMA (needs no split, merges with RW neighbors).
            const void* buf = fault_slots_[slot].buf;
            // A page whose neighbors are both plain RW is alone in its VMA:
            // the single-page restore merges, so skip the /proc/self/maps scan.
            bool restored;
            if (uffdPage(page_idx)) {
                restored = restorePageContents(page_addr, buf, page_idx);
            } else {
                const int split = inaccessibleNeighbors(page_idx);
                const bool near_cap = split > 0 && vma_near_cap_.load(std::memory_order_relaxed);
                restored = near_cap && restoreNearCap(page_idx, buf);
                if (!restored) {
                    restored = restorePageContents(page_addr, buf, page_idx);
                    if (restored) noteFaultSplits(split);
                }
                if (!restored) restored = restoreWholeVma(page_idx, buf);
            }
            releaseFaultSlot(slot);
            if (!restored) {
                // Could not make the page accessible (a neighbor in its VMA
                // was busy). Leave it COMPRESSED with its blob intact so the
                // access re-faults and retries. The old code released the
                // blob and marked the still-inaccessible page ACTIVE, which
                // no later fault could repair.
                if (was_pending)
                    deferred_pending_[page_idx].store(true, std::memory_order_release);
                locks_->unlock(page_idx);
#ifdef __linux__
                syscall(SYS_sched_yield);
#endif
                return true;
            }

#ifdef SMASH_TEST_HOOKS
            testNoteRestored(reinterpret_cast<uintptr_t>(page_addr));
            testStall(kWhereFault, kPointRestored, reinterpret_cast<uintptr_t>(page_addr));
#endif
            // Release compressed blob (sharded store)
            releaseBlob(page_idx);
            compressed_[page_idx] = {};
            if (page_tier_) page_tier_[page_idx] = kTierNone;
#ifdef SMASH_TEST_HOOKS
            testStall(kWhereFault, kPointReleased, reinterpret_cast<uintptr_t>(page_addr));
#endif

#ifdef SMASH_RETENTION_TRACE
            rtrace::onExit(page_idx, vm::faultWasWrite() == 0 ? pstats::kRefaultRead
                                                              : pstats::kRefaultWrite,
                           comp_age_ ? static_cast<uint32_t>(comp_age_[page_idx]) : 0u);
#endif
            if (pst_t0) [[unlikely]] {
                pstats::onExit(page_idx, vm::faultWasWrite() == 0
                                             ? pstats::kRefaultRead
                                             : pstats::kRefaultWrite);
                pstats::g.decomp_ns.fetch_add(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        dec_t1 - dec_t0).count(), std::memory_order_relaxed);
            }
            states_->set(page_idx, PageState::ACTIVE);
            cold_count_[page_idx] = refaultColdStart();
            if (restore_mark_) { restore_mark_[page_idx] = restoreMarkTicks(); migBitSet(page_idx); migrate_count_[page_idx] = 0; if (probed_) probed_[page_idx] = 0; }
            if (pf_mark_) pf_mark_[page_idx] = 0;
            compress_fail_count_[page_idx] = 0;  // access → verdict stale
            locks_->unlock(page_idx);
            if (pst_t0) [[unlikely]]
                pstats::g.fault_ns.fetch_add(pstats::monoNs() - pst_t0,
                                             std::memory_order_relaxed);

            // Recompression-thrash signal. The act of faulting back from
            // COMPRESSED is direct evidence the page was hotter than we
            // thought; bump the per-page count and feed the per-bucket EMA
            // so phase2 backs off on this page (and on fresh pages from the
            // same allocation site) the next round.
            //
            // Only a refault that comes SOON after reclaim is thrash (within
            // thrash_window_ ticks spent COMPRESSED; see config.h "Thrash
            // classification"). A page that stayed compressed past the
            // window paid for its compression; one random touch of it must
            // not lengthen its next cold wait, nor its bucket's. Nor is a
            // refault that is part of a sequential stream (a scan reads each
            // page once): decided after prefetch, below.
            const bool soon = thrashRefault(page_idx);
            size_t thrash_bidx = SIZE_MAX;
            uint8_t prev_rc = recompress_count_[page_idx];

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
            //
            // Same lookup gives us (arena, size_class) for the bucket EMA
            // update — do both in one Span fetch.
            bool is_external = page_idx >= vm_->contigPages();
            if (is_external) {
                // External page thrashed — mark for profile persistence so
                // future runs skip external pages entirely.
                external_pages_hot_.store(true, std::memory_order_relaxed);
            }
            if (page_map_) {
                Span* sp = page_map_->get(reinterpret_cast<uintptr_t>(page_addr));
                if (sp) {
                    // Slab-only feedback (decompressed_fn_ keys on real
                    // slab size_class for the heap's adaptive-cap tables).
                    if (decompressed_fn_ && !sp->is_large &&
                        sp->size_class < kNumClasses) {
                        decompressed_fn_(page_idx, sp->arena_id, sp->size_class,
                                         decompressed_ctx_);
                    }
                    // Unified bucket for the rc-ema and time-budget tables —
                    // large allocs land in the kNumClasses+log2(pages) slot.
                    uint8_t sc_b = sp->is_large
                        ? largeSizeClass(sp->page_count)
                        : sp->size_class;
                    // An eager fill page that refaults says the page was not
                    // write-once; it must not lengthen the cold wait of the
                    // whole bucket (that delayed SQLite's normal cold wave by
                    // ~13 s after its hot rows were eagerly compressed).
                    const bool eager_page = fill_mark_ && fill_mark_[page_idx] == kFillEagerDone;
                    if (sc_b < kTotalBucketsPerArena && !eager_page) {
                        size_t bidx = statsIndex(sp->arena_id, sc_b);
                        if (bidx < kBucketTableLen &&
                            !ROIConfig::instance().thrash_backoff_legacy) {
                            bucket_refault_win_[bidx].fetch_add(1, std::memory_order_relaxed);
                            thrash_bidx = bidx;
                        }
                        if (bidx < kBucketTableLen) {
                            // EMA α=1/4, ×256 fixed-point. Relaxed atomics; tearing
                            // on the EMA is acceptable. Drives the bucket bias
                            // only under SMASH_THRASH_BACKOFF_LEGACY=1.
                            uint16_t old = bucket_rc_ema_x256_[bidx].load(std::memory_order_relaxed);
                            uint16_t sample_x256 = static_cast<uint16_t>(prev_rc + 1) * 256;
                            uint8_t cnt = bucket_rc_count_[bidx].load(std::memory_order_relaxed);
                            uint16_t neu = (cnt == 0)
                                ? sample_x256
                                : static_cast<uint16_t>(static_cast<int32_t>(old)
                                    + (static_cast<int32_t>(sample_x256) - static_cast<int32_t>(old)) / 4);
                            bucket_rc_ema_x256_[bidx].store(neu, std::memory_order_relaxed);
                            if (cnt < 64)
                                bucket_rc_count_[bidx].store(cnt + 1, std::memory_order_relaxed);

                            // Time-budget: charge decompress wall-time against
                            // the bucket. Worker 0 is the canonical sink since
                            // we can't know which worker compressed this page.
                            // recomputeMarginalEfficiency aggregates across
                            // workers, so it doesn't matter where we land.
                            workers_[0].sc_stats[bidx].time_cost_total_us.fetch_add(
                                dec_us, std::memory_order_relaxed);
                            // v6 profile: track decompression for thrash rate
                            workers_[0].sc_stats[bidx].decompress_count.fetch_add(
                                1, std::memory_order_relaxed);
                        }
                    }
                }
            }

            // Prefetch compressed neighbours (policy: prefetchWindow)
            const bool stream = prefetchAfterFault(page_idx);

            // Thrash = soon after reclaim AND not a sequential stream. The
            // adaptive prefetcher's stream table decides streams; without it
            // (SMASH_PREFETCH=off/fixed) a neighbour restored this very tick
            // stands in (a scan's previous page, or its prefetch window).
            bool in_stream = stream;
            if (!in_stream && pf_mode_ != PrefetchMode::kAdaptive && restore_mark_) {
                const uint8_t now_mark = restoreMarkTicks();
                in_stream = (page_idx > 0 && restore_mark_[page_idx - 1] == now_mark) ||
                            (page_idx + 1 < vm_->totalPages() && restore_mark_[page_idx + 1] == now_mark);
            }
            const bool thrash = soon && (!in_stream || ROIConfig::instance().thrash_backoff_legacy);
            (thrash ? refaults_thrash_ : refaults_benign_)
                .fetch_add(1, std::memory_order_relaxed);
            if (thrash) {
                if (prev_rc < 255) recompress_count_[page_idx] = static_cast<uint8_t>(prev_rc + 1);
                if (thrash_bidx != SIZE_MAX)
                    bucket_thrash_win_[thrash_bidx].fetch_add(1, std::memory_order_relaxed);
            }

            rstats::recordDecompressFault(rstats::monoNs() - rs_t0);
            return true;
        }

        case PageState::COMPRESSING: {
            // TLA+ model proves this is unreachable: fault handler acquires
            // the page lock, but compressor holds it during COMPRESSING.
            // Verified unreachable via TLA+ model checking and
            // 576 benchmark runs with __builtin_trap() (zero crashes).
            // Retained as defensive fallback.
            void* page_addr = vm_->pageAddress(page_idx);
            if (uffdFault(page_idx)) {
                uffdResolve(page_addr, page_idx);
            } else if (!vm::commitPages(page_addr, kPageSize)) {
                vm::remapPages(page_addr, kPageSize, true, true);
            }
            states_->set(page_idx, PageState::ACTIVE);
            cold_count_[page_idx] = 0;
            compress_fail_count_[page_idx] = 0;
            locks_->unlock(page_idx);
            return true;
        }

        case PageState::ACTIVE_MONITORING: {
            void* page_addr = vm_->pageAddress(page_idx);
            if (uffdFault(page_idx)) {
                uffdResolve(page_addr, page_idx);
            } else if (!makeResidentPageWritable(page_idx, page_addr)) {
                // VMA cap, neighbor busy: stay monitored, re-fault, retry.
                locks_->unlock(page_idx);
#ifdef __linux__
                syscall(SYS_sched_yield);
#endif
                return true;
            }
            accessed_[page_idx].store(true, std::memory_order_relaxed);
            states_->set(page_idx, PageState::ACTIVE);
            locks_->unlock(page_idx);
            rstats::noteTrackingFault();
            return true;
        }

        case PageState::ACTIVE: {
            // Race: Phase 3's batched mprotect(PROT_READ) can overwrite a
            // per-page PROT_RW restoration done by a concurrent fault handler.
            void* page_addr = vm_->pageAddress(page_idx);
            rstats::noteTrackingFault();
            if (uffdFault(page_idx)) {
                // MISSING page (first touch / decommitted).
                uffdResolve(page_addr, page_idx);
                locks_->unlock(page_idx);
                return true;
            }
            bool writable = makeResidentPageWritable(page_idx, page_addr);
            locks_->unlock(page_idx);
#ifdef __linux__
            if (!writable) syscall(SYS_sched_yield);  // VMA cap: retry
#else
            (void)writable;
#endif
            return true;
        }

        case PageState::COMPRESSED_SHADOW: {
            // Page was still accessible (PROT_RW or PROT_READ from Phase 3).
            // Fault means Phase 3 set PROT_READ and a write occurred.
            // Discard the shadow blob, restore to ACTIVE.
            void* page_addr = vm_->pageAddress(page_idx);
            if (uffdFault(page_idx)) uffdResolve(page_addr, page_idx);  // racing MISSING
            else vm::protectPages(page_addr, kPageSize, true, true);
            releaseBlob(page_idx);
            compressed_[page_idx] = {};
            if (shadow_tick_) shadow_tick_[page_idx] = 0;
            if (page_tier_) page_tier_[page_idx] = kTierNone;
            cold_count_[page_idx] = 0;
            compress_fail_count_[page_idx] = 0;  // write → contents changed
            if (recompress_count_[page_idx] < 255)
                recompress_count_[page_idx]++;
            pstats::onExit(page_idx, pstats::kShadowDiscard);
            states_->set(page_idx, PageState::ACTIVE);
            locks_->unlock(page_idx);
            rstats::noteTrackingFault();
            return true;
        }

        default:
            if (uffdFault(page_idx) && page_idx < vm_->committedPages()) {
                // EMPTY / never-tracked page in the registered arena: a
                // first touch arrives as a MISSING fault.
                uffdResolve(vm_->pageAddress(page_idx), page_idx);
                locks_->unlock(page_idx);
                rstats::noteTrackingFault();
                return true;
            }
            locks_->unlock(page_idx);
            return false;
        }
    }

    // Release any compressed data for a range of pages (called during span release)
    // ── External-page lifecycle (SMASH_TRACK_EXTERNAL) ────────────────────
    //
    // An application (or a bundled allocator: jemalloc, mimalloc, CPython's
    // obmalloc) keeps operating on memory smash has registered — and possibly
    // compressed — with mmap/munmap/madvise/mprotect/mremap. The interposers
    // call detachExternalRange BEFORE the real syscall so smash's view of each
    // page is settled first:
    //
    //   kUnmap   munmap: free the blob, untrack, recycle the slot. (Before,
    //            the blob leaked and the slot was never reused.)
    //   kPurge   madvise(DONTNEED/FREE/REMOVE): the app is discarding the
    //            contents. Free the blob and make a compressed page accessible
    //            again so the app's madvise acts on it. Stays tracked (the
    //            allocator will reuse the range). Without this, a later access
    //            decompressed the STALE blob over a page the app had purged —
    //            jemalloc treats DONTNEED'd extents as zeroed, so calloc
    //            returned old data.
    //   kRestore mprotect / mremap / MAP_FIXED-over: the app changes the
    //            mapping itself. Put the real contents back (decompress via the
    //            fault path), then untrack and recycle. Without this the app's
    //            mprotect(PROT_READ) exposed a decommitted (zero) page, mremap
    //            moved a PROT_NONE page whose blob was then orphaned, and an
    //            app guard page (PROT_NONE) was compressed and came back zero.
    //
    // Returns the number of pages that were tracked. Runs on an application
    // thread outside any signal handler; takes only per-page locks (and
    // VmRegion's leaf track_lock_), so lock order matches handleFault.
    enum class ExtDetach : uint8_t { kUnmap, kPurge, kRestore };

    // Detaches hold per-page locks and change page state: the fork gate
    // keeps fork() out of them (their nested handleFault passes it).
    using DetachGate = ForkGateScope;

    // Pages leaving tracking whose range is registered with smash's uffd
    // (kRestore: mprotect / mremap / MAP_FIXED / mlock / sigaltstack /
    // madvise(WIPEONFORK...) / an app's own UFFDIO_REGISTER) are unregistered
    // after the detach, before the app's syscall: an untracked page left
    // registered for MISSING faults would turn the app's next madvise
    // (DONTNEED) into a kernel-mode EFAULT trap. Address-contiguous runs, one
    // UFFDIO_UNREGISTER each (no page lock held).
    struct UnregRun {
        CompressorThread* t;
        uintptr_t lo = 0, hi = 0;
        bool ext = false;  // run registered on ext_uffd_ (kExtMiss)
        void add(uintptr_t a, bool on_ext = false) {
            if (hi == a && on_ext == ext) { hi += kPageSize; return; }
            flush();
            lo = a; hi = a + kPageSize; ext = on_ext;
        }
        void flush() {
            if (hi > lo) t->uffdUnregister(lo, hi - lo, ext);
            lo = hi = 0;
        }
        ~UnregRun() { flush(); }
    };
    void uffdUnregister(uintptr_t lo, size_t len, bool ext = false) {
#ifdef __linux__
        const int fd = (ext && ext_uffd_ >= 0) ? ext_uffd_ : uffd_;
        if (fd < 0) return;
        struct uffdio_range r{};
        r.start = lo;
        r.len = len;
        (void)syscall(SYS_ioctl, fd, UFFDIO_UNREGISTER, &r);
#else
        (void)lo; (void)len; (void)ext;
#endif
    }

    size_t detachExternalRange(uintptr_t start, uintptr_t end, ExtDetach mode) {
        if (!vm_ || !states_ || !locks_) return 0;
        DetachGate gate(this);
        const size_t contig = vm_->contigPages();
        UnregRun ur{this};
        size_t n = 0;
        for (uintptr_t p = start; p < end; p += kPageSize) {
            size_t idx = vm_->pageIndex(p);
            if (idx == 0 || idx < contig) continue;  // not an external page
            uint8_t reg = 0;
            if (detachExternalPage(p, idx, mode, &reg)) ++n;
            if (mode == ExtDetach::kRestore && (reg & (kExtMiss | kExtWp))) ur.add(p, (reg & kExtMiss) != 0);
        }
        return n;
    }

    // mlockall: restore and untrack every external page.
    size_t detachAllExternal() {
        if (!vm_ || !states_ || !locks_) return 0;
        DetachGate gate(this);
        UnregRun ur{this};
        size_t n = 0;
        const size_t end = vm_->committedPages();
        for (size_t idx = vm_->contigPages(); idx < end; ++idx) {
            const uintptr_t a = reinterpret_cast<uintptr_t>(vm_->pageAddress(idx));
            uint8_t reg = 0;
            if (a && detachExternalPage(a, idx, ExtDetach::kRestore, &reg)) ++n;
            if (reg & (kExtMiss | kExtWp)) ur.add(a, (reg & kExtMiss) != 0);
        }
        return n;
    }

    // After a discard madvise (DONTNEED / FREE converted to DONTNEED) of
    // tracked pages registered for MISSING faults: map the now-empty PTEs to
    // the zero page, so a kernel-mode access (read() into the purged extent)
    // sees what an unregistered mapping would: zeros, not EFAULT. An app
    // access in the meantime takes the SIGBUS path (ACTIVE: zero-fill).
    void refillExternalRange(uintptr_t start, uintptr_t end) {
#ifdef __linux__
        if (!vm_ || uffd_ < 0 || !ext_wp_ || ext_uffd_pages_.load(std::memory_order_relaxed) == 0) return;
        const size_t contig = vm_->contigPages();
        const int zfd = ext_uffd_ >= 0 ? ext_uffd_ : uffd_;
        // The app's madvise has returned: the kernel has zapped the range.
        // Pages observed empty now (mincore) need no zpend_ any more; the
        // observation and the clear in one shared section (see ext_uffd_).
        // The libc detach (kPurge) before the madvise already ended smash's
        // custody of every page here.
        if (ext_remove_) {
            constexpr size_t kChunk = 256;
            unsigned char vec[kChunk];
            for (uintptr_t c = start; c < end; c += kChunk * kPageSize) {
                const uintptr_t ce = (end - c > kChunk * kPageSize) ? c + kChunk * kPageSize : end;
                GateGuard g(this, true);
                if (syscall(SYS_mincore, reinterpret_cast<void*>(c), ce - c, vec) != 0) continue;
                for (uintptr_t p = c; p < ce; p += kPageSize) {
                    const size_t idx = vm_->pageIndex(p);
                    if (idx == 0 || !extMiss(idx) || !zpendFlag(idx)) continue;
                    if (vec[(p - c) / kPageSize] & 1) continue;
                    zpend_[idx].store(0, std::memory_order_seq_cst);
                    rm_cleared_.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        if (!ext_remove_) {
            uintptr_t lo = 0, hi = 0;
            for (uintptr_t p = start; p < end; p += kPageSize) {
                const size_t idx = vm_->pageIndex(p);
                const bool miss = idx >= contig && idx != 0 && (ext_wp_[idx] & kExtMiss);
                if (miss && hi == p) { hi += kPageSize; continue; }
                if (hi > lo) vm::uffdZeroFillRange(lo, hi, zfd);
                lo = hi = 0;
                if (miss) { lo = p; hi = p + kPageSize; }
            }
            if (hi > lo) vm::uffdZeroFillRange(lo, hi, zfd);
            return;
        }
        // Only ACTIVE pages, checked under their locks held across the fill:
        // a page the compressor took custody of during the madvise (MISSING
        // because smash holds its contents) must not get the zero page over
        // it. Locks are taken with tryLock while others are held, so this
        // never waits holding a lock; runs of up to kRun pages share one
        // ZEROPAGE (#177).
        constexpr int kRun = 64;
        size_t held[kRun];
        int nh = 0;
        uintptr_t lo = 0, hi = 0;
        auto flush = [&] {
            if (hi > lo) vm::uffdZeroFillRange(lo, hi, zfd);
            for (int k = 0; k < nh; ++k) locks_->unlock(held[k]);
            nh = 0;
            lo = hi = 0;
        };
        for (uintptr_t p = start; p < end; p += kPageSize) {
            const size_t idx = vm_->pageIndex(p);
            const bool miss = idx >= contig && idx != 0 && (ext_wp_[idx] & kExtMiss);
            if (!miss) { flush(); continue; }
            if (hi != p || nh == kRun) flush();
            if (!locks_->tryLock(idx)) {
                flush();
                locks_->lock(idx);
            }
            if (vm_->pageIndex(p) != idx || states_->get(idx) != PageState::ACTIVE) {
                locks_->unlock(idx);
                flush();
                continue;
            }
            if (nh == 0) lo = p;
            held[nh++] = idx;
            hi = p + kPageSize;
        }
        flush();
#else
        (void)start; (void)end;
#endif
    }

    // *reg_out: the page's uffd registration flags as it leaves tracking
    // (kRestore / kUnmap), read after the untrack so a run registration
    // racing this detach (which validates tracking under the VmRegion track
    // lock) is either seen here or fails its check.
    bool detachExternalPage(uintptr_t addr, size_t idx, ExtDetach mode, uint8_t* reg_out = nullptr) {
        for (;;) {
            locks_->lock(idx);
            if (vm_->pageIndex(addr) != idx) {  // concurrently untracked
                locks_->unlock(idx);
                return false;
            }
            const PageState st = states_->get(idx);
            if (mode == ExtDetach::kRestore &&
                (st == PageState::COMPRESSED || st == PageState::ACTIVE_MONITORING)) {
                // Materialize through the ordinary fault path (decompress +
                // restore PROT_RW), then re-check under the lock: the page
                // cannot be recompressed in between without first going back
                // through ACTIVE for kColdTicks.
                locks_->unlock(idx);
                handleFault(addr);
#ifdef __linux__
                if (states_->get(idx) == st) syscall(SYS_sched_yield);
#endif
                continue;
            }
            if (deferred_pending_)
                deferred_pending_[idx].store(false, std::memory_order_release);
            if ((st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW) &&
                compressed_[idx].data)
                releaseBlob(idx);
            compressed_[idx] = {};
            resetExternalPageMeta(idx);
            if (mode == ExtDetach::kPurge) {
                if (st == PageState::COMPRESSED) {
                    // Blob gone: make it accessible. A uffd-reclaimed page is
                    // MISSING with its protection untouched; the caller's
                    // madvise + refill (or the SIGBUS path) maps it to zero.
                    // A PROT_NONE one gets RW back; if that fails (VMA cap)
                    // the next access takes the ACTIVE fault path, which
                    // restores PROT_RW; the app's madvise has dropped the old
                    // bytes by then either way.
                    if (!uffdPage(idx) || prot_none_[idx]) {
                        if (makeResidentPageWritable(idx, reinterpret_cast<void*>(addr)) && prot_none_)
                            prot_none_[idx] = 0;
                    }
                }
                if (st != PageState::ACTIVE_MONITORING && st != PageState::EMPTY)
                    states_->set(idx, PageState::ACTIVE);
                locks_->unlock(idx);
                return true;
            }
            states_->set(idx, PageState::EMPTY);
            vm_->untrackExternalPage(addr, /*recycle=*/false);
            if (ext_wp_) {
                const uint8_t f = ext_wp_[idx];
                if (reg_out) *reg_out = f;
                if (f & kExtMiss) ext_uffd_pages_.fetch_sub(1, std::memory_order_relaxed);
                ext_wp_[idx] = 0;
            }
            if (prot_none_) prot_none_[idx] = 0;
            if (zpend_) zpend_[idx].store(0, std::memory_order_seq_cst);  // the slot leaves tracking
            vm_->recycleExternalSlot(idx);
            locks_->unlock(idx);
            return true;
        }
    }

    // Per-page history reset for an external slot that is being purged or
    // recycled: the next contents (or the next page given this index) must
    // not inherit the old page's coldness, thrash count or tier. (The uffd
    // registration flags, ext_wp_, describe the mapping, not the contents:
    // a purge keeps them; the untrack path clears them.)
    void resetExternalPageMeta(size_t i) {
        if (removed_) removed_[i].store(0, std::memory_order_seq_cst);
        if (page_tier_) page_tier_[i] = kTierNone;
        if (shadow_tick_) shadow_tick_[i] = 0;
        cold_count_[i] = 0;
        recompress_count_[i] = 0;
        compress_fail_count_[i] = 0;
        accessed_[i].store(false, std::memory_order_relaxed);
        if (restore_mark_) restore_mark_[i] = 0;
        if (migrate_count_) migrate_count_[i] = 0;
        if (probed_) probed_[i] = 0;
        if (write_clean_streak_) write_clean_streak_[i] = 0;
    }

    // True if every page is known to be plain read-write memory: each was
    // claimed from ACTIVE. Protecting or reclaiming a page happens under its
    // lock with the state already moved off ACTIVE, and a restore publishes
    // ACTIVE last, so a page claimed here is neither; the exception is a
    // restore that could not unprotect it (VMA cap), which prot_none_ records.
    bool releaseCompressedPages(size_t start_page, size_t num_pages) {
        bool plain = true;
        for (size_t i = start_page; i < start_page + num_pages; ++i) {
#ifndef SMASH_TT_LOCKED_RELEASE
            // Fast path: a page still ACTIVE owns no blob, so there is nothing
            // to free and no reason to take its lock. Every compressor exit
            // from ACTIVE is itself a CAS (compressPage, armReadCheck), so
            // claiming the page with ACTIVE -> EMPTY decides the race: if we
            // win, the compressor's CAS fails and it leaves the page alone.
            // Retiring empty spans took the per-page lock on every page;
            // that locked RMW plus the owner/unlock stores was ~half of
            // threadtest's time and its cost swung 2x with ASLR layout.
            if (states_->transition(i, PageState::ACTIVE, PageState::EMPTY)) {
                if (prot_none_ && prot_none_[i]) plain = false;
#ifdef SMASH_RETENTION_TRACE
                rtrace::onFreeResident(i);
#endif
                if (pstats::g_stamp) [[unlikely]] states_->set(i, PageState::EMPTY);
                if (obs_stage_) obsClear(i, 1);
                if (deferred_pending_ && deferred_pending_[i].load(std::memory_order_relaxed))
                    deferred_pending_[i].store(false, std::memory_order_release);
                if (shadow_tick_ && shadow_tick_[i]) shadow_tick_[i] = 0;
                if (cold_count_[i]) cold_count_[i] = 0;
                if (recompress_count_[i]) recompress_count_[i] = 0;
                if (compress_fail_count_[i]) compress_fail_count_[i] = 0;
                if (accessed_[i].load(std::memory_order_relaxed))
                    accessed_[i].store(false, std::memory_order_relaxed);
                continue;
            }
#endif
            plain = false;
            locks_->lock(i);
            // Clear deferred-madvise pending BEFORE the state transitions
            // away from COMPRESSED. Sweeper double-checks state under the
            // per-page lock; this just makes the bit consistent with the
            // observed state.
            if (deferred_pending_) {
                deferred_pending_[i].store(false, std::memory_order_release);
            }
            PageState st = states_->get(i);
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
            if (obs_stage_) obsClear(i, 1);
            states_->set(i, PageState::EMPTY);
            cold_count_[i] = 0;
            recompress_count_[i] = 0;
            compress_fail_count_[i] = 0;
            accessed_[i].store(false, std::memory_order_relaxed);
            locks_->unlock(i);
        }
        return plain;
    }
};

} // namespace smash
