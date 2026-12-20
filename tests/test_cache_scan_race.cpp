// From upstream #201.
// The compressor's cached-slot scan (ThreadCache::markCachedLanes) reads
// every thread's cache lanes while their owners push and pop them. Each
// store to a lane's slots and count, on the owner side (lean malloc / free,
// refill, drain, reset) and the scan's OR, must be an atomic access: a plain
// store there is a C++ data race, which the compiler may tear or split, and
// a torn slot value the scan reads in a tick in which an owner operation
// also drops the stale bit leaves a cached slot unheld
// (model/SmashAllocScan.tla, _tornread_buggy).
//
// Worker threads churn small blocks through their caches (lean pops and
// pushes, refills, drains, stale-lane settles) while scanner threads run
// the scan in a tight loop next to the compressor's own. Checked:
//   - under ThreadSanitizer (the CI stress job builds this test with
//     -fsanitize=thread): no data race between the scan and the owners
//     (before the fix: ThreadCache::deallocate's plain slot store raced the
//     scan's load; refill, drainAll and reset wrote the lane plainly too);
//   - every slot value the scan reads is a block address (inside the heap's
//     arena, 8-byte aligned), never a torn value;
//   - every block a worker gets is written first by the kernel (Linux: a
//     getrandom syscall into it) without EFAULT, and its contents survive.
#include "smash_heap.h"
#include "smash/config.h"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <pthread.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif

using namespace smash;

static SmashHeap* g_heap = nullptr;
static std::atomic<bool> g_stop{false};
static std::atomic<uint64_t> g_bad_slot{0}, g_slots_seen{0}, g_scans{0};
static std::atomic<uint64_t> g_efault{0}, g_corrupt{0}, g_null{0}, g_kwrites{0};

static void* scannerThread(void*) {
    const uintptr_t base = g_fast_span_table.base;
    const uintptr_t size = g_fast_span_table.size;
    uint64_t seen = 0, bad = 0, scans = 0;
    while (!g_stop.load(std::memory_order_relaxed)) {
        ThreadCache::markCachedLanes([&](uintptr_t p, size_t sz) {
            ++seen;
            const bool in_arena = size == 0 || (p - base) < size;
            if (!in_arena || (p & 7) != 0 || sz == 0) {
                if (bad < 4) fprintf(stderr, "FAIL: scan read slot value %#lx (size %zu)\n",
                                     static_cast<unsigned long>(p), sz);
                ++bad;
            }
        });
        ++scans;
    }
    g_slots_seen.fetch_add(seen);
    g_bad_slot.fetch_add(bad);
    g_scans.fetch_add(scans);
    return nullptr;
}

// The block's first write comes from the kernel, as in glibc's
// pthread_getattr_np. 0 on success, else errno.
static int kernelFirstWrite(void* p, size_t n) {
#if defined(__linux__) && defined(SYS_getrandom)
    const long r = syscall(SYS_getrandom, p, n, 0);
    return r < 0 ? errno : 0;
#else
    std::memset(p, 0x5a, n);
    return 0;
#endif
}

struct Args { int id; int iters; };

static void* workerThread(void* arg) {
    auto* a = static_cast<Args*>(arg);
    g_heap->threadInit();
    // Sizes from several classes; the held count crosses the lane depth so
    // pops, pushes, refills and drains all happen.
    static const size_t kSizes[] = {16, 32, 48, 64, 96, 128, 256, 512};
    constexpr int kNumSizes = sizeof(kSizes) / sizeof(kSizes[0]);
    constexpr int kHeld = 40;
    void* held[kHeld] = {};
    uint8_t tagv[kHeld] = {};
    uint32_t rng = 0x9e3779b9u * static_cast<uint32_t>(a->id + 1);
    for (int it = 0; it < a->iters; ++it) {
        rng = rng * 1664525u + 1013904223u;
        const int j = static_cast<int>(rng >> 8) % kHeld;
        const size_t sz = kSizes[(rng >> 20) % kNumSizes];
        if (held[j]) {
            const auto* b = static_cast<const uint8_t*>(held[j]);
            if (b[0] != tagv[j]) g_corrupt.fetch_add(1, std::memory_order_relaxed);
            g_heap->free(held[j]);
            held[j] = nullptr;
            continue;
        }
        void* p = g_heap->malloc(sz);
        if (!p) { g_null.fetch_add(1, std::memory_order_relaxed); continue; }
        if (kernelFirstWrite(p, 16) == EFAULT) g_efault.fetch_add(1, std::memory_order_relaxed);
        g_kwrites.fetch_add(1, std::memory_order_relaxed);
        tagv[j] = static_cast<uint8_t>(it);
        static_cast<uint8_t*>(p)[0] = tagv[j];
        held[j] = p;
    }
    for (int j = 0; j < kHeld; ++j) g_heap->free(held[j]);
    g_heap->threadCleanup();
    return nullptr;
}

int main(int argc, char** argv) {
    // As test_contention: a heap of the test's own, used through its
    // methods (the full path: the same pops, pushes, refills and drains as
    // the lean entries make, by the same loads and stores).
    alignas(SmashHeap) static char heap_buf[sizeof(SmashHeap)];
    g_heap = new (heap_buf) SmashHeap();
    g_heap->threadInit();

    const int iters = argc > 1 ? std::atoi(argv[1]) : 200000;
    constexpr int kWorkers = 6;
    constexpr int kScanners = 2;
    pthread_t w[kWorkers], s[kScanners];
    Args args[kWorkers];
    for (int i = 0; i < kScanners; ++i) pthread_create(&s[i], nullptr, scannerThread, nullptr);
    // Several rounds of threads: a finished thread's cache is reset and
    // pooled, and the next thread reuses it while the scan reads it.
    for (int round = 0; round < 3; ++round) {
        for (int i = 0; i < kWorkers; ++i) {
            args[i] = {round * kWorkers + i, iters};
            pthread_create(&w[i], nullptr, workerThread, &args[i]);
        }
        for (int i = 0; i < kWorkers; ++i) pthread_join(w[i], nullptr);
    }
    g_stop.store(true);
    for (int i = 0; i < kScanners; ++i) pthread_join(s[i], nullptr);

    fprintf(stderr,
            "cache_scan_race: %llu scans, %llu slots read, %llu bad; %llu kernel first writes, "
            "%llu EFAULT, %llu corrupt, %llu null\n",
            (unsigned long long)g_scans.load(), (unsigned long long)g_slots_seen.load(),
            (unsigned long long)g_bad_slot.load(), (unsigned long long)g_kwrites.load(),
            (unsigned long long)g_efault.load(), (unsigned long long)g_corrupt.load(),
            (unsigned long long)g_null.load());
    const bool ok = g_bad_slot.load() == 0 && g_efault.load() == 0 && g_corrupt.load() == 0 &&
                    g_null.load() == 0 && g_scans.load() > 0 && g_slots_seen.load() > 0;
    fprintf(stderr, "cache_scan_race: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
