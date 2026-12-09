// compress_store_test.cpp - how the compressed-blob store reuses and returns
// its 16 MiB regions (src/compress/compress_store.h).
//
// Added for a 128-core arm64 application whose store held 15.7 GiB for 1.6
// GiB of live blobs after hours of compress/decompress churn: a freed blob
// left a hole only a blob of the same size or smaller could reuse, and a
// region went back to the OS only once every blob in it was gone. Then the
// free list those holes sat on was dropped: every store searched it first-fit
// under the shard lock (~500 slots, 14 us a store, the fault path's release
// waiting up to 18 ms behind it).
//
// Checks, all in shard 0 (page index 0) unless said otherwise:
//   - a freed blob's bytes are never handed out again: stores only bump;
//   - a region emptied by releases is refilled by bump, not handed one blob
//     and abandoned for a new region;
//   - markDraining(50) marks a full region under half live, never the region
//     the shard bumps into, and no new blob lands in a draining region;
//   - moving a draining region's blobs out (storeMoved a copy, release the
//     old) empties it: it is reset, decommitted, no longer draining;
//   - moved blobs and new blobs never share a region;
//   - markDraining(0) marks nothing;
//   - stores and releases from several threads at once (release takes the
//     lock only when a region empties) keep every live blob intact and
//     leave nothing held once all are released;
//   - trim() returns the pages no live blob has a byte on (from upstream
//     #100): with one blob in 16 kept, most of a full region leaves RSS and
//     the count of held bytes, the kept blobs stay intact, a second trim
//     finds nothing, and the region still resets and refills afterwards.
#include "compress/compress_store.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include <sys/mman.h>
#include <unistd.h>

using namespace smash;

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}

constexpr size_t kRegion = 16u << 20;
constexpr size_t kBlob = 4000;           // 16-aligned: 4000 bytes per slot
uintptr_t regionOf(const void* p) { return reinterpret_cast<uintptr_t>(p) & ~(kRegion - 1); }

struct Blob { void* p; size_t alloc; unsigned char tag; };

Blob put(CompressStore& s, unsigned char tag) {
    unsigned char buf[kBlob];
    std::memset(buf, tag, sizeof(buf));
    Blob b{nullptr, 0, tag};
    b.p = s.store(buf, sizeof(buf), &b.alloc, 0);
    return b;
}

bool intact(const Blob& b) {
    const auto* c = static_cast<const unsigned char*>(b.p);
    for (size_t i = 0; i < kBlob; ++i)
        if (c[i] != b.tag) return false;
    return true;
}

size_t regions(const CompressStore& s, size_t* held = nullptr) {
    size_t live = 0, h = 0, n = 0;
    s.usage(&live, &h, &n);
    if (held) *held = h;
    return n;
}

// Stores blobs until one lands outside region `r`; returns those inside it.
std::vector<Blob> fillRegion(CompressStore& s, uintptr_t r, Blob* spill, unsigned char tag) {
    std::vector<Blob> in;
    for (;;) {
        Blob b = put(s, tag);
        if (!b.p) { check(false, "store failed"); return in; }
        if (regionOf(b.p) != r) { *spill = b; return in; }
        in.push_back(b);
    }
}

void testNoHoleReuse() {
    CompressStore s;
    s.init();
    std::vector<Blob> a;
    for (int i = 0; i < 64; ++i) a.push_back(put(s, static_cast<unsigned char>(i + 1)));
    uintptr_t top = 0;
    for (const Blob& b : a) top = std::max(top, reinterpret_cast<uintptr_t>(b.p));
    for (size_t i = 0; i < a.size(); i += 2) s.release(a[i].p, a[i].alloc, 0);
    size_t reused = 0;
    for (int i = 0; i < 32; ++i) {
        Blob b = put(s, 99);
        reused += reinterpret_cast<uintptr_t>(b.p) <= top;
        check(b.alloc == kBlob, "a blob's allocation is its own aligned size");
    }
    char what[96];
    std::snprintf(what, sizeof(what), "stores only bump (%zu of 32 reused a freed blob's bytes)", reused);
    check(reused == 0, what);
    bool ok = true;
    for (size_t i = 1; i < a.size(); i += 2) ok = ok && intact(a[i]);
    check(ok, "blobs kept beside released ones intact");
}

