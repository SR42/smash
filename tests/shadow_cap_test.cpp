// shadow_cap_test.cpp - the cap on blob bytes held in COMPRESSED_SHADOW
// (SMASH_SHADOW_CAP_DIV, from upstream #104).
//
// Deferred reclaim keeps a compressed page's frame next to its blob until the
// reclaim phase has seen it unwritten, so every blob byte in shadow is memory
// the process did not hold before. When a whole heap goes cold at once it
// was all in shadow together.
//
//   256 MiB of pages that compress to about half goes cold at once, and RSS
//   is sampled every 20 ms until 95 % of the pages are COMPRESSED.
//
//   shadow_cap_test cap     the cap at its default (1/8 of the committed
//                           heap): RSS must not rise more than 1.5 caps above
//                           the level after the fill; what the reclaim phase
//                           counted in shadow must have reached half a cap
//                           and stayed under 1.25; pages must have been
//                           turned away; and the heap must end compressed.
//   shadow_cap_test off     SMASH_SHADOW_CAP_DIV=0: RSS rises by more than
//                           two of those caps. This is the scenario the cap
//                           is for; a `cap` that passes where `off` fails
//                           has tested nothing.
// Registered with a reclaim delay of 3 ticks, so that shadows outlive the
// tick that made them and the count of what is outstanding decides the
// budget (at a delay of 1, a tick that counted nothing would do as well).
// Run preloaded, large-only mode.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <unistd.h>

namespace {

double rssMb() {
    std::FILE* f = std::fopen("/proc/self/statm", "r");
    long total = 0, res = 0;
    if (!f) return 0;
    if (std::fscanf(f, "%ld %ld", &total, &res) != 2) res = 0;
    std::fclose(f);
    return static_cast<double>(res) * static_cast<double>(sysconf(_SC_PAGESIZE)) / 1048576.0;
}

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
uint64_t checkWord(uint64_t seed) {
    uint64_t s = seed * 0x9e3779b97f4a7c15ull + 1;
    s ^= s << 13; s ^= s >> 7; s ^= s << 17;
    return s;
}

}  // namespace

int main(int argc, char** argv) {
    using info_fn = int (*)(const void*, int*, int*, int*);
    using cap_fn = int (*)(uint64_t*, uint64_t*, uint64_t*, uint64_t*);
    auto page_info = reinterpret_cast<info_fn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    auto cap_info = reinterpret_cast<cap_fn>(dlsym(RTLD_DEFAULT, "smash_shadow_cap_info"));
    if (!page_info || !cap_info) {
        std::fprintf(stderr, "FAIL: smash_page_info or smash_shadow_cap_info not found (not running under libsmash)\n");
        return 1;
    }
    const bool off = argc > 1 && std::strcmp(argv[1], "off") == 0;
    int failures = 0;

    static unsigned char* blk[kBlocks];
    for (size_t i = 0; i < kBlocks; ++i) {
        blk[i] = static_cast<unsigned char*>(std::malloc(kBlock));
        if (!blk[i]) return 1;
        fillBlock(blk[i], i);
    }
    int st0 = -1, c0 = 0, r0 = 0;
    if (page_info(blk[0], &st0, &c0, &r0) != 0 || st0 != 1) {
        std::fprintf(stderr, "FAIL: the blocks are not in the arena (state %d)\n", st0);
        return 1;
    }
    const double fill_mb = rssMb();
    const size_t pages = kBlocks * kBlock / kPage;
    double peak_mb = fill_mb;
    size_t compressed = 0;
    int waited = 0;
    for (; waited < 120000 && compressed < pages * 95 / 100; waited += 20) {
        usleep(20000);
        const double r = rssMb();
        if (r > peak_mb) peak_mb = r;
        if (waited % 200) continue;
        compressed = 0;
        for (size_t i = 0; i < kBlocks; ++i)
            for (size_t o = 0; o < kBlock; o += kPage) {
                int st = 0, c = 0, rc = 0;
                if (page_info(blk[i] + o, &st, &c, &rc) == 0 && st == 2) ++compressed;
            }
    }
    const double end_mb = rssMb();
    uint64_t div = 0, cap_bytes = 0, out_max = 0, turned = 0;
    cap_info(&div, &cap_bytes, &out_max, &turned);
    // Without the cap there is no cap to read: what it would have been.
    const double cap_mb = off ? fill_mb / 8.0 : static_cast<double>(cap_bytes) / 1048576.0;
    std::printf("shadow_cap %s: divisor %llu, cap %.0f MB; RSS %.0f MB after the fill, peak %.0f MB (+%.1f caps), "
                "%.0f MB once %zu of %zu pages were compressed (%d ms); most in shadow at a tick %.0f MB; "
                "%llu pages turned away\n",
                off ? "off" : "cap", static_cast<unsigned long long>(div), cap_mb, fill_mb, peak_mb,
                (peak_mb - fill_mb) / cap_mb, end_mb, compressed, pages, waited,
                static_cast<double>(out_max) / 1048576.0, static_cast<unsigned long long>(turned));

    if (compressed < pages * 95 / 100) { std::fprintf(stderr, "FAIL: the heap did not compress in 120 s\n"); ++failures; }
    if (off) {
        if (div != 0) { std::fprintf(stderr, "FAIL: SMASH_SHADOW_CAP_DIV=0 was not read\n"); ++failures; }
        if (turned != 0) { std::fprintf(stderr, "FAIL: pages were turned away with the cap off\n"); ++failures; }
        if (peak_mb - fill_mb < 2.0 * cap_mb) {
            std::fprintf(stderr, "FAIL: without the cap RSS rose only %.0f MB: the scenario the cap is for did not arise\n",
                         peak_mb - fill_mb);
            ++failures;
        }
    } else {
        if (div == 0 || cap_bytes == 0) { std::fprintf(stderr, "FAIL: the cap is off\n"); ++failures; }
        if (turned == 0) { std::fprintf(stderr, "FAIL: no page was turned away: the cap did not bind\n"); ++failures; }
        if (out_max < cap_bytes / 2) {
            std::fprintf(stderr, "FAIL: the reclaim phase counted at most %.0f MB in shadow, under half the cap\n",
                         static_cast<double>(out_max) / 1048576.0);
            ++failures;
        }
        if (out_max > cap_bytes + cap_bytes / 4) {
            std::fprintf(stderr, "FAIL: %.0f MB of blobs were in shadow at one tick, over the cap of %.0f MB\n",
                         static_cast<double>(out_max) / 1048576.0, cap_mb);
            ++failures;
        }
        if (peak_mb - fill_mb > 1.5 * cap_mb) {
            std::fprintf(stderr, "FAIL: RSS rose %.0f MB above the fill level, over 1.5 caps\n", peak_mb - fill_mb);
            ++failures;
        }
    }
    size_t bad = 0;
    for (size_t i = 0; i < kBlocks; ++i) {
        uint64_t w;
        std::memcpy(&w, blk[i], 8);
        bad += w != checkWord(i);
        std::free(blk[i]);
    }
    if (bad) { std::fprintf(stderr, "FAIL: %zu blocks read back wrong\n", bad); ++failures; }
    if (failures) { std::fprintf(stderr, "shadow_cap: %d failure(s)\n", failures); return 1; }
    std::printf("shadow_cap: all tests passed\n");
    return 0;
}
