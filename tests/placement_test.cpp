// placement_test.cpp - the placement policies of SMASH_AGE_ORDER (from
// upstream #100; compiled in with -DSMASH_PLACEMENT_EXPERIMENTS, so this runs
// against libsmash_placement). Each mode frees objects of 256 bytes (16 to a
// page) and looks at where the next allocations of that size land.
//
//   tap      SMASH_AGE_ORDER=3, cold timeout 1 s
//     Two objects are freed on each of 64 compressed pages, which leaves the
//     pages 87 % live. None of the next 256 allocations may land on one of
//     those pages. Then a compressed page is read, which restores it; a free
//     on it right afterwards is still a free on a cold page (refault
//     probation), so the next allocation is not that slot.
//   off      the same without SMASH_AGE_ORDER: the freed slots are handed
//     out again. The control that shows the scenario of `tap` arises.
//   sparse   SMASH_AGE_ORDER=3: 15 of 16 objects are freed on each of 64
//     compressed pages (6 % live, under SMASH_AGE_SPARSE_PCT's 25). Such a
//     page is refilled, up to that share and no further: 3 objects.
//   age      SMASH_AGE_ORDER=1: a quarter of every page's objects is freed.
//     The slots of a span that has been full are not handed out again; once
//     everything is freed, the memory is.
//   age2     SMASH_AGE_ORDER=2, cold timeout 2 s: holes on pages that are
//     still warm are reused; once the pages are compressed they are not.
//     (Nothing counts as cooling until the first page of the process has
//     been compressed: Span::classifySlotPage's latch.)
//   density  SMASH_AGE_ORDER=4: a page with 12 of 16 objects live is dense
//     and its holes stay; freed down to 4 of 16 it is refilled up to 8.
// Run preloaded, full mode.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace {

using info_fn = int (*)(const void*, int*, int*, int*);
info_fn g_info;
constexpr size_t kObj = 256, kPerPage = 4096 / kObj;
constexpr size_t kObjects = 8192;

// One call site for every allocation of the test, so that all of them are
// routed to one arena. The empty asm keeps the call from becoming a jump:
// as a tail call, malloc's return address is site()'s caller, and the two
// callers below were two call sites in two arenas (in one run out of two the
// allocations after the frees came from a slab the frees never reached).
__attribute__((noinline)) void* site() {
    void* p = std::malloc(kObj);
    __asm__ volatile("");
    return p;
}

// The slot of a warm object comes straight back: what every mode's counts
// rest on (one arena, and a thread cache that hands back what it was given).
bool warmSlotComesBack() {
    auto* a = static_cast<unsigned char*>(site());
    if (!a) return false;
    a[0] = 1;
    std::free(a);
    void* b = site();
    if (b != a) {
        std::fprintf(stderr, "FAIL: a slot freed on a page just written was not handed out again\n");
        return false;
    }
    return true;
}

int stateOf(const void* p) {
    int st = -1, c = 0, r = 0;
    return g_info(p, &st, &c, &r) == 0 ? st : -1;
}
uintptr_t pageOf(const void* p) { return reinterpret_cast<uintptr_t>(p) & ~uintptr_t{4095}; }

using Page = std::vector<unsigned char*>;
// The pages that hold 16 of the objects, each as its objects in address order.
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

bool fill(std::vector<unsigned char*>& v) {
    for (auto& p : v) {
        p = static_cast<unsigned char*>(site());
        if (!p) return false;
        std::memset(p, 0x5a, kObj);
    }
    if (stateOf(v[0]) < 0) {
        std::fprintf(stderr, "FAIL: the objects are not in the arena (wrong mode?)\n");
        return false;
    }
    return true;
}

// Wait until nine in ten of the pages are compressed, then for two more
// ticks so that Phase 1 has published their temperature.
bool waitCompressed(const std::vector<Page>& pages) {
    size_t compressed = 0;
    for (int waited = 0; waited < 60000; waited += 100) {
        usleep(100000);
        compressed = 0;
        for (const Page& pg : pages) compressed += stateOf(pg[0]) == 2;
        if (compressed >= pages.size() * 9 / 10) { usleep(2500000); return true; }
    }
    std::fprintf(stderr, "FAIL: %zu of %zu pages compressed after 60 s\n", compressed, pages.size());
    return false;
}

