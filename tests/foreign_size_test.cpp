// foreign_size_test.cpp - size/ownership queries on pointers smash never returned.
//
// macOS documents malloc_size() as returning 0 for a pointer no zone owns, and
// system frameworks rely on it: CoreFoundation's binary-plist parser asks
// malloc_size() about objects that can be tagged pointers (top bit set on
// arm64, the payload in the other bits). Under smash, alloc8's malloc_size
// interposer asks xxowns(), which fell through to PageMap::get(). That indexed
// the radix L1 table with addr >> (page shift + L2 bits) and no bound, so any
// pointer at or above 2^kAddressBits read far past the table and took SIGBUS.
// Firefox's parent process died this way at startup in both malloc modes
// (HIServices TransformProcessType -> CFBinaryPlist -> malloc_size).
//
// Every probe below must return 0 (and the process must not fault). Run under
// DYLD_INSERT_LIBRARIES in full and large-only mode (tests/CMakeLists.txt).
#include <CoreFoundation/CoreFoundation.h>
#include <malloc/malloc.h>
#include <sys/mman.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>

static int failures = 0;

static void expectZero(const char* what, const void* p) {
    size_t s = malloc_size(p);
    std::printf("%-34s %p -> malloc_size=%zu\n", what, p, s);
    std::fflush(stdout);
    if (s != 0) {
        std::printf("FAIL: %s: expected 0\n", what);
        ++failures;
    }
}

int main() {
    // Foreign but canonical addresses.
    int on_stack = 0;
    expectZero("stack", &on_stack);
    void* ro = mmap(nullptr, 1 << 16, PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0);
    void* none = mmap(nullptr, 1 << 16, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (ro == MAP_FAILED || none == MAP_FAILED) { std::perror("mmap"); return 2; }
    expectZero("read-only mmap", static_cast<char*>(ro) + 128);
    expectZero("PROT_NONE mmap", static_cast<char*>(none) + 128);
    expectZero("text", reinterpret_cast<const void*>(&main));
    expectZero("1<<47", reinterpret_cast<const void*>(uintptr_t{1} << 47));

    // At or above 2^48: outside the page map's address space.
    expectZero("1<<48", reinterpret_cast<const void*>(uintptr_t{1} << 48));
    expectZero("tagged 0xa000000000000013", reinterpret_cast<const void*>(uintptr_t{0xa000000000000013ULL}));
    expectZero("top bit only", reinterpret_cast<const void*>(uintptr_t{1} << 63));
    expectZero("all ones (aligned)", reinterpret_cast<const void*>(~uintptr_t{0xf}));

    // A real CoreFoundation tagged pointer, when the runtime makes one.
    int v = 42;
    CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &v);
    if (reinterpret_cast<uintptr_t>(n) >> 48) {
        expectZero("CFNumber(42) tagged pointer", n);
    } else {
        std::printf("note: CFNumber(42) is not a tagged pointer here (%p)\n", (const void*)n);
    }
    CFRelease(n);

    // malloc_zone_from_ptr walks every zone's size() callback, ours included.
    if (malloc_zone_from_ptr(reinterpret_cast<const void*>(uintptr_t{0xa000000000000013ULL})) != nullptr) {
        std::printf("FAIL: malloc_zone_from_ptr(tagged) found a zone\n");
        ++failures;
    }

    // Sanity: a real allocation still sizes correctly.
    void* p = std::malloc(100);
    size_t ps = malloc_size(p);
    std::printf("%-34s %p -> malloc_size=%zu\n", "malloc(100)", p, ps);
    if (ps < 100) { std::printf("FAIL: malloc(100) sized %zu\n", ps); ++failures; }
    std::free(p);

    if (failures) { std::printf("%d failure(s)\n", failures); return 1; }
    std::puts("PASS");
    return 0;
}
