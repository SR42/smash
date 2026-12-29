// Test prefetch: fault on middle page decompresses adjacent, boundary clipping
#include "vm/vm_region.h"
#include <memory>
#include "vm/page_state.h"
#include "compress/compress_store.h"
#include "compress/compress_engine.h"
#include "compress/compressor_thread.h"
#include "core/page_map.h"
#include "core/span.h"
#include "smash/config.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>

using namespace smash;

static int failures = 0;

#define CHECK(cond, msg, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: " msg "\n", ##__VA_ARGS__); \
        ++failures; \
    } \
} while (0)

#define IS_COMPRESSED(idx) \
    (states.get(idx) == PageState::COMPRESSED || \
     states.get(idx) == PageState::COMPRESSED_SHADOW)

static void testPrefetchAdjacentPages() {
    // The fixed policy: kPrefetchWindow pages each way on every fault.
    setenv("SMASH_PREFETCH", "fixed", 1);
    // Set up all components
    constexpr size_t kTestPages = 64;
    VmRegion vm;
    bool ok = vm.init(kTestPages * kPageSize);
    CHECK(ok, "VmRegion init failed");

    PageStateTable states;
    states.init(vm.totalPages());

    PageLockTable locks;
    locks.init(vm.totalPages());

    CompressStore store;
    store.init();

    CompressEngine engine;
    engine.init();

    PageMap page_map;
    page_map.init();

    // Heap, not stack: CompressorThread is several MB (per-arena x per-class

    // stats) and overflowed the 8 MB default stack once size classes grew.

    auto compressor_owner = std::make_unique<CompressorThread>();

    CompressorThread& compressor = *compressor_owner;
    compressor.init(&vm, &states, &locks, &store, &engine, &page_map);

    // Allocate a contiguous run of 8 pages (simulating a span)
    constexpr int kSpanPages = 8;
    void* span_base = vm.allocatePages(kSpanPages);
    CHECK(span_base != nullptr, "span alloc failed");

    // Create a span descriptor and register in page map
    Span* span = newSpanDescriptor();
    span->init(span_base, kSpanPages, 0);
    span->is_large = true;  // not a real slab page; prevent zeroFreeSlots from zeroing test data
    page_map.setRange(reinterpret_cast<uintptr_t>(span_base), kSpanPages, span);

    size_t base_idx = vm.pageIndex(reinterpret_cast<uintptr_t>(span_base));

    // Set all pages ACTIVE and fill with distinct patterns
    for (int p = 0; p < kSpanPages; ++p) {
        states.set(base_idx + p, PageState::ACTIVE);
        void* addr = vm.pageAddress(base_idx + p);
        memset(addr, 0x30 + p, kPageSize);  // Each page has a distinct byte
    }

    // Tick three times to compress all pages (two-level monitoring)
    compressor.compressTick();
    compressor.compressTick();
    compressor.compressTick();

    // Verify all pages are compressed
    for (int p = 0; p < kSpanPages; ++p) {
        CHECK(IS_COMPRESSED(base_idx + p),
              "page %d should be COMPRESSED, got %d",
              p, static_cast<int>(states.get(base_idx + p)));
    }

    // Fault on page 4 (middle of span)
    // This should decompress page 4 + prefetch pages 2,3,5,6
    size_t fault_page = base_idx + 4;
    bool handled = compressor.handleFault(
        reinterpret_cast<uintptr_t>(vm.pageAddress(fault_page)));
    CHECK(handled, "handleFault should succeed");

    // Check page 4 is ACTIVE
    CHECK(states.get(fault_page) == PageState::ACTIVE,
          "faulted page should be ACTIVE");

    // Check adjacent pages within ±kPrefetchWindow are also ACTIVE (or
    // COMPRESSED_SHADOW in deferred mode where prefetch is a no-op since
    // shadow pages are still readable).
    for (int delta = -kPrefetchWindow; delta <= kPrefetchWindow; ++delta) {
        if (delta == 0) continue;
        size_t adj = fault_page + delta;
        if (adj < base_idx || adj >= base_idx + kSpanPages) continue;
        CHECK(states.get(adj) == PageState::ACTIVE ||
              states.get(adj) == PageState::COMPRESSED_SHADOW,
              "adjacent page at offset %d should be ACTIVE or SHADOW, got %d",
              delta, static_cast<int>(states.get(adj)));
    }

    // Verify data integrity for all decompressed pages
    for (int delta = -kPrefetchWindow; delta <= kPrefetchWindow; ++delta) {
        size_t idx = fault_page + delta;
        if (idx < base_idx || idx >= base_idx + kSpanPages) continue;
        void* addr = vm.pageAddress(idx);
        auto* bytes = static_cast<uint8_t*>(addr);
        int page_num = static_cast<int>(idx - base_idx);
        uint8_t expected = static_cast<uint8_t>(0x30 + page_num);
        bool data_ok = true;
        for (size_t i = 0; i < kPageSize; ++i) {
            if (bytes[i] != expected) {
                data_ok = false;
                break;
            }
        }
        CHECK(data_ok, "data mismatch on page %d (offset %d)", page_num, delta);
    }

    // Pages outside prefetch window should still be COMPRESSED
    // Pages 0 and 1 should still be compressed (fault_page=4, window=2 → min prefetched=2)
    CHECK(IS_COMPRESSED(base_idx + 0),
          "page 0 should still be COMPRESSED");
    CHECK(IS_COMPRESSED(base_idx + 1),
          "page 1 should still be COMPRESSED");
    // Page 7 should still be compressed (fault_page=4, window=2 → max prefetched=6)
    CHECK(IS_COMPRESSED(base_idx + 7),
          "page 7 should still be COMPRESSED");
}

