// observe_projection_test.cpp — what SMASH_MODE=observe projects beyond "not
// written for the cold timeout" (from upstream #134; the checks are this
// branch's, see agents/tests.md). Preloaded, SMASH_COLD_TIMEOUT_SEC=4, once
// per mode (SMASH_LARGE_ONLY=0/1).
//
//   cold      32 MiB, compressible, written once
//   readhot   16 MiB, compressible, written once, then READ every 50 ms
//   writehot  16 MiB, a byte of every page WRITTEN every 50 ms, to the end
//
// With no tracker that sees reads (soft-dirty and no idle bitmap: the
// unprivileged case), readhot is never written, so it is projected reclaimed
// like cold. A run would keep it. The kernel's referenced bits say how many
// of the arena's pages are being touched, and the projection must hold that
// many back (read_held_bytes):
//   1. while readhot is read, the hold is about its size: not half of it,
//      not the cold region too (the dry run's own snapshots are reads as
//      well, and must not count), and not writehot, whose pages are
//      referenced as well and were never projected;
//   2. the saving reported is the unheld one less the hold, and the unheld
//      one is frames less blobs less a run's metadata plus the dry run's own;
//   3. once the reads stop, the hold ends, with writehot still written.
// Upstream's test also checks a hold for refault back-off; this branch has
// no such hold (agents/estimator.md).

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <time.h>
#include <unistd.h>

namespace {

constexpr size_t kMiB = 1024 * 1024;
constexpr size_t kChunk = 2 * kMiB;
constexpr size_t kNumCold = 16, kNumRead = 8, kNumWrite = 8;
const size_t kPage = static_cast<size_t>(sysconf(_SC_PAGESIZE));

void fill(unsigned char* p, size_t n, unsigned seed) {
    for (size_t i = 0; i < n; ++i)
        p[i] = static_cast<unsigned char>((i % 64) < 8 ? seed + (i / 4096) : (i % 64));
}

double now() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

// The report, read with the system calls themselves and into a buffer on
// the stack: nothing here may touch the heap between two reports, or the
// test's own allocations are part of what it measures.
struct Report {
    char text[8192];
    size_t len = 0;
    bool load(const char* path) {
        len = 0;
        const int fd = open(path, O_RDONLY);
        if (fd < 0) return false;
        ssize_t n;
        while (len < sizeof(text) - 1 && (n = read(fd, text + len, sizeof(text) - 1 - len)) > 0)
            len += static_cast<size_t>(n);
        close(fd);
        text[len] = 0;
        return len > 0;
    }
    long long num(const char* key) const {
        char k[96];
        snprintf(k, sizeof(k), "\"%s\":", key);
        const char* p = strstr(text, k);
        return p ? strtoll(p + strlen(k), nullptr, 10) : -1;
    }
    bool has(const char* key) const {
        char k[96];
        snprintf(k, sizeof(k), "\"%s\":", key);
        return strstr(text, k) != nullptr;
    }
    bool strIs(const char* key, const char* want) const {
        char k[128];
        snprintf(k, sizeof(k), "\"%s\": \"%s\"", key, want);
        return strstr(text, k) != nullptr;
    }
};

volatile unsigned long g_sink = 0;
unsigned char* g_read[kNumRead];
unsigned char* g_write[kNumWrite];
void readHot() {
    unsigned long s = 0;
    for (size_t c = 0; c < kNumRead; ++c)
        for (size_t off = 0; off < kChunk; off += kPage) s += g_read[c][off + 8];
    g_sink = g_sink + s;
}
void writeHot() {
    static unsigned char gen = 0;
    ++gen;
    for (size_t c = 0; c < kNumWrite; ++c)
        for (size_t off = 0; off < kChunk; off += kPage) g_write[c][off + 16] = gen;
}

// Poll the report every 50 ms, reading readhot or not, until pred or cap_s.
template <class Pred>
bool waitFor(const char* path, Report& r, double cap_s, bool reading, Pred pred) {
    const double t0 = now();
    while (now() - t0 < cap_s) {
        if (reading) readHot();
        writeHot();
        usleep(50 * 1000);
        if (r.load(path) && pred(r)) return true;
    }
    return false;
}

}  // namespace

