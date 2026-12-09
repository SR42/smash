// lean_entry_align_test.cpp - the lean allocation entries start on a cache
// line (src/smash_heap.cpp, the declarations in front of ALLOC8_REDIRECT).
//
// Where the linker put xxmalloc decided the speed of a malloc+free pair: the
// same instructions measured 7.4 ns with the entry 0 or 16 bytes into a
// 64-byte line and 9.6 ns with it 32 bytes in (agents/performance.md, "The
// lean entries' alignment"). Unpinned, any relink moved it. Run preloaded.
#include <cstdint>
#include <cstdio>
#include <dlfcn.h>

int main() {
    const char* names[] = {"xxmalloc", "xxfree", "xxcalloc", "xxrealloc"};
    int failures = 0;
    for (const char* n : names) {
        void* p = dlsym(RTLD_DEFAULT, n);
        if (!p) {
            std::fprintf(stderr, "FAIL: %s not found (not running under libsmash)\n", n);
            ++failures;
            continue;
        }
        const unsigned off = static_cast<unsigned>(reinterpret_cast<uintptr_t>(p) & 63);
        std::printf("%s is %u bytes into its cache line\n", n, off);
        if (off != 0) {
            std::fprintf(stderr, "FAIL: %s does not start on a cache line\n", n);
            ++failures;
        }
    }
    if (failures) return 1;
    std::printf("lean_entry_align: all tests passed\n");
    return 0;
}
