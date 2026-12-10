// SMASH_EAGER_FILL and SMASH_PEAK_GUARD (opt-in; from upstream #125, whose
// test is the first mode here). Preloaded; 1 MiB blocks, which are arena
// blocks in full and in large-only mode alike.
//
// No argument (test_peak_fill, test_peak_fill_large_only; SMASH_EAGER_FILL=1,
// the DEFAULT cold timeout of 10 s): 192 MiB of compressible data written
// once, paced over 8 s. Nothing reaches the cold floor before the fill ends,
// so without eager fill RSS grows by the bytes written (measured 1.01x).
// With it a block is compressed some 4 s after it was written (a tick to be
// seen, a tick unwritten, the read check's tick, the reclaim delay), and the
// growth must stay under 0.80x (measured 0.54; upstream, which compresses
// without the read check, 0.41 and a bound of 0.65). Also: pages were raised
// and compressed, few came back, every byte reads back.
//
// "back" (test_peak_fill_back; SMASH_EAGER_FILL=1, cold timeout 6 s): pages
// that do come back. 64 MiB is filled and each block is written again 5 s
// after its first write, when it has been compressed eagerly. Then:
//   * the pages are counted as come back, and eager fill has switched
//     itself off (more than a quarter came back): 64 MiB filled afterwards
//     raises no count;
//   * the come-backs were not held against the blocks' bucket: 8 MiB more,
//     left alone, is compressed within 10.5 s (floor 6 s; with the bucket's
//     back-off the floor is 12 s).
//
// "reuse" (test_peak_fill_reuse; SMASH_EAGER_FILL=1): 64 MiB is filled and
// compressed eagerly, freed while compressed, allocated again and written.
// The pages' new owner did not bring them back: the come-back count stays
// where it was.
//
// "twice" (test_peak_fill_twice; SMASH_EAGER_FILL=1): a page is raised only
// after a whole tick unwritten. 96 MiB over 8 s, each block written again
// half a second after its first write. The blocks of the first 3 s are
// compressed by the end of the fill all the same, eagerly, after their
// second write. Raised in the scan that first sees them, the blocks whose
// two writes have a scan between them are armed for the read check,
// written, and never eager again: so it was for the 7 MiB written before
// the first scan, which that scan read as unwritten (see
// softdirty_first_scan_test.cpp).
//
// "ahead" (test_peak_fill_ahead; SMASH_EAGER_FILL=1): a fill page is one
// that has been written. One block of 96 MiB is allocated and then filled
// over 4 s. At no time have more pages been raised than have been written,
// and no page comes back. Marked when first seen, the whole block was
// raised in the first tick and compressed unwritten, and each later write
// was a fault on a compressed page.
//
// "second" (test_peak_fill_second; SMASH_EAGER_FILL=1): a page that was
// being written throughout one fill is no fill page of the next. 8 MiB is
// rewritten every 300 ms through a first fill of 32 MiB and for 3.5 s after
// it, then left alone as a second fill of 32 MiB starts. None of it was
// raised during the first fill (no page of it has a back-off from being
// written while armed for the read check), and at the end of the second
// fill, 4 s later and well short of the cold timeout, it is still in
// memory.
//
// "drain" (test_peak_fill_drain; SMASH_EAGER_FILL=1): the kill switch's
// drain restores the eager pages of a fill; they did not come back, and the
// count stays where it was once compression is on again.
//
// "late" (test_peak_fill_late; SMASH_EAGER_FILL=1): 32 MiB is filled, left
// compressed for 14 s and then read. A page that stayed compressed for 8
// ticks was cold; reading it later is not a come-back of the eager kind,
// and the count stays where it was.
//
// "guard" (test_peak_guard; SMASH_PEAK_GUARD=1, cold timeout 2 s): 256 MiB
// compressing about 4:1 goes cold at once at the process's peak. The shadow
// cap alone lets 32 MiB of blobs sit beside their pages (an eighth of the
// heap), all of it above the peak: measured VmHWM +36 MiB, and +6.9 MiB
// with the guard. With the guard
// the first tick has 4 MiB, and the high-water mark may rise by 16 MiB at
// most while everything is compressed within 90 s.
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