static void testPrefetchBoundaryClipping() {
    // Test that prefetch respects span boundaries
    setenv("SMASH_PREFETCH", "fixed", 1);
    constexpr size_t kTestPages = 64;
    VmRegion vm;
    vm.init(kTestPages * kPageSize);

    PageStateTable states;
    states.init(vm.totalPages());

    PageLockTable locks;
    locks.init(vm.totalPages());

    CompressStore store;
    store.init();

    CompressEngine engine;
    engine.init();

    PageMap page_map;
    page_map.init();

    // Heap, not stack: CompressorThread is several MB (per-arena x per-class

    // stats) and overflowed the 8 MB default stack once size classes grew.

    auto compressor_owner = std::make_unique<CompressorThread>();

    CompressorThread& compressor = *compressor_owner;
    compressor.init(&vm, &states, &locks, &store, &engine, &page_map);

    // Allocate two adjacent spans
    void* span1_base = vm.allocatePages(4);
    void* span2_base = vm.allocatePages(4);
    CHECK(span1_base && span2_base, "span alloc failed");

    Span* span1 = newSpanDescriptor();
    span1->init(span1_base, 4, 0);
    span1->is_large = true;
    page_map.setRange(reinterpret_cast<uintptr_t>(span1_base), 4, span1);

    Span* span2 = newSpanDescriptor();
    span2->init(span2_base, 4, 1);
    span2->is_large = true;
    page_map.setRange(reinterpret_cast<uintptr_t>(span2_base), 4, span2);

    size_t s1_base = vm.pageIndex(reinterpret_cast<uintptr_t>(span1_base));
    size_t s2_base = vm.pageIndex(reinterpret_cast<uintptr_t>(span2_base));

    // Fill and compress all pages in both spans
    for (int p = 0; p < 4; ++p) {
        states.set(s1_base + p, PageState::ACTIVE);
        memset(vm.pageAddress(s1_base + p), 0xA0 + p, kPageSize);
        states.set(s2_base + p, PageState::ACTIVE);
        memset(vm.pageAddress(s2_base + p), 0xB0 + p, kPageSize);
    }

    compressor.compressTick();
    compressor.compressTick();
    compressor.compressTick();

    // Fault on last page of span1 (page index s1_base+3)
    // Prefetch should NOT cross into span2
    bool handled = compressor.handleFault(
        reinterpret_cast<uintptr_t>(vm.pageAddress(s1_base + 3)));
    CHECK(handled, "handleFault should succeed");

    // Span2 pages should still be COMPRESSED (prefetch didn't cross span boundary)
    for (int p = 0; p < 4; ++p) {
        CHECK(IS_COMPRESSED(s2_base + p),
              "span2 page %d should still be COMPRESSED (prefetch shouldn't cross spans), got %d",
              p, static_cast<int>(states.get(s2_base + p)));
    }

    // Verify span1 faulted page data
    auto* bytes = static_cast<uint8_t*>(vm.pageAddress(s1_base + 3));
    bool data_ok = true;
    for (size_t i = 0; i < kPageSize; ++i) {
        if (bytes[i] != 0xA3) { data_ok = false; break; }
    }
    CHECK(data_ok, "span1 page 3 data mismatch");
}