void testSurvivorRegion() {
    CompressStore s;
    s.init();
    // Two regions' worth of each, interleaved: moved and new blobs never
    // share a region, whichever of them fills first.
    std::vector<uintptr_t> fresh, moved;
    unsigned char buf[kBlob];
    std::memset(buf, 7, sizeof(buf));
    for (size_t i = 0; i < 2 * kRegion / kBlob; ++i) {
        // Moved first: the survivor slot is picked while the bump region is
        // still empty, and must not take it.
        size_t alloc = 0;
        moved.push_back(regionOf(s.storeMoved(buf, kBlob, &alloc, 0)));
        fresh.push_back(regionOf(s.store(buf, kBlob, &alloc, 0)));
    }
    size_t shared = 0;
    for (uintptr_t m : moved)
        for (uintptr_t f : fresh)
            if (m == f) { ++shared; break; }
    char what[96];
    std::snprintf(what, sizeof(what), "moved and new blobs never share a region (%zu moved blobs did)", shared);
    check(shared == 0, what);
}

void testThreads() {
    CompressStore s;
    s.init();
    constexpr int kThreads = 4;
    std::vector<std::thread> t;
    int bad[kThreads] = {};
    // trim() runs throughout, as the compressor's tick does: it must never
    // return a page a live blob is on, whatever resets and refills the
    // region meanwhile.
    std::atomic<bool> done{false};
    size_t trimmed = 0;
    std::thread trimmer([&s, &done, &trimmed] {
        while (!done.load(std::memory_order_relaxed)) trimmed += s.trim();
    });
    for (int w = 0; w < kThreads; ++w) {
        t.emplace_back([&s, &bad, w] {
            // Every thread stores into and releases from the same shard, so
            // releases race the stores bumping into the region they empty.
            uint64_t x = 0x9E3779B97F4A7C15ull * static_cast<uint64_t>(w + 1);
            std::vector<Blob> live;
            unsigned char buf[256];
            // First half: at most two blobs live per thread, so the region
            // the shard bumps into keeps emptying while others store into it.
            for (int it = 0; it < 400000; ++it) {
                x ^= x << 13; x ^= x >> 7; x ^= x << 17;
                const size_t floor = it < 200000 ? 1 : 64;
                if (live.size() < floor || (live.size() < 2 * floor && (x & 1))) {
                    Blob b{nullptr, 0, static_cast<unsigned char>(x >> 8)};
                    std::memset(buf, b.tag, sizeof(buf));
                    b.p = (x & 2) ? s.storeMoved(buf, sizeof(buf), &b.alloc, 0)
                                  : s.store(buf, sizeof(buf), &b.alloc, 0);
                    live.push_back(b);
                } else {
                    const size_t k = (x >> 16) % live.size();
                    const auto* c = static_cast<const unsigned char*>(live[k].p);
                    for (size_t i = 0; i < sizeof(buf); ++i)
                        if (c[i] != live[k].tag) { ++bad[w]; break; }
                    s.release(live[k].p, live[k].alloc, 0);
                    live[k] = live.back();
                    live.pop_back();
                }
            }
            for (const Blob& b : live) s.release(b.p, b.alloc, 0);
        });
    }
    for (auto& th : t) th.join();
    done.store(true, std::memory_order_relaxed);
    trimmer.join();
    int total = 0;
    for (int b : bad) total += b;
    std::printf("threads: trim() returned %zu pages while 4 threads stored and released\n", trimmed);
    check(trimmed > 0, "concurrent trim found pages to return");
    char what[96];
    std::snprintf(what, sizeof(what), "concurrent stores and releases keep blobs intact (%d read back wrong)", total);
    check(total == 0, what);
    size_t live = 0, held = 0, n = 0;
    s.usage(&live, &held, &n);
    std::snprintf(what, sizeof(what), "all released: nothing live or held (live %zu, held %zu over %zu regions)",
                  live, held, n);
    // A reset region holds its header (under three pages, most of it the
    // per-page counts trim() reads); the two bump slots keep theirs too.
    check(live == 0 && held <= n * 3 * 4096, what);
}