struct Landing { size_t same_slot = 0, same_page = 0; };
// Allocate n objects and count those that are one of `slots` or on one of
// `pages`. The objects are not written (a write would warm their pages).
Landing allocateAndCount(size_t n, const std::unordered_set<uintptr_t>& slots,
                         const std::unordered_set<uintptr_t>& pages, std::vector<unsigned char*>* keep) {
    Landing l;
    for (size_t k = 0; k < n; ++k) {
        auto* p = static_cast<unsigned char*>(site());
        if (!p) break;
        l.same_slot += slots.count(reinterpret_cast<uintptr_t>(p));
        l.same_page += pages.count(pageOf(p));
        keep->push_back(p);
    }
    return l;
}

// The largest number of `objs` on one page of `pages`.
size_t mostOnOnePage(const std::vector<unsigned char*>& objs, const std::unordered_set<uintptr_t>& pages) {
    std::vector<uintptr_t> on;
    for (auto* p : objs)
        if (pages.count(pageOf(p))) on.push_back(pageOf(p));
    std::sort(on.begin(), on.end());
    size_t most = 0;
    for (size_t k = 0; k < on.size();) {
        size_t e = k;
        while (e < on.size() && on[e] == on[k]) ++e;
        most = std::max(most, e - k);
        k = e;
    }
    return most;
}

// Free object `k` of each of 16 pages and allocate once after each free:
// the number of times the allocation is the slot just freed. A free that
// goes to the thread cache comes straight back; the bulk counts above do
// not see that, since all but one lane's worth of a few thousand frees
// overflow into the slab.
size_t straightBack(const std::vector<const Page*>& pages, size_t first, size_t k,
                    std::vector<unsigned char*>* keep) {
    size_t n = 0;
    for (size_t i = first; i < first + 16 && i < pages.size(); ++i) {
        unsigned char* victim = (*pages[i])[k];
        std::free(victim);
        auto* p = static_cast<unsigned char*>(site());
        n += p == victim;
        keep->push_back(p);
    }
    return n;
}

// Free objects [from, to) of each page (address order) and record them.
void freeOnPages(const std::vector<const Page*>& pages, size_t from, size_t to,
                 std::unordered_set<uintptr_t>* slots, std::unordered_set<uintptr_t>* page_set) {
    for (const Page* pg : pages) {
        page_set->insert(pageOf((*pg)[0]));
        for (size_t k = from; k < to; ++k) {
            slots->insert(reinterpret_cast<uintptr_t>((*pg)[k]));
            std::free((*pg)[k]);
        }
    }
}

// tap / off / sparse.
int runTap(bool tap, bool sparse) {
    std::vector<unsigned char*> objs(kObjects), fresh;
    if (!fill(objs)) return 1;
    const std::vector<Page> pages = fullPages(objs);
    if (pages.size() < 384) { std::fprintf(stderr, "FAIL: only %zu full pages\n", pages.size()); return 1; }
    if (!waitCompressed(pages)) return 1;
    std::vector<const Page*> comp;
    for (const Page& pg : pages)
        if (stateOf(pg[0]) == 2) comp.push_back(&pg);
    if (comp.size() < 200) { std::fprintf(stderr, "FAIL: only %zu compressed pages\n", comp.size()); return 1; }
    int failures = 0;
    // 64 pages from the middle: away from the span the allocations stopped in.
    const std::vector<const Page*> victims(comp.begin() + 64, comp.begin() + 128);
    std::unordered_set<uintptr_t> slots, page_set;

    if (sparse) {
        freeOnPages(victims, 0, 15, &slots, &page_set);
        const Landing l = allocateAndCount(2048, slots, page_set, &fresh);
        const size_t most = mostOnOnePage(fresh, page_set);
        std::printf("placement sparse: 15 of 16 freed on 64 compressed pages; of 2048 allocations %zu land on "
                    "them, at most %zu on one\n", l.same_page, most);
        if (l.same_page < 24) {
            std::fprintf(stderr, "FAIL: pages under 25 %% live are not refilled\n");
            ++failures;
        }
        if (most > 3) {
            std::fprintf(stderr, "FAIL: a cold page was refilled past 25 %% live\n");
            ++failures;
        }
        return failures;
    }

    freeOnPages(victims, 0, 2, &slots, &page_set);
    size_t still = 0;
    for (const Page* pg : victims) still += stateOf((*pg)[2]) == 2;
    const Landing l = allocateAndCount(256, slots, page_set, &fresh);
    std::printf("placement %s: 2 of 16 freed on 64 compressed pages (%zu still compressed); of 256 allocations "
                "%zu are a freed slot, %zu on those pages\n",
                tap ? "tap" : "off", still, l.same_slot, l.same_page);
    if (still < 60) { std::fprintf(stderr, "FAIL: the frees restored the pages\n"); ++failures; }
    if (!tap) {
        if (l.same_slot < 64) {
            std::fprintf(stderr, "FAIL: without a policy the freed slots are handed out again: the scenario "
                                 "did not arise\n");
            ++failures;
        }
        return failures;
    }
    if (l.same_slot || l.same_page) {
        std::fprintf(stderr, "FAIL: allocations landed on cold pages that are 87 %% live\n");
        ++failures;
    }

    // Refault probation: a page a read has just restored is still cold for
    // placement.
    const Page& rp = *comp[160];
    volatile unsigned char sink = rp[5][3];
    (void)sink;
    const int st = stateOf(rp[5]);
    std::free(rp[0]);
    auto* again = static_cast<unsigned char*>(site());
    std::printf("placement tap: restored page: state %d, the slot freed on it %s\n", st,
                again == rp[0] ? "came straight back" : "was not handed out");
    if (st != 1) { std::fprintf(stderr, "FAIL: the read did not restore the page\n"); ++failures; }
    if (again == rp[0] || pageOf(again) == pageOf(rp[0])) {
        std::fprintf(stderr, "FAIL: a slot on a page just restored was handed out at once\n");
        ++failures;
    }
    if (!warmSlotComesBack()) ++failures;
    size_t bad = 0;
    for (const Page* pg : comp)
        for (size_t k = 2; k < kPerPage; ++k)
            if (pg != &rp) bad += (*pg)[k][100] != 0x5a;
    if (bad) { std::fprintf(stderr, "FAIL: %zu objects lost their bytes\n", bad); ++failures; }
    return failures;
}