// Adaptive policy: an isolated fault prefetches nothing; a run of adjacent
// faults is detected as a stream and prefetches forward along it, with a
// window that grows (2, 4, 8, ...) on each confirmed step; a fault that jumps
// away from every stream prefetches nothing again.
static void testAdaptivePrefetch() {
    setenv("SMASH_PREFETCH", "adaptive", 1);
    setenv("SMASH_PREFETCH_MAX", "4", 1);
    constexpr size_t kTestPages = 128;
    VmRegion vm;
    CHECK(vm.init(kTestPages * kPageSize), "VmRegion init failed");
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    PageMap page_map;
    page_map.init();
    auto compressor_owner = std::make_unique<CompressorThread>();
    CompressorThread& compressor = *compressor_owner;
    compressor.init(&vm, &states, &locks, &store, &engine, &page_map);

    constexpr int kSpanPages = 64;
    void* span_base = vm.allocatePages(kSpanPages);
    CHECK(span_base != nullptr, "span alloc failed");
    Span* span = newSpanDescriptor();
    span->init(span_base, kSpanPages, 0);
    span->is_large = true;
    page_map.setRange(reinterpret_cast<uintptr_t>(span_base), kSpanPages, span);
    const size_t base = vm.pageIndex(reinterpret_cast<uintptr_t>(span_base));
    for (int p = 0; p < kSpanPages; ++p) {
        states.set(base + p, PageState::ACTIVE);
        memset(vm.pageAddress(base + p), 0x10 + p, kPageSize);
    }
    // Deferred madvise (the default) parks pages in COMPRESSED_SHADOW for a
    // couple of ticks before releasing them; tick until all are COMPRESSED.
    int compressed = 0;
    for (int t = 0; t < 20 && compressed < kSpanPages; ++t) {
        compressor.compressTick();
        compressed = 0;
        for (int p = 0; p < kSpanPages; ++p) compressed += states.get(base + p) == PageState::COMPRESSED;
    }
    CHECK(compressed == kSpanPages, "adaptive: %d/%d pages COMPRESSED", compressed, kSpanPages);
    auto fault = [&](int p) {
        CHECK(compressor.handleFault(reinterpret_cast<uintptr_t>(vm.pageAddress(base + p))),
              "handleFault(%d) failed", p);
    };
    auto active = [&](int p) { return states.get(base + p) == PageState::ACTIVE; };

    // Isolated fault in the middle: no neighbour restored.
    fault(40);
    CHECK(active(40), "faulted page 40 not ACTIVE");
    CHECK(IS_COMPRESSED(base + 39) && IS_COMPRESSED(base + 41),
          "adaptive: isolated fault prefetched a neighbour");

    // Ascending scan from page 4: fault 4 (new stream, nothing), 5 (step 1:
    // window 2 -> 6, 7), 8 (step 2: window 4 -> 9..12), 13 (cap 4 -> 14..17).
    fault(4);
    CHECK(IS_COMPRESSED(base + 5) && IS_COMPRESSED(base + 3), "adaptive: first stream fault prefetched");
    fault(5);
    CHECK(active(6) && active(7), "adaptive: step 1 did not prefetch 6,7");
    CHECK(IS_COMPRESSED(base + 8) && IS_COMPRESSED(base + 3), "adaptive: step 1 window wider than 2 or backward");
    fault(8);
    for (int p = 9; p <= 12; ++p) CHECK(active(p), "adaptive: step 2 did not prefetch %d", p);
    CHECK(IS_COMPRESSED(base + 13), "adaptive: step 2 window wider than 4");
    fault(13);
    for (int p = 14; p <= 17; ++p) CHECK(active(p), "adaptive: step 3 did not prefetch %d", p);
    CHECK(IS_COMPRESSED(base + 18), "adaptive: window exceeded SMASH_PREFETCH_MAX=4");

    // Data integrity of everything restored so far.
    for (int p : {4, 5, 6, 7, 8, 9, 12, 13, 17, 40}) {
        auto* b = static_cast<uint8_t*>(vm.pageAddress(base + p));
        bool ok = true;
        for (size_t i = 0; i < kPageSize; ++i) if (b[i] != static_cast<uint8_t>(0x10 + p)) { ok = false; break; }
        CHECK(ok, "adaptive: data mismatch on page %d", p);
    }

    // A jump far from every stream: nothing prefetched.
    fault(30);
    CHECK(IS_COMPRESSED(base + 29) && IS_COMPRESSED(base + 31), "adaptive: jump prefetched");

    // Descending stream: 60, 59 -> prefetch 58, 57 (backward only).
    fault(60);
    fault(59);
    CHECK(active(58) && active(57), "adaptive: descending step did not prefetch 58,57");
    CHECK(IS_COMPRESSED(base + 61) && IS_COMPRESSED(base + 56), "adaptive: descending window wrong");
    unsetenv("SMASH_PREFETCH_MAX");
}

