// Test end-to-end compression: compress cold pages, decompress on fault
#include "vm/vm_region.h"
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
#include <unistd.h>
#include <signal.h>
#include <sys/syscall.h>
#include <utility>
#include <type_traits>
#include <new>

using namespace smash;

static int failures = 0;

#define CHECK(cond, msg, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: " msg "\n", ##__VA_ARGS__); \
        ++failures; \
    } \
} while (0)

static void testCompressEngine() {
    CompressEngine engine;
    engine.init();

    // Compress a buffer of repeated bytes (highly compressible)
    auto* src = static_cast<char*>(
        BootstrapAlloc::instance().allocate(kPageSize, kPageSize));
    memset(src, 0x42, kPageSize);

    size_t max_comp = CompressEngine::maxCompressedSize(kPageSize);
    auto* dst = static_cast<char*>(
        BootstrapAlloc::instance().allocate(max_comp, 16));

    size_t comp_size = engine.compress(src, dst, kPageSize, max_comp);
    CHECK(comp_size > 0, "compression failed");
    CHECK(comp_size < kPageSize, "compressed size %zu >= original %zu", comp_size, kPageSize);

    // Decompress and verify
    auto* restored = static_cast<char*>(
        BootstrapAlloc::instance().allocate(kPageSize, kPageSize));
    size_t decomp_size = engine.decompress(dst, restored, comp_size, kPageSize);
    CHECK(decomp_size == kPageSize, "decompressed size %zu != %zu", decomp_size, kPageSize);
    CHECK(memcmp(src, restored, kPageSize) == 0, "decompressed data doesn't match original");
}

static void testCompressStore() {
    CompressStore store;
    store.init();

    // Store some data
    char data[256];
    memset(data, 0xBB, sizeof(data));

    size_t alloc_size = 0;
    void* stored = store.store(data, sizeof(data), &alloc_size);
    CHECK(stored != nullptr, "store failed");
    CHECK(alloc_size >= sizeof(data), "alloc_size %zu < data size %zu", alloc_size, sizeof(data));
    CHECK(memcmp(stored, data, sizeof(data)) == 0, "stored data doesn't match");

    // Release
    store.release(stored, alloc_size);

    // Store again (should reuse from free list)
    void* stored2 = store.store(data, sizeof(data), &alloc_size);
    CHECK(stored2 != nullptr, "second store failed");
    store.release(stored2, alloc_size);
}

static void testCompressorRoundtrip() {
    // Set up all components
    VmRegion vm;
    bool ok = vm.init(64 * kPageSize);
    CHECK(ok, "VmRegion init failed");

    PageStateTable states;
    states.init(vm.totalPages());

    PageLockTable locks;
    locks.init(vm.totalPages());

    CompressStore store;
    store.init();

    CompressEngine engine;
    engine.init();

    CompressorThread compressor;
    compressor.init(&vm, &states, &locks, &store, &engine);

    // Allocate a page and fill with compressible data
    void* page = vm.allocatePages(1);
    CHECK(page != nullptr, "page alloc failed");

    size_t page_idx = vm.pageIndex(reinterpret_cast<uintptr_t>(page));
    states.set(page_idx, PageState::ACTIVE);

    // Fill with a repeating pattern (highly compressible)
    memset(page, 0x42, kPageSize);

    // Tick 1: cold_count goes to 1, page becomes ACTIVE_MONITORING (PROT_READ)
    compressor.compressTick();
    CHECK(states.get(page_idx) == PageState::ACTIVE_MONITORING,
          "after tick 1: expected ACTIVE_MONITORING, got %d",
          static_cast<int>(states.get(page_idx)));

    // Tick 2: cold_count reaches kColdTicks, two-level monitoring escalates
    // to PROT_NONE (deep monitoring) to detect reads as well as writes
    compressor.compressTick();

    // Tick 3: survived deep monitoring, truly cold — compress
    compressor.compressTick();
    CHECK(states.get(page_idx) == PageState::COMPRESSED || states.get(page_idx) == PageState::COMPRESSED_SHADOW,
          "after tick 3: expected COMPRESSED, got %d",
          static_cast<int>(states.get(page_idx)));

    // Simulate a fault: decompress the page
    bool handled = compressor.handleFault(reinterpret_cast<uintptr_t>(page));
    CHECK(handled, "handleFault should return true for compressed page");
    CHECK(states.get(page_idx) == PageState::ACTIVE,
          "after fault: expected ACTIVE, got %d",
          static_cast<int>(states.get(page_idx)));

    // Verify data integrity after decompression
    auto* bytes = static_cast<uint8_t*>(page);
    bool data_ok = true;
    for (size_t i = 0; i < kPageSize; ++i) {
        if (bytes[i] != 0x42) {
            data_ok = false;
            fprintf(stderr, "FAIL: data mismatch at offset %zu: got 0x%02x expected 0x42\n",
                    i, bytes[i]);
            break;
        }
    }
    CHECK(data_ok, "decompressed data doesn't match original");
}

static void testIncompressibleData() {
    VmRegion vm;
    vm.init(64 * kPageSize);

    PageStateTable states;
    states.init(vm.totalPages());

    PageLockTable locks;
    locks.init(vm.totalPages());

    CompressStore store;
    store.init();

    CompressEngine engine;
    engine.init();

    CompressorThread compressor;
    compressor.init(&vm, &states, &locks, &store, &engine);

    // Allocate a page and fill with pseudo-random data (incompressible)
    void* page = vm.allocatePages(1);
    CHECK(page != nullptr, "page alloc failed");

    size_t page_idx = vm.pageIndex(reinterpret_cast<uintptr_t>(page));
    states.set(page_idx, PageState::ACTIVE);

    // Fill with pseudo-random bytes
    auto* bytes = static_cast<uint8_t*>(page);
    uint32_t seed = 12345;
    for (size_t i = 0; i < kPageSize; ++i) {
        seed = seed * 1103515245 + 12345;
        bytes[i] = static_cast<uint8_t>(seed >> 16);
    }

    // Tick three times to attempt compression (two-level monitoring requires 3)
    compressor.compressTick();
    compressor.compressTick();
    compressor.compressTick();

    // With random data, compression ratio likely exceeds kMinCompressRatio,
    // so the page should NOT be compressed. After failed compression, tick's
    // Phase 3 sets remaining ACTIVE pages to ACTIVE_MONITORING.
    PageState st = states.get(page_idx);
    CHECK(st != PageState::COMPRESSED,
          "incompressible page should NOT be COMPRESSED, got %d", static_cast<int>(st));

    // Verify data is still intact
    seed = 12345;
    bool data_ok = true;
    for (size_t i = 0; i < kPageSize; ++i) {
        seed = seed * 1103515245 + 12345;
        uint8_t expected = static_cast<uint8_t>(seed >> 16);
        if (bytes[i] != expected) {
            data_ok = false;
            break;
        }
    }
    CHECK(data_ok, "data corrupted after failed compression attempt");
}

static void testAccessTracking() {
    // Walks the tick-by-tick schedule of a page written once right after it
    // was armed. The re-arm backoff (testRearmBackoff) would hold that page
    // unarmed for two ticks; this test is about the fault resetting the cold
    // count, so it runs without it. Read by init().
    setenv("SMASH_REARM_BACKOFF_MAX", "0", 1);
    VmRegion vm;
    vm.init(64 * kPageSize);

    PageStateTable states;
    states.init(vm.totalPages());

    PageLockTable locks;
    locks.init(vm.totalPages());

    CompressStore store;
    store.init();

    CompressEngine engine;
    engine.init();

    CompressorThread compressor;
    compressor.init(&vm, &states, &locks, &store, &engine);

    // Allocate a page
    void* page = vm.allocatePages(1);
    CHECK(page != nullptr, "page alloc failed");

    size_t page_idx = vm.pageIndex(reinterpret_cast<uintptr_t>(page));
    states.set(page_idx, PageState::ACTIVE);
    memset(page, 0x42, kPageSize);

    // Tick once: page becomes ACTIVE_MONITORING
    compressor.compressTick();
    CHECK(states.get(page_idx) == PageState::ACTIVE_MONITORING,
          "expected ACTIVE_MONITORING");

    // Simulate a write fault (user writes to monitored page)
    bool handled = compressor.handleFault(reinterpret_cast<uintptr_t>(page));
    CHECK(handled, "handleFault for ACTIVE_MONITORING should succeed");
    CHECK(states.get(page_idx) == PageState::ACTIVE,
          "after write fault: expected ACTIVE, got %d",
          static_cast<int>(states.get(page_idx)));

    // Now tick four more times — the fault set accessed_=true, so:
    // Tick 1: accessed_=true → cold_count stays 0, cleared. Phase 3: → ACTIVE_MONITORING
    // Tick 2: accessed_=false → cold_count=1. Phase 2: skip (< kColdTicks)
    // Tick 3: accessed_=false → cold_count=2 (== kColdTicks). Phase 2: escalate to deep monitoring
    // Tick 4: accessed_=false → cold_count=3 (> kColdTicks). Phase 2: compress!
    compressor.compressTick();
    CHECK(states.get(page_idx) == PageState::ACTIVE_MONITORING,
          "after tick 1: expected ACTIVE_MONITORING");

    compressor.compressTick();
    // cold_count=1, not yet compressed
    CHECK(states.get(page_idx) != PageState::COMPRESSED,
          "after tick 2: should not be COMPRESSED yet");

    compressor.compressTick();
    // cold_count=2, deep monitoring escalation — not yet compressed
    CHECK(states.get(page_idx) != PageState::COMPRESSED,
          "after tick 3: should not be COMPRESSED yet (deep monitoring)");

    compressor.compressTick();
    // cold_count=3, survived deep monitoring — should now be compressed
    CHECK(states.get(page_idx) == PageState::COMPRESSED || states.get(page_idx) == PageState::COMPRESSED_SHADOW,
          "after 4 ticks without access: expected COMPRESSED, got %d",
          static_cast<int>(states.get(page_idx)));

    // Decompress and verify
    handled = compressor.handleFault(reinterpret_cast<uintptr_t>(page));
    CHECK(handled, "handleFault for COMPRESSED should succeed");

    auto* bytes = static_cast<uint8_t*>(page);
    bool ok = true;
    for (size_t i = 0; i < kPageSize; ++i) {
        if (bytes[i] != 0x42) { ok = false; break; }
    }
    CHECK(ok, "data mismatch after access tracking round-trip");
}

// Re-arm backoff (page-protection write tracking): a page written within a
// tick of being armed waits 2^exp ticks unarmed, exp rising per hot fault up
// to SMASH_REARM_BACKOFF_MAX, and is never counted idle (so never compressed)
// while it waits.
static void testRearmBackoff() {
    setenv("SMASH_REARM_BACKOFF_MAX", "2", 1);
    VmRegion vm;
    vm.init(64 * kPageSize);
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    CompressorThread compressor;
    compressor.init(&vm, &states, &locks, &store, &engine);

    void* page = vm.allocatePages(1);
    CHECK(page != nullptr, "page alloc failed");
    const size_t page_idx = vm.pageIndex(reinterpret_cast<uintptr_t>(page));
    states.set(page_idx, PageState::ACTIVE);
    memset(page, 0x42, kPageSize);

    compressor.compressTick();
    CHECK(states.get(page_idx) == PageState::ACTIVE_MONITORING, "backoff: first arm");

    // Hot fault #1 -> wait 2 ticks; hot fault #2 -> 4; #3 stays at the cap, 4.
    const int waits[] = {2, 4, 4};
    for (int round = 0; round < 3; ++round) {
        CHECK(compressor.handleFault(reinterpret_cast<uintptr_t>(page)),
              "backoff: write fault %d not handled", round);
        for (int t = 0; t < waits[round]; ++t) {
            compressor.compressTick();
            CHECK(states.get(page_idx) == PageState::ACTIVE,
                  "backoff round %d tick %d: expected ACTIVE (waiting), got %d", round, t,
                  static_cast<int>(states.get(page_idx)));
        }
        compressor.compressTick();
        CHECK(states.get(page_idx) == PageState::ACTIVE_MONITORING,
              "backoff round %d: expected re-armed after %d ticks, got %d", round,
              waits[round], static_cast<int>(states.get(page_idx)));
    }

    // Left alone, the page still goes cold and is compressed.
    bool compressed = false;
    for (int t = 0; t < 12 && !compressed; ++t) {
        compressor.compressTick();
        const PageState st = states.get(page_idx);
        compressed = st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW;
    }
    CHECK(compressed, "backoff: page never compressed after its writes stopped");
    CHECK(compressor.handleFault(reinterpret_cast<uintptr_t>(page)), "backoff: restore fault");
    CHECK(static_cast<uint8_t*>(page)[kPageSize - 1] == 0x42, "backoff: data mismatch");
    unsetenv("SMASH_REARM_BACKOFF_MAX");
}

