// arena_depth_test.cpp - the stack depth is part of a call site's arena
// routing, on every path (from upstream #100; smash_heap.h arenaMemoKey,
// arenaDepthBucket).
//
// The arena is hash(call site, stack-depth bucket, size class), the depth in
// 16 KiB units below the thread's stack base. The per-thread memo in front of
// the hash was keyed on (call site, size class) alone, so on each thread a
// call site kept the arena of the depth it first allocated at, and the depth
// never counted again.
//
// One call site allocates 256-byte objects at 16 stack depths 32 KiB apart,
// 40 at each (more than a thread-cache lane holds, so the lean entry's memo
// hit, the refill and the full path's miss all take part), then at the same
// 16 depths once more.
//   - every object allocated at one depth is in one arena, both times;
//   - the 16 depths use at least 2 arenas (1 with the memo keyed without the
//     depth, or with a hash that ignores it).
// Run preloaded, full mode, SMASH_CPU_ARENA=0.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>

namespace {

using arena_fn = int (*)(const void*);
constexpr int kDepths = 16, kPerDepth = 40;
constexpr size_t kStep = 32 << 10;
volatile uintptr_t g_sink;
arena_fn g_arena_for;
int g_arena[2][kDepths];
int g_mixed, g_foreign;

__attribute__((noinline)) void* site() {
    void* p = std::malloc(256);
    g_sink = reinterpret_cast<uintptr_t>(p) + 1;
    return p;
}

// Allocate at the current depth; the objects are kept (a freed one would come
// back from the thread cache whatever arena the next request names).
__attribute__((noinline)) void allocateHere(int pass, int depth) {
    int first = -2;
    for (int k = 0; k < kPerDepth; ++k) {
        const int a = g_arena_for(site());
        if (a < 0) { ++g_foreign; continue; }
        if (first == -2) first = a;
        else if (a != first) ++g_mixed;
    }
    g_arena[pass][depth] = first;
}

// `levels` frames of 32 KiB each, then the allocations.
__attribute__((noinline)) void descend(int levels, int pass, int depth) {
    volatile char pad[kStep];
    pad[0] = 1;
    pad[kStep - 1] = 1;
    if (levels > 0) descend(levels - 1, pass, depth);
    else allocateHere(pass, depth);
    g_sink = g_sink + pad[0] + pad[kStep - 1];   // no tail call
}

}  // namespace

int main() {
    g_arena_for = reinterpret_cast<arena_fn>(dlsym(RTLD_DEFAULT, "smash_arena_for"));
    if (!g_arena_for) {
        std::fprintf(stderr, "FAIL: smash_arena_for not found (not running under libsmash)\n");
        return 1;
    }
    for (int pass = 0; pass < 2; ++pass)
        for (int d = 0; d < kDepths; ++d) descend(d, pass, d);

    int failures = 0, distinct = 0;
    bool seen[256] = {};
    std::printf("arena at each depth (32 KiB apart):");
    for (int d = 0; d < kDepths; ++d) {
        const int a = g_arena[0][d];
        std::printf(" %d", a);
        if (a >= 0 && a < 256 && !seen[a]) { seen[a] = true; ++distinct; }
    }
    std::printf("\n%d arenas for %d depths; %d objects off their depth's arena, %d outside smash\n",
                distinct, kDepths, g_mixed, g_foreign);
    if (g_foreign > kDepths * kPerDepth / 4) {
        std::fprintf(stderr, "FAIL: %d objects are not smash's (wrong mode?)\n", g_foreign);
        ++failures;
    }
    if (g_mixed) {
        std::fprintf(stderr, "FAIL: %d objects allocated at one depth by one call site are in another arena "
                             "than the first\n", g_mixed);
        ++failures;
    }
    for (int d = 0; d < kDepths; ++d) {
        if (g_arena[0][d] != g_arena[1][d]) {
            std::fprintf(stderr, "FAIL: depth %d: arena %d the first time, %d the second\n", d, g_arena[0][d],
                         g_arena[1][d]);
            ++failures;
        }
    }
    if (distinct < 2) {
        std::fprintf(stderr, "FAIL: one call site at %d stack depths 32 KiB apart used one arena: the depth "
                             "does not reach the routing\n", kDepths);
        ++failures;
    }
    if (failures) return 1;
    std::printf("arena_depth: all tests passed\n");
    return 0;
}