namespace {

constexpr size_t kChunk = 1u << 20;
using Clock = std::chrono::steady_clock;

using PeakFn = int (*)(unsigned*, uint64_t*);
using PageInfoFn = int (*)(const void*, int*, int*, int*);
PeakFn peak_info;
PageInfoFn page_info;

struct Peak { unsigned flags = 0; uint64_t c[5] = {}; };
Peak peak() {
    Peak p;
    peak_info(&p.flags, p.c);
    return p;
}

size_t rssBytes() {
#if defined(__APPLE__)
    mach_task_basic_info_data_t info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS)
        return info.resident_size;
    return 0;
#else
    FILE* f = fopen("/proc/self/statm", "r");
    if (!f) return 0;
    long sz = 0, res = 0;
    const int got = fscanf(f, "%ld %ld", &sz, &res);
    fclose(f);
    return got == 2 ? static_cast<size_t>(res) * static_cast<size_t>(sysconf(_SC_PAGESIZE)) : 0;
#endif
}

// VmHWM in bytes (Linux), 0 elsewhere.
size_t hwmBytes() {
    size_t kb = 0;
    if (FILE* f = fopen("/proc/self/status", "r")) {
        char line[256];
        while (fgets(line, sizeof(line), f))
            if (!strncmp(line, "VmHWM:", 6)) kb = static_cast<size_t>(strtoull(line + 6, nullptr, 10));
        fclose(f);
    }
    return kb * 1024;
}

// Compressible, and different for every block.
void fillChunk(uint8_t* p, size_t idx) {
    char line[64];
    const int n = snprintf(line, sizeof(line), "chunk %06zu record value data store ", idx);
    for (size_t off = 0; off < kChunk; off += static_cast<size_t>(n))
        memcpy(p + off, line, std::min(static_cast<size_t>(n), kChunk - off));
}
bool checkChunk(const uint8_t* p, size_t idx) {
    char line[64];
    const int n = snprintf(line, sizeof(line), "chunk %06zu record value data store ", idx);
    for (size_t off = 0; off < kChunk; off += static_cast<size_t>(n))
        if (memcmp(p + off, line, std::min(static_cast<size_t>(n), kChunk - off)) != 0) return false;
    return true;
}

// Pages of the blocks that are compressed (or in shadow) / all.
struct Count { size_t gone = 0, all = 0; };
Count countGone(const std::vector<uint8_t*>& v) {
    Count c;
    for (uint8_t* p : v)
        for (size_t off = 0; off < kChunk; off += 4096) {
            int st = 0, cold = 0, rc = 0;
            ++c.all;
            if (page_info(p + off, &st, &cold, &rc) == 0 && (st == 2 || st == 5)) ++c.gone;
        }
    return c;
}

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Every block from one call site, so that all of them are in one arena and
// one bucket (what a bucket has learned is asserted below).
__attribute__((noinline)) uint8_t* block() {
    uint8_t* p = static_cast<uint8_t*>(malloc(kChunk));
    if (!p) { fprintf(stderr, "FAIL: malloc\n"); exit(1); }
    asm volatile("" ::: "memory");   // no tail call: the call site is this function's
    return p;
}

// n blocks written once, paced over `sec` seconds; the highest RSS seen.
size_t pacedFill(std::vector<uint8_t*>& v, size_t n, double sec, size_t tag) {
    size_t top = rssBytes();
    const auto t0 = Clock::now();
    for (size_t i = 0; i < n; ++i) {
        uint8_t* p = block();
        fillChunk(p, tag + i);
        v.push_back(p);
        std::this_thread::sleep_until(t0 + std::chrono::duration<double>(sec * static_cast<double>(i + 1) /
                                                                          static_cast<double>(n)));
        const size_t r = rssBytes();
        if (r > top) top = r;
    }
    return top;
}