// Group restore (SMASH_RESTORE_GRANULE_PAGES): a write fault on a watched
// page makes its whole aligned group writable in one mprotect per contiguous
// stretch of ACTIVE / ACTIVE_MONITORING pages — and never touches a
// compressed or shadow neighbour, whose page must stay unwritable.
static bool mapsPerms(const void* addr, char out[5]) {
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return false;
    const auto a = reinterpret_cast<uintptr_t>(addr);
    char line[512];
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        unsigned long lo = 0, hi = 0;
        char perms[5] = {};
        if (sscanf(line, "%lx-%lx %4s", &lo, &hi, perms) == 3 && a >= lo && a < hi) {
            memcpy(out, perms, 5);
            found = true;
            break;
        }
    }
    fclose(f);
    return found;
}

static void testRestoreGranule() {
    setenv("SMASH_REARM_BACKOFF_MAX", "0", 1);
    VmRegion vm;
    vm.init(64 * kPageSize);
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    CompressorThread compressor;
    compressor.init(&vm, &states, &locks, &store, &engine);
    unsetenv("SMASH_REARM_BACKOFF_MAX");
    compressor.setRestoreGranulePages(1);   // one page per fault while setting up

    auto* mem = static_cast<uint8_t*>(vm.allocatePages(8));
    CHECK(mem != nullptr, "granule: alloc failed");
    const size_t idx0 = vm.pageIndex(reinterpret_cast<uintptr_t>(mem));
    const size_t base = (idx0 + 3) & ~size_t{3};          // a 4-aligned group inside
    auto pg = [&](size_t k) { return static_cast<uint8_t*>(vm.pageAddress(base + k)); };
    for (size_t i = 0; i < 8; ++i) {
        states.set(idx0 + i, PageState::ACTIVE);
        memset(mem + i * kPageSize, 0x40 + static_cast<int>(i), kPageSize);
    }
    const uint8_t v1 = pg(1)[0];
    compressor.compressTick();
    CHECK(states.get(base) == PageState::ACTIVE_MONITORING, "granule: first arm");

    // Page 1 goes cold and is compressed while 0, 2, 3 keep being written
    // (group restore off: one page per fault).
    PageState s1 = PageState::ACTIVE_MONITORING;
    for (int t = 0; t < 16; ++t) {
        for (size_t k : {0u, 2u, 3u})
            if (states.get(base + k) == PageState::ACTIVE_MONITORING)
                compressor.handleFault(reinterpret_cast<uintptr_t>(pg(k)));
        compressor.compressTick();
        s1 = states.get(base + 1);
        if (s1 == PageState::COMPRESSED || s1 == PageState::COMPRESSED_SHADOW) break;
    }
    CHECK(s1 == PageState::COMPRESSED || s1 == PageState::COMPRESSED_SHADOW,
          "granule: page 1 never compressed (state %d)", static_cast<int>(s1));
    compressor.compressTick();   // re-arm 0, 2, 3
    for (size_t k : {0u, 2u, 3u})
        CHECK(states.get(base + k) == PageState::ACTIVE_MONITORING,
              "granule: page %zu not re-armed (state %d)", k,
              static_cast<int>(states.get(base + k)));
    s1 = states.get(base + 1);

    compressor.setRestoreGranulePages(4);
    CHECK(compressor.handleFault(reinterpret_cast<uintptr_t>(pg(2))), "granule: fault on 2");
    for (size_t k : {0u, 2u, 3u}) {
        CHECK(states.get(base + k) == PageState::ACTIVE,
              "granule: page %zu not restored with its group (state %d)", k,
              static_cast<int>(states.get(base + k)));
        char perms[5] = {};
        CHECK(mapsPerms(pg(k), perms) && perms[1] == 'w',
              "granule: page %zu not writable after the group restore (%s)", k, perms);
    }
    CHECK(states.get(base + 1) == s1, "granule: compressed neighbour's state changed (%d -> %d)",
          static_cast<int>(s1), static_cast<int>(states.get(base + 1)));
    char perms1[5] = {};
    CHECK(mapsPerms(pg(1), perms1) && perms1[1] != 'w',
          "granule: compressed neighbour made writable (%s)", perms1);
    // Its contents come back through its own fault.
    if (states.get(base + 1) == PageState::COMPRESSED)
        compressor.handleFault(reinterpret_cast<uintptr_t>(pg(1)));
    CHECK(pg(1)[0] == v1 && pg(1)[kPageSize - 1] == v1, "granule: page 1 data mismatch");
    compressor.setRestoreGranulePages(1);
}

// Idle time in nominal ticks: a tick that took 5 s advances the cold count
// by 5, but stops at the cold floor so the page is still escalated (watched
// for reads) before it is compressed; and a shadow page 5 nominal ticks old
// is released at the next tick instead of after two.
static void testNominalTicks() {
    setenv("SMASH_REARM_BACKOFF_MAX", "0", 1);
    VmRegion vm;
    vm.init(64 * kPageSize);
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    CompressorThread compressor;
    compressor.init(&vm, &states, &locks, &store, &engine);
    unsetenv("SMASH_REARM_BACKOFF_MAX");
    compressor.setRestoreGranulePages(1);

    auto* page = static_cast<uint8_t*>(vm.allocatePages(1));
    CHECK(page != nullptr, "nominal: alloc failed");
    const size_t idx = vm.pageIndex(reinterpret_cast<uintptr_t>(page));
    states.set(idx, PageState::ACTIVE);
    memset(page, 0x5c, kPageSize);

    compressor.compressTick();                       // armed
    CHECK(states.get(idx) == PageState::ACTIVE_MONITORING, "nominal: not armed");
    compressor.pretendNextTickAfterMs(5000);
    compressor.compressTick();                       // cold count jumps: stops at the floor
    char perms[5] = {};
    CHECK(states.get(idx) == PageState::ACTIVE_MONITORING,
          "nominal: after a 5 s tick the page was compressed (state %d) without the read watch",
          static_cast<int>(states.get(idx)));
    // Watched for reads either way: PROT_NONE, or as root a verified idle mark
    // on a PROT_READ page. Which one depends on whether the kernel took the
    // mark, i.e. whether the page has left the per-CPU LRU batch yet.
    CHECK(mapsPerms(page, perms) && (perms[0] == '-' || compressor.idleWatchedForTest(idx)),
          "nominal: after a 5 s tick the page is not watched for reads (%s, no idle mark)", perms);
    compressor.pretendNextTickAfterMs(5000);
    compressor.compressTick();                       // survived the read watch: compressed
    const PageState s3 = states.get(idx);
    CHECK(s3 == PageState::COMPRESSED_SHADOW || s3 == PageState::COMPRESSED,
          "nominal: not compressed after the read-watch tick (state %d)", static_cast<int>(s3));
    if (s3 == PageState::COMPRESSED_SHADOW) {
        compressor.pretendNextTickAfterMs(5000);
        compressor.compressTick();                   // 5 nominal ticks in shadow >= delay 2
        CHECK(states.get(idx) == PageState::COMPRESSED,
              "nominal: shadow 5 nominal ticks old not released (state %d)",
              static_cast<int>(states.get(idx)));
    }
    CHECK(compressor.handleFault(reinterpret_cast<uintptr_t>(page)), "nominal: restore fault");
    CHECK(page[0] == 0x5c && page[kPageSize - 1] == 0x5c, "nominal: data mismatch");
}

// Recompression-thrash back-off: a page faulted back from COMPRESSED must
// stay idle 2^rc times the floor before it is compressed again (rc = its
// recompress count, shift capped at kMaxBackoffShift), and the count must
// decay only once the page has stayed compressed -- one step per
// kRcDecayColdTicks cold ticks. With SMASH_RECOMPRESS_BACKOFF=0 every round
// takes the same time (test_compression_backoff_off).
//
// The decay used to run on idle ACTIVE pages too, i.e. during the very wait
// the back-off imposes: at the floor of 2 this test runs with, the waits were
// 4, 8, 8, 8 ticks instead of 4, 8, 16, 32, and at the default floor of 10 a
// page faulted back once waited no longer than one never compressed.
static int ticksUntilCompressed(CompressorThread& c, PageStateTable& states, size_t idx, int max) {
    for (int t = 1; t <= max; ++t) {
        c.compressTick();
        const PageState st = states.get(idx);
        if (st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW) return t;
    }
    return -1;
}

static void testRecompressBackoff() {
    const char* off_env = getenv("SMASH_RECOMPRESS_BACKOFF");
    const bool backoff = !(off_env && atoi(off_env) == 0);
    setenv("SMASH_REARM_BACKOFF_MAX", "0", 1);
    VmRegion vm;
    vm.init(64 * kPageSize);
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    CompressorThread compressor;
    compressor.init(&vm, &states, &locks, &store, &engine);
    unsetenv("SMASH_REARM_BACKOFF_MAX");
    compressor.setRestoreGranulePages(1);

    auto* page = static_cast<uint8_t*>(vm.allocatePages(1));
    CHECK(page != nullptr, "recompress: alloc failed");
    const size_t idx = vm.pageIndex(reinterpret_cast<uintptr_t>(page));
    states.set(idx, PageState::ACTIVE);
    memset(page, 0x3d, kPageSize);
    const smash::Relaxed<uint8_t>* rc = compressor.recompressCounts();
    const int floor = static_cast<int>(ROIConfig::instance().cold_ticks_floor);

    CHECK(ticksUntilCompressed(compressor, states, idx, 40) > 0, "recompress: first compression never happened");
    // Ticks from a restore fault to the next compression, per recompress count.
    int wait[6] = {};
    for (int r = 1; r <= 5; ++r) {
        CHECK(compressor.handleFault(reinterpret_cast<uintptr_t>(page)), "recompress: restore fault %d", r);
        CHECK(page[0] == 0x3d && page[kPageSize - 1] == 0x3d, "recompress: data mismatch after fault %d", r);
        CHECK(rc[idx] == r, "recompress: count %d after fault %d", int(rc[idx].load()), r);
        wait[r] = ticksUntilCompressed(compressor, states, idx, 400);
        fprintf(stderr, "recompress: rc=%d -> compressed again after %d ticks (floor %d, backoff %s)\n", r,
                wait[r], floor, backoff ? "on" : "off");
        CHECK(wait[r] > 0, "recompress: rc=%d never compressed again", r);
    }
    for (int r = 2; r <= 5; ++r) {
        // Each fault doubles the idle streak required, so the wait grows by
        // exactly the difference of the effective floors.
        const int want = backoff ? wait[1] + (floor << r) - (floor << 1) : wait[1];
        CHECK(wait[r] == want, "recompress: rc=%d waited %d ticks, want %d", r, wait[r], want);
    }
    CHECK(!backoff || wait[1] >= floor << 1, "recompress: rc=1 waited %d ticks, under 2x the floor of %d",
          wait[1], floor);

    // Left compressed, the count decays one step per kRcDecayColdTicks cold
    // ticks, to 0; the next fault then starts the schedule over.
    for (int t = 0; t < 5 * kRcDecayColdTicks + 8; ++t) compressor.compressTick();
    CHECK(states.get(idx) == PageState::COMPRESSED, "recompress: page left idle is not compressed (state %d)",
          static_cast<int>(states.get(idx)));
    CHECK(rc[idx] == 0, "recompress: count %d after %d compressed ticks, want 0", int(rc[idx].load()),
          5 * kRcDecayColdTicks + 8);
    // That page has stayed compressed for the window (thrash_window_,
    // kRcDecayColdTicks): its fault is not a page coming back, the count
    // stays 0 and the next compression waits the floor and the tick the read
    // check watches it for, no longer. (It counted, and waited the rc=1
    // wait, until upstream #154's idea was taken.)
    CHECK(compressor.handleFault(reinterpret_cast<uintptr_t>(page)), "recompress: restore fault after decay");
    CHECK(rc[idx] == 0, "recompress: count %d after the fault of a page that had stayed compressed, want 0",
          int(rc[idx].load()));
    const int again = ticksUntilCompressed(compressor, states, idx, 400);
    CHECK(again == floor + 1, "recompress: after a long stay waited %d ticks, want %d (the floor and one)", again,
          floor + 1);
    // Faulted back at once, it has come back: the schedule starts over.
    CHECK(compressor.handleFault(reinterpret_cast<uintptr_t>(page)), "recompress: restore fault after the long stay");
    CHECK(rc[idx] == 1, "recompress: count %d after a fault right after compression, want 1", int(rc[idx].load()));
    const int over = ticksUntilCompressed(compressor, states, idx, 400);
    CHECK(over == wait[1], "recompress: schedule started over with %d ticks, want %d (the rc=1 wait)", over, wait[1]);
    CHECK(compressor.handleFault(reinterpret_cast<uintptr_t>(page)), "recompress: final restore fault");
    CHECK(page[0] == 0x3d && page[kPageSize - 1] == 0x3d, "recompress: data mismatch at the end");
}

