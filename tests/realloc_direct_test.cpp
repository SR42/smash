// A direct-mapped block that realloc grows where it is must be mapped for
// every page smash records for it.
//
// Blocks of 16 KiB to 1 MiB are direct mappings in full mode, and a freed one
// is kept in the block cache, whose sizes lie on a grid (8 steps per power of
// two: 17 pages is 18 there). resizeInPlace rounded the new page count to the
// grid and then grew the mapping to the size asked for, so a block grown in
// place to 17 pages was recorded as 18. The page behind it was nobody's or
// somebody else's: freed, the block took that page with it when the cache
// unmapped it, and whoever had it faulted on an address that is not mapped,
// or a 2-page block next to it grew into the hole and the two overlapped
// (test_soak, about one 20 s run in 65).
//
// The test puts a block right below a mapping of its own, unmaps that so the
// address space behind the block is free, grows the block in place and asks
// the kernel whether the page past the size asked for is mapped. If it is not
// (the block's record is the only way to tell whose it should be), the test
// maps a page of its own there, frees the block and waits for the cache's
// purge: the page must survive.
//
// Preloaded, full mode. Exit 77 where no block could be grown in place.

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

namespace {

constexpr size_t kPage = 4096;
int failures = 0;

void fail(const char* what, size_t pages) {
    std::fprintf(stderr, "FAIL: %s (grown to %zu pages)\n", what, pages);
    ++failures;
}

// By address, not by pointer: one of the questions is about a block that
// has been freed.
bool mapped(uintptr_t addr) {
    unsigned char v;
    return mincore(reinterpret_cast<void*>(addr), kPage, &v) == 0 || errno != ENOMEM;
}
bool mapped(const void* p) { return mapped(reinterpret_cast<uintptr_t>(p)); }

unsigned char pat(size_t off) { return static_cast<unsigned char>(1 + (off / 96) % 239); }

double nowSec() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

// A 10-page block with `room` free pages of address space right behind it,
// or nullptr. The kernel hands out addresses downwards, so a block mapped
// right after a mapping of ours ends where that begins, unless the mapping
// went into a gap that has no room below it (the first one does: the gap an
// aligned arena reservation leaves at its end) or smash mapped something of
// its own in between (it does while it starts up). A miss keeps both, the
// mapping to fill its gap and the block so that the next one is a new
// mapping and not this one out of the cache; neither is touched, so they
// cost address space only.
unsigned char* blockWithRoomBehind(size_t room) {
    constexpr size_t kOld = 10 * kPage - 100;
    for (int attempt = 0; attempt < 512; ++attempt) {
        void* y = mmap(nullptr, room * kPage, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (y == MAP_FAILED) return nullptr;
        auto* x = static_cast<unsigned char*>(std::malloc(kOld));
        if (!x) return nullptr;
        if (x + 10 * kPage == static_cast<unsigned char*>(y)) {
            munmap(y, room * kPage);
            for (size_t j = 0; j < kOld; ++j) x[j] = pat(j);
            return x;
        }
    }
    return nullptr;
}

// Returns 1 when the scenario arose, 0 when no block could be grown in place.
int growTo(size_t pages) {
    constexpr size_t kOld = 10 * kPage - 100;
    unsigned char* x = blockWithRoomBehind(pages + 8);
    if (!x) { std::printf("  %zu pages: no block with free address space behind it\n", pages); return 0; }
    const size_t new_size = pages * kPage - 100;
    auto* q = static_cast<unsigned char*>(std::realloc(x, new_size));
    if (!q) { fail("realloc returned null", pages); return 1; }
    for (size_t j = 0; j < kOld; ++j)
        if (q[j] != pat(j)) { fail("realloc lost the block's bytes", pages); break; }
    if (q != x) {   // moved: nothing to ask
        std::printf("  %zu pages: realloc moved the block\n", pages);
        std::free(q);
        return 0;
    }
    for (size_t j = kOld; j < new_size; ++j) q[j] = pat(j);

    for (size_t p = 0; p < pages; ++p)
        if (!mapped(q + p * kPage)) { fail("a page inside the size asked for is not mapped", pages); break; }

    // The page past the size asked for. Mapped: the block's own (its mapping
    // was grown that far), nothing to do. Not mapped: it must not be the
    // block's either, so a page of ours there has to outlive the block.
    unsigned char* behind = q + pages * kPage;
    if (mapped(behind)) {
        std::printf("  %zu pages: grown in place, the page behind is mapped\n", pages);
        std::free(q);
        return 1;
    }
    std::printf("  %zu pages: grown in place, the page behind is free\n", pages);
    void* n = mmap(behind, kPage, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (n != behind) {   // a thread of smash's took it meanwhile, or an old kernel
        if (n != MAP_FAILED) munmap(n, kPage);
        std::printf("  %zu pages: could not map the page behind\n", pages);
        std::free(q);
        return 0;
    }
    // The page is this test's own from here on: named through what mmap
    // returned, not through the block's pointer.
    auto* mine = static_cast<unsigned char*>(n);
    std::memset(mine, 0x5a, kPage);
    const uintptr_t block_addr = reinterpret_cast<uintptr_t>(q);
    std::free(q);
    // The cache unmaps an idle block after 2 compressor ticks (of 1 s). The
    // wait ends early when the block's address is seen unmapped; that is
    // not required, because smash may map something of its own there within
    // the same tick (seen once in three runs), and 5 s is the verdict then.
    const double end = nowSec() + 5.0;
    bool gone = false, purged = false;
    while (nowSec() < end && !gone && !purged) {
        usleep(50 * 1000);
        gone = !mapped(mine);
        purged = !mapped(block_addr);
    }
    if (!gone && purged) {
        usleep(200 * 1000);
        gone = !mapped(mine);
    }
    if (gone) {
        fail("the freed block took the page behind it: a page mapped by the program was unmapped", pages);
    } else {
        for (size_t j = 0; j < kPage; ++j)
            if (mine[j] != 0x5a) { fail("the page behind the freed block was written", pages); break; }
        munmap(mine, kPage);
    }
    return 1;
}

}  // namespace

int main() {
    if (!dlsym(RTLD_DEFAULT, "smash_page_info")) {
        std::fprintf(stderr, "FAIL: not running under libsmash\n");
        return 1;
    }
    // A direct mapping is page-aligned; a block that is not is the slab's or
    // the system allocator's (large-only mode), and there is nothing to test.
    void* probe = std::malloc(10 * kPage - 100);
    const bool direct = probe && (reinterpret_cast<uintptr_t>(probe) % kPage) == 0;
    if (!direct) {
        std::printf("SKIP: a 40 KiB block is not a direct mapping in this mode\n");
        return 77;
    }
    // 17, 19 and 33 pages are off the cache's grid (18, 20, 36); 24 is on
    // it, and is the size whose page behind is free in a correct library:
    // there the test waits for the block's unmapping.
    const size_t targets[] = {17, 19, 33, 24};
    int arose = 0;
    for (size_t t : targets) arose += growTo(t);
    if (failures) return 1;
    if (!arose) {
        std::printf("SKIP: no block could be grown in place\n");
        return 77;
    }
    std::printf("realloc_direct_test: PASS (%d of %zu sizes grown in place)\n", arose,
                sizeof targets / sizeof targets[0]);
    return 0;
}