int fill() {
    constexpr size_t kBlocks = 192;
    constexpr double kMaxGrowth = 0.80;
    const size_t base = rssBytes();
    std::vector<uint8_t*> v;
    v.reserve(kBlocks);
    const size_t top = pacedFill(v, kBlocks, 8.0, 0);
    const Peak p = peak();
    const double written = static_cast<double>(kBlocks * kChunk);
    const double frac = (top > base ? static_cast<double>(top - base) : 0.0) / written;
    fprintf(stderr, "peak_fill_test: base %.1f MiB, peak %.1f MiB, %.0f MiB written: growth/written %.2f "
                    "(limit %.2f); raised=%llu compressed=%llu back=%llu\n",
            static_cast<double>(base) / 1048576.0, static_cast<double>(top) / 1048576.0, written / 1048576.0,
            frac, kMaxGrowth, (unsigned long long)p.c[0], (unsigned long long)p.c[1], (unsigned long long)p.c[2]);
    int bad = 0;
    size_t corrupt = 0;
    for (size_t i = 0; i < v.size(); ++i)
        if (!checkChunk(v[i], i)) ++corrupt;
    for (uint8_t* q : v) free(q);
    if (corrupt) { fprintf(stderr, "FAIL: %zu blocks read back wrong\n", corrupt); ++bad; }
    if (frac >= kMaxGrowth) { fprintf(stderr, "FAIL: the fill's peak is not bounded\n"); ++bad; }
    const uint64_t pages = kBlocks * kChunk / 4096;
    if (p.c[1] < pages / 4) {
        fprintf(stderr, "FAIL: %llu of %llu pages compressed eagerly by the end of the fill\n",
                (unsigned long long)p.c[1], (unsigned long long)pages);
        ++bad;
    }
    if (p.c[2] * 8 > p.c[1]) {
        fprintf(stderr, "FAIL: %llu of %llu eager pages came back in a fill that writes once\n",
                (unsigned long long)p.c[2], (unsigned long long)p.c[1]);
        ++bad;
    }
    if (!bad) fprintf(stderr, "peak_fill_test: PASS\n");
    return bad ? 1 : 0;
}