void testReuseOfEmptiedRegion() {
    CompressStore s;
    s.init();
    // R0 is shard 0's first region: fill it, then the next blob opens R1.
    Blob first = put(s, 1);
    const uintptr_t r0 = regionOf(first.p);
    Blob spill{};
    std::vector<Blob> a = fillRegion(s, r0, &spill, 1);
    a.push_back(first);
    const uintptr_t r1 = regionOf(spill.p);
    // Empty R0 completely: it is reset and decommitted.
    for (const Blob& b : a) s.release(b.p, b.alloc, 0);
    size_t held_before = 0;
    regions(s, &held_before);
    // Fill R1, then keep storing one more region's worth: R0 must take it.
    Blob next{};
    std::vector<Blob> b1 = fillRegion(s, r1, &next, 2);
    size_t in_r0 = regionOf(next.p) == r0;
    for (size_t i = 0; i < kRegion / kBlob; ++i) {
        Blob b = put(s, 3);
        in_r0 += regionOf(b.p) == r0;
    }
    char what[128];
    std::snprintf(what, sizeof(what), "an emptied region is refilled by bump (%zu of %zu blobs landed in it)",
                  in_r0, kRegion / kBlob);
    check(in_r0 > kRegion / kBlob / 2, what);
}

void testDraining() {
    CompressStore s;
    s.init();
    Blob first = put(s, 1);
    const uintptr_t r0 = regionOf(first.p);
    Blob spill{};
    std::vector<Blob> a = fillRegion(s, r0, &spill, 1);
    a.insert(a.begin(), first);
    // The shard now bumps into R1. Keep one blob in four in R0.
    std::vector<Blob> kept;
    for (size_t i = 0; i < a.size(); ++i) {
        if (i % 4 == 0) kept.push_back(a[i]);
        else s.release(a[i].p, a[i].alloc, 0);
    }
    check(s.markDraining(0) == 0, "markDraining(0) marks nothing");
    check(!CompressStore::draining(kept[0].p), "nothing draining before markDraining(50)");
    const size_t n = s.markDraining(50);
    check(n == 1, "markDraining(50): exactly the 25%-live region drains (not the bump region, not the empty ones)");
    check(CompressStore::draining(kept[0].p), "the 25%-live region is draining");
    check(!CompressStore::draining(spill.p), "the region the shard bumps into is never draining");
    check(CompressStore::ownerOf(kept[0].p) == &s, "ownerOf: the store that mapped the region");
    // New blobs fill R1 and then a fresh region, never R0's holes.
    size_t in_r0 = 0;
    for (size_t i = 0; i < 2 * kRegion / kBlob; ++i) {
        Blob b = put(s, 4);
        in_r0 += regionOf(b.p) == r0;
    }
    check(in_r0 == 0, "no new blob lands in a draining region");
    // Move R0's blobs out the way the compressor does: copy, then release.
    size_t held_before = 0;
    regions(s, &held_before);
    std::vector<Blob> moved;
    for (const Blob& b : kept) {
        Blob m{nullptr, 0, b.tag};
        m.p = s.storeMoved(b.p, kBlob, &m.alloc, 0);
        check(m.p && regionOf(m.p) != r0, "a moved blob leaves the draining region");
        s.release(b.p, b.alloc, 0);
        moved.push_back(m);
    }
    size_t held_after = 0;
    regions(s, &held_after);
    check(!CompressStore::draining(reinterpret_cast<void*>(r0 + 4096)), "an emptied region is no longer draining");
    check(held_before - held_after >= kRegion / 2, "emptying the draining region gives its bytes back");
    bool ok = true;
    for (const Blob& m : moved) ok = ok && intact(m);
    check(ok, "moved blobs intact");
    check(s.markDraining(50) == 0, "nothing left to drain");
}

// Resident bytes of the 16 MiB region at `r` (Linux: mincore; elsewhere
// unknown, -1).
long residentBytes(uintptr_t r) {
#if defined(__linux__)
    const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    std::vector<unsigned char> vec(kRegion / ps);
    if (mincore(reinterpret_cast<void*>(r), kRegion, vec.data()) != 0) return -1;
    long n = 0;
    for (unsigned char v : vec) n += v & 1;
    return n * static_cast<long>(ps);
#else
    (void)r;
    return -1;
#endif
}