// A locally permuted scan (the page order glibc-sized 512 B objects get from
// smash's slab on Linux: 1,0,3,2,5,4,...) is still a stream: the detector
// tracks a page range, and prefetches the holes behind the fault too.
static void testAdaptivePermutedScan() {
    setenv("SMASH_PREFETCH", "adaptive", 1);
    unsetenv("SMASH_PREFETCH_MAX");  // default 8
    constexpr size_t kTestPages = 64;
    VmRegion vm;
    CHECK(vm.init(kTestPages * kPageSize), "VmRegion init failed");
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    PageMap page_map;
    page_map.init();
    auto compressor_owner = std::make_unique<CompressorThread>();
    CompressorThread& compressor = *compressor_owner;
    compressor.init(&vm, &states, &locks, &store, &engine, &page_map);
    constexpr int kSpanPages = 32;
    void* span_base = vm.allocatePages(kSpanPages);
    Span* span = newSpanDescriptor();
    span->init(span_base, kSpanPages, 0);
    span->is_large = true;
    page_map.setRange(reinterpret_cast<uintptr_t>(span_base), kSpanPages, span);
    const size_t base = vm.pageIndex(reinterpret_cast<uintptr_t>(span_base));
    for (int p = 0; p < kSpanPages; ++p) {
        states.set(base + p, PageState::ACTIVE);
        memset(vm.pageAddress(base + p), 0x70 + p, kPageSize);
    }
    int compressed = 0;
    for (int t = 0; t < 20 && compressed < kSpanPages; ++t) {
        compressor.compressTick();
        compressed = 0;
        for (int p = 0; p < kSpanPages; ++p) compressed += states.get(base + p) == PageState::COMPRESSED;
    }
    CHECK(compressed == kSpanPages, "permuted: %d/%d pages COMPRESSED", compressed, kSpanPages);
    auto fault = [&](int p) {
        CHECK(compressor.handleFault(reinterpret_cast<uintptr_t>(vm.pageAddress(base + p))),
              "handleFault(%d) failed", p);
    };
    auto active = [&](int p) { return states.get(base + p) == PageState::ACTIVE; };
    fault(1);
    fault(0);
    CHECK(IS_COMPRESSED(base + 2), "permuted: page 2 prefetched too early");
    fault(3);  // range [0,3], depth 2: window 4 ahead, plus the hole at 2
    CHECK(active(2), "permuted: hole at page 2 not prefetched");
    for (int p = 4; p <= 7; ++p) CHECK(active(p), "permuted: page %d not prefetched", p);
    CHECK(IS_COMPRESSED(base + 8), "permuted: window wider than 4 at depth 2");
    fault(9);  // depth 3: window 8 ahead (10..17), hole at 8
    CHECK(active(8), "permuted: hole at page 8 not prefetched");
    for (int p = 10; p <= 17; ++p) CHECK(active(p), "permuted: page %d not prefetched", p);
    CHECK(IS_COMPRESSED(base + 18), "permuted: window wider than 8");
    for (int p = 0; p <= 17; ++p) {
        auto* b = static_cast<uint8_t*>(vm.pageAddress(base + p));
        bool ok = true;
        for (size_t i = 0; i < kPageSize; ++i) if (b[i] != static_cast<uint8_t>(0x70 + p)) { ok = false; break; }
        CHECK(ok, "permuted: data mismatch on page %d", p);
    }
}

