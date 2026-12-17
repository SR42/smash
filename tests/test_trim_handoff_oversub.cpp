// CompressStore::trim()'s lock handoff on an oversubscribed machine.
//
// Regression (PR #195, macOS nightly on a 3-core runner): the first handoff
// waited for waiting store/release threads only while it spun (2^14 spin
// hints). A waiter that was not on a CPU at that moment (it had called
// sched_yield in Spinlock::lockSlow, which on macOS also lowers its priority,
// or it was preempted) was not waited for: the trimmer took the lock again,
// chunk after chunk. One release spanned up to 1204 trim lock holds (of
// ~4300 in the pass) with 24 busy processes on a 12-core Mac.
//
// This test makes the machine oversubscribed on purpose: on Linux the
// process is pinned to two CPUs and four busy threads share them; elsewhere
// it runs 2 x ncpu busy threads. A releaser thread releases blobs in the
// trimmed shard throughout the pass, and the drop hook
// (SMASH_STORE_TEST_HOOKS) counts the trimmer's lock holds. The measure is
// the number of trim holds taken while one release was inside release():
// with a working handoff the trimmer does not re-take the lock while a
// release waits for it, so this stays at a few holds; preemption of the
// releaser alone does not raise it (a preempted release that is not yet
// waiting is one hold or two). Release wall time is printed but not used:
// under oversubscription it is dominated by the releaser losing its CPU.
//
//   PASS iff in some trial no release spanned more than kMaxSpan holds.
#define SMASH_STORE_TEST_HOOKS 1
#include "compress/compress_store.h"
#include "smash/config.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <thread>
#include <vector>
#include <unistd.h>
#ifdef __linux__
#include <sched.h>
#endif

using namespace smash;
using Clock = std::chrono::steady_clock;

namespace {
struct Blob { void* p; size_t alloc; size_t page; };
double us(Clock::duration d) { return std::chrono::duration<double, std::micro>(d).count(); }
std::atomic<unsigned long> g_holds{0};
void dropHook(void*, int) { g_holds.fetch_add(1, std::memory_order_relaxed); }
constexpr unsigned long kMaxSpan = 8;
}  // namespace

int main() {
    unsigned spinners = 2 * std::max(1u, std::thread::hardware_concurrency());
#ifdef __linux__
    {
        // Two CPUs this process may use (the first two of its mask), four spinners.
        cpu_set_t cur, two;
        CPU_ZERO(&two);
        if (sched_getaffinity(0, sizeof(cur), &cur) == 0) {
            int n = 0;
            for (int c = 0; c < CPU_SETSIZE && n < 2; ++c)
                if (CPU_ISSET(c, &cur)) { CPU_SET(c, &two); ++n; }
            if (n == 2 && sched_setaffinity(0, sizeof(two), &two) == 0) spinners = 4;
        }
    }
#endif
    printf("busy threads: %u\n", spinners);

    static CompressStore store;
    store.init();
    const size_t kBlobs = 1500000;
    const size_t page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    unsigned char buf[16];
    std::memset(buf, 0x5a, sizeof(buf));
    std::vector<Blob> blobs(kBlobs);
    for (size_t i = 0; i < kBlobs; ++i) {
        blobs[i].page = i * kCompressStoreShards;   // shard 0 only
        blobs[i].p = store.store(buf, sizeof(buf), &blobs[i].alloc, blobs[i].page);
        if (!blobs[i].p) { fprintf(stderr, "FAIL: store %zu\n", i); return 1; }
    }
    std::vector<size_t> odd;
    for (size_t i = 1; i < kBlobs; i += 2) odd.push_back(i);
    std::mt19937_64 rng(7);
    std::shuffle(odd.begin(), odd.end(), rng);
    for (size_t i : odd) { store.release(blobs[i].p, blobs[i].alloc, blobs[i].page); blobs[i].p = nullptr; }
    store.trim();
    std::vector<std::vector<size_t>> by_page;
    {
        uintptr_t cur = 0;
        for (size_t i = 0; i < kBlobs; i += 2) {
            const uintptr_t pg = reinterpret_cast<uintptr_t>(blobs[i].p) / page_size;
            if (by_page.empty() || pg != cur) { by_page.emplace_back(); cur = pg; }
            by_page.back().push_back(i);
        }
    }
    std::vector<size_t> feed;
    for (size_t pg = by_page.size() / 2; pg < by_page.size(); ++pg)
        for (size_t i : by_page[pg]) feed.push_back(i);

    std::atomic<bool> stop{false};
    std::vector<std::thread> busy;
    for (unsigned k = 0; k < spinners; ++k)
        busy.emplace_back([&] { while (!stop.load(std::memory_order_relaxed)) {} });
    CompressStore::test_drop_hook_ = dropHook;

    const int kTrials = 5;
    size_t feed_pos = 0;
    unsigned long best = ~0ul;
    for (int t = 0; t < kTrials; ++t) {
        for (size_t i : by_page[10 + t]) store.release(blobs[i].p, blobs[i].alloc, blobs[i].page);
        std::atomic<int> phase{0};
        std::atomic<bool> ready{false};
        unsigned long max_span = 0;
        double worst_us = 0;
        size_t during = 0;
        std::thread releaser([&] {
            ready = true;
            while (phase.load(std::memory_order_acquire) == 0) {}
            const size_t feed_end = feed.size() * (t + 1) / kTrials;
            while (phase.load(std::memory_order_acquire) != 2 && feed_pos < feed_end) {
                for (const auto p0 = Clock::now(); us(Clock::now() - p0) < 2;) {}
                const size_t i = feed[feed_pos++];
                const bool in_trim = phase.load(std::memory_order_acquire) == 1;
                const unsigned long h0 = g_holds.load(std::memory_order_relaxed);
                const auto t0 = Clock::now();
                store.release(blobs[i].p, blobs[i].alloc, blobs[i].page);
                const double w = us(Clock::now() - t0);
                const unsigned long span = g_holds.load(std::memory_order_relaxed) - h0;
                blobs[i].p = nullptr;
                if (in_trim && phase.load(std::memory_order_acquire) == 1) {
                    max_span = std::max(max_span, span);
                    worst_us = std::max(worst_us, w);
                    ++during;
                }
            }
        });
        while (!ready) std::this_thread::yield();
        const unsigned long hp0 = g_holds.load();
        const auto t0 = Clock::now();
        phase.store(1, std::memory_order_release);
        const size_t trimmed = store.trim();
        const double pass_us = us(Clock::now() - t0);
        phase.store(2, std::memory_order_release);
        releaser.join();
        const unsigned long holds = g_holds.load() - hp0;
        printf("trial %d: pass %.0f us, %lu holds, %zu pages trimmed, %zu releases during it, "
               "most holds spanned by one release %lu, longest release %.0f us\n",
               t, pass_us, holds, trimmed, during, max_span, worst_us);
        if (holds < 1000 || during < 100) {
            printf("trial %d did not exercise a long pass with concurrent releases\n", t);
            continue;
        }
        best = std::min(best, max_span);
    }
    stop = true;
    for (auto& b : busy) b.join();
    printf("handoff timeouts: %lu\n", CompressStore::test_handoff_timeouts_.load());
    if (best == ~0ul) { printf("FAIL: no trial exercised the pass\n"); return 1; }
    if (best <= kMaxSpan) { printf("PASS (best trial: %lu holds)\n", best); return 0; }
    printf("FAIL: in every trial some release spanned more than %lu trim lock holds (best %lu): "
           "the trimmer re-took the lock while the release waited\n", kMaxSpan, best);
    return 1;
}