// A restore of a page the allocator marked (it handed out a block there while
// the page was compressed: PageStateTable::markAllocReopened) must not count
// as recompression thrash, and must take the mark; any other restore must
// count. A mark on a neighbouring page changes nothing. Both restore paths:
// from COMPRESSED (decompress) and from COMPRESSED_SHADOW (the write fault on
// a page awaiting deferred reclaim).
static int ticksUntilState(CompressorThread& c, PageStateTable& states, size_t idx, PageState want, int max) {
    for (int t = 1; t <= max; ++t) {
        c.compressTick();
        if (states.get(idx) == want) return t;
    }
    return -1;
}

static void testAllocReopen() {
    setenv("SMASH_REARM_BACKOFF_MAX", "0", 1);
    VmRegion vm;
    vm.init(64 * kPageSize);
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    CompressorThread compressor;
    compressor.init(&vm, &states, &locks, &store, &engine);
    unsetenv("SMASH_REARM_BACKOFF_MAX");
    compressor.setRestoreGranulePages(1);

    auto* mem = static_cast<uint8_t*>(vm.allocatePages(3));
    CHECK(mem != nullptr, "reopen: alloc failed");
    uint8_t* page = mem + kPageSize;
    const size_t idx = vm.pageIndex(reinterpret_cast<uintptr_t>(page));
    for (size_t k = 0; k < 3; ++k) states.set(idx - 1 + k, PageState::ACTIVE);
    memset(mem, 0x6b, 3 * kPageSize);
    const smash::Relaxed<uint8_t>* rc = compressor.recompressCounts();

    struct Case { const char* what; PageState at; long mark; int want_rc; };
    const Case cases[] = {
        {"compressed, page marked", PageState::COMPRESSED, 0, 0},
        {"compressed, nothing marked", PageState::COMPRESSED, -2, 1},
        {"compressed, next page marked", PageState::COMPRESSED, 1, 1},
        {"compressed, page marked again", PageState::COMPRESSED, 0, 0},
        {"shadow, page marked", PageState::COMPRESSED_SHADOW, 0, 0},
        {"shadow, nothing marked", PageState::COMPRESSED_SHADOW, -2, 1},
    };
    for (const Case& c : cases) {
        CHECK(ticksUntilState(compressor, states, idx, c.at, 400) > 0, "reopen: %s: page never reached state %d",
              c.what, static_cast<int>(c.at));
        const int before = rc[idx];
        if (c.mark > -2) states.markAllocReopened(idx + c.mark);
        CHECK(compressor.handleFault(reinterpret_cast<uintptr_t>(page)), "reopen: %s: restore fault", c.what);
        CHECK(rc[idx] - before == c.want_rc, "reopen: %s: recompress count went %d -> %d, want +%d", c.what, before,
              int(rc[idx].load()), c.want_rc);
        CHECK(!states.takeAllocReopened(idx), "reopen: %s: the restore left the page's mark", c.what);
        CHECK(page[0] == 0x6b && page[kPageSize - 1] == 0x6b, "reopen: %s: data mismatch", c.what);
        if (c.mark == 1) (void)states.takeAllocReopened(idx + 1);
    }
}

// Phase B (reclaimShadowRange) must touch exactly the pages of its range.
// Worker ranges are cut at committed / workers, not on 64-page chunk
// boundaries, and the loop walked whole chunks from start / 64: a worker
// reclaimed the previous worker's pages of a shared chunk too, and its
// look-ahead, which arms a run PROT_READ without the pages' locks, could land
// after the other worker had made them PROT_NONE and dropped them -- COMPRESSED
// pages that read zeros without a fault (seen under load: whole runs of a
// test's objects read back as zeros, state 2). It also counted chunks from
// end - start, one short when start is mid-chunk, so the chunk holding the
// range's last pages was never visited. SMASH_DEFERRED_RECLAIM_DELAY=1000
// (test_compression_reclaim_range) keeps the ticks from reclaiming; the
// range runs with no delay.
static void testReclaimRange() {
    setenv("SMASH_REARM_BACKOFF_MAX", "0", 1);
    VmRegion vm;
    vm.init(512 * kPageSize);
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    CompressorThread compressor;
    compressor.init(&vm, &states, &locks, &store, &engine);
    unsetenv("SMASH_REARM_BACKOFF_MAX");
    compressor.setRestoreGranulePages(1);

    auto* mem = static_cast<uint8_t*>(vm.allocatePages(256));
    CHECK(mem != nullptr, "reclaim range: alloc failed");
    const size_t first = vm.pageIndex(reinterpret_cast<uintptr_t>(mem));
    const size_t base = (first + 63) & ~size_t{63};   // a 64-page chunk inside the block
    CHECK(base + 128 <= first + 256, "reclaim range: no two whole chunks in the block");
    for (size_t k = 0; k < 256; ++k) {
        states.set(first + k, PageState::ACTIVE);
        memset(mem + k * kPageSize, static_cast<int>(0x11 + k % 200), kPageSize);
    }
    int shadow = 0;
    for (int t = 0; t < 40 && shadow < 128; ++t) {
        compressor.compressTick();
        shadow = 0;
        for (size_t k = 0; k < 128; ++k) shadow += states.get(base + k) == PageState::COMPRESSED_SHADOW;
    }
    CHECK(shadow == 128, "reclaim range: only %d of 128 pages became COMPRESSED_SHADOW", shadow);

    const size_t lo = base + 10, hi = base + 74;   // starts and ends mid-chunk
    compressor.reclaimShadowRangeForTest(lo, hi);
    int below = 0, inside = 0, above = 0;
    for (size_t k = base; k < base + 128; ++k) {
        const bool reclaimed = states.get(k) == PageState::COMPRESSED;
        if (k < lo) below += reclaimed;
        else if (k < hi) inside += reclaimed;
        else above += reclaimed;
    }
    fprintf(stderr, "reclaim range [+10, +74): reclaimed %d below, %d of 64 inside, %d above\n", below, inside,
            above);
    CHECK(below == 0, "reclaim range: %d pages below the range reclaimed", below);
    CHECK(inside == 64, "reclaim range: %d of 64 pages of the range reclaimed", inside);
    CHECK(above == 0, "reclaim range: %d pages above the range reclaimed", above);
    for (size_t k = 0; k < 256; ++k) {
        const size_t idx = first + k;
        const PageState st = states.get(idx);
        if (st == PageState::COMPRESSED || st == PageState::COMPRESSED_SHADOW)
            CHECK(compressor.handleFault(reinterpret_cast<uintptr_t>(mem + k * kPageSize)),
                  "reclaim range: restore of page %zu", k);
        CHECK(mem[k * kPageSize] == static_cast<uint8_t>(0x11 + k % 200) &&
              mem[k * kPageSize + kPageSize - 1] == static_cast<uint8_t>(0x11 + k % 200),
              "reclaim range: page %zu data mismatch", k);
    }
}

