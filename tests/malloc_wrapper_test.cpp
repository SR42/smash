// The program links a library that defines malloc as a wrapper around
// __libc_malloc (malloc_wrapper_lib.cpp; libOpenFOAM.so is the real one).
//
// With libsmash preloaded the symbol order is: program, libsmash, the
// wrapper library, libc. smash resolved its system allocator with
// dlsym(RTLD_NEXT, "malloc"), which is then the wrapper, and the wrapper's
// __libc_malloc is libsmash's own export: every allocation smash hands to the
// system allocator came straight back to smash.
//   - Large-only mode: a small size goes to the system allocator again, and
//     that never ends. Every OpenFOAM program died of SIGSEGV (the stack)
//     before main.
//   - Full mode, a wrapper that calls: the allocation comes back with the
//     wrapper as its call site and is served from the arena. So a stream's
//     buffer and the loader's blocks, which must be the system allocator's
//     (a stream buffer gone cold loses data, a cold DTV kills the process
//     at a thread's exit), were smash's.
//   - Full mode, a wrapper that ends in a jump (_tail): the call site smash
//     sees is still glibc's, the block goes to the system allocator again,
//     and that never ends either; on glibc 2.39 already at libsmash's start.
//
// Checks: the process gets through stdio and allocations of every kind, and
// the wrapper is never entered while libsmash is loaded (the program's own
// calls bind to libsmash, and smash's system allocator must be glibc's, not
// the next library's idea of malloc).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <unistd.h>

extern "C" unsigned long malloc_wrapper_calls();

static int fail(const char* what) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    return 1;
}

int main() {
#if !defined(__GLIBC__)
    std::printf("SKIP: needs glibc's __libc_malloc\n");
    return 77;
#else
    if (!dlsym(RTLD_DEFAULT, "smash_arena_for")) return fail("not running under libsmash");

    // stdio: a FILE and its buffer are the system allocator's in full mode.
    char path[] = "/tmp/smash_malloc_wrapper_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return fail("mkstemp");
    FILE* f = fdopen(fd, "w+");
    if (!f) return fail("fdopen");
    for (int i = 0; i < 2000; i++) std::fprintf(f, "line %d of the file\n", i);
    std::rewind(f);
    char* line = nullptr;
    size_t cap = 0;
    long lines = 0;
    while (getline(&line, &cap, f) > 0) lines++;
    std::free(line);
    std::fclose(f);
    unlink(path);
    if (lines != 2000) return fail("getline lost lines");

    // Allocations of every kind, right after stdio (operator new takes the
    // caller smash has on record), small and large.
    unsigned long sum = 0;
    for (int round = 0; round < 200; round++) {
        const size_t sizes[] = {24, 472, 4000, 20000, 300000, 3u << 20};
        for (size_t sz : sizes) {
            char* a = static_cast<char*>(std::malloc(sz));
            char* b = new char[sz];
            char* c = static_cast<char*>(std::calloc(1, sz));
            if (!a || !b || !c) return fail("allocation returned null");
            std::memset(a, round, sz);
            std::memset(b, round + 1, sz);
            if (c[sz - 1] != 0) return fail("calloc memory is not zero");
            a = static_cast<char*>(std::realloc(a, sz * 2));
            if (!a || a[sz - 1] != static_cast<char>(round)) return fail("realloc lost data");
            sum += static_cast<unsigned char>(a[0]) + static_cast<unsigned char>(b[sz - 1]);
            std::free(a);
            delete[] b;
            std::free(c);
        }
        FILE* g = std::fopen("/proc/self/stat", "r");
        if (!g) return fail("fopen");
        char buf[64];
        if (!std::fgets(buf, sizeof buf, g)) return fail("fgets");
        std::fclose(g);
    }

    const unsigned long calls = malloc_wrapper_calls();
    if (calls != 0) {
        std::fprintf(stderr, "FAIL: the library's malloc wrapper was entered %lu times: "
                             "smash's system allocator is the wrapper, not glibc\n", calls);
        return 1;
    }
    std::printf("PASS (%lu)\n", sum);
    return 0;
#endif
}
