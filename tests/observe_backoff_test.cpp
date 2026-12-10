// test_observe_backoff: SMASH_MODE=observe backs a page off after a projected
// fault back, as a run does after a real one.
//
// A run that compresses a page and sees it fault back doubles the page's wait
// before the next compression (recompress_count_), so a page that is touched
// once a period is compressed twice and then left alone. The dry run has no
// fault to count: it learns of the access from the tracker, and has to count
// it the same way, or it projects a compression and a fault back for every
// period, for ever, and a saving the run would not keep.
//
//   16 MiB is rewritten every 5 s, eight times, at a cold timeout of 1 s
//   (a page is snapshotted 3 ticks after a write and counts as reclaimed
//   one tick later, so a rewrite 5 s on finds it reclaimed; at 3 s it would
//   find it in its shadow window every time, a discard and no fault). Each
//   page must be projected as faulted back at least once (the scenario
//   arose) and at most four times (backed off: the doubled wait passes the
//   period after two or three; without it, seven), and smash_page_info must
//   show a back-off count on the pages.
// Run preloaded with SMASH_MODE=observe, SMASH_OBSERVE_REPORT, interval 1 s.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <string>
#include <time.h>
#include <unistd.h>

namespace {
constexpr size_t kMiB = 1024 * 1024, kChunk = 2 * kMiB, kChunks = 8, kPage = 4096;

void fill(unsigned char* p, size_t n, unsigned seed) {
    for (size_t i = 0; i < n; ++i)
        p[i] = static_cast<unsigned char>((i % 64) < 8 ? seed + (i / 4096) : (i % 64));
}
double now() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}
long long jsonInt(const char* path, const char* key) {
    std::string js;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) js.append(buf, static_cast<size_t>(n));
    close(fd);
    const std::string k = std::string("\"") + key + "\":";
    const size_t pos = js.find(k);
    return pos == std::string::npos ? -1 : std::strtoll(js.c_str() + pos + k.size(), nullptr, 10);
}
}  // namespace

int main() {
    const char* report = getenv("SMASH_OBSERVE_REPORT");
    const char* mode = getenv("SMASH_MODE");
    using info_fn = int (*)(const void*, int*, int*, int*);
    auto page_info = reinterpret_cast<info_fn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!report || !mode || strcmp(mode, "observe") != 0 || !page_info) {
        fprintf(stderr, "FAIL: needs libsmash preloaded, SMASH_MODE=observe and SMASH_OBSERVE_REPORT\n");
        return 1;
    }
    unlink(report);
    unsigned char* blk[kChunks];
    for (size_t c = 0; c < kChunks; ++c) {
        blk[c] = static_cast<unsigned char*>(malloc(kChunk));
        fill(blk[c], kChunk, 1);
    }
    const long long pages = static_cast<long long>(kChunks * kChunk / kPage);
    const int kPeriods = 8;
    for (int k = 1; k <= kPeriods; ++k) {
        const double t = now();
        while (now() - t < 5.0) usleep(50 * 1000);
        for (size_t c = 0; c < kChunks; ++c) fill(blk[c], kChunk, 1 + static_cast<unsigned>(k));
        fprintf(stderr, "period %d: refaults_write=%lld snapshots=%lld\n", k,
                jsonInt(report, "refaults_write"), jsonInt(report, "snapshots"));
    }
    usleep(2500 * 1000);   // the last rewrite's tick, and a report after it
    const long long rf = jsonInt(report, "refaults_write");
    size_t backed = 0, sampled = 0;
    for (size_t c = 0; c < kChunks; ++c)
        for (size_t off = 0; off < kChunk; off += 64 * kPage, ++sampled) {
            int st = 0, cold = 0, rc = 0;
            if (page_info(blk[c] + off, &st, &cold, &rc) == 0 && rc > 0) ++backed;
        }
    fprintf(stderr, "refaults_write=%lld for %lld pages rewritten %d times; %zu of %zu sampled pages backed off\n",
            rf, pages, kPeriods, backed, sampled);
    int failures = 0;
    if (rf < pages * 8 / 10) {
        fprintf(stderr, "FAIL: under one projected fault back per page: the scenario did not arise\n");
        ++failures;
    }
    if (rf > pages * 4) {
        fprintf(stderr, "FAIL: over four projected faults back per page: no back-off\n");
        ++failures;
    }
    if (backed < sampled * 8 / 10) {
        fprintf(stderr, "FAIL: the pages carry no back-off count\n");
        ++failures;
    }
    for (auto* p : blk) free(p);
    if (failures) return 1;
    fprintf(stderr, "PASS\n");
    return 0;
}
