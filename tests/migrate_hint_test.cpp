// migrate_hint_test.cpp - smash_migrate_hint and smash_migrate_map (from
// upstream #100): an application that can move its own objects asks whether
// the object it is touching sits on a page that is mostly cold.
//
//   migrate_hint_test hint   (cold timeout 1 s)
//     16384 objects of 256 bytes are left alone until their pages are
//     compressed, while 1024 more are rewritten all the time.
//     - a compressed page grants a hint for a quarter of its objects (4 of
//       16: SMASH_MIGRATE_PAGE_PCT, default 25) and no more, its bit in the
//       map is set, and asking does not restore it;
//     - the pages that are written all the time grant nothing and their
//       bits are clear;
//     - a page restored by a read grants 4 again at once (the hot passenger
//       on a cold page), and nothing once its window (3 ticks) is over;
//     - a large block, a stack address and a null pointer grant nothing.
//   migrate_hint_test probe  (SMASH_MIGRATE_PROBE_PCT=100, 50 ms ticks)
//     Pages that are written all the time are never compressed, so they
//     would never grant a hint: probing opens the window on them anyway. A
//     page asked for all its objects every round must grant some, and back
//     off: over 200 ticks 4 to 60 hints (measured about 28; 0 without
//     probing, about 200 without the back-off).
// Run preloaded, full mode.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <unistd.h>
#include <vector>

