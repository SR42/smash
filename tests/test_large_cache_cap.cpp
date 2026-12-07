// test_large_cache_cap.cpp — LargeBlockCache's byte cap scales with live large bytes (#177).
//
// A fixed 32 MiB cap starved programs that churn large blocks from many
// threads: nearly every free overflowed it, the block was decommitted, and the
// next malloc refaulted every page (16 threads freeing 1-4 MiB blocks: 56x
// slower than glibc; at 192 threads the decommit backlog peaked at 3.5x
// glibc's RSS). The cap is now max(32 MiB, live large bytes / N), N = 1 by
// default (SMASH_LARGE_CACHE_FRAC), and SMASH_LARGE_CACHE_MB still fixes it.
#include <cstdio>
#include <cstdlib>

#include "core/large_alloc.h"

using smash::LargeBlockCache;

static int fails = 0;
#define CHECK(c)                                                  \
    do {                                                          \
        if (!(c)) {                                               \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            ++fails;                                              \
        }                                                         \
    } while (0)

int main() {
    unsetenv("SMASH_LARGE_CACHE_MB");
    unsetenv("SMASH_LARGE_CACHE_FRAC");
    constexpr size_t MiB = size_t{1} << 20;
    static LargeBlockCache cache;  // large (bucket arrays): not on the stack

    // Nothing live: the floor.
    CHECK(cache.maxBytes() == LargeBlockCache::kMaxBytesDefault);
    const size_t block = LargeBlockCache::roundPages((2 * MiB) / smash::kPageSize);  // a 2 MiB block's pages
    CHECK(cache.canAccept(block));

    // 1 GiB live: the cap follows it (N = 1).
    cache.noteLive(1024 * MiB, true);
    CHECK(cache.maxBytes() == 1024 * MiB);
    // Fill past the old 32 MiB: every push is accepted until the per-bucket
    // depth (kDepth) or the byte cap.
    static smash::Span spans[LargeBlockCache::kDepth];
    int accepted = 0;
    for (int i = 0; i < LargeBlockCache::kDepth; ++i) accepted += cache.push(&spans[i], block, 1) ? 1 : 0;
    std::printf("cached %d x %zu MiB blocks (%zu MiB) with 1 GiB live\n", accepted,
                block * smash::kPageSize / MiB, cache.cachedBytes() / MiB);
    CHECK(accepted == LargeBlockCache::kDepth);
    CHECK(cache.cachedBytes() > LargeBlockCache::kMaxBytesDefault);

    // The program frees its live memory: the cap falls back to the floor, and
    // a new block no longer fits.
    cache.noteLive(1024 * MiB, false);
    CHECK(cache.maxBytes() == LargeBlockCache::kMaxBytesDefault);
    CHECK(!cache.canAccept(block));

    // Draining what was cached (as purgeIdle does after kIdleTicks).
    int drained = 0;
    cache.purgeIdle(1 + LargeBlockCache::kIdleTicks, [&](smash::Span*, size_t) { ++drained; });
    CHECK(drained == accepted);
    CHECK(cache.cachedBytes() == 0);

    if (fails) return 1;
    std::printf("PASS\n");
    return 0;
}
