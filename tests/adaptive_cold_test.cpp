// adaptive_cold_test.cpp - SMASH_ADAPTIVE_COLD=1 (from upstream #100): the
// cold floor shrinks as the uncompressed heap grows past
// SMASH_ADAPTIVE_COLD_REF_MB (src/compress/compressor_thread.h
// effectiveColdFloor, coldFloor).
//
// Both modes run with a cold timeout of 30 s and a reference of 8 MiB.
//   big:   a 128 MiB block goes idle. The floor is 30 x 8 / 128, under the
//          minimum of 2 ticks, so the block must be compressed within 15 s;
//          with the configured floor nothing is compressed before 30 s.
//   small: a 4 MiB block, under the reference, keeps the configured floor:
//          nothing is compressed after 12 s.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <unistd.h>

int main(int argc, char** argv) {
    const bool big = argc > 1 && std::strcmp(argv[1], "big") == 0;
    using info_fn = int (*)(const void*, int*, int*, int*);
    auto page_info = reinterpret_cast<info_fn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!page_info) { std::fprintf(stderr, "FAIL: smash_page_info missing (libsmash not loaded)\n"); return 1; }
    const char* on = std::getenv("SMASH_ADAPTIVE_COLD");
    const char* ct = std::getenv("SMASH_COLD_TIMEOUT_SEC");
    if (!on || on[0] != '1' || !ct || std::atoi(ct) < 30) {
        std::fprintf(stderr, "FAIL: needs SMASH_ADAPTIVE_COLD=1 and SMASH_COLD_TIMEOUT_SEC >= 30\n");
        return 1;
    }
    const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const size_t bytes = big ? size_t{128} << 20 : size_t{4} << 20;
    const size_t pages = bytes / ps;
    auto* p = static_cast<unsigned char*>(std::malloc(bytes));
    if (!p) return 1;
    auto val = [](size_t off) { return static_cast<unsigned char>((off >> 12) * 5 + (off >> 6)); };
    for (size_t off = 0; off < bytes; off += 64) p[off] = val(off);
    int st0 = 0, c0 = 0, r0 = 0;
    if (page_info(p, &st0, &c0, &r0) != 0) {
        std::fprintf(stderr, "FAIL: the block is not in the arena\n");
        return 1;
    }

    auto count = [&] {
        size_t n = 0;
        for (size_t off = 0; off < bytes; off += ps) {
            int st = 0, c = 0, r = 0;
            if (page_info(p + off, &st, &c, &r) == 0 && st == 2) ++n;
        }
        return n;
    };
    int failures = 0;
    size_t compressed = 0;
    int waited = 0;
    const int limit = big ? 15000 : 12000;
    for (; waited < limit; waited += 250) {
        usleep(250000);
        compressed = count();
        if (big && compressed >= pages * 9 / 10) break;
    }
    std::printf("adaptive_cold %s: %zu of %zu pages compressed after %d ms (cold timeout %s s, reference 8 MiB)\n",
                big ? "big" : "small", compressed, pages, waited, ct);
    if (big && compressed < pages * 9 / 10) {
        std::fprintf(stderr, "FAIL: a heap 16 times the reference was not compressed in 15 s\n");
        ++failures;
    }
    if (!big && compressed > pages / 100) {
        std::fprintf(stderr, "FAIL: a heap under the reference was compressed before the configured floor\n");
        ++failures;
    }
    size_t bad = 0;
    for (size_t off = 0; off < bytes; off += 64) bad += p[off] != val(off);
    if (bad) { std::fprintf(stderr, "FAIL: %zu bytes wrong\n", bad); ++failures; }
    std::free(p);
    if (failures) { std::fprintf(stderr, "adaptive_cold: %d failure(s)\n", failures); return 1; }
    std::printf("adaptive_cold: all tests passed\n");
    return 0;
}
