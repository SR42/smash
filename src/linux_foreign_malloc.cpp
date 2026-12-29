// smash/src/linux_foreign_malloc.cpp: libsmash loaded behind another malloc.
//
// LD_PRELOAD="libjemalloc.so libsmash.so", or a program that exports a malloc
// of its own: the other allocator serves malloc and free, while smash's other
// wrappers (mmap, strdup, getcwd, the fork handlers) are still the ones the
// process calls. From upstream #214; what differs here is said below.
//
// 1. Functions that allocate for the caller to free. libsmash exports strdup,
//    strndup, reallocarray, pvalloc, cfree and the sized frees, which jemalloc
//    and mimalloc leave to libc in part. The caller got a block of smash's
//    heap and gave it to the other allocator's free(): a crash (memcached
//    under jemalloc, upstream). These entries, and getcwd(NULL, n)
//    (linux_syscall_wrappers.cpp; this branch's), use the process's own malloc
//    when that is not smash's.
//
// 2. fork(). An allocator calls mmap with its own lock held, and smash's mmap
//    wrapper takes the external tracking's lock (SMASH_TRACK_EXTERNAL=1): the
//    order is the allocator's lock, then smash's. Prepare handlers run in
//    reverse order of registration. jemalloc registers at its first malloc,
//    before libsmash's constructors, so smash's prepare ran first and took
//    every lock of smash's, and jemalloc's then waited for its own lock, whose
//    holder was in mmap waiting for smash's. libsmash exports
//    __register_atfork, which every pthread_atfork calls, so that
//      a) smash's handlers are registered before anyone else's: prepare runs
//         last, parent and child run first;
//      b) a handler that takes no lock and only waits for the compressor's
//         tick is registered again after every other registration, so it runs
//         before any other prepare. Upstream's ticks can call the other
//         malloc, and waiting for one with that allocator's locks held is a
//         wait for ourselves. No tick of this branch's allocates (looked for
//         with a probe on every malloc made off the main thread), so here it
//         only keeps the other allocator's threads from waiting for a tick.
//    Upstream has a TLA+ model of the order (SmashForkForeign), not run here.
//
// The lookup: upstream makes it at the first strdup. dlsym clears a pending
// dlerror(), so a program that called dlsym (which failed), strdup and then
// dlerror() was told nothing had failed. Here a constructor makes it.
#include "alloc8/alloc8.h"

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <unistd.h>

#define SMASH_FM_EXPORT extern "C" __attribute__((visibility("default")))

extern "C" {
void* malloc(size_t);
void* xxmalloc(size_t);
void* xxrealloc(void*, size_t);
void* xxmemalign(size_t, size_t);
void xxfree(void*);
void xxfree_sized(void*, size_t);
void xxfree_aligned_sized(void*, size_t, size_t);
void smash_atfork_quiesce(void);   // smash_heap.cpp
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

// Two threads may race to the same answer.
int lookUp() {
    // The main program's scope, as its own references resolve. Not
    // RTLD_DEFAULT: libsmash is linked -Bsymbolic, which puts it first in the
    // scope of a lookup it makes itself, and that finds smash's malloc.
    void* const prog = dlopen(nullptr, RTLD_LAZY | RTLD_NOLOAD);
    void* const m = prog ? dlsym(prog, "malloc") : nullptr;
    int k = 1;
    if (m && m != reinterpret_cast<void*>(&::malloc)) {
        Foreign f;
        f.malloc = reinterpret_cast<void* (*)(size_t)>(m);
        f.realloc = reinterpret_cast<void* (*)(void*, size_t)>(dlsym(prog, "realloc"));
        f.free = reinterpret_cast<void (*)(void*)>(dlsym(prog, "free"));
        f.posix_memalign = reinterpret_cast<int (*)(void**, size_t, size_t)>(dlsym(prog, "posix_memalign"));
        if (f.realloc && f.free && f.posix_memalign) {
            g_foreign = f;
            k = 2;
        }
    }
    g_kind.store(k, std::memory_order_release);
    return k;
}

inline bool foreignMalloc() {
    int k = g_kind.load(std::memory_order_acquire);
    if (!k) [[unlikely]] k = lookUp();   // called by a constructor that ran before ours
    return k == 2;
}

__attribute__((constructor(103))) void lookUpAtLoad() {
    if (!g_kind.load(std::memory_order_acquire)) (void)lookUp();
}

}  // namespace