// Wait pins (CompressorThread::pinWaitPage; upstream #146): a page a thread
// is blocked on stays readable and writable for the kernel, which starts an
// interrupted futex wait again by itself and reads the futex word with none
// of the thread's code running. Each path that protects a page is run here
// on a block with one pinned page in it, and what the kernel can do with
// each page is asked of the kernel: a write() of one byte of the page into
// a pipe, and a read() of it back into the page.
static CompressorThread* g_wp_comp = nullptr;
static void wpSegv(int, siginfo_t* si, void*) {
    if (!g_wp_comp || !g_wp_comp->handleFault(reinterpret_cast<uintptr_t>(si->si_addr))) _exit(99);
}
static int g_wp_pipe[2];
static bool wpKernelReads(const void* p) {
    if (syscall(SYS_write, g_wp_pipe[1], p, 1) != 1) return false;
    char c;
    (void)!syscall(SYS_read, g_wp_pipe[0], &c, 1);
    return true;
}
static bool wpKernelWrites(void* p) {
    if (syscall(SYS_write, g_wp_pipe[1], p, 1) != 1) return false;
    if (syscall(SYS_read, g_wp_pipe[0], p, 1) == 1) return true;
    char c;
    (void)!syscall(SYS_read, g_wp_pipe[0], &c, 1);
    return false;
}
static void testWaitPins() {
    setenv("SMASH_REARM_BACKOFF_MAX", "0", 1);
    VmRegion vm;
    vm.init(512 * kPageSize);
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    CompressorThread compressor;
    compressor.init(&vm, &states, &locks, &store, &engine);
    unsetenv("SMASH_REARM_BACKOFF_MAX");
    compressor.setRestoreGranulePages(1);
    g_wp_comp = &compressor;
    struct sigaction sa{}, old{};
    sa.sa_sigaction = wpSegv;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, &old);
    CHECK(pipe(g_wp_pipe) == 0, "wait pins: pipe");

    constexpr size_t kN = 32;
    auto* mem = static_cast<uint8_t*>(vm.allocatePages(kN));
    CHECK(mem != nullptr, "wait pins: alloc failed");
    const size_t first = vm.pageIndex(reinterpret_cast<uintptr_t>(mem));
    auto addr = [&](size_t k) { return reinterpret_cast<uintptr_t>(mem + k * kPageSize) + 100; };
    auto fill = [&] {
        for (size_t k = 0; k < kN; ++k) memset(mem + k * kPageSize, static_cast<int>(0x21 + k), kPageSize);
    };
    auto intact = [&](const char* what) {
        for (size_t k = 0; k < kN; ++k)
            CHECK(mem[k * kPageSize] == static_cast<uint8_t>(0x21 + k) &&
                  mem[k * kPageSize + kPageSize - 1] == static_cast<uint8_t>(0x21 + k),
                  "wait pins: %s: page %zu data mismatch", what, k);
    };
    // Every page ACTIVE and writable again, through the handler.
    auto wake = [&] {
        for (size_t k = 0; k < kN; ++k) {
            __atomic_fetch_add(mem + k * kPageSize + 50, 0, __ATOMIC_RELAXED);
            CHECK(states.get(first + k) == PageState::ACTIVE, "wait pins: page %zu not ACTIVE after a write", k);
        }
    };

    // The count.
    size_t idx = ~size_t{0};
    int on_stack = 0;
    CHECK(!compressor.pinWaitPage(reinterpret_cast<uintptr_t>(&on_stack), idx), "wait pins: a stack address pinned");
    CHECK(!compressor.pinWaitPage(addr(4), idx) && compressor.waitPins(first + 4) == 0,
          "wait pins: a page that is not live pinned (count %u)", compressor.waitPins(first + 4));
    for (size_t k = 0; k < kN; ++k) states.set(first + k, PageState::ACTIVE);
    fill();
    CHECK(compressor.pinWaitPage(addr(4), idx) && idx == first + 4, "wait pins: pin failed");
    CHECK(compressor.pinWaitPage(addr(4), idx) && compressor.waitPins(first + 4) == 2, "wait pins: count not 2");
    compressor.unpinWaitPage(first + 4);
    CHECK(compressor.waitPins(first + 4) == 1, "wait pins: count not 1 after one unpin");
    compressor.unpinWaitPage(first + 4);
    compressor.unpinWaitPage(first + 4);   // one too many: stays 0
    CHECK(compressor.waitPins(first + 4) == 0, "wait pins: count %u after the last unpin",
          compressor.waitPins(first + 4));

    // The ticks: every page but the pinned one is compressed, and the
    // pinned one stays as it is (with SMASH_SOFTDIRTY=0 through Phase 3's
    // watch, which arms the others PROT_READ every tick).
    CHECK(compressor.pinWaitPage(addr(5), idx), "wait pins: pin failed");
    auto compressedCount = [&] {
        int n = 0;
        for (size_t k = 0; k < kN; ++k) {
            const PageState st = states.get(first + k);
            n += st == PageState::COMPRESSED_SHADOW || st == PageState::COMPRESSED;
        }
        return n;
    };
    // (A read each tick: a write from the kernel is a write to the
    // soft-dirty bit too, and a page written every tick is never cold,
    // pin or no pin.)
    for (int t = 0; t < 40 && compressedCount() < static_cast<int>(kN) - 1; ++t) {
        compressor.compressTick();
        CHECK(wpKernelReads(mem + 5 * kPageSize + 200), "wait pins: tick %d: the pinned page is protected", t);
    }
    CHECK(wpKernelWrites(mem + 5 * kPageSize + 200), "wait pins: the pinned page is read-only after the ticks");
    CHECK(compressedCount() == static_cast<int>(kN) - 1, "wait pins: %d of %zu pages compressed around the pin",
          compressedCount(), kN - 1);
    CHECK(states.get(first + 5) == PageState::ACTIVE, "wait pins: the pinned page left ACTIVE (state %d)",
          static_cast<int>(states.get(first + 5)));
    // The wait is over: the page is any page.
    compressor.unpinWaitPage(first + 5);
    for (int t = 0; t < 40 && compressedCount() < static_cast<int>(kN); ++t) compressor.compressTick();
    CHECK(compressedCount() == static_cast<int>(kN), "wait pins: the page is not compressed after its unpin");

    // A pin on a page that is compressed, and reclaimed: back, in the pin.
    compressor.reclaimShadowRangeForTest(first, first + kN);
    CHECK(states.get(first + 7) == PageState::COMPRESSED && !wpKernelReads(mem + 7 * kPageSize),
          "wait pins: page 7 was not reclaimed (state %d)", static_cast<int>(states.get(first + 7)));
    const uint64_t faults_before = compressor.apiStats().decompress_faults;
    CHECK(compressor.pinWaitPage(addr(7), idx), "wait pins: pin of a compressed page failed");
    // Brought back by the pin, quietly: the thread used the object a moment
    // ago, so this is no fault back for the page's bucket to answer for.
    CHECK(compressor.apiStats().decompress_faults == faults_before,
          "wait pins: the pin of a compressed page counted as %llu fault(s)",
          static_cast<unsigned long long>(compressor.apiStats().decompress_faults - faults_before));
    CHECK(states.get(first + 7) == PageState::ACTIVE && wpKernelWrites(mem + 7 * kPageSize + 200),
          "wait pins: a compressed page is not back after its pin (state %d)",
          static_cast<int>(states.get(first + 7)));
    compressor.unpinWaitPage(first + 7);
    wake();
    intact("after compression");

    size_t all[kN];
    for (size_t k = 0; k < kN; ++k) all[k] = first + k;

    // The read check's arm (PROT_NONE): not on a pinned page, and a page
    // armed before its pin is taken out of the watch by the pin.
    if (compressor.readCheckArraysForTest()) {
        CHECK(compressor.pinWaitPage(addr(3), idx), "wait pins: pin failed");
        compressor.armReadBatchForTest(all, kN);
        for (size_t k = 0; k < kN; ++k) {
            if (k == 3) continue;
            CHECK(states.get(first + k) == PageState::ACTIVE_MONITORING && !wpKernelReads(mem + k * kPageSize),
                  "wait pins: read arm: page %zu not armed", k);
        }
        CHECK(states.get(first + 3) == PageState::ACTIVE && wpKernelWrites(mem + 3 * kPageSize + 200),
              "wait pins: read arm: the pinned page was armed (state %d)", static_cast<int>(states.get(first + 3)));
        CHECK(compressor.pinWaitPage(addr(9), idx), "wait pins: pin of an armed page failed");
        CHECK(states.get(first + 9) == PageState::ACTIVE && wpKernelWrites(mem + 9 * kPageSize + 200),
              "wait pins: a page armed before its pin is still out of the kernel's reach (state %d)",
              static_cast<int>(states.get(first + 9)));
        compressor.unpinWaitPage(first + 3);
        compressor.unpinWaitPage(first + 9);
        wake();
    } else {
        CHECK(getenv("SMASH_READ_CHECK") != nullptr, "wait pins: no read check arrays");
        fprintf(stderr, "wait pins: read check off, its arm not run\n");
    }

    // Phase 3's flush (PROT_READ) over a run whose pages it has claimed.
    CHECK(compressor.pinWaitPage(addr(11), idx), "wait pins: pin failed");
    for (size_t k = 0; k < kN; ++k)
        CHECK(states.transition(first + k, PageState::ACTIVE, PageState::ACTIVE_MONITORING),
              "wait pins: flush: page %zu not ACTIVE", k);
    compressor.flushPhase3RunForTest(first, first + kN);
    for (size_t k = 0; k < kN; ++k) {
        if (k == 11) continue;
        CHECK(states.get(first + k) == PageState::ACTIVE_MONITORING && wpKernelReads(mem + k * kPageSize) &&
              !wpKernelWrites(mem + k * kPageSize + 200),
              "wait pins: flush: page %zu not watched", k);
    }
    CHECK(states.get(first + 11) == PageState::ACTIVE && wpKernelWrites(mem + 11 * kPageSize + 200),
          "wait pins: flush: the pinned page was made read-only (state %d)",
          static_cast<int>(states.get(first + 11)));

    // The escalations to PROT_NONE, on a pinned page that is watched all
    // the same (as when its pin and Phase 3's claim crossed): by hand.
    CHECK(states.transition(first + 11, PageState::ACTIVE, PageState::ACTIVE_MONITORING), "wait pins: escalate setup");
    CHECK(compressor.pinWaitPage(addr(13), idx) && compressor.waitPins(first + 13) == 1, "wait pins: pin failed");
    // (That pin's write took page 13 out of the watch; put it back.)
    CHECK(states.transition(first + 13, PageState::ACTIVE, PageState::ACTIVE_MONITORING), "wait pins: escalate setup 2");
    compressor.escalateForTest(first + 11);
    compressor.escalateForTest(first + 12);
    CHECK(wpKernelReads(mem + 11 * kPageSize), "wait pins: escalation made a pinned page PROT_NONE");
    CHECK(!wpKernelReads(mem + 12 * kPageSize), "wait pins: escalation did not reach an unpinned page");
    compressor.escalateBatchForTest(all, kN);
    CHECK(wpKernelReads(mem + 11 * kPageSize) && wpKernelReads(mem + 13 * kPageSize),
          "wait pins: batched escalation made a pinned page PROT_NONE");
    CHECK(!wpKernelReads(mem + 14 * kPageSize) && !wpKernelReads(mem + 20 * kPageSize),
          "wait pins: batched escalation did not reach an unpinned page");
    // (Watched by hand and never protected: back by hand.)
    CHECK(states.transition(first + 11, PageState::ACTIVE_MONITORING, PageState::ACTIVE) &&
          states.transition(first + 13, PageState::ACTIVE_MONITORING, PageState::ACTIVE),
          "wait pins: a pinned page left the watch by itself");
    compressor.unpinWaitPage(first + 11);
    compressor.unpinWaitPage(first + 13);
    wake();
    intact("at the end");

    sigaction(SIGSEGV, &old, nullptr);
    g_wp_comp = nullptr;
    close(g_wp_pipe[0]);
    close(g_wp_pipe[1]);
}

