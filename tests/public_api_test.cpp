// smash_hint_cold / smash_hint_hot / smash_get_stats under interposition,
// both modes (test_public_api, test_public_api_large_only). The scenario of
// phases 1, 2 (set A) and 5 is upstream #124's test; the rest is this
// branch's.
//
// SMASH_COLD_TIMEOUT_SEC=30: nothing goes cold by itself while the test
// runs, so whatever is compressed was hinted. 1 MiB blocks of compressible
// data (in the arena in both modes), in sets, each page's state read through
// smash_page_info:
//   1. control: 5 s without a hint compress nothing;
//   2. smash_hint_cold on A (idle for those 5 s), on C in the instant
//      it was rewritten, and on all but the first and last 100 bytes of each
//      block of F: A, C and F's inner pages are compressed, B (never hinted)
//      and F's first and last page are not;
//   3. D (16 MiB) is hinted cold and, the moment the first of its pages is
//      seen leaving the resident states, hot: the hint finds pages in
//      shadow (compressed, not yet released), pages being compressed and
//      pages this tick has chosen and not yet reached, and none of them is
//      compressed afterwards;
//   4. E is hinted cold and hot in one go: never compressed;
//   5. smash_hint_hot on A: resident when the call returns, no fault was
//      counted for it, and reading A afterwards causes none; C, outside the
//      range, stays compressed; B's idle counts start again; hinted cold
//      once more, A and D are compressed once more (what a hot hint brings
//      back is no fault back: counted as one, it put every block of this
//      size under the bucket's back-off, twice the cold wait);
//   6. a cold hint while the kill switch is off (G), and one that the switch
//      goes off behind (H), compress nothing once it is on again, while a
//      hint given then (I) does;
//   7. every byte reads back.
// The functions are looked up with dlsym, so the binary runs without
// libsmash too (and fails: the test is registered preloaded).
//
// "hot-then-idle" (test_public_api_hot_then_idle, cold timeout 2 s): a block
// hinted hot and then left alone is compressed like any other once it has
// been idle. A hot hint holds its pages back from compression until their
// next scan; held for good, they are never compressed again and nothing
// says so.
#include <dlfcn.h>
#include <time.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "smash/smash.h"

namespace {

using HintFn = void (*)(void*, size_t);
using StatsFn = int (*)(SmashStats*);
using InfoFn = int (*)(const void*, int*, int*, int*);
using SwitchFn = int (*)(void);

HintFn hint_cold, hint_hot;
StatsFn get_stats;
InfoFn page_info;
SwitchFn sw_disable, sw_enable;

constexpr size_t kChunk = 1u << 20;
size_t g_page = 4096;
int g_failures = 0;

#define FAIL(...) do { fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); ++g_failures; } while (0)

struct Set {
    const char* name;
    size_t n;
    unsigned seed;
    unsigned char* c[16];
};

unsigned char pat(unsigned seed, size_t i, size_t j) {
    return static_cast<unsigned char>((seed + i * 7 + j / 512) & 0x3f);
}
void fill(Set& s) {
    for (size_t i = 0; i < s.n; ++i)
        for (size_t j = 0; j < kChunk; ++j) s.c[i][j] = pat(s.seed, i, j);
}
void alloc(Set& s) {
    for (size_t i = 0; i < s.n; ++i) {
        s.c[i] = static_cast<unsigned char*>(malloc(kChunk));
        if (!s.c[i]) { fprintf(stderr, "FAIL: malloc\n"); exit(1); }
    }
    fill(s);
}
bool intact(const Set& s) {
    for (size_t i = 0; i < s.n; ++i)
        for (size_t j = 0; j < kChunk; ++j)
            if (s.c[i][j] != pat(s.seed, i, j)) {
                FAIL("set %s block %zu byte %zu reads %u, written %u", s.name, i, j,
                     (unsigned)s.c[i][j], (unsigned)pat(s.seed, i, j));
                return false;
            }
    return true;
}

// States as PageState has them.
enum { kActive = 1, kCompressed = 2, kCompressing = 3, kMonitoring = 4, kShadow = 5 };
struct Count {
    size_t pages = 0, resident = 0, compressed = 0, shadow = 0, compressing = 0, unknown = 0;
    int min_cold = 1 << 30, max_cold = 0;
};
// The pages lying wholly inside [lo, hi) of every block of the set; with
// edge = true, the pages that overlap the range without lying inside it.
Count countRange(const Set& s, size_t lo_off, size_t hi_off, bool edge = false) {
    Count r;
    for (size_t i = 0; i < s.n; ++i) {
        const uintptr_t lo = reinterpret_cast<uintptr_t>(s.c[i]) + lo_off;
        const uintptr_t hi = reinterpret_cast<uintptr_t>(s.c[i]) + hi_off;
        for (uintptr_t p = lo & ~(g_page - 1); p < hi; p += g_page) {
            const bool inside = p >= lo && p + g_page <= hi;
            if (inside == edge) continue;
            int st = 0, cold = 0, rc = 0;
            ++r.pages;
            if (page_info(reinterpret_cast<void*>(p), &st, &cold, &rc) != 0) { ++r.unknown; continue; }
            if (st == kActive || st == kMonitoring) {
                ++r.resident;
                if (cold < r.min_cold) r.min_cold = cold;
                if (cold > r.max_cold) r.max_cold = cold;
            } else if (st == kCompressed) ++r.compressed;
            else if (st == kShadow) ++r.shadow;
            else if (st == kCompressing) ++r.compressing;
        }
    }
    return r;
}
Count count(const Set& s) { return countRange(s, 0, kChunk); }
void hintAll(HintFn fn, const Set& s) {
    for (size_t i = 0; i < s.n; ++i) fn(s.c[i], kChunk);
}
void sleepMs(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, nullptr);
}
void expectResident(const Set& s, const char* when) {
    const Count c = count(s);
    if (c.resident != c.pages)
        FAIL("set %s %s: %zu of %zu pages resident (%zu compressed, %zu in shadow, %zu compressing)",
             s.name, when, c.resident, c.pages, c.compressed, c.shadow, c.compressing);
}

