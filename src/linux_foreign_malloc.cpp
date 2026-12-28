// smash/src/linux_foreign_malloc.cpp — libsmash loaded beside another malloc.
//
// LD_PRELOAD="libjemalloc.so libsmash.so" (or an executable that exports its
// own malloc): the other allocator serves malloc and free, while smash's
// other wrappers (mmap, fork handlers, strdup, ...) are still the ones the
// process calls. Two things go wrong unless smash accounts for it.
//
// 1. Functions that allocate for the caller to free(). alloc8 exports strdup,
//    strndup, reallocarray, pvalloc, cfree, free_sized, free_aligned_sized;
//    jemalloc and mimalloc leave some of them to libc. The caller then got a
//    string from smash's heap and passed it to jemalloc's free: SIGSEGV
//    (memcached's server_sockets: 18 of 48 starts-and-fills). These entries
//    use the process's own malloc when that is not smash's.
//
// 2. fork(). An allocator calls mmap holding its own lock, and smash's mmap
//    wrapper takes the VmRegion's tracking lock (external tracking): the
//    order is allocator lock, then smash lock. Prepare handlers run in
//    reverse registration order; jemalloc registers at its first malloc,
//    before smash's constructor, so smash's prepare ran first, took the
//    tracking lock, and jemalloc's then waited for an arena lock whose holder
//    was in mmap waiting for the tracking lock (Valkey, which forks at
//    startup: 103 of 480 starts hung). libsmash exports __register_atfork,
//    which every pthread_atfork calls, so that
//      a) smash's locking handlers are registered before anyone else's:
//         prepare runs last, parent and child run first;
//      b) a handler that only waits for the compressor's tick to finish (no
//         lock taken) is registered again after each foreign registration, so
//         it runs before any foreign prepare. A tick can call the other
//         malloc (it creates helper threads; pthread_create callocs), so
//         waiting for it with that allocator's locks held would deadlock.
//    model/SmashForkForeign.tla.
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <unistd.h>

#define SMASH_FM_EXPORT extern "C" __attribute__((visibility("default")))

// alloc8's implementations (gnu_wrapper.cpp; its public names for these are
// renamed in CMakeLists.txt so that the ones below are exported). Called in
// tail position: they record their return address as the allocation site.
extern "C" {
void* custommalloc(size_t);
char* customstrdup(const char*);
char* customstrndup(const char*, size_t);
void* customreallocarray(void*, size_t, size_t);
void* custompvalloc(size_t);
void customcfree(void*);
void customfree_sized(void*, size_t);
void customfree_aligned_sized(void*, size_t, size_t);
void* malloc(size_t);

// smash_heap.cpp
void smash_atfork_quiesce(void);

extern void* __dso_handle __attribute__((visibility("hidden")));
}

namespace {

struct Foreign {
    void* (*malloc)(size_t);
    void* (*realloc)(void*, size_t);
    void (*free)(void*);
    int (*posix_memalign)(void**, size_t, size_t);
};
Foreign g_foreign;
std::atomic<int> g_kind{0};  // 0: not looked, 1: smash serves malloc, 2: another allocator does

// Looked up on first use, never from malloc itself. Two threads may race to
// the same answer.
bool foreignMalloc() {
    int k = g_kind.load(std::memory_order_acquire);
    if (k) [[likely]] return k == 2;
    // The main program's scope, as its own references resolve. Not
    // RTLD_DEFAULT: libsmash is linked -Bsymbolic, which puts libsmash itself
    // first in the scope of a lookup it makes, so that finds smash's malloc.
    void* const prog = dlopen(nullptr, RTLD_LAZY | RTLD_NOLOAD);
    void* m = prog ? dlsym(prog, "malloc") : nullptr;
    k = 1;
    if (m && m != reinterpret_cast<void*>(&::malloc) && m != reinterpret_cast<void*>(&custommalloc)) {
        Foreign f;
        f.malloc = reinterpret_cast<void* (*)(size_t)>(m);
        f.realloc = reinterpret_cast<void* (*)(void*, size_t)>(dlsym(prog, "realloc"));
        f.free = reinterpret_cast<void (*)(void*)>(dlsym(prog, "free"));
        f.posix_memalign =
            reinterpret_cast<int (*)(void**, size_t, size_t)>(dlsym(prog, "posix_memalign"));
        if (f.realloc && f.free && f.posix_memalign) {
            g_foreign = f;
            k = 2;
        }
    }
    g_kind.store(k, std::memory_order_release);
    return k == 2;
}

char* foreignCopy(const char* s, size_t len) {
    char* p = static_cast<char*>(g_foreign.malloc(len + 1));
    if (p) {
        std::memcpy(p, s, len);
        p[len] = 0;
    }
    return p;
}

}  // namespace

