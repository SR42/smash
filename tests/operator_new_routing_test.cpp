// Linux: every operator new must record its own caller. A C++ program binds to
// _Znwm@GLIBCXX_3.4 & co., whose wrappers (src/linux_syscall_wrappers.cpp) once
// did not: smash then used the return address of the thread's previous malloc.
// All `new` sites shared one arena, and if that malloc came from ld.so, whose
// allocations smash hands to the system allocator, so did every later `new`
// (LevelDB: 90 MB in glibc's heap, never compressed).
//
// For each form: dlopen a library, so that ld.so allocates on this thread, then
// allocate from 16 call sites. All blocks must be smash's, in several arenas.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <new>
#include <utility>

static volatile uintptr_t g_sink;
constexpr int kSites = 16;
constexpr auto kAl = std::align_val_t{64};

template <int Form, int N>
__attribute__((noinline)) void* site() {
    void* p;
    if constexpr (Form == 0) p = ::operator new(256);
    else if constexpr (Form == 1) p = ::operator new[](256);
    else if constexpr (Form == 2) p = ::operator new(256, std::nothrow);
    else if constexpr (Form == 3) p = ::operator new[](256, std::nothrow);
    else if constexpr (Form == 4) p = ::operator new(256, kAl);
    else if constexpr (Form == 5) p = ::operator new[](256, kAl);
    else if constexpr (Form == 6) p = ::operator new(256, kAl, std::nothrow);
    else p = ::operator new[](256, kAl, std::nothrow);
    g_sink = reinterpret_cast<uintptr_t>(p) + N;  // no tail call, no folding
    return p;
}

using arena_fn = int (*)(const void*);

template <int Form, int... N>
bool check(arena_fn arena_for, std::integer_sequence<int, N...>) {
    static const char* const kName[] = {"new", "new[]", "new nothrow", "new[] nothrow", "new aligned",
                                        "new[] aligned", "new aligned nothrow", "new[] aligned nothrow"};
    void* (*const sites[])() = {site<Form, N>...};
    void* p[kSites];
    void* h = dlopen("libresolv.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!h) { fprintf(stderr, "FAIL: dlopen: %s\n", dlerror()); return false; }
    for (int i = 0; i < kSites; ++i) p[i] = sites[i]();
    dlclose(h);
    int owned = 0, distinct = 0;
    bool seen[256] = {};
    for (void* q : p) {
        const int a = arena_for(q);
        if (a < 0 || a > 255) continue;
        ++owned;
        if (!seen[a]) { seen[a] = true; ++distinct; }
    }
    const bool ok = owned == kSites && distinct >= 2;
    printf("%s %-22s owned=%d/%d distinct_arenas=%d\n", ok ? "ok  " : "FAIL", kName[Form], owned, kSites, distinct);
    return ok;
}

template <int... F>
bool all(arena_fn f, std::integer_sequence<int, F...>) {
    bool ok = true;
    ((ok &= check<F>(f, std::make_integer_sequence<int, kSites>{})), ...);
    return ok;
}

int main() {
    auto arena_for = reinterpret_cast<arena_fn>(dlsym(RTLD_DEFAULT, "smash_arena_for"));
    if (!arena_for) { fprintf(stderr, "FAIL: not running under libsmash\n"); return 1; }
    if (!all(arena_for, std::make_integer_sequence<int, 8>{})) return 1;
    puts("PASS");
    return 0;
}