// An allocation's hold (CompressorThread::settleAllocPage, from upstream
// #201): the page under a block malloc has just handed out is memory the
// kernel can write, and stays so for three ticks. The hold is ticks in the
// page's hold word, so every path that passes over a waiter's pin passes
// over it: what is checked here is that it is set, counted down and
// honoured, and that a page that is compressed or armed comes back in the
// settle, with no fault counted.
static void testAllocHolds() {
    setenv("SMASH_REARM_BACKOFF_MAX", "0", 1);
    VmRegion vm;
    vm.init(512 * kPageSize);
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    CompressorThread compressor;
    compressor.init(&vm, &states, &locks, &store, &engine);
    unsetenv("SMASH_REARM_BACKOFF_MAX");
    compressor.setRestoreGranulePages(1);
    g_wp_comp = &compressor;
    struct sigaction sa{}, old{};
    sa.sa_sigaction = wpSegv;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, &old);
    CHECK(pipe(g_wp_pipe) == 0, "alloc holds: pipe");

    constexpr size_t kN = 32;
    auto* mem = static_cast<uint8_t*>(vm.allocatePages(kN));
    CHECK(mem != nullptr, "alloc holds: alloc failed");
    const size_t first = vm.pageIndex(reinterpret_cast<uintptr_t>(mem));
    auto addr = [&](size_t k) { return reinterpret_cast<uintptr_t>(mem + k * kPageSize) + 100; };
    for (size_t k = 0; k < kN; ++k) states.set(first + k, PageState::ACTIVE);
    for (size_t k = 0; k < kN; ++k) memset(mem + k * kPageSize, static_cast<int>(0x21 + k), kPageSize);
    auto intact = [&](const char* what) {
        for (size_t k = 0; k < kN; ++k)
            CHECK(mem[k * kPageSize] == static_cast<uint8_t>(0x21 + k) &&
                  mem[k * kPageSize + kPageSize - 1] == static_cast<uint8_t>(0x21 + k),
                  "alloc holds: %s: page %zu data mismatch", what, k);
    };
    auto wake = [&] {
        for (size_t k = 0; k < kN; ++k) {
            __atomic_fetch_add(mem + k * kPageSize + 50, 0, __ATOMIC_RELAXED);
            CHECK(states.get(first + k) == PageState::ACTIVE, "alloc holds: page %zu not ACTIVE after a write", k);
        }
    };
    auto compressedCount = [&] {
        int n = 0;
        for (size_t k = 0; k < kN; ++k) {
            const PageState st = states.get(first + k);
            n += st == PageState::COMPRESSED_SHADOW || st == PageState::COMPRESSED;
        }
        return n;
    };

    // Three ticks, one taken by each Phase 1.
    int on_stack = 0;
    compressor.settleAllocPage(reinterpret_cast<uintptr_t>(&on_stack));   // not smash's: nothing
    CHECK(compressor.allocHoldTicks(first + 5) == 0, "alloc holds: a hold before any settle");
    CHECK(!compressor.allocSettledForTest(first + 5), "alloc holds: a page vouched for before any settle");
    compressor.settleAllocPage(addr(5));
    CHECK(compressor.allocHoldTicks(first + 5) == 3, "alloc holds: %u ticks after a settle, not 3",
          compressor.allocHoldTicks(first + 5));
    // The word vouches for the page (what a hand-out asks) while two ticks
    // or more are left, and a waiter's pin and unpin leave that alone.
    CHECK(compressor.allocSettledForTest(first + 5), "alloc holds: a settled page is not vouched for");
    {
        size_t idx = 0;
        CHECK(compressor.pinWaitPage(addr(5), idx) && compressor.allocSettledForTest(first + 5),
              "alloc holds: a waiter's pin took the settled mark");
        compressor.unpinWaitPage(first + 5);
        CHECK(compressor.allocSettledForTest(first + 5) && compressor.allocHoldTicks(first + 5) == 3,
              "alloc holds: a waiter's unpin took the settled mark or the hold (%u ticks)",
              compressor.allocHoldTicks(first + 5));
    }
    for (uint32_t want = 2;; --want) {
        compressor.compressTick();
        CHECK(compressor.allocHoldTicks(first + 5) == want, "alloc holds: %u ticks, not %u",
              compressor.allocHoldTicks(first + 5), want);
        CHECK(compressor.allocSettledForTest(first + 5) == (want >= 2),
              "alloc holds: with %u ticks left the page is%s vouched for", want, want >= 2 ? " not" : "");
        if (want == 0) break;   // (any page again: Phase 3 may watch it in this very tick)
        CHECK(states.get(first + 5) == PageState::ACTIVE && wpKernelWrites(mem + 5 * kPageSize + 200),
              "alloc holds: the held page is out of the kernel's reach with %u ticks left (state %d)", want,
              static_cast<int>(states.get(first + 5)));
    }
    // The page's cold wait went on under the hold, so where nothing saw
    // the writes above (the PROT_READ watch: the page was never watched) it
    // is compressed already, with the rest. All back.
    wake();
    // A page that keeps being handed out from stays, while every other
    // page is compressed. (The kernel's write above is a write for the
    // soft-dirty bit too: from here on the page is only read.)
    for (int t = 0; t < 40 && compressedCount() < static_cast<int>(kN) - 1; ++t) {
        compressor.settleAllocPage(addr(5));
        compressor.compressTick();
        CHECK(wpKernelReads(mem + 5 * kPageSize + 200), "alloc holds: tick %d: the held page is protected", t);
    }
    CHECK(compressedCount() == static_cast<int>(kN) - 1, "alloc holds: %d of %zu pages compressed around the hold",
          compressedCount(), kN - 1);
    CHECK(states.get(first + 5) == PageState::ACTIVE && wpKernelWrites(mem + 5 * kPageSize + 200),
          "alloc holds: the held page left ACTIVE (state %d)", static_cast<int>(states.get(first + 5)));
    // Left alone it is any page.
    for (int t = 0; t < 40 && compressedCount() < static_cast<int>(kN); ++t) compressor.compressTick();
    CHECK(compressedCount() == static_cast<int>(kN), "alloc holds: the page is not compressed once its hold is over");
    CHECK(compressor.allocHoldTicks(first + 5) == 0, "alloc holds: ticks left on a compressed page");

    // A settle on a page that is compressed, and reclaimed: back in the
    // settle, by a fault that is the allocator's (one fault for the
    // counters, none for the page's back-off), and held.
    compressor.reclaimShadowRangeForTest(first, first + kN);
    CHECK(states.get(first + 7) == PageState::COMPRESSED && !wpKernelReads(mem + 7 * kPageSize),
          "alloc holds: page 7 was not reclaimed (state %d)", static_cast<int>(states.get(first + 7)));
    const uint64_t faults_before = compressor.apiStats().decompress_faults;
    const int rc_before = compressor.recompressCounts()[first + 7].load();
    compressor.settleAllocPage(addr(7));
    CHECK(compressor.apiStats().decompress_faults == faults_before + 1,
          "alloc holds: the settle of a compressed page counted as %llu fault(s), not 1",
          static_cast<unsigned long long>(compressor.apiStats().decompress_faults - faults_before));
    CHECK(compressor.recompressCounts()[first + 7].load() == rc_before,
          "alloc holds: the allocator's settle took a page's recompress count from %d to %d", rc_before,
          int(compressor.recompressCounts()[first + 7].load()));
    CHECK(states.get(first + 7) == PageState::ACTIVE && wpKernelWrites(mem + 7 * kPageSize + 200) &&
          compressor.allocHoldTicks(first + 7) == 3 && compressor.allocSettledForTest(first + 7),
          "alloc holds: a compressed page is not back and held after its settle (state %d, %u ticks)",
          static_cast<int>(states.get(first + 7)), compressor.allocHoldTicks(first + 7));
    wake();
    intact("after compression");

    size_t all[kN];
    for (size_t k = 0; k < kN; ++k) all[k] = first + k;
    // Every hold gone, for the paths below.
    for (int t = 0; t < 3; ++t) {
        compressor.compressTick();
        wake();
    }

    // The read check's arm (PROT_NONE): not on a held page, and a page
    // armed before its settle is taken out of the watch by the settle.
    if (compressor.readCheckArraysForTest()) {
        compressor.settleAllocPage(addr(3));
        compressor.armReadBatchForTest(all, kN);
        for (size_t k = 0; k < kN; ++k) {
            if (k == 3) continue;
            CHECK(states.get(first + k) == PageState::ACTIVE_MONITORING && !wpKernelReads(mem + k * kPageSize),
                  "alloc holds: read arm: page %zu not armed", k);
        }
        CHECK(states.get(first + 3) == PageState::ACTIVE && wpKernelWrites(mem + 3 * kPageSize + 200),
              "alloc holds: read arm: the held page was armed (state %d)", static_cast<int>(states.get(first + 3)));
        compressor.settleAllocPage(addr(9));
        CHECK(states.get(first + 9) == PageState::ACTIVE && wpKernelWrites(mem + 9 * kPageSize + 200),
              "alloc holds: a page armed before its settle is still out of the kernel's reach (state %d)",
              static_cast<int>(states.get(first + 9)));
        wake();
    } else {
        CHECK(getenv("SMASH_READ_CHECK") != nullptr, "alloc holds: no read check arrays");
        fprintf(stderr, "alloc holds: read check off, its arm not run\n");
    }

    // Phase 3's flush (PROT_READ) over a run whose pages it has claimed.
    compressor.settleAllocPage(addr(11));
    for (size_t k = 0; k < kN; ++k)
        if (states.get(first + k) == PageState::ACTIVE)
            (void)states.transition(first + k, PageState::ACTIVE, PageState::ACTIVE_MONITORING);
    compressor.flushPhase3RunForTest(first, first + kN);
    CHECK(states.get(first + 12) == PageState::ACTIVE_MONITORING && !wpKernelWrites(mem + 12 * kPageSize + 200),
          "alloc holds: flush: page 12 not watched");
    CHECK(states.get(first + 11) == PageState::ACTIVE && wpKernelWrites(mem + 11 * kPageSize + 200),
          "alloc holds: flush: the held page was made read-only (state %d)",
          static_cast<int>(states.get(first + 11)));
    // The escalations to PROT_NONE, on a held page that is watched all the
    // same (as when its settle and Phase 3's claim crossed): by hand.
    CHECK(states.transition(first + 11, PageState::ACTIVE, PageState::ACTIVE_MONITORING), "alloc holds: escalate setup");
    compressor.escalateForTest(first + 11);
    compressor.escalateForTest(first + 12);
    CHECK(wpKernelReads(mem + 11 * kPageSize), "alloc holds: escalation made a held page PROT_NONE");
    CHECK(!wpKernelReads(mem + 12 * kPageSize), "alloc holds: escalation did not reach a page with no hold");
    compressor.escalateBatchForTest(all, kN);
    CHECK(wpKernelReads(mem + 11 * kPageSize), "alloc holds: batched escalation made a held page PROT_NONE");
    CHECK(!wpKernelReads(mem + 14 * kPageSize), "alloc holds: batched escalation did not reach a page with no hold");
    CHECK(states.transition(first + 11, PageState::ACTIVE_MONITORING, PageState::ACTIVE),
          "alloc holds: a held page left the watch by itself");
    wake();
    intact("at the end");

    sigaction(SIGSEGV, &old, nullptr);
    g_wp_comp = nullptr;
    close(g_wp_pipe[0]);
    close(g_wp_pipe[1]);
}

// A pin taken while the non-deferred compressPage has let the page's lock go
// for its snapshot's mprotect (SMASH_DEFERRED_RECLAIM=0). The pin finds the
// page COMPRESSING and the lock free, so its settle waits for nothing; the
// compression must see the hold when it has the lock again and leave the
// page. Before the re-check the pinned page was compressed and made
// inaccessible, and stayed so for as long as the pin: what a thread blocked
// in the kernel on it then meets is EFAULT. (From upstream #176's model of
// its pins, which found the gap in upstream's compressPage; this branch's
// had the same one.)
//
// Only where the page is writable in the gap, which is soft-dirty tracking
// with SMASH_READ_CHECK=0 (the registration's setting). A page the read
// check armed, or one Phase 3 watches, is not: there the pin's own touch
// faults, the handler finds the lock free and makes the page ACTIVE, and
// the compression gives up on its changed state, with or without the
// re-check.
struct WpGap {
    CompressorThread* comp;
    PageStateTable* states;
    size_t target;        // page index to pin
    uintptr_t addr;       // an address on it
    int calls, pinned;
    // The pinned page as the next page's compression finds it, in the same
    // phase: later the phase's flush takes a pinned page back (the look
    // after its mprotect), and the end of the tick shows nothing.
    int looked, state_then, writable_then;
};
static void wpGapPin(void* arg, size_t page_idx) {
    auto* g = static_cast<WpGap*>(arg);
    ++g->calls;
    if (page_idx == g->target && !g->pinned) {
        size_t idx = 0;
        if (g->comp->pinWaitPage(g->addr, idx)) g->pinned = 1;
        return;
    }
    if (g->pinned && !g->looked) {
        g->looked = 1;
        g->state_then = static_cast<int>(g->states->get(g->target));
        g->writable_then = wpKernelWrites(reinterpret_cast<void*>(g->addr));
    }
}
static void testWaitPinsSnapshotGap() {
    VmRegion vm;
    vm.init(512 * kPageSize);
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    CompressorThread compressor;
    compressor.init(&vm, &states, &locks, &store, &engine);
    compressor.setRestoreGranulePages(1);
    g_wp_comp = &compressor;
    struct sigaction sa{}, old{};
    sa.sa_sigaction = wpSegv;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, &old);
    CHECK(pipe(g_wp_pipe) == 0, "snapshot gap: pipe");

    constexpr size_t kN = 32;
    auto* mem = static_cast<uint8_t*>(vm.allocatePages(kN));
    CHECK(mem != nullptr, "snapshot gap: alloc failed");
    const size_t first = vm.pageIndex(reinterpret_cast<uintptr_t>(mem));
    for (size_t k = 0; k < kN; ++k) states.set(first + k, PageState::ACTIVE);
    for (size_t k = 0; k < kN; ++k) memset(mem + k * kPageSize, static_cast<int>(0x31 + k), kPageSize);

    WpGap gap{&compressor, &states, first + 6, reinterpret_cast<uintptr_t>(mem + 6 * kPageSize) + 100, 0, 0, 0, 0, 0};
    compressor.setTestSnapshotGap(wpGapPin, &gap);
    auto compressedCount = [&] {
        int n = 0;
        for (size_t k = 0; k < kN; ++k) n += states.get(first + k) == PageState::COMPRESSED;
        return n;
    };
    for (int t = 0; t < 40 && compressedCount() < static_cast<int>(kN) - 1; ++t) compressor.compressTick();
    CHECK(gap.calls > 0, "snapshot gap: the non-deferred snapshot path never ran (SMASH_DEFERRED_RECLAIM=0 not set?)");
    CHECK(gap.pinned == 1, "snapshot gap: the page was never pinned in the gap (%d calls)", gap.calls);
    CHECK(compressor.waitPins(first + 6) == 1, "snapshot gap: pin count %u", compressor.waitPins(first + 6));
    CHECK(gap.looked == 1, "snapshot gap: no page was compressed after the pinned one in its phase");
    CHECK(gap.state_then == static_cast<int>(PageState::ACTIVE) && gap.writable_then,
          "snapshot gap: the page pinned in the gap was compressed all the same (state %d, kernel-writable %d, "
          "while the next page was compressed)", gap.state_then, gap.writable_then);
    CHECK(states.get(first + 6) == PageState::ACTIVE,
          "snapshot gap: the page pinned in the gap left ACTIVE (state %d)", static_cast<int>(states.get(first + 6)));
    CHECK(wpKernelReads(mem + 6 * kPageSize + 200) && wpKernelWrites(mem + 6 * kPageSize + 200),
          "snapshot gap: the page pinned in the gap is out of the kernel's reach");
    CHECK(compressedCount() == static_cast<int>(kN) - 1, "snapshot gap: %d of %zu pages compressed around the pin",
          compressedCount(), kN - 1);
    // It stays so for as long as the pin does.
    for (int t = 0; t < 6; ++t) compressor.compressTick();
    CHECK(states.get(first + 6) == PageState::ACTIVE && wpKernelWrites(mem + 6 * kPageSize + 200),
          "snapshot gap: the pinned page was taken by a later tick (state %d)",
          static_cast<int>(states.get(first + 6)));
    // The wait is over: the page is any page.
    compressor.unpinWaitPage(first + 6);
    for (int t = 0; t < 40 && compressedCount() < static_cast<int>(kN); ++t) compressor.compressTick();
    CHECK(compressedCount() == static_cast<int>(kN), "snapshot gap: the page is not compressed after its unpin");
    for (size_t k = 0; k < kN; ++k)
        CHECK(mem[k * kPageSize] == static_cast<uint8_t>(0x31 + k) &&
              mem[k * kPageSize + kPageSize - 1] == static_cast<uint8_t>(0x31 + k),
              "snapshot gap: page %zu data mismatch", k);

    compressor.setTestSnapshotGap(nullptr, nullptr);
    sigaction(SIGSEGV, &old, nullptr);
    g_wp_comp = nullptr;
    close(g_wp_pipe[0]);
    close(g_wp_pipe[1]);
}