void testTrim() {
    CompressStore s;
    s.init();
    Blob first = put(s, 1);
    const uintptr_t r = regionOf(first.p);
    Blob spill{};
    std::vector<Blob> in = fillRegion(s, r, &spill, 2);
    in.insert(in.begin(), first);
    check(in.size() > 4000, "trim: a region takes over 4000 blobs of 4000 bytes");
    size_t held_full = 0;
    regions(s, &held_full);
    const long res_full = residentBytes(r);

    // Keep one blob in 16: runs of 15 freed blobs are 60000 bytes, 13 or 14
    // whole pages each.
    std::vector<Blob> kept;
    for (size_t i = 0; i < in.size(); ++i) {
        if (i % 16 == 0) kept.push_back(in[i]);
        else s.release(in[i].p, in[i].alloc);
    }
    size_t held_before = 0;
    regions(s, &held_before);
    check(held_before == held_full, "trim: releasing blobs alone gives nothing back");

    const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const size_t pages = s.trim();
    size_t held_after = 0;
    regions(s, &held_after);
    const long res_after = residentBytes(r);
    std::printf("trim: %zu blobs, %zu kept; trim returned %zu pages; held %zu -> %zu KiB; "
                "resident %ld -> %ld KiB\n", in.size(), kept.size(), pages, held_full >> 10,
                held_after >> 10, res_full >> 10, res_after >> 10);
    // 15 of 16 blobs are gone; a run of 15 loses at most 2 partial pages.
    check(pages * ps > kRegion * 3 / 4, "trim: over three quarters of the region's pages are returned");
    check(held_full - held_after == pages * ps, "trim: the held bytes drop by exactly the pages returned");
    check(s.trimmedPages() == pages, "trim: trimmedPages() counts them");
    if (res_full >= 0)
        check(res_full - res_after >= static_cast<long>(pages * ps * 9 / 10),
              "trim: the region's resident memory drops by the pages returned");
    bool ok = true;
    for (const Blob& b : kept) ok = ok && intact(b);
    check(ok, "trim: every kept blob is intact");
    check(intact(spill), "trim: the blob in the next region is intact");
    check(s.trim() == 0, "trim: a second trim finds nothing");

    // A blob stored now goes to the bump region, never onto a returned page.
    Blob later = put(s, 9);
    check(regionOf(later.p) != r, "trim: a new blob does not land in the trimmed region");
    check(s.trim() == 0, "trim: a store alone gives trim nothing to do");

    // The region still empties, resets and refills.
    for (const Blob& b : kept) s.release(b.p, b.alloc);
    size_t held_reset = 0;
    regions(s, &held_reset);
    s.release(spill.p, spill.alloc);
    s.release(later.p, later.alloc);
    Blob again{};
    bool reused = false;
    std::vector<Blob> refill;
    for (int i = 0; i < 9000 && !reused; ++i) {
        again = put(s, static_cast<unsigned char>(20 + i % 200));
        refill.push_back(again);
        reused = regionOf(again.p) == r;
    }
    check(reused, "trim: the emptied region is bumped into again");
    ok = true;
    for (const Blob& b : refill) ok = ok && intact(b);
    check(ok, "trim: blobs stored after the reset are intact");
    // Second generation: the reset forgot which pages were returned, so the
    // refilled region trims like a new one.
    Blob spill2{};
    std::vector<Blob> in2 = fillRegion(s, r, &spill2, 7);
    refill.push_back(spill2);
    std::vector<Blob> kept2;
    for (size_t i = 0; i < in2.size(); ++i) {
        if (i % 16 == 0) kept2.push_back(in2[i]);
        else s.release(in2[i].p, in2[i].alloc);
    }
    const size_t pages2 = s.trim();
    check(in2.size() > 4000 && pages2 * ps > kRegion * 3 / 4,
          "trim: the refilled region gives back over three quarters of its pages again");
    ok = true;
    for (const Blob& b : kept2) ok = ok && intact(b);
    check(ok, "trim: the refilled region's kept blobs are intact");
    for (const Blob& b : kept2) s.release(b.p, b.alloc);
    for (const Blob& b : refill) s.release(b.p, b.alloc);
    size_t live = 0, held_end = 0, n = 0;
    s.usage(&live, &held_end, &n);
    check(live == 0, "trim: nothing is live at the end");

    // SMASH_STORE_TRIM=0 switches it off.
    setenv("SMASH_STORE_TRIM", "0", 1);
    CompressStore off;
    off.init();
    unsetenv("SMASH_STORE_TRIM");
    Blob a = put(off, 3), b = put(off, 4);
    std::vector<Blob> many;
    for (int i = 0; i < 64; ++i) many.push_back(put(off, 5));
    for (const Blob& m : many) off.release(m.p, m.alloc);
    check(off.trim() == 0, "trim: SMASH_STORE_TRIM=0 returns nothing");
    check(intact(a) && intact(b), "trim: blobs of the store with trim off are intact");
}

}  // namespace

int main() {
    testNoHoleReuse();
    testReuseOfEmptiedRegion();
    testDraining();
    testSurvivorRegion();
    testThreads();
    testTrim();
    if (failures) return 1;
    std::printf("compress_store_test: all checks passed\n");
    return 0;
}
