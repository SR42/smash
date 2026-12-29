// Test VmRegion allocation, release, and reuse
#include "vm/vm_region.h"
#include "vm/page_state.h"
#include "smash/config.h"

#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

using namespace smash;

static int failures = 0;

#define CHECK(cond, msg, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: " msg "\n", ##__VA_ARGS__); \
        ++failures; \
    } \
} while (0)

static void testBasicAlloc() {
    VmRegion vm;
    bool ok = vm.init(64 * kPageSize);
    CHECK(ok, "VmRegion init failed");
    // contigPages() is the bump-arena capacity — the original "total"
    // before VmRegion grew an external-page tail for application-direct
    // mmap / Mach VM tracking. totalPages() now also includes that tail.
    CHECK(vm.contigPages() == 64, "expected 64 contig pages, got %zu", vm.contigPages());
    CHECK(vm.committedPages() == 0, "expected 0 committed pages initially");

    // Allocate 4 pages
    void* p1 = vm.allocatePages(4);
    CHECK(p1 != nullptr, "allocatePages(4) failed");
    CHECK(vm.committedPages() == 4, "expected 4 committed pages");

    // Verify we can read/write the pages
    memset(p1, 0xAA, 4 * kPageSize);
    auto* bytes = static_cast<uint8_t*>(p1);
    CHECK(bytes[0] == 0xAA, "write/read failed at offset 0");
    CHECK(bytes[4 * kPageSize - 1] == 0xAA, "write/read failed at last byte");

    // Allocate more
    void* p2 = vm.allocatePages(2);
    CHECK(p2 != nullptr, "allocatePages(2) failed");
    CHECK(vm.committedPages() == 6, "expected 6 committed pages");

    // Verify no overlap
    memset(p2, 0xBB, 2 * kPageSize);
    CHECK(bytes[0] == 0xAA, "p1 corrupted after p2 alloc");
}

static void testContains() {
    VmRegion vm;
    vm.init(16 * kPageSize);

    void* p = vm.allocatePages(1);
    CHECK(p != nullptr, "alloc failed");

    auto addr = reinterpret_cast<uintptr_t>(p);
    CHECK(vm.contains(addr), "contains(base of alloc) should be true");
    CHECK(vm.contains(addr + kPageSize - 1), "contains(end of page) should be true");
    CHECK(!vm.contains(addr - 1), "contains(before region) should be false");

    size_t idx = vm.pageIndex(addr);
    CHECK(idx == 0, "first allocation should be page index 0, got %zu", idx);

    void* back = vm.pageAddress(idx);
    CHECK(back == p, "pageAddress(pageIndex(addr)) != addr");
}

static void testReleaseAndReuse() {
    VmRegion vm;
    vm.init(32 * kPageSize);

    // Allocate and release
    void* p1 = vm.allocatePages(4);
    CHECK(p1 != nullptr, "alloc p1 failed");
    memset(p1, 0x42, 4 * kPageSize);

    vm.releasePages(p1, 4);

    // Allocate again — should reuse the freed pages
    void* p2 = vm.allocatePages(4);
    CHECK(p2 != nullptr, "realloc failed");

    // Should be able to use the memory
    memset(p2, 0x55, 4 * kPageSize);
}

static void testPageStateTable() {
    PageStateTable pst;
    pst.init(64);

    // All pages should start as EMPTY (zeroed bootstrap memory)
    CHECK(pst.get(0) == PageState::EMPTY, "page 0 should be EMPTY");
    CHECK(pst.get(63) == PageState::EMPTY, "page 63 should be EMPTY");

    // Set and get
    pst.set(10, PageState::ACTIVE);
    CHECK(pst.get(10) == PageState::ACTIVE, "page 10 should be ACTIVE");

    pst.set(10, PageState::COMPRESSED);
    CHECK(pst.get(10) == PageState::COMPRESSED, "page 10 should be COMPRESSED");

    // CAS transition
    bool ok = pst.transition(10, PageState::COMPRESSED, PageState::ACTIVE);
    CHECK(ok, "transition COMPRESSED→ACTIVE should succeed");
    CHECK(pst.get(10) == PageState::ACTIVE, "page 10 should be ACTIVE after transition");

    // Failed CAS (wrong expected state)
    ok = pst.transition(10, PageState::COMPRESSED, PageState::EMPTY);
    CHECK(!ok, "transition with wrong expected state should fail");
    CHECK(pst.get(10) == PageState::ACTIVE, "page 10 should still be ACTIVE");
}

