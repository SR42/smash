// A whole allocator in a library, in the shape of a jemalloc as distributions
// build it: malloc, free, calloc, realloc, posix_memalign and
// malloc_usable_size, and none of glibc's __libc_ names. Loaded behind
// libsmash it is smash's system allocator. Linked by malloc_replacement_test;
// see that file.
//
// It hands out a static pool once and never again (free only counts), which
// is all the test needs; a pointer that is not the pool's is counted as
// foreign and otherwise left alone.
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace {
constexpr size_t kPool = size_t{256} << 20;   // bss: a page costs memory once touched
constexpr uint64_t kMagic = 0x736d6173685f7265ull;
alignas(4096) char g_pool[kPool];
std::atomic<size_t> g_used{0};
std::atomic<unsigned long> g_count[6];   // malloc, free, calloc, realloc, posix_memalign, usable_size
std::atomic<unsigned long> g_foreign{0};

struct Header {
    size_t size;
    uint64_t magic;
};

bool owns(const void* p) {
    const char* c = static_cast<const char*>(p);
    return c >= g_pool + sizeof(Header) && c < g_pool + kPool;
}

Header* headerOf(void* p) {
    if (!owns(p)) return nullptr;
    auto* h = static_cast<Header*>(p) - 1;
    return h->magic == kMagic ? h : nullptr;
}

void* take(size_t align, size_t size) {
    if (align < 16) align = 16;
    for (;;) {
        size_t old = g_used.load(std::memory_order_relaxed);
        size_t at = (old + sizeof(Header) + align - 1) & ~(align - 1);
        if (size > kPool || at > kPool - size) return nullptr;
        if (!g_used.compare_exchange_weak(old, at + size, std::memory_order_relaxed)) continue;
        auto* h = reinterpret_cast<Header*>(g_pool + at) - 1;
        h->size = size;
        h->magic = kMagic;
        return g_pool + at;
    }
}
}  // namespace

#define REPL_EXPORT extern "C" __attribute__((visibility("default")))

REPL_EXPORT void* malloc(size_t size) {
    g_count[0].fetch_add(1, std::memory_order_relaxed);
    return take(16, size ? size : 1);
}

REPL_EXPORT void free(void* p) {
    if (!p) return;
    g_count[1].fetch_add(1, std::memory_order_relaxed);
    if (!headerOf(p)) g_foreign.fetch_add(1, std::memory_order_relaxed);
}

REPL_EXPORT void* calloc(size_t n, size_t size) {
    g_count[2].fetch_add(1, std::memory_order_relaxed);
    if (size && n > SIZE_MAX / size) return nullptr;
    const size_t total = n * size;
    return take(16, total ? total : 1);   // the pool is never handed out twice: zero
}

REPL_EXPORT void* realloc(void* p, size_t size) {
    g_count[3].fetch_add(1, std::memory_order_relaxed);
    if (!p) return take(16, size ? size : 1);
    Header* h = headerOf(p);
    if (!h) {
        g_foreign.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    if (size <= h->size) return p;
    void* q = take(16, size);
    if (q) std::memcpy(q, p, h->size);
    return q;
}

REPL_EXPORT int posix_memalign(void** out, size_t align, size_t size) {
    g_count[4].fetch_add(1, std::memory_order_relaxed);
    if (align < sizeof(void*) || (align & (align - 1))) return EINVAL;
    void* p = take(align, size ? size : 1);
    if (!p) return ENOMEM;
    *out = p;
    return 0;
}

REPL_EXPORT size_t malloc_usable_size(void* p) {
    g_count[5].fetch_add(1, std::memory_order_relaxed);
    if (!p) return 0;
    Header* h = headerOf(p);
    if (!h) {
        g_foreign.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    return h->size;
}

REPL_EXPORT unsigned long malloc_replacement_count(int which) {
    return g_count[which].load(std::memory_order_relaxed);
}
REPL_EXPORT unsigned long malloc_replacement_foreign() {
    return g_foreign.load(std::memory_order_relaxed);
}
REPL_EXPORT int malloc_replacement_owns(const void* p) { return owns(p) ? 1 : 0; }
