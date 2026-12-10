// smash/src/util/run_stats.h - what SMASH_REPORT and SMASH_METRICS_FILE need
// beyond the pipeline counters
//
// From upstream #117, where this header holds a second set of always-on
// counters (fault latency, compressions, tracking faults). This branch
// already counts those in CompressorThread::PipelineCounters (cp_stored,
// cp_gate_fail, f_*, the ft_* fault times per kind), so the report reads
// them there and this header keeps only what was missing:
//
//   * the compressor threads' CPU time: each thread adds what it has used
//     since it last published (one thread-local, one shared sum);
//   * RSS sampled once per compressor tick, only when a report or a metrics
//     file was asked for: highest sample, and the deepest drop below the
//     running peak (the sample minimising rss / peak-so-far, with the peak
//     it is measured against);
//   * when the compressor started.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <ctime>

namespace smash::rstats {

inline uint64_t monoNs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
           static_cast<uint64_t>(ts.tv_nsec);
}

inline uint64_t threadCpuNs() {
    timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
           static_cast<uint64_t>(ts.tv_nsec);
}

struct Counters {
    std::atomic<uint64_t> compressor_cpu_ns{0};
    std::atomic<uint64_t> rss_peak_kb{0};        // highest tick sample
    std::atomic<uint64_t> rss_drop_kb{0};        // sample at the deepest drop
    std::atomic<uint64_t> rss_drop_peak_kb{0};   // running peak it fell from
    std::atomic<uint64_t> rss_last_kb{0};
    std::atomic<uint64_t> start_ns{0};
};
inline Counters g;

// CPU time of the calling thread that is already in g.compressor_cpu_ns. A
// thread fork() left behind in a child is gone with its count; the child's
// threads are new and start at 0, like their clocks.
inline constinit thread_local uint64_t tl_cpu_published = 0;

// A compressor thread adds the CPU time it has used since it last did. No
// slot per thread: the coordinator, the workers and the node groups' threads
// call it alike (upstream keeps a slot per default worker).
inline void publishThreadCpu() {
    const uint64_t now = threadCpuNs();
    const uint64_t before = tl_cpu_published;
    if (now > before) {
        tl_cpu_published = now;
        g.compressor_cpu_ns.fetch_add(now - before, std::memory_order_relaxed);
    }
}

// Publishes at the end of a scope (a phase on a worker).
struct CpuScope {
    CpuScope() = default;
    ~CpuScope() { publishThreadCpu(); }
    CpuScope(const CpuScope&) = delete;
    CpuScope& operator=(const CpuScope&) = delete;
};

// Coordinator thread only (single writer). The deepest drop is the sample
// with the smallest rss / peak-so-far, so a later re-read that sets a new
// peak does not erase an earlier, deeper saving.
inline void sampleRss(uint64_t kb) {
    if (kb == 0) return;
    g.rss_last_kb.store(kb, std::memory_order_relaxed);
    const uint64_t peak = g.rss_peak_kb.load(std::memory_order_relaxed);
    if (kb > peak) {
        g.rss_peak_kb.store(kb, std::memory_order_relaxed);
        return;
    }
    const uint64_t dk = g.rss_drop_kb.load(std::memory_order_relaxed);
    const uint64_t dp = g.rss_drop_peak_kb.load(std::memory_order_relaxed);
    // kb/peak < dk/dp  <=>  kb*dp < dk*peak (dp == 0: no drop recorded yet)
    if (kb < peak && (dp == 0 || kb * dp < dk * peak)) {
        g.rss_drop_kb.store(kb, std::memory_order_relaxed);
        g.rss_drop_peak_kb.store(peak, std::memory_order_relaxed);
    }
}

inline void resetForFork() {
    g.compressor_cpu_ns.store(0, std::memory_order_relaxed);
    g.rss_peak_kb.store(0, std::memory_order_relaxed);
    g.rss_drop_kb.store(0, std::memory_order_relaxed);
    g.rss_drop_peak_kb.store(0, std::memory_order_relaxed);
    g.rss_last_kb.store(0, std::memory_order_relaxed);
    g.start_ns.store(monoNs(), std::memory_order_relaxed);
    // The forking thread's own clock keeps running in the child: what it had
    // published stays published (it is 0 unless a compressor thread forked).
}

// A log2 histogram in microseconds, as PipelineCounters::ft_hist keeps it:
// bucket 0 is < 2 us, bucket b is [2^b, 2^(b+1)) us, the last is open-ended.
// The upper bound (us) of the bucket quantile q falls in; 0 if the histogram
// is empty, UINT32_MAX if it falls in the open-ended bucket.
inline uint32_t log2QuantileUs(const uint64_t* hist, int buckets, double q) {
    uint64_t n = 0;
    for (int b = 0; b < buckets; ++b) n += hist[b];
    if (n == 0) return 0;
    uint64_t want = static_cast<uint64_t>(q * static_cast<double>(n) + 0.999999);
    if (want < 1) want = 1;
    uint64_t acc = 0;
    for (int b = 0; b < buckets - 1; ++b) {
        acc += hist[b];
        if (acc >= want) return uint32_t{2} << b;
    }
    return UINT32_MAX;
}

}  // namespace smash::rstats
