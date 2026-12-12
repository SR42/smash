// foreign_query_test.cpp - queries about pointers smash never returned.
//
// The Linux side of upstream #155 (foreign_size_test.cpp is the macOS one):
// PageMap::get() indexed its first level with addr >> 28 and no bound, so an
// address at or above 2^48 read past the table. On macOS that address is a
// CoreFoundation tagged pointer handed to malloc_size(). On Linux no libc
// entry takes such a pointer without undefined behaviour of its own, but
// libsmash's exported queries do: smash_arena_for() looks any address up, and
// the public calls that take a pointer (smash_migrate_hint, smash_hint_cold,
// smash_hint_hot, smash_page_info) must leave one that is not smash's alone.
//
// Every probe must come back as "not smash's" and the process must not fault.
// Run preloaded in full and in large-only mode (tests/CMakeLists.txt).
#include <dlfcn.h>
#include <sys/mman.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace {
int failures = 0;
int (*arena_for)(const void*);
int (*migrate_hint)(const void*);
void (*hint_cold)(void*, size_t);
void (*hint_hot)(void*, size_t);
int (*page_info)(const void*, int*, int*, int*);

void probe(const char* what, uintptr_t a) {
    void* p = reinterpret_cast<void*>(a);
    std::printf("%-28s %p\n", what, p);
    std::fflush(stdout);   // the line is out before a fault
    const int arena = arena_for(p);
    if (arena != -1) { std::printf("FAIL: %s: smash_arena_for = %d, want -1\n", what, arena); ++failures; }
    if (migrate_hint && migrate_hint(p) != 0) { std::printf("FAIL: %s: smash_migrate_hint granted a hint\n", what); ++failures; }
    if (hint_cold) hint_cold(p, 4096);
    if (hint_hot) hint_hot(p, 4096);
    int st = 0, cold = 0, rc = 0;
    if (page_info && page_info(p, &st, &cold, &rc) == 0) {
        std::printf("FAIL: %s: smash_page_info answered for it\n", what);
        ++failures;
    }
}
}  // namespace

int main() {
    arena_for = reinterpret_cast<int (*)(const void*)>(dlsym(RTLD_DEFAULT, "smash_arena_for"));
    migrate_hint = reinterpret_cast<int (*)(const void*)>(dlsym(RTLD_DEFAULT, "smash_migrate_hint"));
    hint_cold = reinterpret_cast<void (*)(void*, size_t)>(dlsym(RTLD_DEFAULT, "smash_hint_cold"));
    hint_hot = reinterpret_cast<void (*)(void*, size_t)>(dlsym(RTLD_DEFAULT, "smash_hint_hot"));
    page_info = reinterpret_cast<int (*)(const void*, int*, int*, int*)>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!arena_for) { std::fprintf(stderr, "FAIL: not running under libsmash\n"); return 1; }

    // smash's own blocks answer (so -1 below is not what every pointer gets).
    const bool large_only = std::getenv("SMASH_LARGE_ONLY") && std::atoi(std::getenv("SMASH_LARGE_ONLY")) != 0;
    void* big = std::malloc(4u << 20);
    void* small = std::malloc(100);
    if (!big || !small) return 2;
    if (arena_for(big) < 0) { std::printf("FAIL: a 4 MiB block has no arena\n"); ++failures; }
    if (!large_only && arena_for(small) < 0) { std::printf("FAIL: a 100 byte block has no arena\n"); ++failures; }

    // Foreign, canonical.
    int on_stack = 0;
    probe("stack", reinterpret_cast<uintptr_t>(&on_stack));
    void* ro = mmap(nullptr, 1 << 16, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void* none = mmap(nullptr, 1 << 16, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ro == MAP_FAILED || none == MAP_FAILED) { std::perror("mmap"); return 2; }
    probe("read-only mmap", reinterpret_cast<uintptr_t>(ro) + 128);
    probe("PROT_NONE mmap", reinterpret_cast<uintptr_t>(none) + 128);
    probe("text", reinterpret_cast<uintptr_t>(&main));
    probe("1<<47", uintptr_t{1} << 47);
    probe("2^48 - one page", (uintptr_t{1} << 48) - 4096);

    // At or above 2^48: outside the page map's address space.
    probe("1<<48", uintptr_t{1} << 48);
    probe("1<<52", uintptr_t{1} << 52);
    probe("tagged 0xa000000000000013", uintptr_t{0xa000000000000013ULL});
    probe("top bit only", uintptr_t{1} << 63);
    probe("all ones (aligned)", ~uintptr_t{0xfff});

    std::free(small);
    std::free(big);
    if (failures) { std::printf("%d failure(s)\n", failures); return 1; }
    std::puts("PASS");
    return 0;
}
