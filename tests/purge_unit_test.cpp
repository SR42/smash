// purge_unit_test.cpp - SMASH_PURGE_UNIT_KIB: a sub-arena's aged free runs go
// back to the system in whole aligned units (agents/design-subarenas.md).
//
// The purger used to give back every aged free page, a piece of a huge page as
// well as a whole one, which splits the huge page under the blocks next to it.
// With a unit of 2 MiB only the whole aligned 2 MiB inside a free run go.
//
//   purge_unit_test units    what goes and what stays of one run, calloc over
//                            both, and pieces that become a unit when the
//                            block next to them is freed
//   purge_unit_test off      the same block with no unit set: all of it goes
//   purge_unit_test cap      pieces smaller than a unit still obey
//                            SMASH_DIRTY_MAX_MIB
//   purge_unit_test crowd    more such pieces than one purge looks at must not
//                            keep a large run from going back
//
// The arena starts on a 2 MiB boundary, so an address says where a unit starts.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <sched.h>
#include <unistd.h>
#include <vector>

#define CHECK(cond, ...)                         \
    do {                                         \
        if (!(cond)) {                           \
            std::printf("FAIL: " __VA_ARGS__);   \
            std::printf("\n");                   \
            return 1;                            \
        }                                        \
    } while (0)

using Info = int (*)(uint64_t*, uint64_t*);
static Info info;
static constexpr size_t kMiB = 1u << 20, kKiB = 1u << 10;
static const size_t kPage = static_cast<size_t>(sysconf(_SC_PAGESIZE));

static size_t dirtyKiB() {
    uint64_t d = 0, p = 0;
    info(&d, &p);
    return d / kKiB;
}

static bool waitDirty(size_t kib, int ms) {
    for (int i = 0; i < ms / 5; ++i) {
        if (dirtyKiB() == kib) return true;
        usleep(5000);
    }
    return dirtyKiB() == kib;
}

// Resident KiB of [p, p + len), from the page map: freed memory is only looked at.
static size_t residentKiB(const char* p, size_t len) {
    const int fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return ~size_t{0};
    size_t n = 0;
    for (size_t off = 0; off < len; off += kPage) {
        uint64_t e = 0;
        const off_t at = static_cast<off_t>((reinterpret_cast<uintptr_t>(p) + off) / kPage * 8);
        if (pread(fd, &e, 8, at) != 8) { close(fd); return ~size_t{0}; }
        n += e >> 63;
    }
    close(fd);
    return n * kPage / kKiB;
}

// pad [0, 1), block [1, 6.5), guard [6.5, 7.5) MiB from a 2 MiB boundary: the
// block holds the units [2, 4) and [4, 6), 1 MiB before them and 0.5 after.
static int units(bool on) {
    constexpr size_t kBlock = 5 * kMiB + 512 * kKiB;
    auto* pad = static_cast<char*>(std::malloc(kMiB));
    auto* block = static_cast<char*>(std::malloc(kBlock));
    auto* guard = static_cast<char*>(std::malloc(kMiB));
    CHECK(pad && block && guard, "malloc failed");
    CHECK(reinterpret_cast<uintptr_t>(pad) % (2 * kMiB) == 0, "the first block is not on a 2 MiB boundary: %p", pad);
    CHECK(block == pad + kMiB && guard == block + kBlock, "not neighbours: %p %p %p", pad, block, guard);
    std::memset(pad, 0xAA, kMiB);
    std::memset(block, 0xBB, kBlock);
    std::memset(guard, 0xCC, kMiB);

    std::free(block);
    CHECK(dirtyKiB() == kBlock / kKiB, "%zu KiB dirty right after the free", dirtyKiB());
    const size_t stays = on ? 1536 : 0;
    CHECK(waitDirty(stays, 5000), "%zu KiB dirty, expected %zu", dirtyKiB(), stays);
    usleep(400000);   // many sweeps later the pieces are still there
    CHECK(dirtyKiB() == stays, "%zu KiB dirty some sweeps later, expected %zu", dirtyKiB(), stays);
    const size_t head = residentKiB(block, kMiB), mid = residentKiB(block + kMiB, 4 * kMiB),
                 tail = residentKiB(block + 5 * kMiB, 512 * kKiB);
    std::printf("resident of 1024 + 4096 + 512 KiB: %zu, %zu, %zu\n", head, mid, tail);
    CHECK(mid == 0, "%zu KiB of the whole units are still resident", mid);
    CHECK(head == (on ? 1024 : 0) && tail == (on ? 512 : 0), "the pieces: %zu and %zu KiB resident", head, tail);

    // The run is one again: dirty, clean, dirty. calloc must clear it.
    auto* c = static_cast<unsigned char*>(std::calloc(1, kBlock));
    CHECK(c == reinterpret_cast<unsigned char*>(block), "calloc did not take the run back: %p, %p", c, block);
    for (size_t i = 0; i < kBlock; ++i) CHECK(c[i] == 0, "calloc byte %zu reads %#x", i, c[i]);
    CHECK(dirtyKiB() == 0, "%zu KiB dirty after the block took them all", dirtyKiB());
    if (on) {
        std::memset(c, 0xDD, kBlock);
        std::free(c);
        CHECK(waitDirty(1536, 5000), "%zu KiB dirty the second time", dirtyKiB());
        // The pad completes the unit [0, 2); the guard completes none.
        std::free(pad);
        CHECK(waitDirty(512, 5000), "%zu KiB dirty after the block before was freed, expected 512", dirtyKiB());
        for (size_t i = 0; i < kMiB; ++i)
            CHECK(guard[i] == static_cast<char>(0xCC), "guard byte %zu changed", i);
    }
    return 0;
}

