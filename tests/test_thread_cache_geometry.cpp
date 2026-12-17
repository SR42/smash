// test_thread_cache_geometry.cpp - where a thread cache keeps a stack, and how
// much the stack takes, do not depend on the arena count.
//
// A thread cache is a header, the counts and one stack of pointers per
// (arena, size class). The arena count is known at startup only, and the cache
// used to be laid out by it: the count area was as long as the lanes in use
// needed, the stacks followed it, and a stack was as long as the depth in use.
// So the lean malloc and free loaded the stacks' base, the depth's shift and
// the lane mask from the header on every call, besides the depth: malloc(64) +
// free 7.3 ns where upstream, whose 16 x 16 layout is the compiler's, took
// 6.4, and linux-scalability 830 M ops/s against 1090.
//
// Now the stacks start at one offset (the count area is as long as the most
// lanes a build allows need) and every stack has room for 16 pointers, at
// every arena count: 5.9 ns and 1240 M ops/s.
//
// And every stack takes 16. The depth was a budget of 256 pointers a class
// split between the lanes: 8 at 32 arenas, 4 at 64 and 128, so a host above
// 16 CPUs had the shallow cache, which was the slowest shape measured there
// and, with threads, the one that compressed least (a refill of 4 slots is
// half a page of 512-byte objects, and an arena holds several threads' call
// sites: agents/performance.md, "What the depth and the lanes do to
// compression at 64 arenas"). The arena count decides how many lanes there
// are, nothing else.
//
// The test builds a cache in a buffer of its own for the arena count the
// environment gives (SMASH_NUM_ARENAS, set by the ctest, with the lanes and
// the depth to expect as arguments) and holds, for every stack of every lane:
//
//   - the k-th pointer pushed is at buffer + 64 + lanes_max * 64 * 2
//     + ((arena * 64 + class) * 16 + k) * 8, and the stack's count at
//     buffer + 64 + (arena * 64 + class) * 2;
//   - a stack takes `depth` pointers, 16 at 4, 16, 32, 64 and 128 arenas
//     alike, and refuses the next; in a build with a shallower stack
//     (SMASH_CACHE_DEPTH_SHIFT) the slots past the depth are never written;
//   - the pointers come back last in, first out, and then nothing;
//   - nothing is written past the allocation layout() asks for.
//
// It checks where things are, not how fast: nothing in the suite times the
// fast path.

#include "core/thread_cache.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

using namespace smash;

namespace {

int g_fail = 0;

#define CHECK(cond, ...)                                 \
    do {                                                 \
        if (!(cond)) {                                   \
            if (g_fail < 20) {                           \
                std::fprintf(stderr, "FAIL: ");          \
                std::fprintf(stderr, __VA_ARGS__);       \
                std::fprintf(stderr, "\n");              \
            }                                            \
            ++g_fail;                                    \
        }                                                \
    } while (0)

constexpr unsigned char kFill = 0xA5;
constexpr size_t kTail = 4096;
constexpr size_t kStackSlots = 16;   // a stack's room, whatever the depth in use
constexpr size_t kLaneStacks = 64;   // stacks in a lane

void* token(uint32_t arena, uint32_t sc, uint32_t k) {
    return reinterpret_cast<void*>((static_cast<uintptr_t>(arena + 1) << 24) | (static_cast<uintptr_t>(sc + 1) << 8) |
                                   (static_cast<uintptr_t>(k + 1) << 4));
}

bool untouched(const unsigned char* p, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (p[i] != kFill) return false;
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <lanes> <depth>   (with SMASH_NUM_ARENAS set)\n", argv[0]);
        return 2;
    }
    const uint32_t want_lanes = static_cast<uint32_t>(std::atoi(argv[1]));
    const uint32_t want_depth = static_cast<uint32_t>(std::atoi(argv[2]));

    const ThreadCache::Layout l = ThreadCache::layout();
    const uint32_t depth = 1u << l.depth_shift;
    CHECK(l.lanes == want_lanes, "%u lanes, expected %u", l.lanes, want_lanes);
    CHECK(depth == want_depth, "depth %u, expected %u", depth, want_depth);

    // The same at every arena count: the header's line, then counts for the
    // most lanes the build allows.
    const size_t counts_at = 64;
    const size_t stacks_at = 64 + static_cast<size_t>(kTotalArenas) * kLaneStacks * sizeof(uint16_t);
    CHECK(l.ptrs_offset == stacks_at, "the stacks start at %zu, expected %zu whatever the arena count", l.ptrs_offset,
          stacks_at);
    const size_t want_bytes = stacks_at + static_cast<size_t>(l.lanes) * kLaneStacks * kStackSlots * sizeof(void*);
    CHECK(l.bytes == want_bytes, "the cache is %zu bytes, expected %zu", l.bytes, want_bytes);
    if (g_fail) {
        std::fprintf(stderr, "test_thread_cache_geometry: %d failure(s) in the layout\n", g_fail);
        return 1;
    }