int back() {
    constexpr size_t kBlocks = 64;
    std::vector<uint8_t*> v;
    v.reserve(kBlocks);
    // Each block written, and written again 5 s later.
    const auto t0 = Clock::now();
    size_t rewritten = 0;
    auto rewriteDue = [&](double now_s) {
        while (rewritten < v.size() && now_s >= 4.0 * static_cast<double>(rewritten + 1) / kBlocks + 5.0) {
            fillChunk(v[rewritten], 1000 + rewritten);
            ++rewritten;
        }
    };
    for (size_t i = 0; i < kBlocks; ++i) {
        uint8_t* p = block();
        fillChunk(p, i);
        v.push_back(p);
        std::this_thread::sleep_until(t0 + std::chrono::duration<double>(4.0 * static_cast<double>(i + 1) / kBlocks));
        rewriteDue(std::chrono::duration<double>(Clock::now() - t0).count());
    }
    while (rewritten < kBlocks) {
        sleepMs(20);
        rewriteDue(std::chrono::duration<double>(Clock::now() - t0).count());
    }
    sleepMs(2500);   // Phase 1 sees them resident
    const Peak p1 = peak();
    fprintf(stderr, "peak_fill_test back: raised=%llu compressed=%llu back=%llu, eager %s\n",
            (unsigned long long)p1.c[0], (unsigned long long)p1.c[1], (unsigned long long)p1.c[2],
            (p1.flags & 2) ? "on" : "off");
    int bad = 0;
    const uint64_t pages = kBlocks * kChunk / 4096;
    if (p1.c[1] < pages / 2) {
        fprintf(stderr, "FAIL: only %llu of %llu pages were compressed eagerly before their second write\n",
                (unsigned long long)p1.c[1], (unsigned long long)pages);
        ++bad;
    }
    if (p1.c[2] * 2 < p1.c[1]) {
        fprintf(stderr, "FAIL: %llu of %llu eager pages counted as come back; all were written again\n",
                (unsigned long long)p1.c[2], (unsigned long long)p1.c[1]);
        ++bad;
    }
    // A second fill: growing again, and nothing is raised.
    std::vector<uint8_t*> w;
    w.reserve(kBlocks);
    bool saw_growing = false, saw_eager = false;
    const auto t1 = Clock::now();
    for (size_t i = 0; i < kBlocks; ++i) {
        uint8_t* p = block();
        fillChunk(p, 2000 + i);
        w.push_back(p);
        std::this_thread::sleep_until(t1 + std::chrono::duration<double>(4.0 * static_cast<double>(i + 1) / kBlocks));
        const Peak q = peak();
        saw_growing |= (q.flags & 1) != 0;
        saw_eager |= (q.flags & 2) != 0;
    }
    sleepMs(1500);
    const Peak p2 = peak();
    if (!saw_growing) { fprintf(stderr, "FAIL: the second fill was not seen as growth\n"); ++bad; }
    if (saw_eager || p2.c[0] != p1.c[0]) {
        fprintf(stderr, "FAIL: eager fill went on after %llu of %llu pages had come back (raised %llu -> %llu)\n",
                (unsigned long long)p1.c[2], (unsigned long long)p1.c[1], (unsigned long long)p1.c[0],
                (unsigned long long)p2.c[0]);
        ++bad;
    }
    // The bucket: blocks left alone from here are compressed after the
    // floor, not after twice the floor.
    std::vector<uint8_t*> quiet(w.begin(), w.begin() + 8);
    const auto t2 = Clock::now();
    double took = -1;
    while (std::chrono::duration<double>(Clock::now() - t2).count() < 20.0) {
        sleepMs(100);
        const Count c = countGone(quiet);
        if (c.gone == c.all) { took = std::chrono::duration<double>(Clock::now() - t1).count() - 0.5; break; }
    }
    fprintf(stderr, "peak_fill_test back: 8 MiB left alone was compressed %.1f s after it was written\n", took);
    if (took < 0 || took > 10.5) {
        fprintf(stderr, "FAIL: the eager pages that came back were held against their bucket "
                        "(floor 6 s, twice that with the bucket's back-off)\n");
        ++bad;
    }
    size_t corrupt = 0;
    for (size_t i = 0; i < v.size(); ++i) if (!checkChunk(v[i], 1000 + i)) ++corrupt;
    for (size_t i = 0; i < w.size(); ++i) if (!checkChunk(w[i], 2000 + i)) ++corrupt;
    if (corrupt) { fprintf(stderr, "FAIL: %zu blocks read back wrong\n", corrupt); ++bad; }
    if (!bad) fprintf(stderr, "peak_fill_test back: PASS\n");
    return bad ? 1 : 0;
}

int reuse() {
    constexpr size_t kBlocks = 64;
    std::vector<uint8_t*> v;
    v.reserve(kBlocks);
    pacedFill(v, kBlocks, 4.0, 0);
    // Until the fill's pages are compressed.
    Count c;
    for (int t = 0; t < 100; ++t) {
        sleepMs(100);
        c = countGone(v);
        if (c.gone * 10 >= c.all * 9) break;
    }
    const Peak p1 = peak();
    if (c.gone * 10 < c.all * 9 || p1.c[1] < c.all / 2) {
        fprintf(stderr, "FAIL: %zu of %zu pages compressed 10 s after the fill, %llu of them eagerly\n",
                c.gone, c.all, (unsigned long long)p1.c[1]);
        return 1;
    }
    for (uint8_t* p : v) free(p);
    v.clear();
    for (size_t i = 0; i < kBlocks; ++i) {
        uint8_t* p = block();
        fillChunk(p, 500 + i);
        v.push_back(p);
    }
    sleepMs(2500);
    const Peak p2 = peak();
    fprintf(stderr, "peak_fill_test reuse: compressed=%llu; back %llu before the free, %llu after the pages' "
                    "next owner wrote them\n",
            (unsigned long long)p1.c[1], (unsigned long long)p1.c[2], (unsigned long long)p2.c[2]);
    int bad = 0;
    if (p2.c[2] > p1.c[2] + c.all / 16) {
        fprintf(stderr, "FAIL: freed pages count as eager pages that came back\n");
        ++bad;
    }
    for (size_t i = 0; i < v.size(); ++i)
        if (!checkChunk(v[i], 500 + i)) { fprintf(stderr, "FAIL: block %zu reads back wrong\n", i); ++bad; break; }
    if (!bad) fprintf(stderr, "peak_fill_test reuse: PASS\n");
    return bad ? 1 : 0;
}

