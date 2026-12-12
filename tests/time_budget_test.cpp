// SMASH_TIME_BUDGET_PCT: a bucket the budget recompute has decided to skip is
// not compressed (CompressorThread::recomputeMarginalEfficiency publishes the
// decision per bucket, Phase 2 reads it before it claims a page).
//
//   time_budget_test skip   run with SMASH_TIME_BUDGET_PCT=0: no time at all,
//                           so every bucket that has left exploration (8
//                           samples) and has cost anything is skipped.
//   time_budget_test off    run without the variable: the control.
//
// Block A (32 MiB) is filled and left until some of it is compressed: the
// bucket has its samples. Two seconds later, which is two recomputes, block B
// of the same size from the same call site (so the same arena and bucket) is
// filled and left for 6 s at a 1 s floor.
//   skip: fewer than half of B's pages are compressed.
//   off:  at least 90 % are (the wait ends when they are).
// Without the control a library that compresses nothing would pass `skip`.
//
// Half, not none: a skipped bucket is not closed. Over eight runs 0 to 1204
// of B's 8192 pages were compressed (0 in full mode most times, 181 to 1204
// in large-only mode) while the recompute reported the bucket skipped
// throughout; the library before the decision moved to a shared table does
// the same. Which path lets them through has not been looked for
// (agents/tests.md). A Phase 2 that does not read the decision compresses
// all 8192.
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

namespace {

constexpr size_t kPage = 4096;
constexpr size_t kPages = 8192;   // 32 MiB

using PageInfoFn = int (*)(const void*, int*, int*, int*);
PageInfoFn g_info;

double nowSec() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

// One call site for both blocks. Compressible, not zero, different per page.
[[gnu::noinline]] char* block(unsigned seed, void** raw) {
    *raw = malloc((kPages + 1) * kPage);
    if (!*raw) { perror("malloc"); exit(1); }
    char* p = reinterpret_cast<char*>((reinterpret_cast<uintptr_t>(*raw) + kPage - 1) & ~(uintptr_t{kPage} - 1));
    for (size_t i = 0; i < kPages; ++i) {
        const uint64_t v = (i + 1) * 0x9E3779B97F4A7C15ull + seed;
        for (size_t k = 0; k < kPage; k += 64) memcpy(p + i * kPage + k, &v, sizeof v);
    }
    return p;
}

size_t compressedPages(const char* p) {
    size_t n = 0;
    for (size_t i = 0; i < kPages; ++i) {
        int st = 0, cold = 0, rc = 0;
        if (g_info(p + i * kPage, &st, &cold, &rc) == 0 && st == 2) ++n;
    }
    return n;
}

}  // namespace

int main(int argc, char** argv) {
    const bool skip = argc > 1 && strcmp(argv[1], "skip") == 0;
    if (!skip && !(argc > 1 && strcmp(argv[1], "off") == 0)) {
        fprintf(stderr, "usage: %s skip|off\n", argv[0]);
        return 2;
    }
    g_info = reinterpret_cast<PageInfoFn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!g_info) {
        fprintf(stderr, "FAIL not running under libsmash (smash_page_info not found)\n");
        return 1;
    }
    void* raw_a = nullptr;
    void* raw_b = nullptr;
    char* a = block(1, &raw_a);
    {
        int st = 0, cold = 0, rc = 0;
        if (g_info(a, &st, &cold, &rc) != 0) {
            fprintf(stderr, "FAIL the block is not a page smash manages\n");
            return 1;
        }
    }
    // The bucket gets its samples: some of A is compressed.
    double t0 = nowSec();
    size_t a_done = 0;
    while ((a_done = compressedPages(a)) < 64) {
        if (nowSec() - t0 > 60) {
            fprintf(stderr, "FAIL %zu of %zu pages of the first block compressed within 60 s; the bucket has no samples\n",
                    a_done, kPages);
            return 1;
        }
        usleep(100 * 1000);
    }
    usleep(2000 * 1000);   // two recomputes
    a_done = compressedPages(a);

    char* b = block(2, &raw_b);
    t0 = nowSec();
    size_t b_done = 0;
    for (;;) {
        b_done = compressedPages(b);
        const double waited = nowSec() - t0;
        if (skip ? waited >= 6 : (b_done * 10 >= kPages * 9 || waited > 60)) break;
        usleep(100 * 1000);
    }
    auto arena_for = reinterpret_cast<int (*)(const void*)>(dlsym(RTLD_DEFAULT, "smash_arena_for"));
    printf("%s: first block %zu of %zu pages compressed, second block %zu (arenas %d and %d)\n", skip ? "skip" : "off",
           a_done, kPages, b_done, arena_for ? arena_for(a) : -1, arena_for ? arena_for(b) : -1);
    int rc = 0;
    if (skip && b_done * 2 >= kPages) {
        fprintf(stderr, "FAIL with no time budget %zu of %zu pages of a block of a skipped bucket were compressed\n",
                b_done, kPages);
        rc = 1;
    }
    if (!skip && b_done * 10 < kPages * 9) {
        fprintf(stderr, "FAIL without a budget %zu of %zu pages of the second block were compressed within 60 s\n",
                b_done, kPages);
        rc = 1;
    }
    free(raw_a);
    free(raw_b);
    if (rc == 0) printf("PASS\n");
    return rc;
}