// The cold timeout setting: SMASH_COLD_TIMEOUT_SEC (seconds) wins over
// SMASH_COLD_TICKS (ticks); text that is not a positive number keeps the
// default with a warning; a value above kMaxColdTicks is clamped to it with a
// warning -- a page's idle count stops at 255, and Phase 2 compresses only
// above the floor, so a floor of 255 or more compressed nothing.
static void testColdTimeoutParse() {
    struct Case { const char* sec; const char* ticks; int want; bool overridden; const char* warning; };
    const Case cases[] = {
        {nullptr, nullptr, kColdTicksDefault, false, ""},
        {"3", nullptr, 3, true, ""},
        {"100", nullptr, 100, true, ""},
        {"2.4", nullptr, 2, true, ""},
        {"2.5", nullptr, 3, true, ""},
        {"0.2", nullptr, 1, true, ""},
        {"254", nullptr, 254, true, ""},
        {"254.4", nullptr, 254, true, ""},
        {"254.6", nullptr, kMaxColdTicks, true, "is above the maximum of 254 s"},
        {"255", nullptr, kMaxColdTicks, true, "is above the maximum of 254 s"},
        {"99999", nullptr, kMaxColdTicks, true, "SMASH_NO_COMPRESSOR=1"},
        {"1e12", nullptr, kMaxColdTicks, true, "is above the maximum"},
        {"5 ", nullptr, 5, true, ""},
        {"0", nullptr, kColdTicksDefault, false, "is not a positive number"},
        {"-3", nullptr, kColdTicksDefault, false, "is not a positive number"},
        {"", nullptr, kColdTicksDefault, false, "is not a positive number"},
        {"ten", nullptr, kColdTicksDefault, false, "is not a positive number"},
        {"10s", nullptr, kColdTicksDefault, false, "is not a positive number"},
        {"nan", nullptr, kColdTicksDefault, false, "is not a positive number"},
        {"inf", nullptr, kColdTicksDefault, false, "is not a positive number"},
        {"7", "2", 7, true, ""},
        {nullptr, "2", 2, true, ""},
        {nullptr, "300", kMaxColdTicks, true, "SMASH_COLD_TICKS=300 is above the maximum of 254 ticks"},
        {nullptr, "-1", kColdTicksDefault, false, "SMASH_COLD_TICKS=-1 is not a positive number"},
    };
    for (const Case& c : cases) {
        const ColdTicksSetting r = parseColdTicks(c.sec, c.ticks);
        const char* label = c.sec ? c.sec : c.ticks ? c.ticks : "(unset)";
        CHECK(r.ticks == c.want, "cold timeout %s: %d ticks, want %d", label, r.ticks, c.want);
        CHECK(r.overridden == c.overridden, "cold timeout %s: overridden=%d", label, r.overridden);
        if (c.warning[0])
            CHECK(strstr(r.warning, c.warning) != nullptr, "cold timeout %s: warning \"%s\" lacks \"%s\"", label,
                  r.warning, c.warning);
        else
            CHECK(r.warning[0] == '\0', "cold timeout %s: unexpected warning \"%s\"", label, r.warning);
    }
}

// SMASH_COLD_TICKS=300 (test_compression_cold_max): clamped to the maximum
// floor of 254, and a page idle that long is compressed. Unclamped, the floor
// was 300 and the page never was.
static void testColdTicksMax() {
    setenv("SMASH_REARM_BACKOFF_MAX", "0", 1);
    VmRegion vm;
    vm.init(64 * kPageSize);
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    CompressorThread compressor;
    compressor.init(&vm, &states, &locks, &store, &engine);
    unsetenv("SMASH_REARM_BACKOFF_MAX");
    // ROIConfig reads the environment when the compressor initialises it.
    CHECK(ROIConfig::instance().cold_ticks_floor == static_cast<uint32_t>(kMaxColdTicks),
          "cold max: floor %u, want %d", ROIConfig::instance().cold_ticks_floor, kMaxColdTicks);
    auto* page = static_cast<uint8_t*>(vm.allocatePages(1));
    CHECK(page != nullptr, "cold max: alloc failed");
    const size_t idx = vm.pageIndex(reinterpret_cast<uintptr_t>(page));
    states.set(idx, PageState::ACTIVE);
    memset(page, 0x2e, kPageSize);
    const int t = ticksUntilCompressed(compressor, states, idx, 400);
    fprintf(stderr, "cold max: floor %u, compressed after %d ticks\n", ROIConfig::instance().cold_ticks_floor, t);
    CHECK(t > kMaxColdTicks && t <= kMaxColdTicks + 3, "cold max: compressed after %d ticks, want %d..%d", t,
          kMaxColdTicks + 1, kMaxColdTicks + 3);
    CHECK(compressor.handleFault(reinterpret_cast<uintptr_t>(page)), "cold max: restore fault");
    CHECK(page[0] == 0x2e && page[kPageSize - 1] == 0x2e, "cold max: data mismatch");
}

// Coarse watching (SMASH_WATCH_GROUP_PAGES): a group is idle only when all
// its pages are, so it is escalated and compressed in one tick; a fault on
// a compressed page restores the whole group; a group is not armed while one
// of its pages waits out a re-arm backoff.
static void testWatchGroup() {
    setenv("SMASH_REARM_BACKOFF_MAX", "2", 1);
    VmRegion vm;
    vm.init(64 * kPageSize);
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    CompressorThread compressor;
    compressor.init(&vm, &states, &locks, &store, &engine);
    unsetenv("SMASH_REARM_BACKOFF_MAX");
    compressor.setRestoreGranulePages(1);
    compressor.setWatchGroupPages(4);

    auto* mem = static_cast<uint8_t*>(vm.allocatePages(12));
    CHECK(mem != nullptr, "group: alloc failed");
    const size_t idx0 = vm.pageIndex(reinterpret_cast<uintptr_t>(mem));
    const size_t base = (idx0 + 3) & ~size_t{3};               // a 4-aligned group
    auto pg = [&](size_t k) { return static_cast<uint8_t*>(vm.pageAddress(base + k)); };
    auto st = [&](size_t k) { return states.get(base + k); };
    auto compressed = [&](size_t k) {
        return st(k) == PageState::COMPRESSED || st(k) == PageState::COMPRESSED_SHADOW;
    };
    for (size_t i = 0; i < 12; ++i) {
        states.set(idx0 + i, PageState::ACTIVE);
        memset(mem + i * kPageSize, 0x30 + static_cast<int>(i), kPageSize);
    }

    // Page 2 is written every tick (after the first arming): none of the
    // group may be compressed, though pages 0, 1 and 3 are idle.
    compressor.compressTick();
    for (int t = 0; t < 8; ++t) {
        if (st(2) == PageState::ACTIVE_MONITORING)
            compressor.handleFault(reinterpret_cast<uintptr_t>(pg(2)));
        compressor.compressTick();
        for (size_t k : {0u, 1u, 3u})
            CHECK(!compressed(k), "group: page %zu compressed at tick %d while page 2 is "
                  "written every tick", k, t);
        // While page 2 waits out its backoff (ACTIVE), its group is not armed.
        if (st(2) == PageState::ACTIVE)
            for (size_t k : {0u, 1u, 3u})
                CHECK(st(k) != PageState::ACTIVE_MONITORING,
                      "group: page %zu armed while page 2 waits out its backoff", k);
    }
    // Page 2 stops: the group compresses, all four in the same tick.
    int first = -1, last = -1;
    for (int t = 0; t < 40 && last < 0; ++t) {
        compressor.compressTick();
        int n = 0;
        for (size_t k = 0; k < 4; ++k) n += compressed(k);
        if (n > 0 && first < 0) first = t;
        if (n == 4) last = t;
    }
    CHECK(last >= 0, "group: never fully compressed after its writes stopped");
    CHECK(first == last, "group: pages compressed in different ticks (%d .. %d)", first, last);

    // A fault on one compressed page restores the whole group.
    if (st(1) == PageState::COMPRESSED_SHADOW) {
        compressor.pretendNextTickAfterMs(5000);
        compressor.compressTick();                           // release the shadows
    }
    CHECK(st(1) == PageState::COMPRESSED, "group: page 1 not released (state %d)",
          static_cast<int>(st(1)));
    CHECK(compressor.handleFault(reinterpret_cast<uintptr_t>(pg(1))), "group: restore fault");
    for (size_t k = 0; k < 4; ++k)
        CHECK(st(k) == PageState::ACTIVE, "group: page %zu not restored with its group "
              "(state %d)", k, static_cast<int>(st(k)));
    for (size_t k = 0; k < 4; ++k)
        CHECK(pg(k)[0] == 0x30 + (base + k - idx0) && pg(k)[kPageSize - 1] == 0x30 + (base + k - idx0),
              "group: page %zu data mismatch", k);
}