int twice() {
    constexpr size_t kBlocks = 96;
    std::vector<uint8_t*> v;
    v.reserve(kBlocks);
    const auto t0 = Clock::now();
    size_t rewritten = 0;
    auto rewriteDue = [&] {
        const double now_s = std::chrono::duration<double>(Clock::now() - t0).count();
        while (rewritten < v.size() && now_s >= 8.0 * static_cast<double>(rewritten + 1) / kBlocks + 0.5) {
            fillChunk(v[rewritten], 3000 + rewritten);
            ++rewritten;
        }
    };
    for (size_t i = 0; i < kBlocks; ++i) {
        uint8_t* p = block();
        fillChunk(p, i);
        v.push_back(p);
        std::this_thread::sleep_until(t0 + std::chrono::duration<double>(8.0 * static_cast<double>(i + 1) / kBlocks));
        rewriteDue();
    }
    // The blocks of the first 3 s.
    const std::vector<uint8_t*> early(v.begin(), v.begin() + 36);
    const Count c = countGone(early);
    const Peak p = peak();
    while (rewritten < kBlocks) { sleepMs(20); rewriteDue(); }
    fprintf(stderr, "peak_fill_test twice: raised=%llu compressed=%llu back=%llu; %zu of %zu pages of the blocks "
                    "of the first 3 s compressed at the end of the fill\n",
            (unsigned long long)p.c[0], (unsigned long long)p.c[1], (unsigned long long)p.c[2], c.gone, c.all);
    int bad = 0;
    if (c.gone * 10 < c.all * 9) {
        fprintf(stderr, "FAIL: blocks written twice within half a second were not all compressed eagerly "
                        "after the second write\n");
        ++bad;
    }
    if (p.c[2] * 8 > p.c[1] + 8) {
        fprintf(stderr, "FAIL: %llu of %llu eager pages came back: they were raised before their second write\n",
                (unsigned long long)p.c[2], (unsigned long long)p.c[1]);
        ++bad;
    }
    for (size_t i = 0; i < v.size(); ++i)
        if (!checkChunk(v[i], 3000 + i)) { fprintf(stderr, "FAIL: block %zu reads back wrong\n", i); ++bad; break; }
    if (!bad) fprintf(stderr, "peak_fill_test twice: PASS\n");
    return bad ? 1 : 0;
}

int ahead() {
    constexpr size_t kMiB = 96;
    uint8_t* const p = static_cast<uint8_t*>(malloc(kMiB * kChunk));
    if (!p) { fprintf(stderr, "FAIL: malloc\n"); return 1; }
    const auto t0 = Clock::now();
    int bad = 0;
    uint64_t most_raised = 0;
    for (size_t i = 0; i < kMiB; ++i) {
        fillChunk(p + i * kChunk, i);
        std::this_thread::sleep_until(t0 + std::chrono::duration<double>(4.0 * static_cast<double>(i + 1) / kMiB));
        const Peak pk = peak();
        most_raised = pk.c[0];
        if (pk.c[0] > (i + 1) * (kChunk / 4096) && !bad) {
            fprintf(stderr, "FAIL: %llu pages raised when %zu had been written: pages that were never written "
                            "are taken for pages written once\n",
                    (unsigned long long)pk.c[0], (i + 1) * (kChunk / 4096));
            ++bad;
        }
    }
    sleepMs(2500);
    const Peak pk = peak();
    fprintf(stderr, "peak_fill_test ahead: raised=%llu (at the end of the fill %llu) compressed=%llu back=%llu\n",
            (unsigned long long)pk.c[0], (unsigned long long)most_raised, (unsigned long long)pk.c[1],
            (unsigned long long)pk.c[2]);
    if (pk.c[2] > 64) {
        fprintf(stderr, "FAIL: %llu pages of a block that was written once came back\n", (unsigned long long)pk.c[2]);
        ++bad;
    }
    for (size_t i = 0; i < kMiB; ++i)
        if (!checkChunk(p + i * kChunk, i)) { fprintf(stderr, "FAIL: MiB %zu reads back wrong\n", i); ++bad; break; }
    if (!bad) fprintf(stderr, "peak_fill_test ahead: PASS\n");
    return bad ? 1 : 0;
}

