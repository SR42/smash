// A fault slot's decompression context is built when the slot is first used,
// and a thread comes back to its own slot (CompressorThread::slotDCtx,
// acquireFaultSlot; the first from upstream #153).
//
// Each of the 128 slots has a 95 KB zstd context. Built at start, as they
// were, they made 3.1 MiB of every process resident; built at first use but
// with the slot scan starting at a rotating offset, as it did, one thread
// restoring pages builds all 128 in its first 128 faults. So:
//
//   1. before the program has had anything restored, fewer than half the
//      slots have a context (the compressor's threads take a slot too, for
//      the reclaim phase's compare: 3 on the 8-CPU dev box);
//   2. one thread faulting back 2000 pages one at a time adds its own, and
//      no more than kSlack for whatever compressor thread first took a slot
//      meanwhile (1 measured, or 0);
//   3. eight threads each faulting back 500 pages at the same time add at
//      most 2 each (a thread whose own slot another holds takes the next).
//
// Preloaded; SMASH_PREFETCH=off so that every page is a fault of its own.
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

namespace {

constexpr size_t kPage = 4096;
constexpr int kThreads = 8;
constexpr size_t kMainPages = 2000;
constexpr size_t kThreadPages = 500;
constexpr uint64_t kSlack = 6;

using PageInfoFn = int (*)(const void*, int*, int*, int*);
using SlotInfoFn = int (*)(uint64_t*, uint64_t*);
PageInfoFn g_info;
SlotInfoFn g_slots;

double nowSec() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

unsigned char want(size_t page, unsigned seed) { return static_cast<unsigned char>(((page * 7 + seed) & 0xff) | 1); }

char* block(size_t pages, unsigned seed, void** raw) {
    *raw = malloc((pages + 1) * kPage);
    if (!*raw) { perror("malloc"); exit(1); }
    char* p = reinterpret_cast<char*>((reinterpret_cast<uintptr_t>(*raw) + kPage - 1) & ~(uintptr_t{kPage} - 1));
    for (size_t i = 0; i < pages; ++i) memset(p + i * kPage, want(i, seed), kPage);
    return p;
}

size_t compressedPages(const char* p, size_t pages) {
    size_t n = 0;
    for (size_t i = 0; i < pages; ++i) {
        int st = 0, cold = 0, rc = 0;
        if (g_info(p + i * kPage, &st, &cold, &rc) == 0 && st == 2) ++n;
    }
    return n;
}

uint64_t g_total;
uint64_t built() {
    uint64_t b = 0;
    if (g_slots(&g_total, &b) != 0) { fprintf(stderr, "FAIL smash_fault_slot_info: compression is not set up\n"); exit(1); }
    return b;
}

// One byte of every page, in order: `wrong` counts the pages that do not hold
// what was written.
size_t faultBack(const char* p, size_t pages, unsigned seed) {
    size_t wrong = 0;
    for (size_t i = 0; i < pages; ++i)
        wrong += static_cast<unsigned char>(p[i * kPage + 100]) != want(i, seed);
    return wrong;
}

struct Arg {
    const char* p;
    unsigned seed;
    size_t wrong;
};
pthread_barrier_t g_go;

void* reader(void* v) {
    Arg* a = static_cast<Arg*>(v);
    pthread_barrier_wait(&g_go);
    a->wrong = faultBack(a->p, kThreadPages, a->seed);
    return nullptr;
}

}  // namespace

int main() {
    g_info = reinterpret_cast<PageInfoFn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    g_slots = reinterpret_cast<SlotInfoFn>(dlsym(RTLD_DEFAULT, "smash_fault_slot_info"));
    if (!g_info || !g_slots) {
        fprintf(stderr, "FAIL not running under libsmash (smash_fault_slot_info not found)\n");
        return 1;
    }
    void* raw[kThreads + 1];
    char* mainBlock = block(kMainPages, 1, &raw[0]);
    Arg args[kThreads];
    for (int t = 0; t < kThreads; ++t) args[t] = Arg{block(kThreadPages, 10u + t, &raw[t + 1]), 10u + t, 0};
    {
        int st = 0, cold = 0, rc = 0;
        if (g_info(mainBlock, &st, &cold, &rc) != 0) {
            fprintf(stderr, "FAIL the block is not a page smash manages\n");
            return 1;
        }
    }
    const double t0 = nowSec();
    for (;;) {
        size_t done = compressedPages(mainBlock, kMainPages) == kMainPages;
        for (int t = 0; t < kThreads; ++t) done += compressedPages(args[t].p, kThreadPages) == kThreadPages;
        if (done == kThreads + 1) break;
        if (nowSec() - t0 > 60) {
            fprintf(stderr, "FAIL the blocks were not compressed within 60 s (%zu of %zu pages of the first)\n",
                    compressedPages(mainBlock, kMainPages), kMainPages);
            return 1;
        }
        usleep(100 * 1000);
    }

    int rc = 0;
    const uint64_t at_start = built();
    printf("contexts built before any restore: %llu of %llu\n", static_cast<unsigned long long>(at_start),
           static_cast<unsigned long long>(g_total));
    if (at_start * 2 >= g_total) {
        fprintf(stderr, "FAIL %llu of %llu fault slots have a context before anything was restored\n",
                static_cast<unsigned long long>(at_start), static_cast<unsigned long long>(g_total));
        rc = 1;
    }

    size_t wrong = faultBack(mainBlock, kMainPages, 1);
    const size_t left = compressedPages(mainBlock, kMainPages);
    const uint64_t after_one = built();
    printf("after one thread faulted back %zu pages: %llu\n", kMainPages, static_cast<unsigned long long>(after_one));
    if (left != 0) {
        // Nothing was restored through a fault: the scenario did not arise.
        fprintf(stderr, "FAIL %zu pages still compressed after reading them\n", left);
        rc = 1;
    }
    if (after_one < 1 || after_one > at_start + 1 + kSlack) {
        fprintf(stderr, "FAIL one thread's %zu faults: %llu contexts built, %llu before (at most %llu more expected)\n",
                kMainPages, static_cast<unsigned long long>(after_one), static_cast<unsigned long long>(at_start),
                static_cast<unsigned long long>(1 + kSlack));
        rc = 1;
    }

    pthread_barrier_init(&g_go, nullptr, kThreads);
    pthread_t th[kThreads];
    for (int t = 0; t < kThreads; ++t)
        if (pthread_create(&th[t], nullptr, reader, &args[t]) != 0) { perror("pthread_create"); return 1; }
    for (int t = 0; t < kThreads; ++t) {
        pthread_join(th[t], nullptr);
        wrong += args[t].wrong;
    }
    const uint64_t after_all = built();
    printf("after %d more threads faulted back %zu pages each: %llu\n", kThreads, kThreadPages,
           static_cast<unsigned long long>(after_all));
    if (after_all > after_one + 2u * kThreads + kSlack) {
        fprintf(stderr, "FAIL %d threads' faults: %llu contexts built, %llu before (at most %llu more expected)\n",
                kThreads, static_cast<unsigned long long>(after_all), static_cast<unsigned long long>(after_one),
                static_cast<unsigned long long>(2u * kThreads + kSlack));
        rc = 1;
    }
    if (wrong) {
        fprintf(stderr, "FAIL %zu pages came back with the wrong contents\n", wrong);
        rc = 1;
    }
    for (void* r : raw) free(r);
    if (rc == 0) printf("PASS\n");
    return rc;
}