int main() {
    const char* report = getenv("SMASH_OBSERVE_REPORT");
    const char* mode = getenv("SMASH_MODE");
    if (!report || !mode || strcmp(mode, "observe") != 0) {
        fprintf(stderr, "FAIL: needs SMASH_MODE=observe and SMASH_OBSERVE_REPORT\n");
        return 1;
    }
    unlink(report);
    const bool large_only = getenv("SMASH_LARGE_ONLY") && getenv("SMASH_LARGE_ONLY")[0] == '1';

    unsigned char* cold[kNumCold];
    for (size_t c = 0; c < kNumCold; ++c) {
        cold[c] = static_cast<unsigned char*>(malloc(kChunk));
        if (!cold[c]) return 2;
        fill(cold[c], kChunk, 1 + static_cast<unsigned>(c));
    }
    for (size_t c = 0; c < kNumRead; ++c) {
        g_read[c] = static_cast<unsigned char*>(malloc(kChunk));
        if (!g_read[c]) return 2;
        fill(g_read[c], kChunk, 51 + static_cast<unsigned>(c));
    }
    for (size_t c = 0; c < kNumWrite; ++c) {
        g_write[c] = static_cast<unsigned char*>(malloc(kChunk));
        if (!g_write[c]) return 2;
        fill(g_write[c], kChunk, 101 + static_cast<unsigned>(c));
    }
    const long long cold_b = static_cast<long long>(kNumCold * kChunk);
    const long long read_b = static_cast<long long>(kNumRead * kChunk);
    const long long all_b = cold_b + read_b;

    // Both regions projected. No report at all is no libsmash, or no dry run.
    static Report r;
    if (!waitFor(report, r, 60.0, true, [&](const Report& j) {
            return j.num("would_compress_bytes") >= all_b * 8 / 10; })) {
        fprintf(stderr, "FAIL: the regions were never projected (would_compress_bytes=%lld of %lld): %s\n",
                r.num("would_compress_bytes"), all_b, r.len ? r.text : "(no report)");
        return 1;
    }
    for (const char* key : {"projected_saving_no_backoff_bytes", "read_held_bytes", "referenced_bytes",
                            "observe_metadata_bytes", "run_metadata_bytes"})
        if (!r.has(key)) { fprintf(stderr, "FAIL: no %s in the report\n", key); return 1; }
#if !defined(__linux__)
    printf("SKIP: the referenced bits are Linux's\n");
    return 77;
#endif
    if (!r.strIs("read_tracking", "none")) {
        printf("SKIP: this process's reads are tracked page by page; the hold is for when they are not\n");
        return 77;
    }

    // 1. The hold while readhot is read.
    if (!waitFor(report, r, 30.0, true, [&](const Report& j) {
            return j.num("read_held_bytes") >= read_b / 2 &&
                   j.num("would_compress_bytes") >= all_b * 9 / 10; })) {
        fprintf(stderr, "FAIL: read_held_bytes=%lld (referenced_bytes=%lld) with %lld MiB read every 50 ms: %s\n",
                r.num("read_held_bytes"), r.num("referenced_bytes"), read_b / static_cast<long long>(kMiB), r.text);
        return 1;
    }
    fprintf(stderr, "held: %s", r.text);
    // Watched for 3 s more: the reading that holds the dry run's own
    // snapshots of both regions, were they counted, is in this window.
    long long held_max = 0, held_min = all_b;
    const double t1 = now();
    while (now() - t1 < 3.0) {
        readHot();
        writeHot();
        usleep(50 * 1000);
        if (!r.load(report)) continue;
        const long long h = r.num("read_held_bytes");
        if (h > held_max) held_max = h;
        if (h < held_min) held_min = h;
        // 2. The arithmetic, on every report.
        const long long sav = r.num("projected_saving_bytes"), nh = r.num("projected_saving_no_backoff_bytes");
        if (sav != nh - h) {
            fprintf(stderr, "FAIL: projected saving %lld is not the unheld %lld less the hold %lld\n", sav, nh, h);
            return 1;
        }
        const long long want = r.num("would_compress_bytes") - r.num("blob_bytes") -
                               r.num("run_metadata_bytes") + r.num("observe_metadata_bytes");
        if (nh != want) {
            fprintf(stderr, "FAIL: unheld saving %lld, frames - blobs - run metadata + observe metadata is %lld\n",
                    nh, want);
            return 1;
        }
        const long long pages = (r.num("would_compress_bytes") + r.num("shadow_bytes")) / static_cast<long long>(kPage);
        if (r.num("run_metadata_bytes") < pages * 16 || r.num("run_metadata_bytes") > pages * 64) {
            fprintf(stderr, "FAIL: run_metadata_bytes=%lld for %lld pages\n", r.num("run_metadata_bytes"), pages);
            return 1;
        }
        if (r.num("observe_metadata_bytes") <= 0) {
            fprintf(stderr, "FAIL: observe_metadata_bytes=%lld\n", r.num("observe_metadata_bytes"));
            return 1;
        }
    }
    if (held_max > read_b + read_b / 2) {
        fprintf(stderr, "FAIL: read_held_bytes reached %lld, well above the %lld that are read\n", held_max, read_b);
        return 1;
    }
    if (held_min < read_b / 2) {
        fprintf(stderr, "FAIL: read_held_bytes fell to %lld while %lld were still read\n", held_min, read_b);
        return 1;
    }
    if (r.num("projected_saving_bytes") < cold_b / 2) {
        fprintf(stderr, "FAIL: projected saving %lld: the hold took the cold region (%lld) too\n",
                r.num("projected_saving_bytes"), cold_b);
        return 1;
    }

    // 3. The reads stop: so does the hold, a window later.
    if (!waitFor(report, r, 40.0, false, [&](const Report& j) { return j.num("read_held_bytes") < read_b / 8; })) {
        fprintf(stderr, "FAIL: read_held_bytes still %lld long after the last read: %s\n",
                r.num("read_held_bytes"), r.text);
        return 1;
    }
    fprintf(stderr, "released: %s", r.text);
    if (r.num("would_compress_bytes") < all_b * 9 / 10 || r.num("would_compress_bytes") > all_b + all_b / 8) {
        fprintf(stderr, "FAIL: would_compress_bytes is %lld; cold and readhot are %lld, writehot is not cold\n",
                r.num("would_compress_bytes"), all_b);
        return 1;
    }

    for (auto* p : cold) free(p);
    for (auto* p : g_read) free(p);
    for (auto* p : g_write) free(p);
    printf("PASS: observe projection (%s): hold %lld..%lld of %lld read\n", large_only ? "large-only" : "full",
           held_min, held_max, read_b);
    return 0;
}
