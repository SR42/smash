// SMASH_RETENTION=breakeven (src/compress/retention.h): a page's window, the
// stay below which a come-back counts against it, is its bucket's break-even
// gap, stamped on the page when it is compressed, in place of the shared
// window (8 ticks). One executable, run in full and large-only mode
// (tests/CMakeLists.txt).
//
// The test's name and its first two cases are upstream #194's. Upstream reads
// its classification off the SIGUSR2 stats line; this one reads the page's
// own back-off count (smash_page_info's third value), which is what the
// window changes and what Phase 2 goes by, and the published window off the
// metrics file. The third case is this branch's.
//
// Run with SMASH_COLD_TIMEOUT_SEC=1, SMASH_RETENTION=breakeven,
// SMASH_RETENTION_PRICE=0.0001 (memory so cheap that every bucket's gap is
// above the clamp), SMASH_RETENTION_WMAX_SEC=20, SMASH_PREFETCH=off (a fault
// restores its page and nothing else), SMASH_DEFER_PHASES_MS=0,
// SMASH_METRICS_FILE=<path with %p>, SMASH_METRICS_INTERVAL_SEC=1.
//   1. Fill two 2 MiB blocks and wait until a page of block A is COMPRESSED.
//      No bucket has a window yet: the page is stamped with none.
//   2. Wait for the coordinator to publish the windows (every 16 ticks): the
//      metrics file's smash_retention_window_seconds reaches the clamp.
//   3. UNSTAMPED: A's page, compressed without a break for more than the
//      shared window and less than 20 s, is read. Its count must not move:
//      a page's window is the one its compression gave it.
//   4. STAMPED: a fresh block C is filled; a page of it that has been
//      COMPRESSED without a break for 12 s is read. Inside its 20-tick
//      window: its count must go up by one. (Under the shared window it had
//      stayed, and the count does not move.)
//   5. AGAIN: the same page is compressed again and read after another 12 s.
//      Its count must be 2: inside its window a page earns no back-off back.
//      (Decaying every 8 ticks as without the mode, the count was 0 again
//      before the read and 1 after it.)
//   6. The three blocks read back byte for byte.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <thread>
#include <unistd.h>

namespace {

constexpr size_t kChunk = 2 * 1024 * 1024;
constexpr size_t kPage = 4096;
constexpr int kCompressed = 2;   // PageState::COMPRESSED
constexpr double kClampS = 20;   // SMASH_RETENTION_WMAX_SEC
constexpr double kSharedS = 8;   // the shared window, ticks of 1 s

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
void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// The metrics file's smash_retention_window_seconds, or -1.
double publishedWindow(const std::string& path) {
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return -1;
    char line[512];
    double v = -1;
    static const char key[] = "smash_retention_window_seconds ";
    while (fgets(line, sizeof(line), f))
        if (!strncmp(line, key, sizeof(key) - 1)) v = atof(line + sizeof(key) - 1);
    fclose(f);
    return v;
}

// How long the page has been seen COMPRESSED at every poll, kept by poll().
struct Stay {
    const unsigned char* p;
    double since = -1;
    int rc = 0;
    void poll() {
        const Info i = infoOf(p);
        if (i.ok && i.state == kCompressed) {
            if (since < 0) since = nowS();
            rc = i.rc;
        } else {
            since = -1;
        }
    }
    double length() const { return since < 0 ? 0 : nowS() - since; }
    // Poll until the stay is `want` seconds long; false after `timeout_s`.
    bool waitFor(double want, double timeout_s) {
        const double deadline = nowS() + timeout_s;
        for (;;) {
            poll();
            if (length() >= want) return true;
            if (nowS() > deadline) return false;
            sleepMs(20);
        }
    }
};

unsigned char* filled(size_t chunk) {
    auto* b = static_cast<unsigned char*>(malloc(kChunk));
    if (!b) { fprintf(stderr, "FAIL: malloc\n"); exit(1); }
    for (size_t j = 0; j < kChunk; ++j) b[j] = pat(chunk, j);
    return b;
}

}  // namespace

