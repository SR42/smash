// large_stagger_test.cpp - SMASH_LARGE_STAGGER=1: compressible blocks start at
// different offsets in their first page (SmashHeap::allocateLarge).
//
// Every such block used to start on a page boundary, so the arrays a program
// walks together all had the same low 12 address bits at the same index.
// Staggered, a block starts 256 to 3840 bytes in and holds 3840 bytes more
// than was asked for. The pointer the program has is then not the span's
// base, which is what can go wrong: realloc in place (its page count, and the
// neighbour behind it), usable size, alignment, and free of the whole run.
//
//   1. 30 blocks of 1 MiB: every offset a multiple of 256, none 0, at least
//      15 different ones; usable size what was asked for; each block holds
//      its bytes to the last one with all the others written
//   2. realloc: the same size and a few bytes either way keep the pointer;
//      blocks grown and shrunk in random steps keep their bytes and do not
//      touch their neighbours'
//   3. posix_memalign: 64 and 256 staggered and aligned, 512, 4096 and 2 MiB
//      as asked
//   4. calloc reads zero in a block that was written before
//   5. what is freed goes back: rounds of allocate, realloc and free leave the
//      arena's used pages where they were after the first round
//   6. blocks left idle are compressed and read back right, then freed
//   7. below SMASH_LARGE_ALLOC_VM_THRESHOLD nothing is staggered
//
// STAGGER_EXPECT=off: without the variable all blocks start on a page.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <malloc.h>
#include <set>
#include <unistd.h>
#include <vector>

namespace {
constexpr size_t kMiB = 1u << 20;
int failures = 0;
void fail(const char* what) { std::printf("FAIL: %s\n", what); ++failures; }

uint64_t word(uint64_t seed, size_t i) { return (seed << 40) ^ (i >> 6) * 0x9E3779B97F4A7C15ull; }
struct Block {
    unsigned char* p;
    size_t n;
    uint64_t seed;
    void fill(size_t from = 0) {
        for (size_t i = from; i < n; ++i) p[i] = static_cast<unsigned char>(word(seed, i / 8) >> (i % 8 * 8));
    }
    size_t wrong(size_t len) const {
        size_t bad = 0;
        for (size_t i = 0; i < len; ++i) bad += p[i] != static_cast<unsigned char>(word(seed, i / 8) >> (i % 8 * 8));
        return bad;
    }
};
size_t inPage(const void* p) { return reinterpret_cast<uintptr_t>(p) & 4095; }
unsigned rnd() { static unsigned r = 20261228; r = r * 1103515245u + 12345u; return r >> 8; }
}  // namespace

