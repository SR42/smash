// test_observe_shadow_cap: SMASH_MODE=observe is paced by the shadow cap as
// a run is (SMASH_SHADOW_CAP_DIV; shadow_cap_test.cpp has the run's side).
//
// A run holds a compressed page's blob next to its frame until the reclaim
// phase has seen the page unwritten, and caps those blob bytes at 1/8 of the
// committed heap, so a heap that goes cold at once is compressed over several
// ticks. A dry run has no page in shadow. Counting none, it projected the
// whole heap compressed in one tick, a tick's worth of savings the run only
// has later; so the pages it would hold in shadow count against the cap.
//
//   256 MiB of pages that compress to about half goes cold at once (reclaim
//   delay 3 ticks, so that shadows outlive the tick that made them). Until
//   95 % of it is projected as reclaimed: pages must have been turned away,
//   and the most the cap ever counted in shadow must lie between half a cap
//   and 1.25 caps.
// Run preloaded, large-only, with SMASH_MODE=observe and SMASH_OBSERVE_REPORT.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <string>
#include <unistd.h>

namespace {
constexpr size_t kBlock = size_t{4} << 20, kBlocks = 64, kPage = 4096;

// Half of each page pseudo-random, half zero: compresses to about half.
void fillBlock(unsigned char* b, uint64_t seed) {
    uint64_t s = seed * 0x9e3779b97f4a7c15ull + 1;
    for (size_t off = 0; off < kBlock; off += kPage) {
        auto* w = reinterpret_cast<uint64_t*>(b + off);
        for (size_t k = 0; k < kPage / 16; ++k) {
            s ^= s << 13; s ^= s >> 7; s ^= s << 17;
            w[k] = s;
        }
        std::memset(b + off + kPage / 2, 0, kPage / 2);
    }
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
    using cap_fn = int (*)(uint64_t*, uint64_t*, uint64_t*, uint64_t*);
    auto cap_info = reinterpret_cast<cap_fn>(dlsym(RTLD_DEFAULT, "smash_shadow_cap_info"));
    if (!report || !mode || strcmp(mode, "observe") != 0 || !cap_info) {
        std::fprintf(stderr, "FAIL: needs libsmash preloaded, SMASH_MODE=observe and SMASH_OBSERVE_REPORT\n");
        return 1;
    }
    unlink(report);
    unsigned char* blk[kBlocks];
    for (size_t i = 0; i < kBlocks; ++i) {
        blk[i] = static_cast<unsigned char*>(malloc(kBlock));
        if (!blk[i]) { std::fprintf(stderr, "FAIL: malloc\n"); return 1; }
        fillBlock(blk[i], i);
    }
    const long long total = static_cast<long long>(kBlocks * kBlock);
    long long would = 0;
    int waited = 0;
    for (; waited < 120000 && would < total * 95 / 100; waited += 200) {
        usleep(200 * 1000);
        would = jsonInt(report, "would_compress_bytes");
    }
    uint64_t div = 0, cap_bytes = 0, out_max = 0, turned = 0;
    cap_info(&div, &cap_bytes, &out_max, &turned);
    std::fprintf(stderr, "projected %lld of %lld MiB after %d ms; cap %.0f MiB (1/%llu), most in shadow %.0f MiB, "
                         "turned away %llu\n",
                 would >> 20, total >> 20, waited, cap_bytes / 1048576.0, (unsigned long long)div,
                 out_max / 1048576.0, (unsigned long long)turned);
    int failures = 0;
    if (would < total * 95 / 100) { std::fprintf(stderr, "FAIL: the heap was not projected in 120 s\n"); ++failures; }
    if (div == 0 || cap_bytes == 0) { std::fprintf(stderr, "FAIL: the cap is off\n"); ++failures; }
    if (turned == 0) { std::fprintf(stderr, "FAIL: no page was turned away: the cap did not bind\n"); ++failures; }
    if (out_max < cap_bytes / 2) {
        std::fprintf(stderr, "FAIL: the cap counted at most %.0f MiB in shadow, under half of it: the pages a run "
                             "would hold in shadow are not counted\n", out_max / 1048576.0);
        ++failures;
    }
    if (out_max > cap_bytes + cap_bytes / 4) {
        std::fprintf(stderr, "FAIL: %.0f MiB of blobs would have been in shadow at one tick, over the cap of %.0f MiB\n",
                     out_max / 1048576.0, cap_bytes / 1048576.0);
        ++failures;
    }
    for (auto* p : blk) free(p);
    if (failures) return 1;
    std::fprintf(stderr, "PASS\n");
    return 0;
}