int second() {
    constexpr size_t kHot = 8, kBlocks = 32;
    std::vector<uint8_t*> hot, v;
    const auto t0 = Clock::now();
    auto rewriteHot = [&](unsigned round) {
        for (size_t i = 0; i < hot.size(); ++i) fillChunk(hot[i], 4000 + round * 16 + i);
    };
    unsigned round = 0;
    auto last = t0;
    auto keepHot = [&] {
        if (Clock::now() - last >= std::chrono::milliseconds(300)) {
            rewriteHot(++round);
            last = Clock::now();
        }
    };
    // First fill, 4 s. The hot blocks come 1.5 s into it, when the growth
    // has been seen whatever the tick's phase: a page first written in a
    // tick that saw less than 4 MiB of growth is no fill page at all.
    for (size_t i = 0; i < kBlocks; ++i) {
        if (i == 12) {
            for (size_t k = 0; k < kHot; ++k) hot.push_back(block());
            rewriteHot(0);
        }
        uint8_t* p = block();
        fillChunk(p, i);
        v.push_back(p);
        while (std::chrono::duration<double>(Clock::now() - t0).count() < 4.0 * static_cast<double>(i + 1) / kBlocks) {
            keepHot();
            sleepMs(10);
        }
    }
    while (std::chrono::duration<double>(Clock::now() - t0).count() < 7.5) { keepHot(); sleepMs(10); }
    const Peak p1 = peak();
    // A page that is written every tick is never raised, so never armed for
    // the read check: no hot page has been backed off.
    size_t hot_backed_off = 0;
    for (uint8_t* h : hot)
        for (size_t off = 0; off < kChunk; off += 4096) {
            int st = 0, cold = 0, rc = 0;
            if (page_info(h + off, &st, &cold, &rc) == 0 && rc > 0) ++hot_backed_off;
        }
    rewriteHot(++round);
    // Second fill; the hot blocks are left alone from here.
    bool saw_eager = false;
    const auto t1 = Clock::now();
    for (size_t i = 0; i < kBlocks; ++i) {
        uint8_t* p = block();
        fillChunk(p, 100 + i);
        v.push_back(p);
        std::this_thread::sleep_until(t1 + std::chrono::duration<double>(4.0 * static_cast<double>(i + 1) / kBlocks));
        saw_eager |= (peak().flags & 2) != 0;
    }
    const Count c = countGone(hot);
    const Peak p2 = peak();
    fprintf(stderr, "peak_fill_test second: raised %llu in the first fill, %llu by the end of the second; "
                    "%zu of %zu pages of the blocks written throughout the first are compressed\n",
            (unsigned long long)p1.c[0], (unsigned long long)p2.c[0], c.gone, c.all);
    int bad = 0;
    if (!saw_eager || p2.c[0] <= p1.c[0]) {
        fprintf(stderr, "FAIL: nothing was raised in the second fill; the test shows nothing\n");
        ++bad;
    }
    if (c.gone != 0) {
        fprintf(stderr, "FAIL: pages written all through the first fill were taken for fill pages of the second\n");
        ++bad;
    }
    if (hot_backed_off != 0) {
        fprintf(stderr, "FAIL: %zu pages that were written in every tick of the first fill were raised and armed "
                        "for the read check\n", hot_backed_off);
        ++bad;
    }
    for (size_t i = 0; i < hot.size(); ++i)
        if (!checkChunk(hot[i], 4000 + round * 16 + i)) { fprintf(stderr, "FAIL: hot block %zu reads back wrong\n", i); ++bad; break; }
    if (!bad) fprintf(stderr, "peak_fill_test second: PASS\n");
    return bad ? 1 : 0;
}