    auto* buf = static_cast<unsigned char*>(std::aligned_alloc(64, (l.bytes + kTail + 63) & ~size_t{63}));
    if (!buf) return 2;
    std::memset(buf, kFill, l.bytes + kTail);
    ThreadCache* tc = new (buf) ThreadCache(l);
    CHECK(tc->lanes() == want_lanes && tc->laneDepth() == want_depth, "the cache says %u lanes of depth %u", tc->lanes(),
          tc->laneDepth());

    for (uint32_t arena = 0; arena < l.lanes; ++arena) {
        for (uint32_t sc = 0; sc < static_cast<uint32_t>(kNumClasses); ++sc) {
            const size_t stack_no = static_cast<size_t>(arena) * kLaneStacks + sc;
            void** stack = reinterpret_cast<void**>(buf + stacks_at + stack_no * kStackSlots * sizeof(void*));
            const auto* count = reinterpret_cast<const uint16_t*>(buf + counts_at + stack_no * sizeof(uint16_t));
            CHECK(*count == 0, "arena %u class %u: count %u before anything was pushed", arena, sc, *count);
            CHECK(tc->allocate(static_cast<uint8_t>(sc), static_cast<uint8_t>(arena)) == nullptr,
                  "arena %u class %u: an empty stack handed out a pointer", arena, sc);
            for (uint32_t k = 0; k < depth; ++k) {
                void* p = token(arena, sc, k);
                // Both pushes: the lean free's and the one with the double-free scan.
                const bool ok = (k & 1) ? tc->deallocateLean(static_cast<uint8_t>(sc), static_cast<uint8_t>(arena), p)
                                        : tc->deallocate(static_cast<uint8_t>(sc), static_cast<uint8_t>(arena), p);
                CHECK(ok, "arena %u class %u: push %u of %u refused", arena, sc, k + 1, depth);
                CHECK(stack[k] == p, "arena %u class %u: pointer %u is not at its stack's slot %u (found %p there)", arena, sc,
                      k, k, stack[k]);
            }
            CHECK(*count == depth, "arena %u class %u: count %u after %u pushes", arena, sc, *count, depth);
            CHECK(tc->isFull(static_cast<uint8_t>(sc), static_cast<uint8_t>(arena)), "arena %u class %u: not full at depth",
                  arena, sc);
            CHECK(!tc->deallocateLean(static_cast<uint8_t>(sc), static_cast<uint8_t>(arena), token(arena, sc, 15)) &&
                      !tc->deallocate(static_cast<uint8_t>(sc), static_cast<uint8_t>(arena), token(arena, sc, 15)),
                  "arena %u class %u: a full stack took another pointer", arena, sc);
            CHECK(untouched(reinterpret_cast<const unsigned char*>(stack + depth), (kStackSlots - depth) * sizeof(void*)),
                  "arena %u class %u: a slot past the depth (%u) was written", arena, sc, depth);
        }
        // The stacks of the classes that do not exist stay as they were.
        void** unused = reinterpret_cast<void**>(
            buf + stacks_at + (static_cast<size_t>(arena) * kLaneStacks + kNumClasses) * kStackSlots * sizeof(void*));
        CHECK(untouched(reinterpret_cast<const unsigned char*>(unused),
                        (kLaneStacks - kNumClasses) * kStackSlots * sizeof(void*)),
              "arena %u: a stack of a class that does not exist was written", arena);
    }
    CHECK(untouched(buf + l.bytes, kTail), "something was written past the cache's %zu bytes", l.bytes);
    // Counts of lanes that do not exist are not the constructor's to clear.
    if (l.lanes < static_cast<uint32_t>(kTotalArenas))
        CHECK(untouched(buf + counts_at + static_cast<size_t>(l.lanes) * kLaneStacks * sizeof(uint16_t),
                        (static_cast<size_t>(kTotalArenas) - l.lanes) * kLaneStacks * sizeof(uint16_t)),
              "counts of lanes past the %u in use were written", l.lanes);

    for (uint32_t arena = 0; arena < l.lanes; ++arena)
        for (uint32_t sc = 0; sc < static_cast<uint32_t>(kNumClasses); ++sc) {
            for (uint32_t k = depth; k-- > 0;) {
                void* p = tc->allocate(static_cast<uint8_t>(sc), static_cast<uint8_t>(arena));
                CHECK(p == token(arena, sc, k), "arena %u class %u: pop gave %p, expected pointer %u", arena, sc, p, k);
            }
            CHECK(tc->allocate(static_cast<uint8_t>(sc), static_cast<uint8_t>(arena)) == nullptr &&
                      tc->isEmpty(static_cast<uint8_t>(sc), static_cast<uint8_t>(arena)),
                  "arena %u class %u: not empty after %u pops", arena, sc, depth);
        }

    if (g_fail) {
        std::fprintf(stderr, "test_thread_cache_geometry: %d failure(s) at %u lanes, depth %u\n", g_fail, l.lanes, depth);
        return 1;
    }
    std::printf("test_thread_cache_geometry: %u lanes of depth %u, stacks at %zu, %zu bytes: ok\n", l.lanes, depth,
                l.ptrs_offset, l.bytes);
    std::free(buf);
    return 0;
}
