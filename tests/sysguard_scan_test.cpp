// sysguard_scan_test.cpp — the syscall guard's quick scan of a write() buffer
// (sysguard::holdsPlausibleWord) must agree with the obvious word-by-word
// loop. A "no" where a pointer sits would leave the page it names unpinned
// for a device that follows it; a "yes" for text would bring back an fstat
// per write(). In-process: links sysguard.cpp alone.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>

#include "sysguard/sysguard.h"

namespace {
#if defined(__x86_64__)
constexpr int kAddrBits = 56;
#else
constexpr int kAddrBits = 52;
#endif
bool plausible(uint64_t v) { return v >= 0x10000 && v < (uint64_t{1} << kAddrBits); }
bool slow(const unsigned char* p, size_t n) {
    for (size_t i = 0; i + 8 <= n; i += 4) {
        uint64_t v;
        std::memcpy(&v, p + i, 8);
        if (plausible(v)) return true;
    }
    return false;
}
bool fast(const unsigned char* p, size_t n) {
    return smash::sysguard::holdsPlausibleWord(reinterpret_cast<uintptr_t>(p), n);
}
long checks = 0, yes = 0;
bool same(const unsigned char* p, size_t n, const char* what, size_t at) {
    const bool s = slow(p, n), f = fast(p, n);
    ++checks;
    yes += s;
    if (s == f) return true;
    printf("FAIL %s: n=%zu at=%zu align=%zu: scan %d, reference %d\n", what, n, at,
           reinterpret_cast<uintptr_t>(p) & 15, f, s);
    return false;
}
}  // namespace

int main() {
    alignas(64) static unsigned char raw[4096 + 64];
    std::mt19937_64 rng(12345);
    const uint64_t values[] = {0x10000, 0xffff, 0xffffffff, 0x100000000ull, 0x0000ffff80001000ull,
                               0x00007f0012345678ull, (uint64_t{1} << kAddrBits) - 1, uint64_t{1} << kAddrBits,
                               0x7ffffffff000ull, 0};
    const unsigned char fills[] = {' ', 'z', 0x00, 0xff};
    for (size_t align = 0; align < 8; ++align) {
        unsigned char* p = raw + align;
        for (size_t n = 0; n <= 280; ++n) {
            for (unsigned char fill : fills) {
                std::memset(raw, fill, 512);
                if (!same(p, n, "plain", 0)) return 1;
                for (uint64_t v : values)
                    for (size_t at = 0; at + 8 <= n; at += 4) {
                        std::memcpy(p + at, &v, 8);
                        if (!same(p, n, "one value", at)) return 1;
                        std::memset(p + at, fill, 8);
                    }
                // Just past the end: must not be seen.
                const uint64_t v = 0x00007f0012345678ull;
                std::memcpy(p + n, &v, 8);
                if (!same(p, n, "past the end", n)) return 1;
            }
        }
    }
    for (int r = 0; r < 200000; ++r) {  // sparse random words in every size class
        const size_t n = rng() % 4097, align = rng() % 16;
        unsigned char* p = raw + align;
        const int kind = static_cast<int>(rng() % 3);
        if (r % 16 == 0)
            for (size_t i = 0; i < sizeof raw; i += 8) {
                uint64_t v = kind == 0 ? rng() : kind == 1 ? 0x2020202020202020ull : (rng() | 0xff000000ff000000ull);
                std::memcpy(raw + i, &v, 8);
            }
        if (n >= 4) {
            const uint32_t w = static_cast<uint32_t>(rng() >> (32 + rng() % 32));
            std::memcpy(p + (rng() % (n / 4)) * 4, &w, 4);
        }
        if (!same(p, n, "random", 0)) return 1;
    }
    if (yes == 0 || yes == checks) { printf("FAIL: the cases do not discriminate\n"); return 1; }
    // Text: never a candidate (no fstat for a text write()).
    std::memset(raw, 'a', sizeof raw);
    if (fast(raw, 4096)) { printf("FAIL: text taken for pointers\n"); return 1; }
    printf("PASS %ld comparisons, %ld with a pointer-like word\n", checks, yes);
    return 0;
}