SMASH_FM_EXPORT char* strdup(const char* s) noexcept {
    if (foreignMalloc()) [[unlikely]] return foreignCopy(s, std::strlen(s));
    return customstrdup(s);
}
SMASH_FM_EXPORT char* strndup(const char* s, size_t n) noexcept {
    if (foreignMalloc()) [[unlikely]] return foreignCopy(s, strnlen(s, n));
    return customstrndup(s, n);
}
// Also the target of reallocarray@GLIBC_2.26 (alloc8's glibc_versions.cpp).
SMASH_FM_EXPORT void* reallocarray(void* p, size_t n, size_t size) noexcept {
    if (foreignMalloc()) [[unlikely]] {
        size_t total;
        if (__builtin_mul_overflow(n, size, &total)) {
            errno = ENOMEM;
            return nullptr;
        }
        return g_foreign.realloc(p, total);
    }
    return customreallocarray(p, n, size);
}
SMASH_FM_EXPORT void* pvalloc(size_t size) noexcept {
    if (foreignMalloc()) [[unlikely]] {
        const size_t page = static_cast<size_t>(getpagesize());
        if (size > SIZE_MAX - (page - 1)) {
            errno = ENOMEM;
            return nullptr;
        }
        const size_t total = size ? (size + page - 1) & ~(page - 1) : page;
        void* p = nullptr;
        const int e = g_foreign.posix_memalign(&p, page, total);
        if (e) {
            errno = e;
            return nullptr;
        }
        return p;
    }
    return custompvalloc(size);
}
SMASH_FM_EXPORT void cfree(void* p) noexcept {
    if (foreignMalloc()) [[unlikely]] return g_foreign.free(p);
    customcfree(p);
}
SMASH_FM_EXPORT void free_sized(void* p, size_t size) noexcept {
    if (foreignMalloc()) [[unlikely]] return g_foreign.free(p);
    customfree_sized(p, size);
}
SMASH_FM_EXPORT void free_aligned_sized(void* p, size_t align, size_t size) noexcept {
    if (foreignMalloc()) [[unlikely]] return g_foreign.free(p);
    customfree_aligned_sized(p, align, size);
}
extern "C" {
// glibc_versions.cpp's newer versions of the three above land here.
void* smash_reallocarray_entry(void* p, size_t n, size_t size) { return reallocarray(p, n, size); }
void smash_free_sized_entry(void* p, size_t size) { free_sized(p, size); }
void smash_free_aligned_sized_entry(void* p, size_t align, size_t size) { free_aligned_sized(p, align, size); }
}

// ── fork handler order ───────────────────────────────────────────────────

namespace {
using Handler = void (*)(void);
using RegisterFn = int (*)(Handler, Handler, Handler, void*);

// libsmash's own registrations (smash's and alloc8's), run by one set of
// handlers that is registered before any other library's.
struct Own {
    Handler prepare, parent, child;
};
constexpr int kMaxOwn = 8;
Own g_own[kMaxOwn];
std::atomic<int> g_nown{0};
std::atomic<int> g_first{0};       // 1: ownPrepare & co. are registered
std::atomic<int> g_quiesces{0};    // times the wait-only handler was registered
constexpr int kMaxQuiesce = 32;    // a library registers once; an app a few times

void ownPrepare() {
    for (int i = g_nown.load(std::memory_order_acquire) - 1; i >= 0; --i)
        if (g_own[i].prepare) g_own[i].prepare();
}
void ownParent() {
    for (int i = 0, n = g_nown.load(std::memory_order_acquire); i < n; ++i)
        if (g_own[i].parent) g_own[i].parent();
}
void ownChild() {
    for (int i = 0, n = g_nown.load(std::memory_order_acquire); i < n; ++i)
        if (g_own[i].child) g_own[i].child();
}

RegisterFn realRegister() {
    static std::atomic<RegisterFn> fn{nullptr};
    RegisterFn f = fn.load(std::memory_order_acquire);
    if (!f) {
        f = reinterpret_cast<RegisterFn>(dlsym(RTLD_NEXT, "__register_atfork"));
        fn.store(f, std::memory_order_release);
    }
    return f;
}
}  // namespace

// What pthread_atfork (static in every object, from libc_nonshared.a) calls.
// May run before libsmash's constructors: only constant-initialized state.
SMASH_FM_EXPORT int __register_atfork(Handler prepare, Handler parent, Handler child, void* dso) {
    RegisterFn real = realRegister();
    if (!real) return ENOSYS;
    void* const self = &__dso_handle;
    if (!g_first.exchange(1, std::memory_order_acq_rel)) {
        if (const int e = real(ownPrepare, ownParent, ownChild, self)) {
            g_first.store(0, std::memory_order_release);
            return e;
        }
    }
    if (dso == self) {
        // Constructors only: one thread.
        const int n = g_nown.load(std::memory_order_relaxed);
        if (n == kMaxOwn) return ENOMEM;
        g_own[n] = Own{prepare, parent, child};
        g_nown.store(n + 1, std::memory_order_release);
        return 0;
    }
    const int e = real(prepare, parent, child, dso);
    if (!e && prepare && g_quiesces.load(std::memory_order_relaxed) < kMaxQuiesce) {
        g_quiesces.fetch_add(1, std::memory_order_relaxed);
        (void)real(smash_atfork_quiesce, nullptr, nullptr, self);
    }
    return e;
}