static void testPageLockTable() {
    PageLockTable plt;
    plt.init(16);

    // Basic lock/unlock
    plt.lock(5);
    plt.unlock(5);

    // Lock multiple pages
    plt.lock(0);
    plt.lock(1);
    plt.unlock(0);
    plt.unlock(1);
}

// The external-page directory: tracking a few thousand pages of one mapping
// makes a table page resident for each 1024 of them (a radix tree, from
// upstream #153). It was a hash: one table page per tracked page while every
// page was hashed by itself, one per 64 once a 64-page group took one place
// (upstream #141). Lookups and untracking still work.
static void testTrackHashLocality() {
    VmRegion vm;
    if (!vm.init(64 * kPageSize)) { CHECK(false, "init"); return; }
    constexpr size_t kN = 4096;
    void* r = mmap(nullptr, kN * kPageSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    CHECK(r != MAP_FAILED, "reserve");
    if (r == MAP_FAILED) return;
    const uintptr_t base = reinterpret_cast<uintptr_t>(r);
    const size_t before = vm.trackDirResidentBytes();
    for (size_t i = 0; i < kN; ++i)
        CHECK(vm.trackExternalPage(base + i * kPageSize) != 0, "track page %zu", i);
    const size_t grown = vm.trackDirResidentBytes() - before;
    const size_t os_page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    fprintf(stderr, "vm_region: tracking %zu pages made %zu bytes (%zu OS pages) of the directory resident\n", kN,
            grown, grown / os_page);
    CHECK(grown > 0, "the directory's resident bytes did not move: the count is not working");
    // 4096 pages in a row are in 4 or 5 second-level pages (one more where
    // the run crosses a table's end), and the first level takes one or two.
    // The grouped hash took 64.
    CHECK(grown / os_page <= 8, "tracking %zu pages in a row made %zu bytes of the directory resident; want 8 "
          "pages at most", kN, grown);
    for (size_t i = 0; i < kN; ++i) {
        const size_t idx = vm.pageIndex(base + i * kPageSize);
        CHECK(idx >= vm.contigPages() && vm.pageAddress(idx) == reinterpret_cast<void*>(base + i * kPageSize),
              "lookup of page %zu", i);
    }
    for (size_t i = 0; i < kN; i += 2) vm.untrackExternalPage(base + i * kPageSize, true);
    for (size_t i = 0; i < kN; ++i)
        CHECK(vm.contains(base + i * kPageSize) == (i % 2 == 1), "contains after untrack, page %zu", i);
    munmap(r, kN * kPageSize);
}

// The tracking directory is a radix tree with 2^16-page L2 tables: pages on
// both sides of an L2 boundary, far apart in the address space, must track,
// look up, untrack and re-track independently.
static void testTrackDirBoundaries() {
    VmRegion vm;
    if (!vm.init(64 * kPageSize)) { CHECK(false, "init"); return; }
    const size_t span = (size_t{3} << 16) * kPageSize;  // three L2 tables' worth
    void* r = mmap(nullptr, span, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    CHECK(r != MAP_FAILED, "reserve");
    const uintptr_t base = reinterpret_cast<uintptr_t>(r);
    // First page at or after an L2 boundary inside the reservation.
    const uintptr_t l2_bytes = (uintptr_t{1} << 16) * kPageSize;
    const uintptr_t edge = (base + l2_bytes - 1) & ~(l2_bytes - 1);
    const uintptr_t pages[] = {edge - 2 * kPageSize, edge - kPageSize, edge, edge + kPageSize,
                               edge + l2_bytes - kPageSize, edge + l2_bytes};
    size_t idx[6];
    for (int i = 0; i < 6; ++i) {
        idx[i] = vm.trackExternalPage(pages[i]);
        CHECK(idx[i] >= vm.contigPages(), "track boundary page %d", i);
        CHECK(vm.trackExternalPage(pages[i]) == idx[i], "re-track returns the same index, page %d", i);
    }
    for (int i = 0; i < 6; ++i) {
        CHECK(vm.pageIndex(pages[i]) == idx[i], "lookup boundary page %d", i);
        CHECK(vm.pageAddress(idx[i]) == reinterpret_cast<void*>(pages[i]), "reverse map page %d", i);
        for (int k = 0; k < i; ++k) CHECK(idx[k] != idx[i], "distinct indices %d/%d", k, i);
    }
    CHECK(!vm.contains(edge + 2 * kPageSize), "untracked neighbour is not contained");
    CHECK(vm.untrackExternalPage(pages[2], true) == idx[2], "untrack returns the index");
    CHECK(!vm.contains(pages[2]) && vm.contains(pages[1]) && vm.contains(pages[3]), "untrack is per page");
    CHECK(vm.untrackExternalPage(pages[2], true) == 0, "second untrack is a no-op");
    const size_t again = vm.trackExternalPage(pages[2]);
    CHECK(again == idx[2], "recycled slot is reused (%zu vs %zu)", again, idx[2]);
    munmap(r, span);
}

// The slot budget (4 GiB of live tracked memory). With every slot taken a
// page that is tracked already still answers with its index, a new page is
// refused without a table being made for it, and a slot given back by an
// untrack is taken by the next page.
static void testTrackBudget() {
    VmRegion vm;
    if (!vm.init(64 * kPageSize)) { CHECK(false, "init"); return; }
    const size_t budget = vm.totalPages() - vm.contigPages();
    const size_t extra = 16;
    void* r = mmap(nullptr, (budget + extra) * kPageSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    CHECK(r != MAP_FAILED, "reserve");
    if (r == MAP_FAILED) return;
    const uintptr_t base = reinterpret_cast<uintptr_t>(r);
    size_t tracked = 0;
    for (size_t i = 0; i < budget; ++i) tracked += vm.trackExternalPage(base + i * kPageSize) != 0;
    CHECK(tracked == budget, "%zu of %zu pages tracked within the budget", tracked, budget);
    const size_t first = vm.pageIndex(base);
    const size_t last = vm.pageIndex(base + (budget - 1) * kPageSize);
    CHECK(first >= vm.contigPages() && last >= vm.contigPages() && first != last, "lookups at the budget's ends");
    size_t refused = 0;
    for (size_t i = 0; i < extra; ++i) refused += vm.trackExternalPage(base + (budget + i) * kPageSize) == 0;
    CHECK(refused == extra, "%zu of %zu pages past the budget were refused", refused, extra);
    CHECK(!vm.contains(base + budget * kPageSize), "a page past the budget is contained");
    CHECK(vm.trackExternalPage(base) == first && vm.trackExternalPage(base + (budget - 1) * kPageSize) == last,
          "with the budget spent a tracked page no longer answers with its index");
    CHECK(vm.untrackExternalPage(base + 5 * kPageSize, true) != 0, "untrack within a full budget");
    const size_t reused = vm.trackExternalPage(base + budget * kPageSize);
    CHECK(reused >= vm.contigPages() && vm.pageAddress(reused) == reinterpret_cast<void*>(base + budget * kPageSize),
          "the slot an untrack gave back was not taken by the next page (index %zu)", reused);
    CHECK(vm.externalLivePages() == budget, "%zu live external pages, want %zu", vm.externalLivePages(), budget);
    munmap(r, (budget + extra) * kPageSize);
}

// allActiveRelaxed reads eight states a load between two byte-wise ends: one
// page of each other state, at every place of ranges that start and end at
// every offset in a word.
static void testAllActive() {
    PageStateTable t;
    t.init(64);
    for (size_t i = 0; i < 64; ++i) t.set(i, PageState::ACTIVE);
    int wrong = 0;
    for (size_t first = 0; first < 9; ++first)
        for (size_t n = 1; n <= 33; ++n) {
            wrong += !t.allActiveRelaxed(first, n);
            for (int st = 0; st <= 5; ++st) {
                if (st == static_cast<int>(PageState::ACTIVE)) continue;
                for (size_t i = 0; i < first + n + 2; ++i) {
                    t.set(i, static_cast<PageState>(st));
                    const bool in = i >= first && i < first + n;
                    wrong += t.allActiveRelaxed(first, n) == in;
                    t.set(i, PageState::ACTIVE);
                }
            }
        }
    CHECK(wrong == 0, "allActiveRelaxed: %d wrong answers", wrong);
}

int main() {
    testTrackHashLocality();
    testTrackDirBoundaries();
    testTrackBudget();
    testBasicAlloc();
    testContains();
    testReleaseAndReuse();
    testPageStateTable();
    testAllActive();
    testPageLockTable();

    if (failures == 0) {
        fprintf(stderr, "vm_region: all tests passed\n");
        return 0;
    } else {
        fprintf(stderr, "vm_region: %d failures\n", failures);
        return 1;
    }
}
