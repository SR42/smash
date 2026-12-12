// What counts as coming back for the recompression back-off: a page that
// faults back backs off only if it had been compressed for fewer than
// SMASH_THRASH_WINDOW_TICKS ticks. One executable, run in full and large-only
// mode (tests/CMakeLists.txt).
//
// The test's name and its two cases are upstream #154's. Upstream reads its
// classification off the SIGUSR2 stats line; this one reads the page's own
// back-off count (smash_page_info's third value), which is what the rule
// changes and what Phase 2 goes by.
//
// Run with SMASH_COLD_TIMEOUT_SEC=1, SMASH_THRASH_WINDOW_TICKS=3,
// SMASH_DEFER_PHASES_MS=0, SMASH_PREFETCH=off (a fault restores its page and
// nothing else, so the pages of the two cases stay as they are).
//   1. Fill two 2 MiB blocks (compressible in both modes), wait until a page
//      of each is COMPRESSED.
//   2. SOON: read a page of block A the moment it is seen COMPRESSED. Its
//      count must go up by one.
//   3. LATE: a page of block B that has been seen COMPRESSED without a break
//      for 6 s (3 ticks and a margin) is read. Its count must not move.
//   4. Both blocks read back byte for byte.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <thread>
#include <unistd.h>

namespace {

constexpr size_t kChunk = 2 * 1024 * 1024;
constexpr size_t kPage = 4096;
constexpr int kCompressed = 2;   // PageState::COMPRESSED

using info_fn = int (*)(const void*, int*, int*, int*);
info_fn g_info;

unsigned char pat(size_t chunk, size_t off) {
    return static_cast<unsigned char>(0x21 + chunk * 31 + (off / kPage) * 7 + (off % kPage) / 96);
}

struct Info { int state = -1, cold = 0, rc = 0; bool ok = false; };
Info infoOf(const unsigned char* p) {
    Info i;
    i.ok = g_info(p, &i.state, &i.cold, &i.rc) == 0;
    return i;
}

double nowS() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Wait until the page is COMPRESSED; false after `timeout_s`.
bool waitCompressed(const unsigned char* p, double timeout_s) {
    const double t0 = nowS();
    while (nowS() - t0 < timeout_s) {
        const Info i = infoOf(p);
        if (i.ok && i.state == kCompressed) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

}  // namespace

int main() {
    g_info = reinterpret_cast<info_fn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!g_info) {
        fprintf(stderr, "FAIL: not running under libsmash (no smash_page_info)\n");
        return 1;
    }
    unsigned char* blk[2];
    for (size_t c = 0; c < 2; ++c) {
        blk[c] = static_cast<unsigned char*>(malloc(kChunk));
        if (!blk[c]) { fprintf(stderr, "FAIL: malloc\n"); return 1; }
        for (size_t j = 0; j < kChunk; ++j) blk[c][j] = pat(c, j);
    }
    if (!infoOf(blk[0] + 64 * kPage).ok || !infoOf(blk[1] + 64 * kPage).ok) {
        fprintf(stderr, "SKIP: the blocks are not in the arena (smash_page_info says so)\n");
        return 77;
    }
    int failures = 0;

    // SOON. The page is read within a poll of becoming COMPRESSED, so it has
    // been compressed for less than a tick.
    {
        const unsigned char* p = blk[0] + 64 * kPage;
        if (!waitCompressed(p, 60)) { fprintf(stderr, "FAIL: block A's page was never compressed\n"); return 1; }
        const int rc0 = infoOf(p).rc;
        volatile unsigned char sink = p[17];
        (void)sink;
        const Info after = infoOf(p);
        fprintf(stderr, "soon: count %d -> %d (state %d)\n", rc0, after.rc, after.state);
        if (after.state == kCompressed) { fprintf(stderr, "FAIL: the read did not restore the page\n"); ++failures; }
        if (after.rc != rc0 + 1) {
            fprintf(stderr, "FAIL: a page read right after it was compressed did not back off\n");
            ++failures;
        }
    }

    // LATE. Seen COMPRESSED at every poll for 6 s: at least 5 ticks counted,
    // against a window of 3.
    {
        const unsigned char* p = blk[1] + 64 * kPage;
        const double deadline = nowS() + 90;
        double since = -1;
        int rc0 = 0;
        for (;;) {
            if (nowS() > deadline) { fprintf(stderr, "FAIL: block B's page did not stay compressed for 6 s\n"); return 1; }
            const Info i = infoOf(p);
            if (i.ok && i.state == kCompressed) {
                if (since < 0) since = nowS();
                rc0 = i.rc;
                if (nowS() - since >= 6.0) break;
            } else {
                since = -1;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        volatile unsigned char sink = p[23];
        (void)sink;
        const Info after = infoOf(p);
        fprintf(stderr, "late: count %d -> %d (state %d)\n", rc0, after.rc, after.state);
        if (after.state == kCompressed) { fprintf(stderr, "FAIL: the read did not restore the page\n"); ++failures; }
        if (after.rc != rc0) {
            fprintf(stderr, "FAIL: a page that had stayed compressed for the window backed off when it was read\n");
            ++failures;
        }
    }

    long corrupt = 0;
    for (size_t c = 0; c < 2; ++c)
        for (size_t j = 0; j < kChunk; ++j)
            if (blk[c][j] != pat(c, j)) ++corrupt;
    if (corrupt) { fprintf(stderr, "FAIL: %ld bytes read back wrong\n", corrupt); ++failures; }
    fprintf(stderr, "thrash_classify_test: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
