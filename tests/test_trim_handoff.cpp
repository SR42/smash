// CompressStore::trim() must not make a blob release wait for its whole pass.
//
// Regression (Unbound DNS p99, after #192): trim() walked a shard's free
// lists with the shard lock held for the whole shard, 3-5 ms per shard on
// Unbound. A fault releasing its blob in that shard waited the whole walk,
// and the resolver's queued queries with it (DNS p99 about 10 -> 17 ms). Now the
// walk works in short chunks and hands the lock to waiting releases.
//
// Setup: one shard holding ~750K free 16-byte slots in random list order
// (so the walk is a chain of cache misses) and one freshly dead page, so
// trim() walks them all. A second thread releases blobs in the same shard,
// one every ~2 us from the moment the pass starts, and records how long each
// release that started during the pass waited. Per trial,
// ratio = longest wait / pass duration: a single-hold trim makes some
// release wait for nearly the whole pass (ratio near 1); with the handoff
// no release waits longer than about one chunk. Five trials, the smallest
// ratio counts, so one descheduled thread cannot fail a correct build.
//
//   test_trim_handoff                    PASS iff min ratio < 0.1
//   test_trim_handoff --expect-blocking  (run with SMASH_TRIM_HANDOFF=0)
//                                        PASS iff min ratio > 0.5: shows the
//                                        test detects the single hold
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
#include <unistd.h>
#include <vector>

using namespace smash;
using Clock = std::chrono::steady_clock;

namespace {
struct Blob { void* p; size_t alloc; size_t page; };
double us(Clock::duration d) { return std::chrono::duration<double, std::micro>(d).count(); }
}  // namespace

int main(int argc, char** argv) {
    const bool expect_blocking = argc > 1 && std::strcmp(argv[1], "--expect-blocking") == 0;
    static CompressStore store;
    store.init();
    const size_t kBlobs = 1500000;
    const size_t page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    unsigned char buf[16];
    std::memset(buf, 0x5a, sizeof(buf));
    // Shard 0 only: page_idx a multiple of kCompressStoreShards.
    std::vector<Blob> blobs(kBlobs);
    for (size_t i = 0; i < kBlobs; ++i) {
        blobs[i].page = i * kCompressStoreShards;
        blobs[i].p = store.store(buf, sizeof(buf), &blobs[i].alloc, blobs[i].page);
        if (!blobs[i].p) { fprintf(stderr, "FAIL: store %zu\n", i); return 1; }
    }
    // Free every other blob, in random order: ~750K nodes, every page still
    // has live blobs, and the free list order is unrelated to addresses.
    std::vector<size_t> odd;
    for (size_t i = 1; i < kBlobs; i += 2) odd.push_back(i);
    std::mt19937_64 rng(7);
    std::shuffle(odd.begin(), odd.end(), rng);
    for (size_t i : odd) { store.release(blobs[i].p, blobs[i].alloc, blobs[i].page); blobs[i].p = nullptr; }
    store.trim();  // no dead page yet: nothing to walk; clears the counters

    // Live blobs grouped by page, to kill one page per trial and to feed the
    // releasing thread from other pages.
    std::vector<std::vector<size_t>> by_page;
    {
        uintptr_t cur = 0;
        for (size_t i = 0; i < kBlobs; i += 2) {
            const uintptr_t pg = reinterpret_cast<uintptr_t>(blobs[i].p) / page_size;
            if (by_page.empty() || pg != cur) { by_page.emplace_back(); cur = pg; }
            by_page.back().push_back(i);
        }
    }
    const int kTrials = 5;
    double min_ratio = 1e9, max_ratio = 0;
    // Releases for the other thread: live blobs of the second half of the
    // pages, consumed across the trials.
    std::vector<size_t> feed;
    for (size_t pg = by_page.size() / 2; pg < by_page.size(); ++pg)
        for (size_t i : by_page[pg]) feed.push_back(i);
    size_t feed_pos = 0;
    for (int t = 0; t < kTrials; ++t) {
        // Kill one page: release every live blob on it.
        for (size_t i : by_page[10 + t]) store.release(blobs[i].p, blobs[i].alloc, blobs[i].page);
        std::atomic<int> phase{0};     // 0 warm-up, 1 trim running, 2 trim done
        std::atomic<bool> ready{false};
        double worst_us = 0;
        size_t during = 0;
        std::thread releaser([&] {
            ready = true;
            // Wait for the pass to start (spinning, so the thread is on a core).
            while (phase.load(std::memory_order_acquire) == 0) {}
            const size_t feed_end = feed.size() * (t + 1) / kTrials;
            while (phase.load(std::memory_order_acquire) != 2 && feed_pos < feed_end) {
                // Pace the releases (~2 us apart) so the feed lasts the pass.
                for (const auto p0 = Clock::now(); us(Clock::now() - p0) < 2;) {}
                const size_t i = feed[feed_pos++];
                const bool in_trim = phase.load(std::memory_order_acquire) == 1;
                const auto t0 = Clock::now();
                store.release(blobs[i].p, blobs[i].alloc, blobs[i].page);
                const double w = us(Clock::now() - t0);
                blobs[i].p = nullptr;
                if (in_trim) {  // started while the pass ran: its whole wait counts
                    worst_us = std::max(worst_us, w);
                    ++during;
                }
            }
        });
        while (!ready) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        const auto t0 = Clock::now();
        phase.store(1, std::memory_order_release);
        const size_t trimmed = store.trim();
        const double pass_us = us(Clock::now() - t0);
        phase.store(2, std::memory_order_release);
        releaser.join();
        const double ratio = worst_us / pass_us;
        printf("trial %d: pass %.0f us, %zu pages trimmed, %zu releases during it, longest wait %.0f us, ratio %.3f\n",
               t, pass_us, trimmed, during, worst_us, ratio);
        if (pass_us < 2000 || during == 0) {
            printf("trial %d did not exercise a long pass with concurrent releases\n", t);
            continue;
        }
        min_ratio = std::min(min_ratio, ratio);
        max_ratio = std::max(max_ratio, ratio);
    }
    if (min_ratio > 1e8) { printf("FAIL: no trial exercised the pass\n"); return 1; }
    printf("min ratio %.3f, max ratio %.3f\n", min_ratio, max_ratio);
    if (expect_blocking) {
        if (min_ratio > 0.5) { printf("PASS (single-hold trim blocks releases, as expected)\n"); return 0; }
        printf("FAIL: expected the single-hold trim to block a release for most of its pass\n");
        return 1;
    }
    if (min_ratio < 0.1) { printf("PASS\n"); return 0; }
    printf("FAIL: a release waited %.0f%% of the trim pass (lock held for the walk)\n", 100 * min_ratio);
    return 1;
}