int main() {
    auto in_arena = reinterpret_cast<int (*)(const void*)>(dlsym(RTLD_DEFAULT, "smash_in_arena"));
    auto arena = reinterpret_cast<int (*)(size_t*, size_t*)>(dlsym(RTLD_DEFAULT, "smash_shared_arena_info"));
    auto info = reinterpret_cast<int (*)(const void*, int*, int*, int*)>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!in_arena || !arena || !info) { std::printf("FAIL: not running under libsmash\n"); return 1; }
    const char* e = std::getenv("STAGGER_EXPECT");
    const bool on = !(e && !std::strcmp(e, "off"));
    const char* lo = std::getenv("SMASH_LARGE_ONLY");
    const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));

    // 1. offsets, sizes, contents
    std::vector<Block> live;
    std::set<size_t> offsets;
    for (uint64_t i = 0; i < 30; ++i) {
        Block b{static_cast<unsigned char*>(std::malloc(kMiB)), kMiB, i + 1};
        if (!b.p) { fail("malloc(1 MiB) returned null"); return 1; }
        if (!in_arena(b.p)) { fail("a 1 MiB block is not in the arena"); return 1; }
        if (malloc_usable_size(b.p) != kMiB) fail("usable size is not the size asked for");
        offsets.insert(inPage(b.p));
        b.fill();
        live.push_back(b);
    }
    size_t bad = 0;
    for (const Block& b : live) bad += b.wrong(b.n);
    if (bad) fail("a block lost bytes to another");
    std::printf("large_stagger: 30 blocks of 1 MiB start at %zu different offsets in their page\n", offsets.size());
    if (!on) {
        if (offsets.size() != 1 || *offsets.begin() != 0) fail("a block is not on a page boundary with the variable unset");
    } else {
        if (offsets.size() < 15) fail("fewer than 15 different offsets");
        for (size_t o : offsets) if (o == 0 || o % 256) { fail("an offset that is 0 or no multiple of 256"); break; }
    }

    // 2. realloc: in place where nothing needs to move
    for (size_t k = 0; k < live.size(); k += 3) {
        Block& b = live[k];
        for (size_t n : {b.n, b.n - 1, b.n - 200, b.n}) {
            auto* q = static_cast<unsigned char*>(std::realloc(b.p, n));
            if (q != b.p) { fail("realloc by a few bytes moved a block"); b.p = q; }
            if (malloc_usable_size(q) != n) fail("usable size after realloc is not the size asked for");
        }
        b.n = kMiB;
        b.fill(b.n - 200);
    }
    // Every block grows and shrinks among written neighbours.
    size_t kept = 0, steps = 0;
    for (int round = 0; round < 12; ++round) {
        for (Block& b : live) {
            const size_t n = kMiB + rnd() % (2 * kMiB);
            auto* q = static_cast<unsigned char*>(std::realloc(b.p, n));
            if (!q) { fail("realloc returned null"); return 1; }
            kept += q == b.p;
            ++steps;
            const size_t old = b.n;
            b.p = q;
            b.n = n;
            if (malloc_usable_size(q) != n) fail("usable size after realloc is not the size asked for");
            b.fill(old < n ? old : n);
        }
        for (const Block& b : live) bad += b.wrong(b.n);
        if (bad) { fail("realloc lost bytes, or wrote over a neighbour"); break; }
    }
    std::printf("large_stagger: %zu of %zu reallocs in place, %zu wrong bytes\n", kept, steps, bad);
    if (!kept) fail("no realloc stayed in place");

    // 3. aligned blocks
    for (size_t align : {size_t{64}, size_t{256}, size_t{512}, size_t{4096}, 2 * kMiB}) {
        size_t off0 = 0;
        for (int i = 0; i < 8; ++i) {
            void* p = nullptr;
            if (posix_memalign(&p, align, kMiB + 8) != 0) { fail("posix_memalign failed"); break; }
            if (reinterpret_cast<uintptr_t>(p) % align) fail("an aligned block is not aligned");
            off0 += inPage(p) == 0;
            std::memset(p, 1, kMiB + 8);
            std::free(p);
        }
        if (on && align <= 256 && off0) fail("a block of a small alignment is not staggered");
        if (align > 256 && off0 != 8) fail("a block of a large alignment is staggered");
    }

    // 4. calloc
    for (int i = 0; i < 8; ++i) {
        const size_t n = kMiB + static_cast<size_t>(i) * 5000;
        auto* d = static_cast<unsigned char*>(std::malloc(n));
        std::memset(d, 0xff, n);
        std::free(d);
        auto* z = static_cast<unsigned char*>(std::calloc(1, n));
        size_t dirty = 0;
        for (size_t k = 0; k < n; ++k) dirty += z[k] != 0;
        if (dirty) { fail("calloc handed out bytes that are not zero"); std::free(z); break; }
        std::free(z);
    }

    // 5. nothing leaks: the used pages less the free ones come back
    long first = 0, last = 0;
    for (int round = 0; round < 6; ++round) {
        std::vector<void*> v;
        for (int i = 0; i < 20; ++i) {
            void* p = std::malloc(kMiB + static_cast<size_t>(i) * 4096);
            static_cast<char*>(p)[0] = 1;
            if (i & 1) p = std::realloc(p, kMiB + static_cast<size_t>(i) * 3000 + 4000);
            v.push_back(p);
        }
        for (void* p : v) std::free(p);
        // The decommit queue drains in the background: wait for the figure.
        long now = 0;
        for (int w = 0; w < 60; ++w) {
            size_t used = 0, idle = 0;
            arena(&used, &idle);
            now = static_cast<long>(used) - static_cast<long>(idle);
            if (round && now <= first) break;
            usleep(50000);
        }
        if (!round) first = now;
        last = now;
    }
    std::printf("large_stagger: %ld arena pages in use after round 1, %ld after round 6\n", first, last);
    if (last > first + 5) fail("allocate, realloc and free leave pages behind");

    // 6. compressed and back
    const size_t kPages = live[0].n / ps - 2;
    size_t cold = 0;
    int waited = 0;
    for (; waited < 60000 && cold < kPages * 9 / 10; waited += 200) {
        usleep(200000);
        cold = 0;
        for (size_t i = 1; i <= kPages; ++i) {
            int st = 0, c = 0, r = 0;
            if (info(live[0].p + i * ps, &st, &c, &r) == 0 && st == 2) ++cold;
        }
    }
    std::printf("large_stagger: %zu of %zu pages compressed after %d ms\n", cold, kPages, waited);
    if (cold < kPages * 9 / 10) fail("an idle block was not compressed within 60 s");
    for (size_t k = 0; k < live.size(); k += 2) bad += live[k].wrong(live[k].n);
    if (bad) fail("a compressed block read back wrong");
    for (Block& b : live) std::free(b.p);   // half of them still compressed

    // 7. below the threshold (full mode: a mapping of its own)
    if (!(lo && lo[0] == '1')) {
        for (int i = 0; i < 8; ++i) {
            void* p = std::malloc(64u << 10);
            if (inPage(p)) fail("a 64 KiB block is staggered");
            std::free(p);
        }
    }
    if (failures) { std::printf("large_stagger: %d failure(s)\n", failures); return 1; }
    std::printf("large_stagger: all checks passed\n");
    return 0;
}