int main() {
    g_info = reinterpret_cast<info_fn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!g_info) {
        fprintf(stderr, "FAIL: not running under libsmash (no smash_page_info)\n");
        return 1;
    }
    const char* mf = getenv("SMASH_METRICS_FILE");
    if (!mf || !strstr(mf, "%p")) {
        fprintf(stderr, "FAIL: SMASH_METRICS_FILE with %%p is not set\n");
        return 1;
    }
    std::string metrics(mf);
    metrics.replace(metrics.find("%p"), 2, std::to_string(static_cast<long>(getpid())));

    unsigned char* blk[3] = {filled(0), filled(1), nullptr};
    if (!infoOf(blk[0] + 64 * kPage).ok) {
        fprintf(stderr, "SKIP: the blocks are not in the arena (smash_page_info says so)\n");
        return 77;
    }
    int failures = 0;

    // 1, 2. A's page compressed, then the windows published.
    Stay a{blk[0] + 64 * kPage};
    if (!a.waitFor(0.0001, 60)) { fprintf(stderr, "FAIL: block A's page was never compressed\n"); return 1; }
    {
        const double deadline = nowS() + 60;
        double w = -1;
        for (;;) {
            a.poll();
            w = publishedWindow(metrics);
            if (w >= kClampS - 0.5) break;
            if (nowS() > deadline) {
                fprintf(stderr, "FAIL: no break-even window published (smash_retention_window_seconds %.1f, "
                                "want %.0f; -1: no such metric)\n", w, kClampS);
                return 1;
            }
            sleepMs(50);
        }
        fprintf(stderr, "published: mean window %.1f s; A's page compressed for %.1f s\n", w, a.length());
    }

    // 3. UNSTAMPED.
    {
        if (!a.waitFor(kSharedS + 1.5, 30)) {
            fprintf(stderr, "FAIL: block A's page did not stay compressed past the shared window\n");
            return 1;
        }
        const double stay = a.length();
        if (stay > kClampS - 2.5) {
            // Not inside the published window either: the read below would
            // prove nothing.
            fprintf(stderr, "SKIP: the windows were published %.1f s after block A's page was compressed\n", stay);
            return 77;
        }
        const int rc0 = a.rc;
        volatile unsigned char sink = a.p[17];
        (void)sink;
        const Info after = infoOf(a.p);
        fprintf(stderr, "unstamped: compressed %.1f s, count %d -> %d (state %d)\n", stay, rc0, after.rc, after.state);
        if (after.state == kCompressed) { fprintf(stderr, "FAIL: the read did not restore the page\n"); ++failures; }
        if (after.rc != rc0) {
            fprintf(stderr, "FAIL: a page compressed before any window existed was judged by a later one\n");
            ++failures;
        }
    }

    // 4. STAMPED, and 5. AGAIN.
    blk[2] = filled(2);
    Stay c{blk[2] + 64 * kPage};
    for (int round = 1; round <= 2; ++round) {
        if (!c.waitFor(12.0, 120)) {
            fprintf(stderr, "FAIL: block C's page did not stay compressed for 12 s (round %d)\n", round);
            return 1;
        }
        const double stay = c.length();
        const int rc0 = c.rc;
        volatile unsigned char sink = c.p[23];
        (void)sink;
        const Info after = infoOf(c.p);
        fprintf(stderr, "stamped, round %d: compressed %.1f s, count %d -> %d (state %d)\n",
                round, stay, rc0, after.rc, after.state);
        if (after.state == kCompressed) { fprintf(stderr, "FAIL: the read did not restore the page\n"); ++failures; }
        if (stay > kClampS - 2.5) {
            fprintf(stderr, "FAIL: the read came %.1f s into the stay, too close to the window's end\n", stay);
            ++failures;
        } else if (round == 1 && after.rc != rc0 + 1) {
            fprintf(stderr, "FAIL: a page read 12 s into its 20 s break-even window did not back off\n");
            ++failures;
        } else if (round == 2 && after.rc != 2) {
            fprintf(stderr, "FAIL: the second come-back inside the window left the count at %d, not 2 "
                            "(%d before the read: the back-off decayed inside the window)\n", after.rc, rc0);
            ++failures;
        }
        c.since = -1;
    }

    long corrupt = 0;
    for (size_t b = 0; b < 3; ++b)
        for (size_t j = 0; j < kChunk; ++j)
            if (blk[b][j] != pat(b, j)) ++corrupt;
    if (corrupt) { fprintf(stderr, "FAIL: %ld bytes read back wrong\n", corrupt); ++failures; }
    fprintf(stderr, "retention_breakeven_test: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