// The time budget and the thrash rate must count every page of a large
// block. The fault handler found a restored page's bucket through the page
// map, which registers a large block's first page only, while compressPage
// counted the compression of every page: a call site whose blocks came back
// whole showed one decompression per block, a thrash rate up to the block's
// page count too low, and a saved profile marked it stable_cold -- the next
// run compressed it after a quarter of the cold timeout. The profile save
// also took the rate from the one worker with the most samples, over its own
// compressions, though every decompression is charged to worker 0.
//
// A 64-page block registered by its first page only, as LargeAlloc does:
// pages 0-62 hold data, page 63 zeros (a zero page counts no compression, so
// its restore counts no decompression). All 64 compressed, then the interior
// pages restored, then the first. SMASH_PREFETCH_WINDOW=0: a prefetched
// neighbour is restored without a fault.
static void testInteriorBucketStats() {
    char path[] = "/tmp/smash_bucket_profile_XXXXXX";
    const int fd = mkstemp(path);
    CHECK(fd >= 0, "bucket stats: mkstemp failed");
    if (fd < 0) return;
    close(fd);
    setenv("SMASH_PROFILE_FILE", path, 1);
    setenv("SMASH_PROFILE_FILE_SAVE", "1", 1);
    setenv("SMASH_PREFETCH_WINDOW", "0", 1);
    setenv("SMASH_REARM_BACKOFF_MAX", "0", 1);
    VmRegion vm;
    vm.init(256 * kPageSize);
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
    CompressorThread compressor;
    compressor.init(&vm, &states, &locks, &store, &engine, &page_map);
    unsetenv("SMASH_REARM_BACKOFF_MAX");
    compressor.setRestoreGranulePages(1);

    constexpr uint32_t kPages = 64;
    constexpr uint8_t kArena = 2;
    const uint8_t sc = largeSizeClass(kPages);
    auto* mem = static_cast<uint8_t*>(vm.allocatePages(kPages));
    CHECK(mem != nullptr, "bucket stats: alloc failed");
    if (!mem) return;
    Span* span = newSpanDescriptor();
    span->init(mem, kPages, 0, kArena);
    span->is_large = true;
    page_map.setRange(reinterpret_cast<uintptr_t>(mem), 1, span);
    const size_t first = vm.pageIndex(reinterpret_cast<uintptr_t>(mem));
    // 16 letters at random: compresses to about half, so each restore takes
    // a measurable decompression.
    auto want = [](size_t k, size_t i) {
        if (k == kPages - 1) return uint8_t{0};
        uint64_t x = (k * kPageSize + i + 1) * 0x9E3779B97F4A7C15ull;
        x ^= x >> 29;
        return static_cast<uint8_t>('a' + (x >> 60));
    };
    for (size_t k = 0; k < kPages; ++k) {
        states.set(first + k, PageState::ACTIVE);
        for (size_t i = 0; i < kPageSize; ++i) mem[k * kPageSize + i] = want(k, i);
    }
    size_t done = 0;
    for (int t = 0; t < 400 && done < kPages; ++t) {
        compressor.compressTick();
        done = 0;
        for (size_t k = 0; k < kPages; ++k) done += states.get(first + k) == PageState::COMPRESSED;
    }
    CHECK(done == kPages, "bucket stats: %zu of %u pages compressed", done, kPages);

    auto sums = [&](uint8_t arena, uint64_t* cc, uint64_t* dc, uint64_t* tc) {
        *cc = *dc = *tc = 0;
        for (int w = 0; w < kMaxCompressorWorkers; ++w) {
            const auto& st = compressor.bucketStatsForTest(w, arena, sc);
            *cc += st.compress_count.load();
            *dc += st.decompress_count.load();
            *tc += st.time_cost_total_us.load();
        }
    };
    uint64_t cc0, dc0, tc0, cc1, dc1, tc1, cc2, dc2, tc2;
    sums(kArena, &cc0, &dc0, &tc0);
    for (size_t k = 1; k < kPages; ++k)
        CHECK(compressor.handleFault(reinterpret_cast<uintptr_t>(mem + k * kPageSize)),
              "bucket stats: restore of page %zu", k);
    sums(kArena, &cc1, &dc1, &tc1);
    CHECK(compressor.handleFault(reinterpret_cast<uintptr_t>(mem)), "bucket stats: restore of page 0");
    sums(kArena, &cc2, &dc2, &tc2);
    fprintf(stderr, "bucket stats: %llu compressions; decompressions %llu, +%llu after 63 interior restores "
            "(+%llu us), +%llu after the first page\n", (unsigned long long)cc0, (unsigned long long)dc0,
            (unsigned long long)(dc1 - dc0), (unsigned long long)(tc1 - tc0), (unsigned long long)(dc2 - dc1));
    CHECK(cc0 == kPages - 1, "bucket stats: %llu compressions counted, want %u (the zero page counts none)",
          (unsigned long long)cc0, kPages - 1);
    CHECK(dc0 == 0, "bucket stats: %llu decompressions before any restore", (unsigned long long)dc0);
    CHECK(dc1 - dc0 == kPages - 2, "bucket stats: interior restores counted %llu decompressions, want %u",
          (unsigned long long)(dc1 - dc0), kPages - 2);
    CHECK(tc1 > tc0, "bucket stats: interior restores charged no decompression time");
    CHECK(dc2 - dc1 == 1, "bucket stats: the first page's restore counted %llu", (unsigned long long)(dc2 - dc1));
    size_t bad = 0;
    for (size_t k = 0; k < kPages; ++k)
        for (size_t i = 0; i < kPageSize; ++i) bad += mem[k * kPageSize + i] != want(k, i);
    CHECK(bad == 0, "bucket stats: %zu bytes read back wrong", bad);

    // Bucket (kArena + 1, sc), set by hand: worker 1 holds the most samples
    // and the compressions, worker 0 the decompressions, as the fault
    // handler records them. 80 of 100 came back.
    auto& w0 = compressor.bucketStatsForTest(0, kArena + 1, sc);
    auto& w1 = compressor.bucketStatsForTest(1, kArena + 1, sc);
    w0.count = 8;
    w0.decompress_count.store(80);
    w1.count = 64;
    w1.compress_count.store(100);
    // And its budget efficiency: 1000 bytes saved for 100 us over the two
    // workers is 10 bytes per microsecond, 2560 in the table's x256. The
    // recompute publishes it to the one table all workers read, the save
    // takes it from there, and a compressor that loads the file has it.
    w0.bytes_saved_total.store(400);
    w0.time_cost_total_us.store(30);
    w1.bytes_saved_total.store(600);
    w1.time_cost_total_us.store(70);
    compressor.recomputeEfficiencyForTest();
    CHECK(compressor.budgetEfficiencyForTest(kArena + 1, sc) == 2560,
          "bucket stats: the recompute published efficiency %u for 1000 bytes in 100 us; want 2560",
          compressor.budgetEfficiencyForTest(kArena + 1, sc));

    compressor.saveProfileFileForTest();
    {
        VmRegion vm2;
        vm2.init(64 * kPageSize);
        PageStateTable states2;
        states2.init(vm2.totalPages());
        PageLockTable locks2;
        locks2.init(vm2.totalPages());
        CompressStore store2;
        store2.init();
        CompressEngine engine2;
        engine2.init();
        CompressorThread loaded;
        loaded.init(&vm2, &states2, &locks2, &store2, &engine2);
        loaded.loadProfileFileForTest();   // start() does it
        CHECK(loaded.budgetEfficiencyForTest(kArena + 1, sc) == 2560,
              "bucket stats: a compressor that loaded the profile has efficiency %u for the bucket; want 2560",
              loaded.budgetEfficiencyForTest(kArena + 1, sc));
    }
    using Persist = std::remove_reference_t<decltype(w0)>::Persist;
    struct Header { uint32_t magic, version; uint16_t num_arenas, num_classes; uint32_t flags; };
    static_assert(sizeof(Header) == 16, "profile header layout");
    Persist rec[2] = {};
    bool read_ok = false;
    if (FILE* f = fopen(path, "rb")) {
        Header h{};
        read_ok = fread(&h, sizeof h, 1, f) == 1 && h.num_classes == kTotalBucketsPerArena &&
                  fseek(f, static_cast<long>(sizeof(Persist) * (kArena * kTotalBucketsPerArena + sc)), SEEK_CUR) == 0 &&
                  fread(&rec[0], sizeof(Persist), 1, f) == 1 &&
                  fseek(f, static_cast<long>(sizeof(Persist) * (kTotalBucketsPerArena - 1)), SEEK_CUR) == 0 &&
                  fread(&rec[1], sizeof(Persist), 1, f) == 1;
        fclose(f);
    }
    unlink(path);
    char lock[sizeof path + 8];
    snprintf(lock, sizeof lock, "%s.lock", path);
    unlink(lock);
    CHECK(read_ok, "bucket stats: profile file %s not readable", path);
    fprintf(stderr, "bucket stats: saved thrash rate %u/255 stable_cold %u (whole block restored); %u/255 "
            "stable_cold %u (80 of 100, counts split over two workers)\n", rec[0].thrash_rate, rec[0].stable_cold,
            rec[1].thrash_rate, rec[1].stable_cold);
    CHECK(rec[0].thrash_rate == 255 && !rec[0].stable_cold,
          "bucket stats: profile saved thrash rate %u/255, stable_cold %u for a block restored whole; want 255, 0",
          rec[0].thrash_rate, rec[0].stable_cold);
    CHECK(rec[1].efficiency_x256 == 2560, "bucket stats: profile saved efficiency %u for the bucket; want 2560",
          rec[1].efficiency_x256);
    CHECK(rec[1].thrash_rate == 80 * 255 / 100 && !rec[1].stable_cold,
          "bucket stats: profile saved thrash rate %u/255, stable_cold %u with the counts on two workers; "
          "want %d, 0", rec[1].thrash_rate, rec[1].stable_cold, 80 * 255 / 100);
}

// A worker allocated after worker 0 starts from worker 0's knowledge of each
// bucket (ratio window, cost EMAs, the persisted hints a profile loads into
// the workers that exist then), never from its totals: every reader sums
// those over all workers, and a copy counted worker 0's compressions once
// more per late worker (63 became 1953 over 31 workers).
static void testSeedBucketStats() {
    VmRegion vm;
    vm.init(64 * kPageSize);
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    CompressorThread compressor;
    compressor.init(&vm, &states, &locks, &store, &engine);

    constexpr uint8_t kArena = 1, kSc = 3;
    auto& w0 = compressor.bucketStatsForTest(0, kArena, kSc);
    w0.count = 12;
    w0.head = 12;
    for (int i = 0; i < 12; ++i) w0.ratios[i] = 200;
    w0.sum = 12 * 200;
    w0.cost_ema_x16[0] = 1600;
    w0.cost_count[0] = 9;
    w0.persist_hint = 1;
    w0.profile_stable_cold = 1;
    w0.setBestTier(0);
    w0.compress_count.store(63);
    w0.decompress_count.store(21);
    w0.bytes_saved_total.store(123456);
    w0.time_cost_total_us.store(777);

    // The last worker of the pool: allocated now, by this call.
    const auto& late = compressor.bucketStatsForTest(kMaxCompressorWorkers - 1, kArena, kSc);
    fprintf(stderr, "seed stats: late worker count %u sum %u cost %u/%u hint %u stable %u tier %u; "
            "totals %llu %llu %llu %llu\n", late.count, late.sum, late.cost_ema_x16[0], late.cost_count[0],
            late.persist_hint, late.profile_stable_cold, late.bestTier(),
            (unsigned long long)late.compress_count.load(), (unsigned long long)late.decompress_count.load(),
            (unsigned long long)late.bytes_saved_total.load(), (unsigned long long)late.time_cost_total_us.load());
    CHECK(late.count == 12 && late.head == 12 && late.sum == 12 * 200 && late.ratios[11] == 200,
          "seed stats: a late worker's ratio window is %u samples, sum %u; want worker 0's 12, %u",
          late.count, late.sum, 12 * 200);
    CHECK(late.cost_ema_x16[0] == 1600 && late.cost_count[0] == 9,
          "seed stats: a late worker's cost EMA %u (%u samples); want worker 0's 1600 (9)",
          late.cost_ema_x16[0], late.cost_count[0]);
    CHECK(late.persist_hint == 1 && late.profile_stable_cold == 1 && late.bestTier() == 0,
          "seed stats: a late worker's profile hints %u/%u/%u; want worker 0's 1/1/0",
          late.persist_hint, late.profile_stable_cold, late.bestTier());
    CHECK(late.compress_count.load() == 0, "seed stats: a late worker starts with %llu compressions, want 0",
          (unsigned long long)late.compress_count.load());
    CHECK(late.decompress_count.load() == 0, "seed stats: a late worker starts with %llu decompressions, want 0",
          (unsigned long long)late.decompress_count.load());
    CHECK(late.bytes_saved_total.load() == 0, "seed stats: a late worker starts with %llu bytes saved, want 0",
          (unsigned long long)late.bytes_saved_total.load());
    CHECK(late.time_cost_total_us.load() == 0, "seed stats: a late worker starts with %llu us spent, want 0",
          (unsigned long long)late.time_cost_total_us.load());
}

// init() initializes the function-local statics that read the environment
// (warmupClassStatics), so none of them first runs getenv later, inside a
// tick or a fault. The warm-up used to call getenv itself, which initialized
// none of them: each took whatever the environment held at its first use.
// Each variable is set before init() and changed after it; the value in
// effect must be the first. Its own process: these statics live for good.
static void testWarmStatics() {
    setenv("SMASH_PROTECT_CHUNK_PAGES", "7", 1);
    setenv("SMASH_P2_CHUNK", "0", 1);
    setenv("SMASH_SOFTDIRTY", "0", 1);
    setenv("SMASH_IDLE_READ_TRACK", "0", 1);
    setenv("SMASH_CPU_PRESSURE_CAP", "0", 1);
    VmRegion vm;
    vm.init(64 * kPageSize);
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    CompressorThread compressor;
    compressor.init(&vm, &states, &locks, &store, &engine);
    setenv("SMASH_PROTECT_CHUNK_PAGES", "9", 1);
    setenv("SMASH_P2_CHUNK", "1", 1);
    setenv("SMASH_SOFTDIRTY", "1", 1);
    setenv("SMASH_IDLE_READ_TRACK", "1", 1);
    setenv("SMASH_CPU_PRESSURE_CAP", "1", 1);

    size_t chunk = 0;
    bool p2 = true, sd = true, cap = true;
    int idle_mode = 0;
    CompressorThread::envStaticsForTest(&chunk, &p2, &sd, &idle_mode, &cap);
    fprintf(stderr, "warm statics: protect chunk %zu, p2 chunk %d, softdirty %d, idle read mode %d, "
            "cpu pressure cap %d\n", chunk, p2, sd, idle_mode, cap);
    CHECK(chunk == 7, "warm statics: SMASH_PROTECT_CHUNK_PAGES in effect %zu, want 7 (set before init)", chunk);
    CHECK(!p2, "warm statics: SMASH_P2_CHUNK=0 set before init is not in effect");
    CHECK(!sd, "warm statics: SMASH_SOFTDIRTY=0 set before init is not in effect");
    CHECK(idle_mode == -1, "warm statics: SMASH_IDLE_READ_TRACK mode %d, want -1 (0 set before init)", idle_mode);
    CHECK(!cap, "warm statics: SMASH_CPU_PRESSURE_CAP=0 set before init is not in effect");
}

