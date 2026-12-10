// thread_cache_drain_test.cpp - what a thread leaves in its cache goes back
// to the slab of its own size class.
//
// A thread's cache is drained when the thread exits (ThreadCache::drainAll).
// The sweep goes over the cache's stacks by index and has to turn an index
// back into a size class; the stacks are laid out kLaneStride (64) to a lane
// since the classes became 52, so the class is the index's low six bits and
// no longer its remainder by the class count. A block handed to the slab of
// another class is freed in its own span all the same, and that span is then
// linked into the other class's lists: nothing fails until that slab hands
// out a block of the wrong size.
//
//   Four threads, one after the other, each allocate eight blocks of each of
//   13 sizes from each of 16 call sites (so from many arenas, which is what
//   puts blocks in lanes other than the first), free them, and exit. A fifth
//   thread then takes blocks of every class size from the same call sites and
//   writes each one full. Every block's usable size must be the size asked
//   for (these are class sizes), and every block must still hold what was
//   written to it at the end.
//
// Run preloaded, full mode.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <malloc.h>
#include <pthread.h>

namespace {

volatile int g_sink;

// 16 call sites: the arena is chosen by the call site (and the class).
template <int N>
__attribute__((noinline)) void* site(size_t size) {
    g_sink = g_sink + N;                 // keeps the instantiations distinct
    void* volatile p = std::malloc(size);
    return p;
}
using SiteFn = void* (*)(size_t);
const SiteFn kSites[] = {site<0>, site<1>, site<2>,  site<3>,  site<4>,  site<5>,  site<6>,  site<7>,
                         site<8>, site<9>, site<10>, site<11>, site<12>, site<13>, site<14>, site<15>};
constexpr int kNumSites = 16;

const size_t kLeaveSizes[] = {16, 48, 128, 320, 640, 1024, 1408, 2304, 3328, 4608, 7168, 11264, 16384};

void* leaver(void*) {
    for (int s = 0; s < kNumSites; ++s) {
        for (size_t size : kLeaveSizes) {
            void* p[8];
            for (auto& b : p) { b = kSites[s](size); if (b) std::memset(b, 0x11, size); }
            for (auto& b : p) std::free(b);
        }
    }
    return nullptr;
}

struct Block { unsigned char* p; uint32_t size; uint8_t tag; };
int g_failures = 0;

void* taker(void*) {
    // Every class size: steps of 16 to 128, 32 to 256, 64 to 512, 128 to
    // 2048, 256 to 4096, 512 to 8192, 1024 to 16384.
    static size_t sizes[64];
    int n_sizes = 0;
    for (size_t s = 16; s <= 16384;) {
        sizes[n_sizes++] = s;
        s += s < 128 ? 16 : s < 256 ? 32 : s < 512 ? 64 : s < 2048 ? 128 : s < 4096 ? 256 : s < 8192 ? 512 : 1024;
    }
    constexpr int kPerSite = 4;
    const int total = n_sizes * kNumSites * kPerSite;
    Block* blocks = static_cast<Block*>(std::calloc(total, sizeof(Block)));
    if (!blocks) { ++g_failures; return nullptr; }
    int n = 0;
    for (int i = 0; i < n_sizes; ++i) {
        for (int s = 0; s < kNumSites; ++s) {
            for (int k = 0; k < kPerSite; ++k) {
                auto* p = static_cast<unsigned char*>(kSites[s](sizes[i]));
                if (!p) { std::fprintf(stderr, "FAIL: malloc(%zu) failed\n", sizes[i]); ++g_failures; continue; }
                const size_t usable = malloc_usable_size(p);
                if (usable != sizes[i]) {
                    if (g_failures < 5)
                        std::fprintf(stderr, "FAIL: a block of %zu B from call site %d has a usable size of %zu B: "
                                     "it comes from a span of another size class\n", sizes[i], s, usable);
                    ++g_failures;
                }
                const uint8_t tag = static_cast<uint8_t>(n * 31 + 7);
                std::memset(p, tag, usable < sizes[i] ? usable : sizes[i]);
                blocks[n++] = Block{p, static_cast<uint32_t>(usable < sizes[i] ? usable : sizes[i]), tag};
            }
        }
    }
    int overwritten = 0;
    for (int i = 0; i < n; ++i) {
        const Block& b = blocks[i];
        for (uint32_t j = 0; j < b.size; ++j) {
            if (b.p[j] != b.tag) {
                if (overwritten < 5)
                    std::fprintf(stderr, "FAIL: block %d (%u B) reads 0x%02x at offset %u, 0x%02x was written: "
                                 "two blocks overlap\n", i, b.size, b.p[j], j, b.tag);
                ++overwritten;
                break;
            }
        }
    }
    g_failures += overwritten;
    std::printf("%d blocks of %d sizes taken from %d call sites after the caches were drained\n",
                n, n_sizes, kNumSites);
    for (int i = 0; i < n; ++i) std::free(blocks[i].p);
    std::free(blocks);
    return nullptr;
}

} // namespace

int main() {
    if (!dlsym(RTLD_DEFAULT, "smash_page_info")) {
        std::fprintf(stderr, "FAIL: smash_page_info not found (not running under libsmash)\n");
        return 1;
    }
    for (int i = 0; i < 4; ++i) {
        pthread_t t;
        if (pthread_create(&t, nullptr, leaver, nullptr) != 0) { std::fprintf(stderr, "FAIL: pthread_create\n"); return 1; }
        pthread_join(t, nullptr);
    }
    pthread_t t;
    if (pthread_create(&t, nullptr, taker, nullptr) != 0) { std::fprintf(stderr, "FAIL: pthread_create\n"); return 1; }
    pthread_join(t, nullptr);
    if (g_failures) {
        std::fprintf(stderr, "FAIL: %d blocks were of the wrong size or overwritten\n", g_failures);
        return 1;
    }
    std::printf("PASS: test_thread_cache_drain_class\n");
    return 0;
}