// age / age2.
int runAge(bool hot_reuse) {
    std::vector<unsigned char*> objs(kObjects), fresh;
    if (!fill(objs)) return 1;
    const std::vector<Page> pages = fullPages(objs);
    if (pages.size() < 384) { std::fprintf(stderr, "FAIL: only %zu full pages\n", pages.size()); return 1; }
    std::vector<const Page*> all;
    for (const Page& pg : pages) all.push_back(&pg);
    int failures = 0;
    if (!hot_reuse) {
        // One free in a span that is full, then one allocation.
        const size_t back = straightBack(all, 200, 15, &fresh);
        std::printf("placement age: of 16 slots freed in full spans %zu came straight back\n", back);
        if (back) {
            std::fprintf(stderr, "FAIL: a slot freed in a span that has been full was handed out at once\n");
            ++failures;
        }
    }
    std::unordered_set<uintptr_t> slots, page_set;
    freeOnPages(all, 0, 4, &slots, &page_set);
    const Landing warm = allocateAndCount(slots.size(), slots, page_set, &fresh);
    std::printf("placement %s: 4 of 16 freed on %zu pages; of %zu allocations %zu are a freed slot\n",
                hot_reuse ? "age2" : "age", all.size(), slots.size(), warm.same_slot);
    if (hot_reuse) {
        // Every page was written a moment ago: warm holes are reused.
        if (warm.same_slot < slots.size() / 2) {
            std::fprintf(stderr, "FAIL: holes on warm pages are not reused\n");
            ++failures;
        }
        if (!waitCompressed(pages)) return 1;
        std::vector<const Page*> comp;
        for (const Page& pg : pages)
            if (stateOf(pg[8]) == 2) comp.push_back(&pg);
        const size_t back = straightBack(comp, 100, 15, &fresh);
        std::printf("placement age2: of 16 slots freed on compressed pages %zu came straight back\n", back);
        if (back) {
            std::fprintf(stderr, "FAIL: a slot freed on a compressed page of an aged span was handed out at once\n");
            ++failures;
        }
        std::unordered_set<uintptr_t> slots2, pages2;
        freeOnPages(comp, 4, 8, &slots2, &pages2);
        const Landing cool = allocateAndCount(slots2.size(), slots2, pages2, &fresh);
        std::printf("placement age2: 4 more freed on each of %zu compressed pages; of %zu allocations %zu are a "
                    "freed slot\n", comp.size(), slots2.size(), cool.same_slot);
        if (comp.size() < 200) { std::fprintf(stderr, "FAIL: too few compressed pages\n"); ++failures; }
        if (cool.same_slot > slots2.size() / 8) {
            std::fprintf(stderr, "FAIL: holes on compressed pages of aged spans are reused\n");
            ++failures;
        }
        return failures;
    }
    // The span the allocations stopped in has never been full, and its
    // holes are reused: an eighth is far more than one span's share.
    if (warm.same_slot > slots.size() / 8) {
        std::fprintf(stderr, "FAIL: slots of spans that have been full are handed out again\n");
        ++failures;
    }
    // Free everything: empty spans are no longer aged, and their memory is
    // what the next allocations get.
    for (size_t i = 0; i < pages.size(); ++i)
        for (size_t k = 4; k < kPerPage; ++k)
            if (!(k == 15 && i >= 200 && i < 216)) std::free(pages[i][k]);   // those went above
    std::unordered_set<uintptr_t> none;
    std::vector<unsigned char*> fresh2;
    const Landing after = allocateAndCount(2048, none, page_set, &fresh2);
    std::printf("placement age: everything freed; of 2048 allocations %zu land on the old pages\n", after.same_page);
    if (after.same_page < 1024) {
        std::fprintf(stderr, "FAIL: the memory of emptied spans is not reused\n");
        ++failures;
    }
    return failures;
}

