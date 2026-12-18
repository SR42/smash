// A library that defines malloc itself, as a wrapper around glibc's
// __libc_malloc: what libOpenFOAM.so does (its wrapper can fill new memory
// with NaN). Linked by malloc_wrapper_test; see that file.
//
// Two forms, because what went wrong differed with the wrapper's last
// instruction. The default calls __libc_malloc and does something afterwards,
// as OpenFOAM's does. With MALLOC_WRAPPER_TAIL the call is the last thing and
// compiles to a jump, so the return address libsmash's __libc_malloc sees is
// still the wrapper's own caller (glibc's stream code, say).
#include <atomic>
#include <cstddef>
#include <cstring>
#include <unistd.h>

#if defined(__GLIBC__)
extern "C" void* __libc_malloc(size_t);

static std::atomic<unsigned long> g_calls{0};

// Entered again and again for one allocation: the recursion this test is
// about, which is a stack overflow or, where the calls are jumps, a loop that
// never ends. Say so and stop.
static inline __attribute__((always_inline)) void countCall() {
    if (g_calls.fetch_add(1, std::memory_order_relaxed) > 20000000ul) {
        static const char msg[] = "FAIL: the library's malloc wrapper is called without end "
                                  "(smash's system allocator is the wrapper)\n";
        (void)!write(2, msg, sizeof msg - 1);
        _exit(1);
    }
}

#if defined(MALLOC_WRAPPER_TAIL)
// The jump needs the sibling-call optimization whatever the build type is.
// Where the attribute is not known (clang) a debug build makes this the
// default form, which the other registration runs anyway.
#if defined(__GNUC__) && !defined(__clang__)
#define MW_JUMP __attribute__((optimize("O2")))
#else
#define MW_JUMP
#endif
extern "C" __attribute__((visibility("default"))) MW_JUMP void* malloc(size_t size) {
    countCall();
    return __libc_malloc(size);
}
#else
static volatile int g_fill = 0;

extern "C" __attribute__((visibility("default"))) void* malloc(size_t size) {
    countCall();
    void* p = __libc_malloc(size);
    if (g_fill && p) std::memset(p, 0xff, size);   // work after the call: no jump
    return p;
}
#endif

extern "C" __attribute__((visibility("default"))) unsigned long malloc_wrapper_calls() {
    return g_calls.load(std::memory_order_relaxed);
}
#else
extern "C" __attribute__((visibility("default"))) unsigned long malloc_wrapper_calls() { return 0; }
#endif
