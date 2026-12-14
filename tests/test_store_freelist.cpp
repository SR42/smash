// CompressStore free lists under recompression churn.
//
// Regression: a region's free slots were one first-fit list. Under churn
// (Unbound: every heap page compressed ~3 times in a 150 s Zipf phase) a
// region accumulated tens of thousands of small free slots, and each store()
// that missed walked all of them: 45% of the process's CPU in
// CompressStore::store, with fault-path releases waiting on the shard lock.
//
// 1. Bounded work: 30000 free 48-byte slots, then 2000 stores of 1 KiB. The
//    store must visit O(1) free-list nodes per allocation (first fit: 30000
//    each, 60M in all).
// 2. Integrity: random store / release / trim with per-blob patterns; every
//    live blob must read back intact (no two live slots overlap), and slots
//    freed by small blobs must be reused (the store does not grow without
//    bound under steady churn).
#include "compress/compress_store.h"
#include "smash/config.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

using namespace smash;

static int failures = 0;
#define CHECK(cond, msg, ...) do { \
    if (!(cond)) { fprintf(stderr, "FAIL: " msg "\n", ##__VA_ARGS__); ++failures; } \
} while (0)

namespace {
struct Blob { void* p; size_t size; size_t alloc; size_t page; uint8_t tag; };

void fill(unsigned char* b, size_t n, uint8_t tag) {
    for (size_t i = 0; i < n; ++i) b[i] = static_cast<uint8_t>(tag + i * 31);
}
bool intact(const Blob& x) {
    const auto* b = static_cast<const unsigned char*>(x.p);
    for (size_t i = 0; i < x.size; ++i)
        if (b[i] != static_cast<uint8_t>(x.tag + i * 31)) return false;
    return true;
}
}  // namespace

static void boundedWork() {
    static CompressStore store;
    store.init();
    unsigned char buf[4096];
    std::vector<Blob> small;
    // Shard 0 only (page_idx % kCompressStoreShards == 0).
    for (int i = 0; i < 60000; ++i) {
        Blob x{nullptr, 48, 0, static_cast<size_t>(i) * kCompressStoreShards, static_cast<uint8_t>(i)};
        fill(buf, x.size, x.tag);
        x.p = store.store(buf, x.size, &x.alloc, x.page);
        CHECK(x.p, "store %d failed", i);
        small.push_back(x);
    }
    for (size_t i = 0; i < small.size(); i += 2) store.release(small[i].p, small[i].alloc, small[i].page);
    const uint64_t before = store.freeProbes();
    std::vector<Blob> big;
    for (int i = 0; i < 2000; ++i) {
        Blob x{nullptr, 1024, 0, static_cast<size_t>(i) * kCompressStoreShards, static_cast<uint8_t>(i * 7)};
        fill(buf, x.size, x.tag);
        x.p = store.store(buf, x.size, &x.alloc, x.page);
        CHECK(x.p, "big store %d failed", i);
        big.push_back(x);
    }
    const uint64_t probes = store.freeProbes() - before;
    printf("bounded: %llu free-list probes for %zu stores with 30000 free 48 B slots\n",
           static_cast<unsigned long long>(probes), big.size());
    CHECK(probes <= 2 * big.size(), "free-list probes %llu > %zu: allocation walks the free slots",
          static_cast<unsigned long long>(probes), 2 * big.size());
    for (size_t i = 1; i < small.size(); i += 2) CHECK(intact(small[i]), "small blob %zu corrupted", i);
    for (size_t i = 0; i < big.size(); ++i) CHECK(intact(big[i]), "big blob %zu corrupted", i);
}

static void integrity() {
    static CompressStore store;
    store.init();
    std::mt19937_64 rng(12345);
    unsigned char buf[4096];
    std::vector<Blob> live;
    size_t peak_live_bytes = 0, live_bytes = 0;
    for (int op = 0; op < 400000; ++op) {
        const bool add = live.size() < 2000 || (rng() % 100) < 50;
        if (add) {
            // Compressed-page-like sizes: mostly small, some up to 3 KiB.
            size_t size = (rng() % 4 == 0) ? 16 + rng() % 3056 : 16 + rng() % 600;
            Blob x{nullptr, size, 0, static_cast<size_t>(rng() % 100000), static_cast<uint8_t>(rng())};
            fill(buf, size, x.tag);
            x.p = store.store(buf, size, &x.alloc, x.page);
            CHECK(x.p, "store failed at op %d", op);
            if (!x.p) return;
            CHECK(x.alloc >= size && x.alloc % 16 == 0, "alloc_size %zu for %zu", x.alloc, size);
            live.push_back(x);
            live_bytes += x.alloc;
            if (live_bytes > peak_live_bytes) peak_live_bytes = live_bytes;
        } else {
            size_t k = rng() % live.size();
            CHECK(intact(live[k]), "blob corrupted before release at op %d", op);
            store.release(live[k].p, live[k].alloc, live[k].page);
            live_bytes -= live[k].alloc;
            live[k] = live.back();
            live.pop_back();
        }
        if (op % 20000 == 0) store.trim();
    }
    size_t bad = 0;
    for (const Blob& x : live) if (!intact(x)) ++bad;
    CHECK(bad == 0, "%zu of %zu live blobs corrupted", bad, live.size());
    // Steady churn around ~2000 live blobs must be served from freed slots:
    // the store's regions stay a small multiple of the peak live bytes.
    const auto res = store.resident();
    printf("integrity: %zu live blobs, peak live %zu KiB, store data resident %zu KiB, %zu regions\n",
           live.size(), peak_live_bytes / 1024, res.data / 1024, res.regions);
    CHECK(res.data <= 4 * peak_live_bytes + kCompressStoreShards * 64 * 1024,
          "store data resident %zu B for peak live %zu B: freed slots not reused", res.data, peak_live_bytes);
}

int main() {
    boundedWork();
    integrity();
    if (failures) { fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    printf("PASS\n");
    return 0;
}