// For a wrapper that allocates for its caller (getcwd). Not exported.
extern "C" __attribute__((visibility("hidden"))) void* smash_malloc_for_caller(size_t n) {
    return foreignMalloc() ? g_foreign.malloc(n) : malloc(n);
}

// ── The entries ──────────────────────────────────────────────────────────
//
// In place of alloc8's (gnu_wrapper.cpp), whose public names CMakeLists.txt
// renames. Defined by symbol name, not by their C names: string.h declares the
// arguments nonnull, which would let the compiler drop the checks alloc8's
// had. Each records its caller itself (arena routing).

SMASH_FM_EXPORT char* smashStrdup(const char* s) __asm__("strdup");
SMASH_FM_EXPORT char* smashStrndup(const char* s, size_t n) __asm__("strndup");
SMASH_FM_EXPORT void* smashReallocarray(void* p, size_t n, size_t size) __asm__("reallocarray");
SMASH_FM_EXPORT void* smashPvalloc(size_t size) __asm__("pvalloc");
SMASH_FM_EXPORT void smashCfree(void* p) __asm__("cfree");
SMASH_FM_EXPORT void smashFreeSized(void* p, size_t size) __asm__("free_sized");
SMASH_FM_EXPORT void smashFreeAlignedSized(void* p, size_t align, size_t size) __asm__("free_aligned_sized");

char* smashStrdup(const char* s) {
    ALLOC8_SET_CALLER_RA();
    if (!s) return nullptr;
    const size_t len = std::strlen(s) + 1;
    void* const p = foreignMalloc() ? g_foreign.malloc(len) : xxmalloc(len);
    return p ? static_cast<char*>(std::memcpy(p, s, len)) : nullptr;
}
char* smashStrndup(const char* s, size_t n) {
    ALLOC8_SET_CALLER_RA();
    if (!s) return nullptr;
    const size_t len = strnlen(s, n);
    auto* const p = static_cast<char*>(foreignMalloc() ? g_foreign.malloc(len + 1) : xxmalloc(len + 1));
    if (!p) return nullptr;
    std::memcpy(p, s, len);
    p[len] = 0;
    return p;
}
// reallocarray@GLIBC_2.26 and the sized frees @GLIBC_2.43 are aliases that
// call these (linux_syscall_wrappers.cpp).
void* smashReallocarray(void* p, size_t n, size_t size) {
    ALLOC8_SET_CALLER_RA();
    size_t total;
    if (__builtin_mul_overflow(n, size, &total)) [[unlikely]] {
        errno = ENOMEM;
        return nullptr;
    }
    return foreignMalloc() ? g_foreign.realloc(p, total) : xxrealloc(p, total);
}
void* smashPvalloc(size_t size) {
    ALLOC8_SET_CALLER_RA();
    const auto page = static_cast<size_t>(getpagesize());
    if (size > SIZE_MAX - (page - 1)) {
        errno = ENOMEM;
        return nullptr;
    }
    const size_t total = size ? (size + page - 1) & ~(page - 1) : page;
    if (!foreignMalloc()) return xxmemalign(page, total);
    void* p = nullptr;
    if (const int e = g_foreign.posix_memalign(&p, page, total)) {
        errno = e;
        return nullptr;
    }
    return p;
}
void smashCfree(void* p) {
    if (!p) return;
    if (foreignMalloc()) g_foreign.free(p);
    else xxfree(p);
}
void smashFreeSized(void* p, size_t size) {
    if (!p) return;
    if (foreignMalloc()) g_foreign.free(p);
    else xxfree_sized(p, size);
}
void smashFreeAlignedSized(void* p, size_t align, size_t size) {
    if (!p) return;
    if (foreignMalloc()) g_foreign.free(p);
    else xxfree_aligned_sized(p, align, size);
}

// ── The order of the fork handlers ───────────────────────────────────────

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
std::atomic<int> g_first{0};      // 1: ownPrepare and the others are registered
std::atomic<int> g_quiesces{0};   // times the wait-only handler was registered
constexpr int kMaxQuiesce = 32;   // a library registers once, a program a few times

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
        // From libsmash's constructors only: one thread.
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
