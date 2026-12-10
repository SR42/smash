// The first soft-dirty scan and the pages written before it.
//
// The tracker is chosen at the first tick that finds pages in the arena, and
// the soft-dirty probe clears the process's soft-dirty bits (it has to see a
// clear work). The scan that follows read every page written until then as
// unwritten, so its idle count started a tick ahead: a page written in the
// process's first second and never again was compressed a tick short of the
// cold timeout. The first read after the probe now takes a page that is in
// memory or in swap for written.
//
// Preloaded, large-only (nothing is in the arena before the block). A thread
// is started (the compressor starts with it), 8 MiB is allocated and written
// at once, and the test waits for the next tick. Then:
//   - the written pages have an idle count of 0 (they were 1);
//   - 8 MiB allocated at the same time and never written has an idle count
//     of 1: a page that is not in memory was not written.
// Exit 77 when a tick began while the block was being written (the scenario
// did not arise), or the tracker is not soft-dirty.
#include <dlfcn.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace {
constexpr size_t kBytes = 8u << 20;
using TickFn = int (*)(uint64_t*, uint64_t*, uint64_t*);
using PageInfoFn = int (*)(const void*, int*, int*, int*);
using TrackFn = const char* (*)();
}  // namespace

int main() {
    const auto tick_info = reinterpret_cast<TickFn>(dlsym(RTLD_DEFAULT, "smash_tick_cost_info"));
    const auto page_info = reinterpret_cast<PageInfoFn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    const auto tracker = reinterpret_cast<TrackFn>(dlsym(RTLD_DEFAULT, "smash_write_tracker"));
    if (!tick_info || !page_info || !tracker) {
        fprintf(stderr, "FAIL: libsmash is not preloaded (no smash_tick_cost_info)\n");
        return 1;
    }
    std::thread([] { free(malloc(64)); }).join();
    auto ticks = [&] {
        uint64_t t = 0;
        tick_info(nullptr, nullptr, &t);
        return t;
    };
    const uint64_t t0 = ticks();
    auto* written = static_cast<volatile uint8_t*>(malloc(kBytes));
    auto* untouched = static_cast<uint8_t*>(malloc(kBytes));
    if (!written || !untouched) { fprintf(stderr, "FAIL: malloc\n"); return 1; }
    for (size_t off = 0; off < kBytes; off += 4096) written[off] = static_cast<uint8_t>(off >> 12 | 1);
    if (ticks() != t0) {
        printf("SKIP: a tick began while the block was being written\n");
        return 77;
    }
    // The next tick, and time for it to finish.
    for (int i = 0; i < 300 && ticks() == t0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (ticks() == t0) { fprintf(stderr, "FAIL: no tick in 3 s\n"); return 1; }
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    if (strcmp(tracker(), "softdirty") != 0) {
        printf("SKIP: the write tracker is %s\n", tracker());
        return 77;
    }
    size_t pages = 0, w0 = 0, u1 = 0, unknown = 0;
    for (size_t off = 0; off < kBytes; off += 4096) {
        int st = 0, cold = -1, rc = 0;
        ++pages;
        if (page_info(const_cast<uint8_t*>(written) + off, &st, &cold, &rc) != 0) ++unknown;
        else if (cold == 0) ++w0;
        if (page_info(untouched + off, &st, &cold, &rc) != 0) ++unknown;
        else if (cold == 1) ++u1;
    }
    fprintf(stderr, "softdirty_first_scan_test: after the first scan, idle count 0 on %zu of %zu written pages, "
                    "1 on %zu of %zu pages never written\n", w0, pages, u1, pages);
    int bad = 0;
    if (unknown) { fprintf(stderr, "FAIL: %zu pages are not arena pages\n", unknown); ++bad; }
    if (w0 != pages) {
        fprintf(stderr, "FAIL: pages written before the first scan were read as unwritten by it\n");
        ++bad;
    }
    if (u1 != pages) {
        fprintf(stderr, "FAIL: pages never written were read as written by the first scan\n");
        ++bad;
    }
    if (!bad) fprintf(stderr, "softdirty_first_scan_test: PASS\n");
    return bad ? 1 : 0;
}