static void testReleaseCompressedPages() {
    VmRegion vm;
    vm.init(64 * kPageSize);

    PageStateTable states;
    states.init(vm.totalPages());

    PageLockTable locks;
    locks.init(vm.totalPages());

    CompressStore store;
    store.init();

    CompressEngine engine;
    engine.init();

    CompressorThread compressor;
    compressor.init(&vm, &states, &locks, &store, &engine);

    // Allocate, compress, then release
    void* page = vm.allocatePages(1);
    CHECK(page != nullptr, "page alloc failed");

    size_t page_idx = vm.pageIndex(reinterpret_cast<uintptr_t>(page));
    states.set(page_idx, PageState::ACTIVE);
    memset(page, 0x42, kPageSize);

    // Compress it (3 ticks: monitoring + deep monitoring + compress)
    compressor.compressTick();
    compressor.compressTick();
    compressor.compressTick();
    CHECK(states.get(page_idx) == PageState::COMPRESSED || states.get(page_idx) == PageState::COMPRESSED_SHADOW,
          "expected COMPRESSED");

    // Release the compressed page (simulates span deallocation)
    compressor.releaseCompressedPages(page_idx, 1);
    CHECK(states.get(page_idx) == PageState::EMPTY,
          "after release: expected EMPTY, got %d",
          static_cast<int>(states.get(page_idx)));
}

// Resident memory that is not a file's: statm's resident less its shared
// pages. The tables these checks are about are anonymous memory, and the
// whole figure also grows when code runs for the first time: the kernel maps
// the 64 KiB of the executable around a page of text it faults in, and a
// relink that put the recompute on a page of its own read as 68 KiB against
// a cap of 64 (the UBSan build, 2026-12-16; 4 KiB of it anonymous).
static long residentKb() {
    long pages = 0, rss = 0, shared = 0;
    FILE* f = fopen("/proc/self/statm", "r");
    if (!f) return -1;
    if (fscanf(f, "%ld %ld %ld", &pages, &rss, &shared) != 3) rss = -1;
    fclose(f);
    return rss < 0 ? -1 : (rss - shared) * (sysconf(_SC_PAGESIZE) / 1024);
}

// A worker's bucket stats cost nothing until a bucket is used.
//
// They are most of a megabyte per worker (kNumArenas x kTotalBucketsPerArena
// buckets), and the workers of the whole pool and of every NUMA node group
// are made at start(). As a member array each table was value-initialized and
// then overwritten with a copy of worker 0's (no bucket compared equal to
// zero, because one field started at 255): 16 workers on a 4-node, 8-CPU host
// wrote 30 MB and took 2700 page faults in every process, 8.6 MiB of RSS
// before the first allocation. The tables are zero mappings now, which only
// works while zero bytes are a bucket's initial state.
//
// Returns false where the process's RSS cannot be read (no /proc/self/statm):
// the checks that do not need it have run, the two that do have not.
static bool testLazyBucketStats() {
    using Stats = std::remove_reference_t<
        decltype(std::declval<CompressorThread&>().bucketStatsForTest(0, 0, 0))>;

    // 1. A default-constructed bucket is all zero bytes. Built twice, over
    // 0x00 and over 0xFF: a byte that differs between the two is padding the
    // compiler left alone, and is not compared.
    {
        alignas(Stats) static unsigned char lo[sizeof(Stats)], hi[sizeof(Stats)];
        memset(lo, 0x00, sizeof(lo));
        memset(hi, 0xFF, sizeof(hi));
        new (lo) Stats();
        new (hi) Stats();
        size_t nonzero = 0, first = 0;
        for (size_t i = 0; i < sizeof(Stats); ++i) {
            if (lo[i] != hi[i]) continue;
            if (lo[i] != 0 && !nonzero++) first = i;
        }
        CHECK(nonzero == 0,
              "lazy stats: a default bucket has %zu non-zero bytes (first at offset %zu of %zu). A worker's "
              "buckets are zero pages that are never constructed, so every field must start at 0",
              nonzero, first, sizeof(Stats));
    }

    VmRegion vm;
    vm.init(64 * kPageSize);
    PageStateTable states;
    states.init(vm.totalPages());
    PageLockTable locks;
    locks.init(vm.totalPages());
    CompressStore store;
    store.init();
    CompressEngine engine;
    engine.init();
    CompressorThread compressor;
    compressor.init(&vm, &states, &locks, &store, &engine);

    // 2. Making the rest of the pool leaves the tables untouched.
    const size_t table_kb = static_cast<size_t>(kNumArenas) * kTotalBucketsPerArena * sizeof(Stats) / 1024;
    const int made = kMaxCompressorWorkers - kCompressorWorkers;
    const long before = residentKb();
    const bool rss_known = before > 0;
    for (int w = kCompressorWorkers; w < kMaxCompressorWorkers; ++w)
        (void)&compressor.bucketStatsForTest(w, 0, 0);
    const long grew = residentKb() - before;
    fprintf(stderr, "lazy stats: %d workers made, each with a %zu KiB table: RSS grew by %ld KiB\n",
            made, table_kb, grew);
    CHECK(!rss_known || grew < static_cast<long>(made * table_kb / 8),
          "lazy stats: making %d workers grew RSS by %ld KiB, %zu KiB of tables among them: "
          "the tables must stay untouched until a bucket is used", made, grew, made * table_kb);

    // 3. And every bucket of a worker made that way reads as the initial state.
    const auto& b = compressor.bucketStatsForTest(kMaxCompressorWorkers - 1, kNumArenas - 1, kTotalBucketsPerArena - 1);
    CHECK(b.count == 0 && b.sum == 0 && b.bestTier() == 255 && b.persist_hint == 0 &&
          b.compress_count.load() == 0,
          "lazy stats: an untouched bucket reads count %u sum %u best tier %u hint %u compressions %u; "
          "want 0, 0, 255 (unknown), 0, 0", b.count, b.sum, b.bestTier(), b.persist_hint,
          b.compress_count.load());

    // 4. The coordinator's periodic recompute looks at every bucket of every
    // worker. It must write into no worker's table, and into its own tables
    // only for a bucket with samples: one bucket here has enough to leave
    // exploration, and its decision is in the one table all workers read.
    compressor.bucketStatsForTest(0, 1, 2).count = 8;
    const long before_recompute = residentKb();
    compressor.recomputeEfficiencyForTest();
    const long recompute_grew = residentKb() - before_recompute;
    fprintf(stderr, "lazy stats: a recompute over %d workers' tables grew RSS by %ld KiB\n",
            kMaxCompressorWorkers, recompute_grew);
    // Half a page per worker: a store into each worker's table, as it was
    // until the decision moved to one shared table, is a page for each
    // (128 KiB here), and an entry for every bucket in the recompute's own
    // table is 240 KiB. Measured: 8 KiB or less.
    const long recompute_cap_kb = kMaxCompressorWorkers * 2;
    CHECK(!rss_known || recompute_grew < recompute_cap_kb,
          "lazy stats: the periodic recompute grew RSS by %ld KiB (cap %ld; the workers' tables are %zu KiB): "
          "it must write nothing for a bucket without samples and nothing into a worker's table",
          recompute_grew, recompute_cap_kb, kMaxCompressorWorkers * table_kb);
    const unsigned sampled = compressor.budgetHintForTest(1, 2);
    const unsigned other = compressor.budgetHintForTest(1, 3);
    CHECK(sampled == Stats::kBudgetCompress && other == Stats::kBudgetExplore,
          "lazy stats: after the recompute the sampled bucket's decision is %u (want %u) and its "
          "neighbour's is %u (want %u)",
          sampled, static_cast<unsigned>(Stats::kBudgetCompress), other,
          static_cast<unsigned>(Stats::kBudgetExplore));
    // A bucket that has lost its samples goes back to exploring.
    compressor.bucketStatsForTest(0, 1, 2).count = 0;
    compressor.recomputeEfficiencyForTest();
    CHECK(compressor.budgetHintForTest(1, 2) == Stats::kBudgetExplore,
          "lazy stats: a bucket with no samples left keeps the decision %u (want %u, explore)",
          static_cast<unsigned>(compressor.budgetHintForTest(1, 2)), static_cast<unsigned>(Stats::kBudgetExplore));
    return rss_known;
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "lazystats") == 0) {
        const bool rss_known = testLazyBucketStats();
        if (failures) {
            fprintf(stderr, "compression: %d failures\n", failures);
            return 1;
        }
        if (!rss_known) {
            fprintf(stderr, "compression: SKIP: this host gives no /proc/self/statm, so whether the tables "
                            "stay untouched was not measured (the checks that need no RSS passed)\n");
            return 77;
        }
        fprintf(stderr, "compression: all tests passed\n");
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "bucketstats") == 0) {
        testInteriorBucketStats();
        fprintf(stderr, failures ? "compression: %d failures\n" : "compression: all tests passed\n", failures);
        return failures ? 1 : 0;
    }
    if (argc > 1 && strcmp(argv[1], "warmstatics") == 0) {
        testWarmStatics();
        fprintf(stderr, failures ? "compression: %d failures\n" : "compression: all tests passed\n", failures);
        return failures ? 1 : 0;
    }
    if (argc > 1 && strcmp(argv[1], "seedstats") == 0) {
        testSeedBucketStats();
        fprintf(stderr, failures ? "compression: %d failures\n" : "compression: all tests passed\n", failures);
        return failures ? 1 : 0;
    }
    if (argc > 1 && strcmp(argv[1], "reclaimrange") == 0) {
        testReclaimRange();
        fprintf(stderr, failures ? "compression: %d failures\n" : "compression: all tests passed\n", failures);
        return failures ? 1 : 0;
    }
    if (argc > 1 && strcmp(argv[1], "waitpins_gap") == 0) {
        testWaitPinsSnapshotGap();
        fprintf(stderr, failures ? "compression: %d failures\n" : "compression: all tests passed\n", failures);
        return failures ? 1 : 0;
    }
    if (argc > 1 && strcmp(argv[1], "allocholds") == 0) {
        testAllocHolds();
        fprintf(stderr, failures ? "compression: %d failures\n" : "compression: all tests passed\n", failures);
        return failures ? 1 : 0;
    }
    if (argc > 1 && strcmp(argv[1], "waitpins") == 0) {
        testWaitPins();
        fprintf(stderr, failures ? "compression: %d failures\n" : "compression: all tests passed\n", failures);
        return failures ? 1 : 0;
    }
    if (argc > 1 && strcmp(argv[1], "coldmax") == 0) {
        testColdTicksMax();
        fprintf(stderr, failures ? "compression: %d failures\n" : "compression: all tests passed\n", failures);
        return failures ? 1 : 0;
    }
    if (argc > 1 && strcmp(argv[1], "recompress") == 0) {
        testRecompressBackoff();
        fprintf(stderr, failures ? "compression: %d failures\n" : "compression: all tests passed\n", failures);
        return failures ? 1 : 0;
    }
    testCompressEngine();
    testCompressStore();
    testCompressorRoundtrip();
    testIncompressibleData();
    testAccessTracking();
    unsetenv("SMASH_REARM_BACKOFF_MAX");
    testRearmBackoff();
    testRestoreGranule();
    testNominalTicks();
    testWatchGroup();
    testRecompressBackoff();
    testAllocReopen();
    testColdTimeoutParse();
    testReleaseCompressedPages();

    if (failures == 0) {
        fprintf(stderr, "compression: all tests passed\n");
        return 0;
    } else {
        fprintf(stderr, "compression: %d failures\n", failures);
        return 1;
    }
}