int drain() {
    using VoidFn = void (*)();
    const auto disable = reinterpret_cast<VoidFn>(dlsym(RTLD_DEFAULT, "smash_disable"));
    const auto enable = reinterpret_cast<VoidFn>(dlsym(RTLD_DEFAULT, "smash_enable"));
    if (!disable || !enable) { fprintf(stderr, "FAIL: no smash_disable\n"); return 1; }
    constexpr size_t kBlocks = 32;
    std::vector<uint8_t*> v;
    v.reserve(kBlocks);
    pacedFill(v, kBlocks, 2.0, 0);
    Count c;
    for (int t = 0; t < 80; ++t) {
        sleepMs(100);
        c = countGone(v);
        if (c.gone * 10 >= c.all * 8) break;
    }
    const Peak p1 = peak();
    if (c.gone * 10 < c.all * 8 || p1.c[1] < c.all / 2) {
        fprintf(stderr, "FAIL: %zu of %zu pages compressed 8 s after the fill, %llu of them eagerly\n",
                c.gone, c.all, (unsigned long long)p1.c[1]);
        return 1;
    }
    disable();
    for (int t = 0; t < 100; ++t) {
        sleepMs(100);
        c = countGone(v);
        if (c.gone == 0) break;
    }
    int bad = 0;
    if (c.gone != 0) { fprintf(stderr, "FAIL: %zu pages still compressed 10 s after smash_disable()\n", c.gone); ++bad; }
    enable();
    sleepMs(3500);
    const Peak p2 = peak();
    fprintf(stderr, "peak_fill_test drain: compressed=%llu; back %llu before the drain, %llu after it and 3 ticks\n",
            (unsigned long long)p1.c[1], (unsigned long long)p1.c[2], (unsigned long long)p2.c[2]);
    if (p2.c[2] > p1.c[2] + c.all / 16 + 64) {
        fprintf(stderr, "FAIL: pages the drain restored count as eager pages that came back\n");
        ++bad;
    }
    for (size_t i = 0; i < v.size(); ++i)
        if (!checkChunk(v[i], i)) { fprintf(stderr, "FAIL: block %zu reads back wrong\n", i); ++bad; break; }
    if (!bad) fprintf(stderr, "peak_fill_test drain: PASS\n");
    return bad ? 1 : 0;
}

int late() {
    constexpr size_t kBlocks = 32;
    std::vector<uint8_t*> v;
    v.reserve(kBlocks);
    pacedFill(v, kBlocks, 2.0, 0);
    sleepMs(14000);
    const Count c = countGone(v);
    const Peak p1 = peak();
    int bad = 0;
    // (Not all: the fill's last blocks are written after the growth was
    // last seen, and wait out the cold timeout.)
    if (c.gone * 10 < c.all * 9 || p1.c[1] < c.all / 2) {
        fprintf(stderr, "FAIL: %zu of %zu pages compressed 14 s after the fill, %llu of them eagerly\n",
                c.gone, c.all, (unsigned long long)p1.c[1]);
        return 1;
    }
    for (size_t i = 0; i < v.size(); ++i)
        if (!checkChunk(v[i], i)) { fprintf(stderr, "FAIL: block %zu reads back wrong\n", i); ++bad; break; }
    sleepMs(2500);
    const Peak p2 = peak();
    fprintf(stderr, "peak_fill_test late: compressed=%llu; back %llu before the read, %llu after\n",
            (unsigned long long)p1.c[1], (unsigned long long)p1.c[2], (unsigned long long)p2.c[2]);
    if (p2.c[2] > p1.c[2] + c.all / 16) {
        fprintf(stderr, "FAIL: pages that had stayed compressed for 10 s count as eager pages that came back\n");
        ++bad;
    }
    if (!bad) fprintf(stderr, "peak_fill_test late: PASS\n");
    return bad ? 1 : 0;
}