// Speculative prefetch: once most faults in a bucket have been followed by a
// fault next to them (16 adjacent pairs, far apart), an isolated fault in
// that bucket gets the fixed +-kPrefetchWindow window; with
// SMASH_PREFETCH_SPECULATE=0, or without that history, it gets nothing.
static int isolatedFaultNeighbours(bool speculate, bool history) {
    setenv("SMASH_PREFETCH", "adaptive", 1);
    setenv("SMASH_PREFETCH_SPECULATE", speculate ? "1" : "0", 1);
    constexpr size_t kTestPages = 300;
    VmRegion vm;
    CHECK(vm.init(kTestPages * kPageSize), "VmRegion init failed");
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    PageMap page_map;
    page_map.init();
    auto compressor_owner = std::make_unique<CompressorThread>();
    CompressorThread& compressor = *compressor_owner;
    compressor.init(&vm, &states, &locks, &store, &engine, &page_map);
    constexpr int kSpanPages = 256;
    void* span_base = vm.allocatePages(kSpanPages);
    Span* span = newSpanDescriptor();
    span->init(span_base, kSpanPages, 0);
    span->is_large = true;
    page_map.setRange(reinterpret_cast<uintptr_t>(span_base), kSpanPages, span);
    const size_t base = vm.pageIndex(reinterpret_cast<uintptr_t>(span_base));
    for (int p = 0; p < kSpanPages; ++p) {
        states.set(base + p, PageState::ACTIVE);
        memset(vm.pageAddress(base + p), 0x20 + (p & 63), kPageSize);
    }
    int compressed = 0;
    for (int t = 0; t < 20 && compressed < kSpanPages; ++t) {
        compressor.compressTick();
        compressed = 0;
        for (int p = 0; p < kSpanPages; ++p) compressed += states.get(base + p) == PageState::COMPRESSED;
    }
    CHECK(compressed == kSpanPages, "speculate: %d/%d pages COMPRESSED", compressed, kSpanPages);
    auto fault = [&](int p) {
        compressor.handleFault(reinterpret_cast<uintptr_t>(vm.pageAddress(base + p)));
    };
    for (int k = 0; history && k < 16; ++k) {  // 10 pages apart: out of each other's reach
        fault(10 * k);
        fault(10 * k + 1);
    }
    fault(200);
    int n = (states.get(base + 198) == PageState::ACTIVE) + (states.get(base + 199) == PageState::ACTIVE) +
            (states.get(base + 201) == PageState::ACTIVE) + (states.get(base + 202) == PageState::ACTIVE);
    CHECK(IS_COMPRESSED(base + 203) && IS_COMPRESSED(base + 197), "speculate: window wider than 2");
    unsetenv("SMASH_PREFETCH_SPECULATE");
    return n;
}

static void testSpeculative() {
    const int on = isolatedFaultNeighbours(true, true);
    const int off = isolatedFaultNeighbours(false, true);
    const int fresh = isolatedFaultNeighbours(true, false);
    CHECK(on == 4, "speculate: isolated fault after 16 adjacent pairs restored %d of 4 neighbours", on);
    CHECK(off == 0, "speculate=0: isolated fault restored %d neighbours", off);
    CHECK(fresh == 0, "speculate, no history: isolated fault restored %d neighbours", fresh);
}

