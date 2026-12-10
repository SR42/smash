// release_lockfree_test.cpp - freeing memory whose pages are still ACTIVE
// does not take their page locks (from upstream #102), and the compressor
// does not go on to compress a page that was freed under it.
//
//   release_lockfree_test held
//     A thread holds the lock of one page of a 4 MiB block for 600 ms
//     (smash_debug_hold_page_lock: what a thread in the fault handler or a
//     compressor thread does). free() of the block must not wait for it,
//     and must leave every page EMPTY.
//   release_lockfree_test claim   (SMASH_TEST_CLAIM_DELAY_US=200000, timeout 1 s,
//                                  SMASH_READ_CHECK=0 so that a cold page is
//                                  still ACTIVE when the compressor takes it)
//     The compressor sleeps 200 ms with the lock of each page it has found
//     ACTIVE and is about to claim. The block is freed while compression is
//     under way, so some compressor thread is asleep on a page of it. The
//     free must not wait, and once the sleepers are awake every page must
//     still be EMPTY: a sleeper that marks its page COMPRESSING goes on to
//     compress a page that is free.
// Run preloaded, large-only mode.
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <thread>
#include <unistd.h>

namespace {

using info_fn = int (*)(const void*, int*, int*, int*);
using hold_fn = int (*)(const void*, unsigned);
info_fn g_info;
hold_fn g_hold;
constexpr size_t kBlock = size_t{4} << 20, kPage = 4096, kPages = kBlock / kPage;

int stateOf(const void* p) {
    int st = -1, c = 0, r = 0;
    return g_info(p, &st, &c, &r) == 0 ? st : -1;
}

double msSince(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

unsigned char* makeBlock() {
    auto* b = static_cast<unsigned char*>(std::malloc(kBlock));
    if (!b) return nullptr;
    for (size_t i = 0; i < kBlock; ++i) b[i] = static_cast<unsigned char>((i >> 6) * 7 + 1);
    if (stateOf(b) != 1) {
        std::fprintf(stderr, "FAIL: the block is not in the arena, or not ACTIVE (state %d)\n", stateOf(b));
        std::free(b);
        return nullptr;
    }
    return b;
}

// Pages of the block at `base` that are not EMPTY (the block has been
// freed; its addresses are only looked up, never touched).
size_t notEmpty(uintptr_t base, int* example) {
    size_t n = 0;
    for (size_t p = 0; p < kPages; ++p) {
        const int st = stateOf(reinterpret_cast<const void*>(base + p * kPage));
        if (st != 0) { ++n; *example = st; }
    }
    return n;
}

int runHeld() {
    // The compressor must have started, or the release is the bulk path of
    // a process that never had one.
    std::thread([] {}).join();
    std::thread([] {}).join();
    usleep(200000);
    unsigned char* b = makeBlock();
    if (!b) return 1;
    const uintptr_t base = reinterpret_cast<uintptr_t>(b);
    std::thread holder([b] { g_hold(b + kBlock / 4, 600); });
    usleep(100000);   // the holder has the lock by now
    const auto t0 = std::chrono::steady_clock::now();
    std::free(b);
    const double ms = msSince(t0);
    int example = 0;
    const size_t left = notEmpty(base, &example);
    holder.join();
    std::printf("release_lockfree held: free() of 4 MiB with one page lock held for 600 ms took %.1f ms; %zu "
                "pages not EMPTY\n", ms, left);
    int failures = 0;
    if (ms > 250.0) { std::fprintf(stderr, "FAIL: free() waited for a page lock on a page that is ACTIVE\n"); ++failures; }
    if (left) { std::fprintf(stderr, "FAIL: %zu freed pages are not EMPTY (state %d)\n", left, example); ++failures; }
    return failures;
}

int runClaim() {
    unsigned char* b = makeBlock();
    if (!b) return 1;
    // Wait for the first page of the block to leave ACTIVE: compression of
    // the block is under way, and its threads sleep on the pages they take
    // next.
    int waited = 0;
    bool started = false;
    for (; waited < 60000 && !started; waited += 5) {
        usleep(5000);
        for (size_t p = 0; p < kPages && !started; ++p) started = stateOf(b + p * kPage) != 1;
    }
    if (!started) { std::fprintf(stderr, "FAIL: no page of the block was compressed in 60 s\n"); return 1; }
    usleep(20000);   // into the sleepers' next 200 ms
    size_t active = 0;
    for (size_t p = 0; p < kPages; ++p) active += stateOf(b + p * kPage) == 1;
    const uintptr_t base = reinterpret_cast<uintptr_t>(b);
    const auto t0 = std::chrono::steady_clock::now();
    std::free(b);
    const double ms = msSince(t0);
    usleep(700000);   // every sleeper has woken, and those of the next round too
    int example = 0;
    const size_t left = notEmpty(base, &example);
    std::printf("release_lockfree claim: compression started after %d ms; %zu of %zu pages still ACTIVE at the "
                "free, which took %.1f ms; %zu pages not EMPTY 700 ms later\n", waited, active, kPages, ms, left);
    int failures = 0;
    if (active < kPages / 2) { std::fprintf(stderr, "FAIL: the block was mostly compressed before the free: nothing to race\n"); ++failures; }
    if (ms > 150.0) { std::fprintf(stderr, "FAIL: free() waited for a compressor thread asleep on an ACTIVE page\n"); ++failures; }
    if (left) {
        std::fprintf(stderr, "FAIL: %zu pages of the freed block were taken by the compressor (state %d)\n", left, example);
        ++failures;
    }
    return failures;
}

}  // namespace

int main(int argc, char** argv) {
    g_info = reinterpret_cast<info_fn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    g_hold = reinterpret_cast<hold_fn>(dlsym(RTLD_DEFAULT, "smash_debug_hold_page_lock"));
    if (!g_info || !g_hold) {
        std::fprintf(stderr, "FAIL: smash_page_info or smash_debug_hold_page_lock not found (not running under libsmash)\n");
        return 1;
    }
    const bool claim = argc > 1 && std::strcmp(argv[1], "claim") == 0;
    const int failures = claim ? runClaim() : runHeld();
    if (failures) { std::fprintf(stderr, "release_lockfree: %d failure(s)\n", failures); return 1; }
    std::printf("release_lockfree: all tests passed\n");
    return 0;
}