int runDensity() {
    std::vector<unsigned char*> objs(kObjects), fresh;
    if (!fill(objs)) return 1;
    const std::vector<Page> pages = fullPages(objs);
    if (pages.size() < 384) { std::fprintf(stderr, "FAIL: only %zu full pages\n", pages.size()); return 1; }
    usleep(500000);   // ten 50 ms ticks: Phase 1 has marked the dense pages
    std::vector<const Page*> all;
    for (const Page& pg : pages) all.push_back(&pg);
    int failures = 0;
    const size_t back = straightBack(all, 200, 15, &fresh);
    std::printf("placement density: of 16 slots freed on full pages %zu came straight back\n", back);
    if (back) {
        std::fprintf(stderr, "FAIL: a slot freed on a dense page was handed out at once\n");
        ++failures;
    }
    std::unordered_set<uintptr_t> slots, page_set;
    freeOnPages(all, 0, 4, &slots, &page_set);
    const Landing dense = allocateAndCount(slots.size(), slots, page_set, &fresh);
    std::printf("placement density: 4 of 16 freed on %zu pages; of %zu allocations %zu are a freed slot\n",
                all.size(), slots.size(), dense.same_slot);
    if (dense.same_slot > slots.size() / 8) {
        std::fprintf(stderr, "FAIL: holes on pages that are 75 %% live are reused\n");
        ++failures;
    }
    // 64 pages down to 4 of 16: sparse, so all their 12 holes are reusable.
    const std::vector<const Page*> victims(all.begin() + 64, all.begin() + 128);
    std::unordered_set<uintptr_t> slots2, pages2;
    freeOnPages(victims, 4, 12, &slots2, &pages2);
    usleep(500000);
    const Landing sparse = allocateAndCount(1024, slots2, pages2, &fresh);
    const size_t most = mostOnOnePage(fresh, pages2);
    std::printf("placement density: 64 pages freed down to 4 of 16; of 1024 allocations %zu land on them, at "
                "most %zu on one\n", sparse.same_page, most);
    if (sparse.same_page < 192) {
        std::fprintf(stderr, "FAIL: pages under 50 %% live are not refilled\n");
        ++failures;
    }
    if (most > 4) {
        std::fprintf(stderr, "FAIL: a page was refilled past 50 %% live\n");
        ++failures;
    }
    return failures;
}

}  // namespace

int main(int argc, char** argv) {
    g_info = reinterpret_cast<info_fn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!g_info) {
        std::fprintf(stderr, "FAIL: smash_page_info not found (not running under libsmash)\n");
        return 1;
    }
    const char* mode = argc > 1 ? argv[1] : "tap";
    int failures;
    if (!std::strcmp(mode, "tap")) failures = runTap(true, false);
    else if (!std::strcmp(mode, "off")) failures = runTap(false, false);
    else if (!std::strcmp(mode, "sparse")) failures = runTap(true, true);
    else if (!std::strcmp(mode, "age")) failures = runAge(false);
    else if (!std::strcmp(mode, "age2")) failures = runAge(true);
    else if (!std::strcmp(mode, "density")) failures = runDensity();
    else { std::fprintf(stderr, "unknown mode %s\n", mode); return 2; }
    if (failures) { std::fprintf(stderr, "placement %s: %d failure(s)\n", mode, failures); return 1; }
    std::printf("placement %s: all tests passed\n", mode);
    return 0;
}