// 24 free pieces of 1 MiB between blocks in use, against a cap of 8 MiB.
static int cap() {
    char* p[48];
    for (auto& q : p) CHECK((q = static_cast<char*>(std::malloc(kMiB))), "malloc failed");
    for (int i = 0; i < 48; ++i) std::memset(p[i], i + 1, kMiB);
    for (int i = 0; i < 48; i += 2) std::free(p[i]);
    CHECK(waitDirty(8192, 5000), "%zu KiB dirty in pieces smaller than a unit; the cap is 8192", dirtyKiB());
    usleep(400000);
    CHECK(dirtyKiB() == 8192, "%zu KiB dirty some sweeps later, expected 8192", dirtyKiB());
    for (int i = 1; i < 48; i += 2)
        for (size_t k = 0; k < kMiB; k += 512) CHECK(p[i][k] == i + 1, "block %d changed at %zu", i, k);
    return 0;
}

// 400 pieces, more than the 256 runs one purge takes on, then an 8 MiB run.
static int crowd() {
    std::vector<char*> p(800);
    for (auto& q : p) CHECK((q = static_cast<char*>(std::malloc(kMiB))), "malloc failed");
    auto* big = static_cast<char*>(std::malloc(8 * kMiB));
    auto* guard = static_cast<char*>(std::malloc(kMiB));
    CHECK(big && guard, "malloc failed");
    for (size_t i = 0; i < p.size(); i += 2) std::free(p[i]);
    usleep(400000);
    const size_t pieces = dirtyKiB();
    CHECK(pieces == 400 * 1024, "%zu KiB dirty in 400 pieces of 1 MiB", pieces);
    std::free(big);
    for (int i = 0; i < 1000 && dirtyKiB() > pieces + 2048; ++i) usleep(5000);
    CHECK(dirtyKiB() <= pieces + 2048, "an 8 MiB run is still held behind 400 pieces: %zu KiB dirty", dirtyKiB());
    return 0;
}

int main(int argc, char** argv) {
    info = reinterpret_cast<Info>(dlsym(RTLD_DEFAULT, "smash_subarena_info"));
    if (!info) { std::printf("FAIL: not running under libsmash\n"); return 1; }
    // One CPU, so one sub-arena serves every block.
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(sched_getcpu(), &set);
    CHECK(sched_setaffinity(0, sizeof(set), &set) == 0, "cannot pin");
    const char* what = argc > 1 ? argv[1] : "";
    int rc = 2;
    if (!std::strcmp(what, "units")) rc = units(true);
    else if (!std::strcmp(what, "off")) rc = units(false);
    else if (!std::strcmp(what, "cap")) rc = cap();
    else if (!std::strcmp(what, "crowd")) rc = crowd();
    if (rc == 0) std::printf("PASS\n");
    return rc;
}