// A large allocation registers only its first page in the page map, so its
// interior pages have no Span: the fixed policy never prefetched there; an
// adaptive stream does.
static void testStreamThroughLargeInterior() {
    setenv("SMASH_PREFETCH", "adaptive", 1);
    setenv("SMASH_PREFETCH_SPECULATE", "0", 1);
    constexpr size_t kTestPages = 64;
    VmRegion vm;
    CHECK(vm.init(kTestPages * kPageSize), "VmRegion init failed");
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    PageMap page_map;
    page_map.init();
    auto compressor_owner = std::make_unique<CompressorThread>();
    CompressorThread& compressor = *compressor_owner;
    compressor.init(&vm, &states, &locks, &store, &engine, &page_map);
    constexpr int kSpanPages = 32;
    void* span_base = vm.allocatePages(kSpanPages);
    Span* span = newSpanDescriptor();
    span->init(span_base, kSpanPages, 0);
    span->is_large = true;
    page_map.set(reinterpret_cast<uintptr_t>(span_base), span);  // first page only, as LargeAlloc does
    const size_t base = vm.pageIndex(reinterpret_cast<uintptr_t>(span_base));
    for (int p = 0; p < kSpanPages; ++p) {
        states.set(base + p, PageState::ACTIVE);
        memset(vm.pageAddress(base + p), 0x40 + p, kPageSize);
    }
    int compressed = 0;
    for (int t = 0; t < 20 && compressed < kSpanPages; ++t) {
        compressor.compressTick();
        compressed = 0;
        for (int p = 0; p < kSpanPages; ++p) compressed += states.get(base + p) == PageState::COMPRESSED;
    }
    CHECK(compressed == kSpanPages, "large: %d/%d pages COMPRESSED", compressed, kSpanPages);
    compressor.handleFault(reinterpret_cast<uintptr_t>(vm.pageAddress(base + 10)));
    compressor.handleFault(reinterpret_cast<uintptr_t>(vm.pageAddress(base + 11)));
    CHECK(states.get(base + 12) == PageState::ACTIVE && states.get(base + 13) == PageState::ACTIVE,
          "large: stream did not prefetch interior pages 12, 13");
    CHECK(IS_COMPRESSED(base + 14), "large: window wider than 2 at depth 1");
    for (int p = 10; p <= 13; ++p) {
        auto* b = static_cast<uint8_t*>(vm.pageAddress(base + p));
        bool ok = true;
        for (size_t i = 0; i < kPageSize; ++i) if (b[i] != static_cast<uint8_t>(0x40 + p)) { ok = false; break; }
        CHECK(ok, "large: data mismatch on page %d", p);
    }
    unsetenv("SMASH_PREFETCH_SPECULATE");
}