int hotThenIdle() {
    Set J{"J", 4, 10, {}};
    alloc(J);
    sleepMs(1500);
    hintAll(hint_hot, J);
    Count j;
    for (int t = 0; t < 300; ++t) {
        sleepMs(100);
        j = count(J);
        if (j.compressed == j.pages) break;
    }
    if (j.compressed != j.pages)
        FAIL("hinted hot and idle for 30 s since, yet %zu of J's %zu pages are compressed "
             "(%zu resident, idle counts %d..%d)", j.compressed, j.pages, j.resident, j.min_cold, j.max_cold);
    intact(J);
    if (g_failures) return 1;
    fprintf(stderr, "public_api_test hot-then-idle: PASS (%zu pages compressed)\n", j.compressed);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    hint_cold = reinterpret_cast<HintFn>(dlsym(RTLD_DEFAULT, "smash_hint_cold"));
    hint_hot = reinterpret_cast<HintFn>(dlsym(RTLD_DEFAULT, "smash_hint_hot"));
    get_stats = reinterpret_cast<StatsFn>(dlsym(RTLD_DEFAULT, "smash_get_stats"));
    page_info = reinterpret_cast<InfoFn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    sw_disable = reinterpret_cast<SwitchFn>(dlsym(RTLD_DEFAULT, "smash_disable"));
    sw_enable = reinterpret_cast<SwitchFn>(dlsym(RTLD_DEFAULT, "smash_enable"));
    if (!hint_cold || !hint_hot || !get_stats || !page_info || !sw_disable || !sw_enable) {
        fprintf(stderr, "FAIL: libsmash is not preloaded, or lacks the hint API\n");
        return 1;
    }
    g_page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    if (argc > 1 && !strcmp(argv[1], "hot-then-idle")) return hotThenIdle();

    Set A{"A", 8, 1, {}}, B{"B", 4, 2, {}}, C{"C", 4, 3, {}}, D{"D", 16, 4, {}}, E{"E", 2, 5, {}},
        F{"F", 2, 6, {}}, G{"G", 2, 7, {}}, H{"H", 2, 8, {}}, I{"I", 2, 9, {}};
    Set* all[] = {&A, &B, &C, &D, &E, &F, &G, &H, &I};
    size_t blocks = 0;
    for (Set* s : all) { alloc(*s); blocks += s->n; }

    SmashStats st{};
    if (get_stats(&st) != 0) { FAIL("smash_get_stats returned an error"); return 1; }
    if (st.managed_bytes < blocks * kChunk)
        FAIL("managed_bytes=%llu with %zu MiB allocated", st.managed_bytes, blocks);
    if (count(A).unknown) { FAIL("the blocks are not in the arena (smash_page_info)"); return 1; }

    // 1. No hint, nothing compressed.
    sleep(5);
    get_stats(&st);
    fprintf(stderr, "public_api_test: control (no hint, 5 s) compressed=%llu\n", st.compressed_pages);
    if (st.compressed_pages != 0) FAIL("%llu pages compressed without a hint", st.compressed_pages);
    for (Set* s : all) expectResident(*s, "before any hint");
    const Count b_idle = count(B);

    // 2. Cold hints: a block idle for 5 s, a block written this instant, and
    // a range that ends inside pages.
    C.seed = 33;
    fill(C);
    hintAll(hint_cold, C);
    hintAll(hint_cold, A);
    for (size_t i = 0; i < F.n; ++i) hint_cold(F.c[i] + 100, kChunk - 200);
    Count a, c, f;
    for (int t = 0; t < 200; ++t) {
        sleepMs(100);
        a = count(A); c = count(C); f = countRange(F, 100, kChunk - 100);
        if (a.compressed == a.pages && c.compressed == c.pages && f.compressed == f.pages) break;
    }
    fprintf(stderr, "public_api_test: after smash_hint_cold: A %zu/%zu, C (just written) %zu/%zu, "
                    "F inner %zu/%zu compressed\n",
            a.compressed, a.pages, c.compressed, c.pages, f.compressed, f.pages);
    if (a.compressed != a.pages) FAIL("hinted cold, yet %zu of A's %zu pages are compressed", a.compressed, a.pages);
    if (c.compressed != c.pages)
        FAIL("written and hinted cold at once: %zu of C's %zu pages are compressed", c.compressed, c.pages);
    if (f.compressed != f.pages) FAIL("%zu of F's %zu inner pages are compressed", f.compressed, f.pages);
    const Count fe = countRange(F, 100, kChunk - 100, /*edge=*/true);
    if (fe.pages == 0 || fe.resident != fe.pages)
        FAIL("a page the cold hint covered only partly was compressed (%zu of %zu resident)", fe.resident, fe.pages);
    expectResident(B, "after the hints for A, C and F");
    get_stats(&st);
    const unsigned long long want = a.compressed + c.compressed + f.compressed;
    if (st.compressed_pages < want) FAIL("compressed_pages=%llu, the test counts %llu", st.compressed_pages, want);
    if (st.compressed_bytes != st.compressed_pages * g_page)
        FAIL("compressed_bytes=%llu for %llu pages", st.compressed_bytes, st.compressed_pages);
    if (st.stored_bytes == 0 || st.stored_bytes >= st.compressed_bytes)
        FAIL("stored_bytes=%llu for %llu compressed bytes", st.stored_bytes, st.compressed_bytes);
    if (st.compressions < st.compressed_pages)
        FAIL("compressions=%llu, compressed_pages=%llu", st.compressions, st.compressed_pages);

    // 3. Hot hint in the middle of the tick that compresses D. 4. Cold and
    // hot in one go.
    hintAll(hint_cold, D);
    Count d;
    bool caught = false;
    for (int t = 0; t < 200000 && !caught; ++t) {
        struct timespec ts = {0, 100000};
        nanosleep(&ts, nullptr);
        d = count(D);
        caught = d.resident != d.pages;
    }
    // Highest block first: the workers come up through the arena, so the
    // blocks they have not reached are hinted while their pages are still
    // resident, and compressed afterwards unless the hint stops that. Lowest
    // first, the hint walked behind the workers and met every page after
    // them, compressed or in shadow.
    for (size_t i = D.n; i-- > 0;) hint_hot(D.c[i], kChunk);
    fprintf(stderr, "public_api_test: smash_hint_hot on D with %zu of %zu pages in shadow, %zu being "
                    "compressed, %zu compressed, %zu not yet reached\n",
            d.shadow, d.pages, d.compressing, d.compressed, d.resident);
    if (!caught) FAIL("D was hinted cold and none of its pages left the resident states in 20 s");
    else if (d.resident == 0)
        fprintf(stderr, "public_api_test: note: the tick had reached all of D; a page chosen and not "
                        "yet compressed was not part of this run\n");
    hintAll(hint_cold, E);
    hintAll(hint_hot, E);
    sleep(4);
    expectResident(D, "4 s after a hot hint in the tick that was compressing it");
    expectResident(E, "4 s after a cold hint and a hot hint in one go");

    // 5. Hot hint on compressed pages, and on idle ones.
    SmashStats s0{}, s1{}, s2{};
    get_stats(&s0);
    hintAll(hint_hot, A);
    get_stats(&s1);
    expectResident(A, "when smash_hint_hot returned");
    if (s1.compressed_pages + a.pages > s0.compressed_pages)
        FAIL("compressed_pages %llu before the hot hint for A's %zu pages, %llu after",
             s0.compressed_pages, a.pages, s1.compressed_pages);
    if (!intact(A)) return 1;
    get_stats(&s2);
    fprintf(stderr, "public_api_test: smash_hint_hot on A: %llu faults counted in the call, %llu reading A afterwards\n",
            s1.decompress_faults - s0.decompress_faults, s2.decompress_faults - s1.decompress_faults);
    if (s1.decompress_faults != s0.decompress_faults)
        FAIL("the hot hint's restores were counted as %llu faults", s1.decompress_faults - s0.decompress_faults);
    if (s2.decompress_faults != s1.decompress_faults)
        FAIL("%llu faults reading A after the hot hint", s2.decompress_faults - s1.decompress_faults);
    c = count(C);
    if (c.compressed != c.pages) FAIL("the hot hint for A restored pages of C (%zu of %zu compressed)", c.compressed, c.pages);
    hintAll(hint_hot, B);
    sleepMs(1500);
    const Count b_hot = count(B);
    fprintf(stderr, "public_api_test: B's idle counts %d..%d before the hot hint, %d..%d after\n",
            b_idle.min_cold, b_idle.max_cold, b_hot.min_cold, b_hot.max_cold);
    if (b_idle.min_cold < 3)
        fprintf(stderr, "public_api_test: note: B was idle for under 3 ticks, its counts are not checked\n");
    else if (b_hot.max_cold > 2)
        FAIL("hinted hot, yet an idle count of B is %d (was %d..%d)", b_hot.max_cold, b_idle.min_cold, b_idle.max_cold);
    // Cold again after hot: A had been compressed, D had been in the middle
    // of it.
    hintAll(hint_cold, A);
    hintAll(hint_cold, D);
    for (int t = 0; t < 200; ++t) {
        sleepMs(100);
        a = count(A); d = count(D);
        if (a.compressed == a.pages && d.compressed == d.pages) break;
    }
    fprintf(stderr, "public_api_test: hinted cold again: A %zu/%zu, D %zu/%zu compressed\n",
            a.compressed, a.pages, d.compressed, d.pages);
    if (a.compressed != a.pages)
        FAIL("hinted cold after a hot hint, yet %zu of A's %zu pages are compressed (idle counts %d..%d)",
             a.compressed, a.pages, a.min_cold, a.max_cold);
    if (d.compressed != d.pages)
        FAIL("hinted cold after a hot hint in mid-compression, yet %zu of D's %zu pages are compressed (idle counts %d..%d)",
             d.compressed, d.pages, d.min_cold, d.max_cold);

    // 6. Hints and the kill switch.
    hintAll(hint_cold, H);
    if (sw_disable() != 0) FAIL("smash_disable()");
    hintAll(hint_cold, G);
    if (sw_enable() != 0) FAIL("smash_enable()");
    hintAll(hint_cold, I);
    Count ic;
    for (int t = 0; t < 200; ++t) {
        sleepMs(100);
        ic = count(I);
        if (ic.compressed == ic.pages) break;
    }
    if (ic.compressed != ic.pages)
        FAIL("hinted cold with the switch on again, yet %zu of I's %zu pages are compressed "
             "(%zu resident with idle counts %d..%d, %zu in shadow)",
             ic.compressed, ic.pages, ic.resident, ic.min_cold, ic.max_cold, ic.shadow);
    sleep(2);
    expectResident(G, "after a cold hint given while the switch was off");
    expectResident(H, "after a cold hint the switch went off behind");

    // 7. The data. I is compressed, and reading it is what a fault is:
    // those are counted.
    SmashStats f0{};
    get_stats(&f0);
    for (Set* s : all) intact(*s);
    get_stats(&st);
    if (st.decompress_faults == f0.decompress_faults)
        FAIL("reading %llu compressed pages back counted no fault (decompress_faults=%llu)",
             f0.compressed_pages, st.decompress_faults);
    if (g_failures) {
        fprintf(stderr, "public_api_test: %d failure(s)\n", g_failures);
        return 1;
    }
    fprintf(stderr, "public_api_test: PASS (compressions=%llu decompress_faults=%llu)\n",
            st.compressions, st.decompress_faults);
    return 0;
}
