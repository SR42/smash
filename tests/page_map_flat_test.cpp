// PageMap with a VmRegion attached (src/core/page_map.h): the spans of the
// contiguous arena are held by the region's flat table alone, and the radix
// tree holds what lies outside it. Header only; no libsmash.
//
//   1. An arena page set one at a time and a run set as a range read back
//      through get() and getFast(), their neighbours read as no span, and
//      clearRange() takes them away.
//   2. None of that made a radix table for the arena's addresses (it did:
//      8 bytes a page beside the flat table's 8).
//   3. The page tag the lean free() reads is written with the span and
//      cleared with it.
//   4. An address outside the arena still goes to the radix tree (and, for
//      a tracked external page, to the flat table at the page's index), and
//      a PageMap with no region attached works as before.
//   5. An address at or above 2^48 has no span.
#include "core/page_map.h"
#include "core/span.h"
#include "vm/vm_region.h"
#include "smash/config.h"

#include <cstdio>
#include <sys/mman.h>

using namespace smash;

static int failures = 0;
#define CHECK(cond, msg, ...) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL: " msg "\n", ##__VA_ARGS__); \
            ++failures; \
        } \
    } while (0)

int main() {
    VmRegion vm;
    if (!vm.init(4096 * kPageSize)) {
        fprintf(stderr, "FAIL: VmRegion::init\n");
        return 1;
    }
    if (!vm.hasSpanTable() || vm.contigPages() == 0) {
        fprintf(stderr, "page_map_flat: SKIP: this region has no flat span table\n");
        return 77;
    }
    PageMap pm;
    pm.init();
    pm.attachVmRegion(&vm);

    const uintptr_t base = reinterpret_cast<uintptr_t>(vm.base());
    Span small{}, large{};
    small.size_class = 5;
    small.arena_id = 2;
    large.is_large = true;

    // 1, 2, 3
    const uintptr_t one = base + 7 * kPageSize;
    pm.set(one, &small);
    CHECK(pm.get(one) == &small && pm.get(one + 100) == &small, "an arena page set does not read back through get()");
    CHECK(pm.getFast(one) == &small, "an arena page set does not read back through getFast()");
    CHECK(pm.get(one - kPageSize) == nullptr && pm.get(one + kPageSize) == nullptr,
          "the neighbours of a page that was set have a span");
    CHECK(vm.getSpan(7) == &small, "the flat table does not hold the span of an arena page");
    const uint16_t tag = vm.pageTagTable() ? vm.pageTagTable()[7].load() : 0;
    CHECK(!vm.pageTagTable() || tag == (VmRegion::kPageTagSmall | (2u << 6) | 5u),
          "a small span's page tag is 0x%x; want small, arena 2, class 5", tag);

    const uintptr_t run = base + 100 * kPageSize;
    pm.setRange(run, 40, &large);
    size_t hit = 0;
    for (size_t i = 0; i < 40; ++i) hit += pm.get(run + i * kPageSize) == &large;
    CHECK(hit == 40, "%zu of 40 pages of a run read back", hit);
    CHECK(pm.get(run - 1) == nullptr && pm.get(run + 40 * kPageSize) == nullptr, "a run reads back past its ends");
    CHECK(!vm.pageTagTable() || vm.pageTagTable()[100].load() == 0, "a large span's page has a tag");
    CHECK(!pm.radixTableForTest(one) && !pm.radixTableForTest(run),
          "setting arena pages made a radix table for them: the flat table holds them alone");

    pm.clearRange(run, 40);
    hit = 0;
    for (size_t i = 0; i < 40; ++i) hit += pm.get(run + i * kPageSize) != nullptr;
    CHECK(hit == 0, "%zu of 40 pages still have a span after clearRange", hit);
    pm.set(one, nullptr);
    CHECK(pm.get(one) == nullptr && pm.getFast(one) == nullptr, "a cleared arena page still has a span");
    CHECK(!vm.pageTagTable() || vm.pageTagTable()[7].load() == 0, "a cleared page keeps its tag");

    // 4: a mapping of the test's own, far from the arena.
    void* out = mmap(nullptr, 64 * kPageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(out != MAP_FAILED, "mmap");
    const uintptr_t o = reinterpret_cast<uintptr_t>(out);
    CHECK(!vm.inContigArena(o), "the test's own mapping lies in the arena");
    pm.setRange(o, 3, &large);
    CHECK(pm.get(o) == &large && pm.get(o + 2 * kPageSize) == &large && pm.get(o + 3 * kPageSize) == nullptr,
          "a run outside the arena does not read back");
    CHECK(pm.getFast(o + kPageSize) == &large, "a page outside the arena does not read back through getFast()");
    CHECK(pm.radixTableForTest(o), "a run outside the arena made no radix table");
    pm.clearRange(o, 3);
    CHECK(pm.get(o) == nullptr, "a cleared page outside the arena still has a span");

    // A tracked external page has an index in the region's tables, and a
    // span set for it is in the flat table too (as it always was).
    CHECK(!vm.tracksOutsideArena(), "a region with nothing tracked says it tracks pages outside the arena");
    const uintptr_t ext = o + 10 * kPageSize;
    const size_t ext_idx = vm.trackExternalPage(ext);
    CHECK(ext_idx >= vm.contigPages() && vm.tracksOutsideArena(), "tracking an external page gave index %zu", ext_idx);
    pm.set(ext, &large);
    CHECK(pm.get(ext) == &large && vm.getSpan(ext_idx) == &large,
          "a span set for a tracked external page is not in the flat table at the page's index");
    pm.set(ext, nullptr);
    CHECK(pm.get(ext) == nullptr && vm.getSpan(ext_idx) == nullptr, "a tracked external page keeps its span when cleared");

    PageMap bare;
    bare.init();
    bare.set(one, &small);
    CHECK(bare.get(one) == &small && bare.radixTableForTest(one),
          "a PageMap with no region attached does not keep an arena address in its radix tree");
    CHECK(pm.get(one) == nullptr, "a second PageMap's set shows in the first");

    // 5
    CHECK(pm.get(uintptr_t{1} << 63) == nullptr && pm.get(~uintptr_t{0}) == nullptr,
          "an address above the address space has a span");

    if (failures) {
        fprintf(stderr, "page_map_flat: %d failures\n", failures);
        return 1;
    }
    fprintf(stderr, "page_map_flat: all tests passed\n");
    return 0;
}