// One lookup that reads two objects from two call sites faults on two
// neighbouring spans, at a random place each time (Redis: hash entry, then
// key). Such a pair is no stream and no evidence for speculation, however
// often it repeats; a third fault next to it is.
static void testCrossBucketPairs(bool speculate) {
    setenv("SMASH_PREFETCH", "adaptive", 1);
    setenv("SMASH_PREFETCH_SPECULATE", speculate ? "1" : "0", 1);
    unsetenv("SMASH_PREFETCH_MAX");
    constexpr int kPages = 512, kPer = 2;  // two-page spans, alternating between two arenas
    VmRegion vm;
    CHECK(vm.init(kPages * kPageSize), "VmRegion init failed");
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    PageMap page_map;
    page_map.init();
    auto compressor_owner = std::make_unique<CompressorThread>();
    CompressorThread& compressor = *compressor_owner;
    compressor.init(&vm, &states, &locks, &store, &engine, &page_map);
    void* first = nullptr;
    for (int i = 0; i < kPages / kPer; ++i) {
        void* p = vm.allocatePages(kPer);
        if (!first) first = p;
        Span* span = newSpanDescriptor();
        span->init(p, kPer, 0);
        span->is_large = true;
        span->arena_id = static_cast<uint8_t>(i & 1);
        page_map.setRange(reinterpret_cast<uintptr_t>(p), kPer, span);
    }
    const size_t base = vm.pageIndex(reinterpret_cast<uintptr_t>(first));
    for (int p = 0; p < kPages; ++p) {
        states.set(base + p, PageState::ACTIVE);
        memset(vm.pageAddress(base + p), 0x20 + (p & 63), kPageSize);
    }
    int compressed = 0;
    for (int t = 0; t < 20 && compressed < kPages; ++t) {
        compressor.compressTick();
        compressed = 0;
        for (int p = 0; p < kPages; ++p) compressed += states.get(base + p) == PageState::COMPRESSED;
    }
    CHECK(compressed == kPages, "pairs: %d/%d pages COMPRESSED", compressed, kPages);
    auto fault = [&](int p) { compressor.handleFault(reinterpret_cast<uintptr_t>(vm.pageAddress(base + p))); };
    auto restored = [&] {
        int n = 0;
        for (int p = 0; p < kPages; ++p) n += states.get(base + p) == PageState::ACTIVE;
        return n;
    };
    constexpr int kPairs = 24;
    for (int k = 0; k < kPairs; ++k) {  // 16 pages apart: out of each other's reach
        fault(16 * k + 1);  // last page of one arena's span ...
        fault(16 * k + 2);  // ... first page of the other's
    }
    CHECK(restored() == 2 * kPairs, "pairs: %d pages restored by %d faults", restored(), 2 * kPairs);
    fault(16 * (kPairs - 1) + 3);  // a third fault confirms a scan: window 4 ahead
    for (int p = 4; p <= 7; ++p)
        CHECK(states.get(base + 16 * (kPairs - 1) + p) == PageState::ACTIVE, "pairs: scan did not prefetch +%d", p);
    unsetenv("SMASH_PREFETCH_SPECULATE");
}

static void testPrefetchOff() {
    setenv("SMASH_PREFETCH", "off", 1);
    constexpr size_t kTestPages = 64;
    VmRegion vm;
    vm.init(kTestPages * kPageSize);
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    PageMap page_map;
    page_map.init();
    auto compressor_owner = std::make_unique<CompressorThread>();
    CompressorThread& compressor = *compressor_owner;
    compressor.init(&vm, &states, &locks, &store, &engine, &page_map);
    void* span_base = vm.allocatePages(8);
    Span* span = newSpanDescriptor();
    span->init(span_base, 8, 0);
    span->is_large = true;
    page_map.setRange(reinterpret_cast<uintptr_t>(span_base), 8, span);
    const size_t base = vm.pageIndex(reinterpret_cast<uintptr_t>(span_base));
    for (int p = 0; p < 8; ++p) {
        states.set(base + p, PageState::ACTIVE);
        memset(vm.pageAddress(base + p), 0x60 + p, kPageSize);
    }
    for (int t = 0; t < 20 && states.get(base + 5) != PageState::COMPRESSED; ++t)
        compressor.compressTick();
    CHECK(states.get(base + 5) == PageState::COMPRESSED, "off: page not COMPRESSED");
    for (int p = 2; p <= 4; ++p)
        compressor.handleFault(reinterpret_cast<uintptr_t>(vm.pageAddress(base + p)));
    CHECK(IS_COMPRESSED(base + 5) && IS_COMPRESSED(base + 1), "off: a neighbour was prefetched");
}

int main() {
    testPrefetchAdjacentPages();
    testPrefetchBoundaryClipping();
    testAdaptivePrefetch();
    testAdaptivePermutedScan();
    testSpeculative();
    testStreamThroughLargeInterior();
    testCrossBucketPairs(true);
    testCrossBucketPairs(false);
    testPrefetchOff();

    if (failures == 0) {
        fprintf(stderr, "prefetch: all tests passed\n");
        return 0;
    } else {
        fprintf(stderr, "prefetch: %d failures\n", failures);
        return 1;
    }
}
