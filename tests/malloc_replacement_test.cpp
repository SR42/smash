// The program links a library that is a whole allocator and exports none of
// glibc's __libc_ names (malloc_replacement_lib.cpp; a distribution's
// libjemalloc.so.2 is the real one). Behind a preloaded libsmash it is
// smash's system allocator: where smash passes an allocation on, the block is
// the library's, and it goes back to the library's free.
//
// The counterpart of malloc_wrapper_test. The first fix for the wrapper there
// asked for glibc's own names (__libc_malloc, ...) before the plain ones: with
// such a library loaded, malloc, free, calloc and realloc were then glibc's
// while posix_memalign and malloc_usable_size were still the library's, so a
// block of one allocator reached the other's functions.
//
// Large-only mode: every small malloc, calloc, realloc and posix_memalign is
// the library's. Full mode: a stream's buffer is (glibc's stream code is a
// call site smash sends to the system allocator). Both: a large block is
// smash's, and the library is never handed a pointer that is not its own.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <malloc.h>

extern "C" unsigned long malloc_replacement_count(int which);
extern "C" unsigned long malloc_replacement_foreign();
extern "C" int malloc_replacement_owns(const void* p);

static int fail(const char* what) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    return 1;
}

int main() {
#if !defined(__GLIBC__)
    std::printf("SKIP: needs glibc\n");
    return 77;
#else
    auto in_arena = reinterpret_cast<int (*)(const void*)>(dlsym(RTLD_DEFAULT, "smash_in_arena"));
    if (!in_arena) return fail("not running under libsmash");
    const char* lo = std::getenv("SMASH_LARGE_ONLY");
    const bool large_only = lo && lo[0] == '1';

    // A stream's buffer: the system allocator's in full mode by its call
    // site, in large-only mode by its size.
    FILE* f = std::fopen("/proc/self/stat", "r");
    char line[64];
    if (!f || !std::fgets(line, sizeof line, f)) return fail("fopen/fgets");
    if (!malloc_replacement_owns(f->_IO_buf_base))
        return fail("a stream's buffer is not the library's: smash's system allocator is another one");
    std::fclose(f);

    if (large_only) {
        const unsigned long m0 = malloc_replacement_count(0), f0 = malloc_replacement_count(1);
        const int kRounds = 2000;
        for (int i = 0; i < kRounds; i++) {
            char* a = static_cast<char*>(std::malloc(100));
            char* c = static_cast<char*>(std::calloc(3, 50));
            void* p = nullptr;
            if (posix_memalign(&p, 64, 200) != 0) return fail("posix_memalign");
            if (!a || !c || !p) return fail("allocation returned null");
            if (!malloc_replacement_owns(a)) return fail("a small malloc is not the library's");
            if (!malloc_replacement_owns(c)) return fail("a small calloc is not the library's");
            if (!malloc_replacement_owns(p)) return fail("a small posix_memalign is not the library's");
            if (reinterpret_cast<uintptr_t>(p) % 64) return fail("posix_memalign alignment");
            if (malloc_usable_size(a) < 100) return fail("malloc_usable_size of a small block");
            std::memset(a, i, 100);
            a = static_cast<char*>(std::realloc(a, 4000));
            if (!a || a[99] != static_cast<char>(i)) return fail("realloc lost data");
            if (!malloc_replacement_owns(a)) return fail("a small realloc is not the library's");
            std::free(a);
            std::free(c);
            std::free(p);
        }
        if (malloc_replacement_count(0) - m0 < static_cast<unsigned long>(kRounds))
            return fail("the library's malloc did not see the small allocations");
        if (malloc_replacement_count(1) - f0 < 3ul * kRounds)
            return fail("the library's free did not see the small blocks");
    }

    // A block of a compressible size is smash's in both modes.
    char* big = static_cast<char*>(std::malloc(3u << 20));
    if (!big) return fail("large malloc");
    std::memset(big, 1, 3u << 20);
    if (malloc_replacement_owns(big) || !in_arena(big)) return fail("a 3 MiB block is not in smash's arena");
    std::free(big);

    const unsigned long foreign = malloc_replacement_foreign();
    if (foreign) {
        std::fprintf(stderr, "FAIL: the library was handed %lu pointers that are not its own\n", foreign);
        return 1;
    }
    std::printf("PASS (library: %lu malloc, %lu free)\n", malloc_replacement_count(0), malloc_replacement_count(1));
    return 0;
#endif
}
