// class_rounding_test.cpp - what a block of 1 KiB to 16 KiB costs in memory.
//
// A small block costs its size class, and its share of whatever its span
// has left over behind the last object. Both were large above 1 KiB: classes
// 4 per doubling rounded a block up by as much as 25 %, and a span capped
// at 8 pages left up to 2 KiB behind 30 KiB of objects. SQLite's in-memory
// pages (about 4.4 KB) took the 5120 class, 6 to a span: 5461 B each.
//
// From upstream #106 the classes above 1 KiB are 8 per doubling. The span
// lengths are this branch's: a capped class takes the length between 8 and
// 15 pages with the smallest left-over share (upstream chooses between 4
// and 8, which leaves 6 % in several classes and gives a span fewer objects).
//
//   The test fills 48 MiB with blocks of one size, with the compressor off,
//   and compares the growth of RSS with the bytes asked for:
//
//     4400 B   under 12 %   (4608 class: 4.7 % by rounding; 25 % at 5120)
//     5000 B   under 7 %    (5120 class, 8 to 10 pages: 2.4 %; 6 to 8 pages
//                            leave 2 KiB: 9.2 %)
//    15000 B   under 7 %    (15360 class, 4 to 15 pages: 2.4 %; 2 to 8 pages:
//                            9.2 %, which is what upstream's lengths give)
//
// Run preloaded, full mode, SMASH_NO_COMPRESSOR=1 (a compressed page would
// leave RSS, and the comparison with it). Exit 77 on a page size other than
// 4 KiB: the numbers above are for 4 KiB pages.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <unistd.h>

namespace {

long rssKb() {
    std::FILE* f = std::fopen("/proc/self/statm", "r");
    long total = 0, res = 0;
    if (!f) return 0;
    if (std::fscanf(f, "%ld %ld", &total, &res) != 2) res = 0;
    std::fclose(f);
    return res * (sysconf(_SC_PAGESIZE) / 1024);
}

// One call site for every block of a size, so they share an arena's slab.
__attribute__((noinline)) void* take(size_t size) {
    void* volatile p = std::malloc(size);
    return p;
}

} // namespace

int main() {
    if (!dlsym(RTLD_DEFAULT, "smash_page_info")) {
        std::fprintf(stderr, "FAIL: smash_page_info not found (not running under libsmash)\n");
        return 1;
    }
    if (sysconf(_SC_PAGESIZE) != 4096) {
        std::printf("SKIP: the expected overheads are for 4 KiB pages\n");
        return 77;
    }
    struct Case { size_t size; double max_overhead_pct; };
    const Case cases[] = {{4400, 12.0}, {5000, 7.0}, {15000, 7.0}};
    const size_t kFill = size_t{48} << 20;
    int failures = 0;
    for (const Case& c : cases) {
        const size_t n = kFill / c.size;
        void** blocks = static_cast<void**>(std::malloc(n * sizeof(void*)));
        if (!blocks) { std::fprintf(stderr, "FAIL: out of memory\n"); return 1; }
        std::memset(blocks, 0, n * sizeof(void*));
        const long before = rssKb();
        for (size_t i = 0; i < n; ++i) {
            blocks[i] = take(c.size);
            if (!blocks[i]) { std::fprintf(stderr, "FAIL: malloc(%zu) failed\n", c.size); return 1; }
            std::memset(blocks[i], static_cast<int>(i | 1), c.size);
        }
        const long after = rssKb();
        const double asked = static_cast<double>(n) * c.size / 1024.0;
        const double overhead = 100.0 * ((after - before) / asked - 1.0);
        std::printf("%5zu B x %zu: %.1f MiB asked for, RSS +%.1f MiB, overhead %.1f %% (limit %.0f %%)\n",
                    c.size, n, asked / 1024.0, (after - before) / 1024.0, overhead, c.max_overhead_pct);
        if (overhead > c.max_overhead_pct) {
            std::fprintf(stderr, "FAIL: blocks of %zu B cost %.1f %% more than their size (limit %.0f %%): "
                         "the size class or the span's left-over is larger than it should be\n",
                         c.size, overhead, c.max_overhead_pct);
            ++failures;
        }
        if (overhead < 0.0) {
            std::fprintf(stderr, "FAIL: RSS grew by less than the bytes written (%.1f %%): "
                         "the measurement is not seeing the blocks\n", overhead);
            ++failures;
        }
        // Nothing is freed: a freed span's pages stay resident for a while,
        // and the next size would grow RSS by less than it uses.
    }
    if (failures) return 1;
    std::printf("PASS: test_class_rounding\n");
    return 0;
}