namespace {

using hint_fn = int (*)(const void*);
using map_fn = int (*)(const uint64_t**, uintptr_t*, size_t*);
using info_fn = int (*)(const void*, int*, int*, int*);
hint_fn g_hint;
map_fn g_map;
info_fn g_info;
constexpr size_t kObj = 256, kPerPage = 4096 / kObj;

__attribute__((noinline)) void* coldSite() { return std::malloc(kObj); }
__attribute__((noinline)) void* hotSite() { return std::malloc(kObj); }

int stateOf(const void* p) {
    int st = -1, c = 0, r = 0;
    return g_info(p, &st, &c, &r) == 0 ? st : -1;
}
uintptr_t pageOf(const void* p) { return reinterpret_cast<uintptr_t>(p) & ~uintptr_t{4095}; }

struct Map {
    const uint64_t* bits = nullptr;
    uintptr_t base = 0;
    size_t npages = 0;
    bool has(const void* p) const {
        const uintptr_t a = reinterpret_cast<uintptr_t>(p);
        return a >= base && a < base + npages * 4096;
    }
    bool bit(const void* p) const {
        const size_t i = (reinterpret_cast<uintptr_t>(p) - base) >> 12;
        return (__atomic_load_n(&bits[i >> 6], __ATOMIC_RELAXED) >> (i & 63)) & 1;
    }
};

// The pages that hold 16 objects of `v`, as the page's objects in address
// order (the thread cache does not hand slots out in address order).
using Page = std::vector<unsigned char*>;
std::vector<Page> fullPages(std::vector<unsigned char*> v) {
    std::sort(v.begin(), v.end());
    std::vector<Page> out;
    for (size_t k = 0; k < v.size();) {
        size_t e = k;
        while (e < v.size() && pageOf(v[e]) == pageOf(v[k])) ++e;
        if (e - k == kPerPage) out.emplace_back(v.begin() + static_cast<long>(k), v.begin() + static_cast<long>(e));
        k = e;
    }
    return out;
}

void touch(std::vector<unsigned char*>& hot, unsigned round) {
    for (auto* p : hot) p[8] = static_cast<unsigned char>(round);
}

int grants(const Page& pg) {
    int n = 0;
    for (auto* p : pg) n += g_hint(p) != 0;
    return n;
}

int runHint() {
    std::vector<unsigned char*> cold(16384), hot(1024);
    for (auto& p : cold) { p = static_cast<unsigned char*>(coldSite()); if (!p) return 1; std::memset(p, 0x5a, kObj); }
    for (auto& p : hot) { p = static_cast<unsigned char*>(hotSite()); if (!p) return 1; std::memset(p, 0x33, kObj); }
    if (stateOf(cold[0]) < 0 || stateOf(hot[0]) < 0) {
        std::fprintf(stderr, "FAIL: the objects are not in the arena (wrong mode?)\n");
        return 1;
    }
    int failures = 0;
    (void)g_hint(cold[0]);   // the first call switches the bookkeeping on
    Map m;
    if (g_map(&m.bits, &m.base, &m.npages) != 1 || !m.bits || !m.has(cold[0]) || !m.has(hot[0])) {
        std::fprintf(stderr, "FAIL: smash_migrate_map gave no map that covers the objects\n");
        return 1;
    }
    const std::vector<Page> cp = fullPages(cold), hp = fullPages(hot);
    if (cp.size() < 512 || hp.size() < 16) {
        std::fprintf(stderr, "FAIL: %zu and %zu pages hold 16 of the test's objects each: too few\n", cp.size(),
                     hp.size());
        return 1;
    }
    // Wait for the cold pages to be compressed; the hot ones are written.
    size_t compressed = 0;
    int waited = 0;
    for (; waited < 60000 && compressed < cp.size() * 9 / 10; waited += 100) {
        usleep(100000);
        touch(hot, static_cast<unsigned>(waited));
        compressed = 0;
        for (const Page& pg : cp) compressed += stateOf(pg[0]) == 2;
    }
    if (compressed < cp.size() * 9 / 10) {
        std::fprintf(stderr, "FAIL: %zu of %zu cold pages compressed after 60 s\n", compressed, cp.size());
        return 1;
    }
    // One more tick, so that Phase 1 has seen them compressed.
    for (int ms = 0; ms < 1500; ms += 100) { usleep(100000); touch(hot, static_cast<unsigned>(ms)); }

    // Compressed pages: 4 of 16, the bit set, the page left compressed.
    size_t pages_asked = 0, wrong_grants = 0, bit_clear = 0, restored = 0;
    const Page* restore_page = nullptr;
    for (const Page& pg : cp) {
        if (stateOf(pg[0]) != 2) continue;
        if (!restore_page) { restore_page = &pg; continue; }   // kept for the restore
        if (pages_asked == 64) break;
        ++pages_asked;
        if (!m.bit(pg[0])) ++bit_clear;
        const int g = grants(pg);
        if (g != 4) ++wrong_grants;
        if (grants(pg) != 0) ++wrong_grants;    // the cap is spent
        if (stateOf(pg[0]) != 2) ++restored;
    }
    std::printf("migrate_hint: %zu cold pages compressed after %d ms; asked %zu: %zu did not grant exactly 4 of "
                "16 once, %zu bits clear, %zu restored by asking\n",
                compressed, waited, pages_asked, wrong_grants, bit_clear, restored);
    if (pages_asked < 32) { std::fprintf(stderr, "FAIL: too few compressed pages to ask\n"); ++failures; }
    if (wrong_grants) { std::fprintf(stderr, "FAIL: a compressed page grants a quarter of its objects, once\n"); ++failures; }
    if (bit_clear) { std::fprintf(stderr, "FAIL: compressed pages with a clear bit in the map\n"); ++failures; }
    if (restored) { std::fprintf(stderr, "FAIL: asking for a hint restored pages\n"); ++failures; }

    // Hot pages: nothing.
    size_t hot_grants = 0, hot_bits = 0;
    for (const Page& pg : hp) {
        hot_grants += static_cast<size_t>(grants(pg));
        hot_bits += m.bit(pg[0]);
    }
    std::printf("migrate_hint: %zu pages written all the time: %zu hints, %zu bits set\n", hp.size(), hot_grants,
                hot_bits);
    if (hot_grants || hot_bits) { std::fprintf(stderr, "FAIL: pages that are written all the time grant hints\n"); ++failures; }

    // A restored page: 4 at once, nothing after its window.
    if (!restore_page) { std::fprintf(stderr, "FAIL: no page left to restore\n"); return 1; }
    const Page& rp = *restore_page;
    volatile unsigned char sink = rp[0][3];   // the fault restores the page
    (void)sink;
    const int st_after = stateOf(rp[0]);
    const int g_now = grants(rp);
    for (int ms = 0; ms < 6000; ms += 100) {    // keep it (and the hot set) written past the window
        usleep(100000);
        touch(hot, static_cast<unsigned>(ms));
        rp[0][9] = static_cast<unsigned char>(ms);
    }
    const int g_late = grants(rp);
    const bool bit_late = m.bit(rp[0]);
    std::printf("migrate_hint: restored page: state %d, %d hints at once, %d after 6 s (bit %d)\n", st_after, g_now,
                g_late, bit_late ? 1 : 0);
    if (st_after != 1) { std::fprintf(stderr, "FAIL: the read did not restore the page\n"); ++failures; }
    if (g_now != 4) { std::fprintf(stderr, "FAIL: a page just restored grants a quarter of its objects\n"); ++failures; }
    if (g_late != 0 || bit_late) { std::fprintf(stderr, "FAIL: the restore window never closed\n"); ++failures; }

    // Nothing for what is not a small object in the arena.
    void* big = std::malloc(size_t{2} << 20);
    int on_stack = 0;
    if (g_hint(big) || g_hint(&on_stack) || g_hint(nullptr)) {
        std::fprintf(stderr, "FAIL: a hint for a large block, a stack address or a null pointer\n");
        ++failures;
    }
    std::free(big);
    size_t bad = 0;
    for (auto* p : cold) bad += p[100] != 0x5a;
    (void)hot;
    if (bad) { std::fprintf(stderr, "FAIL: %zu objects lost their bytes\n", bad); ++failures; }
    return failures;
}

int runProbe() {
    std::vector<unsigned char*> hot(1024);
    for (auto& p : hot) { p = static_cast<unsigned char*>(hotSite()); if (!p) return 1; std::memset(p, 0x33, kObj); }
    (void)g_hint(hot[0]);
    const std::vector<Page> hp = fullPages(hot);
    if (hp.size() < 16) { std::fprintf(stderr, "FAIL: only %zu full pages\n", hp.size()); return 1; }
    size_t total = 0, compressed_seen = 0;
    for (int ms = 0; ms < 10000; ms += 20) {
        usleep(20000);
        touch(hot, static_cast<unsigned>(ms));
        for (const Page& pg : hp) {
            total += static_cast<size_t>(grants(pg));
            compressed_seen += stateOf(pg[0]) == 2;
        }
    }
    const double per_page = static_cast<double>(total) / static_cast<double>(hp.size());
    std::printf("migrate_hint probe: %zu pages written all the time, %.1f hints a page in 10 s (200 ticks)\n",
                hp.size(), per_page);
    int failures = 0;
    if (compressed_seen) { std::fprintf(stderr, "FAIL: the hot pages were compressed; the test shows nothing\n"); ++failures; }
    if (per_page < 4) { std::fprintf(stderr, "FAIL: probing opened no window on resident pages\n"); ++failures; }
    if (per_page > 60) { std::fprintf(stderr, "FAIL: a page that gives up its whole cap every time is not backed off\n"); ++failures; }
    return failures;
}

}  // namespace

int main(int argc, char** argv) {
    g_hint = reinterpret_cast<hint_fn>(dlsym(RTLD_DEFAULT, "smash_migrate_hint"));
    g_map = reinterpret_cast<map_fn>(dlsym(RTLD_DEFAULT, "smash_migrate_map"));
    g_info = reinterpret_cast<info_fn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!g_hint || !g_map || !g_info) {
        std::fprintf(stderr, "FAIL: smash_migrate_hint, smash_migrate_map or smash_page_info missing\n");
        return 1;
    }
    const bool probe = argc > 1 && std::strcmp(argv[1], "probe") == 0;
    const int failures = probe ? runProbe() : runHint();
    if (failures) { std::fprintf(stderr, "migrate_hint: %d failure(s)\n", failures); return 1; }
    std::printf("migrate_hint: all tests passed\n");
    return 0;
}
