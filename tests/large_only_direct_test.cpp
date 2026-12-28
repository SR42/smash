// large_only_direct_test.cpp - SMASH_LARGE_ONLY_DIRECT=1: in large-only mode
// the blocks that are the system allocator's go straight to it
// (g_large_only_direct, SmashFastRedirect::mallocFull and freeFull).
//
// What must not change by it is whose a block is. The argument is the largest
// size that may go the short way ("band": one page below the compressible
// sizes; 0: it must stay closed, see the registrations).
//
//   1. open or closed, and up to which size (smash_large_only_direct_max)
//   2. at every size around the edges a block is in the arena, or not, as
//      the mode's rule has it, from malloc, calloc, realloc and new, and it
//      holds its bytes
//   3. free(nullptr) does nothing; malloc(0) gives a block; a size no
//      allocator can serve is null with ENOMEM
//   4. blocks of both owners freed by the thread that did not allocate them,
//      four pairs at once; the arena has its pages back afterwards
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <malloc.h>
#include <new>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
constexpr size_t kMiB = 1u << 20;
std::atomic<int> failures{0};
void fail(const char* what, size_t n = 0) { std::printf("FAIL: %s (%zu)\n", what, n); ++failures; }
int (*in_arena)(const void*);
int (*arena)(size_t*, size_t*);

long arenaUse() {
    size_t used = 0, idle = 0;
    arena(&used, &idle);
    return static_cast<long>(used) - static_cast<long>(idle);
}

// The other thread's half: a slot each way, 64 deep.
struct Pair {
    std::atomic<unsigned char*> slot[64]{};
    std::atomic<size_t> size[64]{};
};
void give(Pair& pr, unsigned seed, int count) {
    unsigned r = seed;
    for (int i = 0; i < count; ++i) {
        r = r * 1103515245u + 12345u;
        const size_t n = (r >> 8) % 64 == 0 ? kMiB + (r >> 14) % 100000 : 1 + (r >> 14) % 3000;
        auto* p = static_cast<unsigned char*>(std::malloc(n));
        p[0] = p[n - 1] = static_cast<unsigned char>(n);
        auto& s = pr.slot[i % 64];
        while (s.load(std::memory_order_acquire)) std::this_thread::yield();
        pr.size[i % 64].store(n, std::memory_order_relaxed);
        s.store(p, std::memory_order_release);
    }
}
void take(Pair& pr, int count) {
    for (int i = 0; i < count; ++i) {
        auto& s = pr.slot[i % 64];
        unsigned char* p;
        while (!(p = s.load(std::memory_order_acquire))) std::this_thread::yield();
        const size_t n = pr.size[i % 64].load(std::memory_order_relaxed);
        if (p[0] != static_cast<unsigned char>(n) || p[n - 1] != static_cast<unsigned char>(n))
            fail("a block changed on its way to the other thread", n);
        s.store(nullptr, std::memory_order_release);
        std::free(p);
    }
}
}  // namespace

int main(int argc, char** argv) {
    in_arena = reinterpret_cast<int (*)(const void*)>(dlsym(RTLD_DEFAULT, "smash_in_arena"));
    arena = reinterpret_cast<int (*)(size_t*, size_t*)>(dlsym(RTLD_DEFAULT, "smash_shared_arena_info"));
    auto direct_max = reinterpret_cast<size_t (*)()>(dlsym(RTLD_DEFAULT, "smash_large_only_direct_max"));
    if (!in_arena || !arena || !direct_max || argc < 2) {
        std::printf("FAIL: not running under libsmash, or no argument\n");
        return 1;
    }
    const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const bool band = !std::strcmp(argv[1], "band");
    const size_t want = band ? kMiB - ps : std::strtoul(argv[1], nullptr, 10);
    const char* lo = std::getenv("SMASH_LARGE_ONLY");
    const bool full = !(lo && lo[0] == '1');

    // 1.
    std::free(std::malloc(100));
    const size_t got = direct_max();
    std::printf("large_only_direct: open up to %zu bytes\n", got);
    if (got != want) fail("the short way is not open up to the size expected", want);

    // 2. Outside the arena up to `edge`, inside above it.
    const char* t = std::getenv("SMASH_LARGE_ONLY_THRESHOLD");
    const char* mid = std::getenv("SMASH_MID_BINS");
    const size_t edge = full ? 0 : t ? std::strtoul(t, nullptr, 10) : mid ? 16384 : kMiB - ps;
    std::vector<size_t> sizes{1, 16, 100, 1024, 4095, 4096, 4097, 8192, 16383, 16384,
                              kMiB - 1, kMiB, kMiB + 1, 3 * kMiB};
    if (!full && edge != 4096) for (size_t n : {size_t{16385}, 64 * size_t{1024}, 500 * size_t{1000},
                                               kMiB - ps - 1, kMiB - ps, kMiB - ps + 1}) sizes.push_back(n);
    for (int round = 0; round < 50; ++round) {
        for (size_t n : sizes) {
            void* b[4] = {std::malloc(n), std::calloc(1, n), std::realloc(std::malloc(n / 2 + 1), n),
                          ::operator new(n, std::nothrow)};
            for (int k = 0; k < 4; ++k) {
                auto* p = static_cast<unsigned char*>(b[k]);
                if (!p) { fail("a null block", n); return 1; }
                // (realloc leaves a block that fits where it is.)
                if (k != 2 && (in_arena(p) != 0) != (n > edge)) fail("a block of the wrong allocator", n);
                if (malloc_usable_size(p) < n) fail("a block smaller than asked for", n);
                if (k == 1 && (p[0] || p[n / 2] || p[n - 1])) fail("calloc's block is not zero", n);
                std::memset(p, k + 1, n);
            }
            for (int k = 0; k < 4; ++k) {
                auto* p = static_cast<unsigned char*>(b[k]);
                if (p[0] != k + 1 || p[n / 2] != k + 1 || p[n - 1] != k + 1) fail("a block was written by another's owner", n);
                if (k == 3) ::operator delete(p); else std::free(p);
            }
        }
        if (failures) return 1;
    }

    // 3.
    std::free(nullptr);
    void* z = std::malloc(0);
    if (!z) fail("malloc(0) is null");
    std::free(z);
    for (size_t n : {SIZE_MAX, SIZE_MAX - 100, SIZE_MAX / 2 + 1}) {
        volatile size_t huge = n;
        errno = 0;
        void* h = std::malloc(huge);
        if (h || errno != ENOMEM) fail("a size that cannot be served is not ENOMEM", n);
    }

    // 4.
    const long before = arenaUse();
    static Pair pairs[4];
    std::vector<std::thread> th;
    for (unsigned i = 0; i < 4; ++i) {
        th.emplace_back(give, std::ref(pairs[i]), i + 1, 40000);
        th.emplace_back(take, std::ref(pairs[i]), 40000);
    }
    for (auto& x : th) x.join();
    long after = arenaUse();
    if (!full) {
        // Freed runs come back through the decommit queue.
        for (int w = 0; w < 100 && after > before; ++w) { usleep(50000); after = arenaUse(); }
        std::printf("large_only_direct: arena pages in use %ld before the threads, %ld after\n", before, after);
        if (after > before) fail("large blocks freed by another thread did not go back to the arena");
    }

    if (direct_max() != want) fail("the short way opened or closed on the way", want);
    if (failures) { std::printf("large_only_direct: %d failure(s)\n", failures.load()); return 1; }
    std::printf("large_only_direct: all checks passed\n");
    return 0;
}