int guard() {
#if !defined(__linux__)
    fprintf(stderr, "SKIP: reads VmHWM (Linux)\n");
    return 77;
#else
    constexpr size_t kBlocks = 256;
    std::vector<uint8_t*> v;
    v.reserve(kBlocks);
    // A quarter of every 4 KiB random, the rest text: about 4:1.
    uint64_t x = 88172645463325252ull;
    for (size_t i = 0; i < kBlocks; ++i) {
        uint8_t* p = block();
        fillChunk(p, i);
        for (size_t off = 0; off < kChunk; off += 4096)
            for (size_t j = 0; j < 896; ++j) {
                x ^= x << 13; x ^= x >> 7; x ^= x << 17;
                p[off + j] = static_cast<uint8_t>(x);
            }
        v.push_back(p);
    }
    const size_t h0 = hwmBytes();
    const auto t0 = Clock::now();
    Count c;
    bool saw_guard = false;
    while (std::chrono::duration<double>(Clock::now() - t0).count() < 90.0) {
        sleepMs(100);
        saw_guard |= (peak().flags & 4) != 0;
        c = countGone(v);
        if (c.gone == c.all) break;
    }
    const double took = std::chrono::duration<double>(Clock::now() - t0).count();
    const size_t h1 = hwmBytes();
    const Peak p = peak();
    const double rise = static_cast<double>(h1 > h0 ? h1 - h0 : 0) / 1048576.0;
    fprintf(stderr, "peak_fill_test guard: %zu of %zu pages compressed in %.1f s; VmHWM %.1f -> %.1f MiB "
                    "(+%.1f); the guard turned %llu pages away\n",
            c.gone, c.all, took, static_cast<double>(h0) / 1048576.0, static_cast<double>(h1) / 1048576.0, rise,
            (unsigned long long)p.c[3]);
    int bad = 0;
    if (!h0 || !h1) { fprintf(stderr, "FAIL: no VmHWM in /proc/self/status\n"); return 1; }
    if (c.gone != c.all) { fprintf(stderr, "FAIL: the cold set is not compressed after 90 s\n"); ++bad; }
    if (!saw_guard) { fprintf(stderr, "FAIL: the guard was never on\n"); ++bad; }
    if (p.c[3] == 0) { fprintf(stderr, "FAIL: the guard turned nothing away in a cold wave at the peak\n"); ++bad; }
    if (rise > 16.0) {
        fprintf(stderr, "FAIL: the cold wave raised the high-water mark by %.1f MiB (limit 16)\n", rise);
        ++bad;
    }
    // The data: the random part cannot be recomputed per block here, so
    // the text part of every page.
    char line[64];
    for (size_t i = 0; i < kBlocks && !bad; ++i) {
        const int n = snprintf(line, sizeof(line), "chunk %06zu record value data store ", i);
        for (size_t off = 0; off < kChunk; off += 4096) {
            // The text repeats with period n from the block's start.
            const size_t at = off + 2048;
            if (v[i][at] != static_cast<uint8_t>(line[at % static_cast<size_t>(n)])) {
                fprintf(stderr, "FAIL: block %zu page %zu reads back wrong\n", i, off / 4096);
                ++bad;
                break;
            }
        }
    }
    if (!bad) fprintf(stderr, "peak_fill_test guard: PASS\n");
    return bad ? 1 : 0;
#endif
}

}  // namespace

int main(int argc, char** argv) {
    peak_info = reinterpret_cast<PeakFn>(dlsym(RTLD_DEFAULT, "smash_peak_info"));
    page_info = reinterpret_cast<PageInfoFn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!peak_info || !page_info) {
        fprintf(stderr, "FAIL: libsmash is not preloaded, or lacks smash_peak_info\n");
        return 1;
    }
    // The compressor starts with the first thread, as in any threaded program.
    for (int i = 0; i < 2; ++i) std::thread([] { free(malloc(64)); }).join();
    sleepMs(1500);
    const char* mode = argc > 1 ? argv[1] : "fill";
    if (!strcmp(mode, "fill")) return fill();
    if (!strcmp(mode, "back")) return back();
    if (!strcmp(mode, "reuse")) return reuse();
    if (!strcmp(mode, "twice")) return twice();
    if (!strcmp(mode, "ahead")) return ahead();
    if (!strcmp(mode, "second")) return second();
    if (!strcmp(mode, "drain")) return drain();
    if (!strcmp(mode, "late")) return late();
    if (!strcmp(mode, "guard")) return guard();
    fprintf(stderr, "usage: peak_fill_test [fill|back|reuse|twice|ahead|second|drain|late|guard]\n");
    return 2;
}
