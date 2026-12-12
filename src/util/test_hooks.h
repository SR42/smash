// smash/src/util/test_hooks.h — fork / restore fault injection for
// tests/fork_restore_race_test.cpp.
//
// From upstream #165. The struct is plain shared state; the test reaches the
// library's instance through the exported smash_test_hooks() (smash_heap.cpp),
// which exists only in libsmash_testhooks (-DSMASH_TEST_HOOKS). The shipped
// libsmash compiles none of the hook call sites. On this branch the instance
// is a member of the compressor (CompressorThread::test_fork_), like its
// other hooks, and the functions below take it.
#pragma once

#include <atomic>
#include <cstdint>

#ifdef SMASH_TEST_HOOKS
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#endif

struct SmashTestHooks {
    // Restorer stall: a restore of page `stall_page` at site `stall_where`
    // (kWhereFault: handleFault, kWherePrefetch: prefetchPage, kWhereDrain:
    // drainCompressedLocked, the restore of a hint, a pin or a hold) parks at
    // `stall_point` until `stall_release` (or the fork gate drains it, or
    // 10 s pass). kPointRestored: page restored (accessible), blob still
    // held; kPointReleased: blob released and compressed_[] cleared, state
    // not yet ACTIVE.
    std::atomic<uintptr_t> stall_page{0};
    std::atomic<int> stall_where{0};
    std::atomic<int> stall_point{0};
    std::atomic<int> stall_reached{0};
    std::atomic<int> stall_release{0};
    std::atomic<int> stall_drained{0};    // stalls the fork gate let through
    std::atomic<int> stall_timed_out{0};  // stalls that hit the 10 s cap
    // Forker hold: the next SmashHeap::lock() (fork prepare, every allocator
    // lock taken) sets fork_held and parks until a restore of `watch_page`
    // has made it accessible (or 1 s), then 50 ms more, then lets fork() go.
    std::atomic<int> fork_hold{0};
    std::atomic<int> fork_held{0};
    std::atomic<int> fork_hold_saw_restore{0};  // watch_restored when the hold let fork() go
    // Restores of `watch_page` that made it accessible (handleFault /
    // prefetchPage), counted right after restorePageContents succeeds.
    std::atomic<uintptr_t> watch_page{0};
    std::atomic<int> watch_restored{0};
    // Set while the fork prepare waits for in-flight restores (fork gate).
    std::atomic<int> gate_draining{0};
};

#ifdef SMASH_TEST_HOOKS
namespace smash {
enum : int { kWhereFault = 1, kWherePrefetch = 2, kWhereDrain = 3 };   // 3: this branch's quiet restore
// A raw system call on Linux: these run in the fault handler.
inline void testSleepUs(unsigned us) {
#if defined(__linux__)
    struct timespec ts{static_cast<time_t>(us / 1000000u), static_cast<long>(us % 1000000u) * 1000L};
    syscall(SYS_nanosleep, &ts, nullptr);
#else
    usleep(us);
#endif
}
enum : int { kPointRestored = 1, kPointReleased = 2 };

inline void testNoteRestored(SmashTestHooks& h, uintptr_t page) {
    if (h.watch_page.load(std::memory_order_relaxed) == page)
        h.watch_restored.fetch_add(1, std::memory_order_seq_cst);
}
// Async-signal-safe (atomics and a sleep): called from the fault handler.
inline void testStall(SmashTestHooks& h, int where, int point, uintptr_t page) {
    if (h.stall_page.load(std::memory_order_relaxed) != page ||
        h.stall_where.load(std::memory_order_relaxed) != where ||
        h.stall_point.load(std::memory_order_relaxed) != point)
        return;
    uintptr_t expect = page;
    if (!h.stall_page.compare_exchange_strong(expect, 0)) return;  // one stall per arm
    h.stall_reached.fetch_add(1, std::memory_order_seq_cst);
    for (int i = 0;; ++i) {
        if (h.stall_release.load(std::memory_order_seq_cst)) break;
        if (h.gate_draining.load(std::memory_order_seq_cst)) {
            h.stall_drained.fetch_add(1, std::memory_order_seq_cst);
            break;
        }
        if (i >= 1000000) {  // 10 s cap
            h.stall_timed_out.fetch_add(1, std::memory_order_seq_cst);
            break;
        }
        testSleepUs(10);
    }
}
// End of SmashHeap::lock().
inline void testForkHold(SmashTestHooks& h) {
    if (!h.fork_hold.exchange(0)) return;
    h.fork_held.store(1, std::memory_order_seq_cst);
    // 1 s at most, by the clock (a 10 us sleep takes 60: counted, upstream's
    // 100000 of them were 6 s).
    struct timespec t0{}, t{};
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (!h.watch_restored.load(std::memory_order_seq_cst)) {
        clock_gettime(CLOCK_MONOTONIC, &t);
        if ((t.tv_sec - t0.tv_sec) * 1000000000L + (t.tv_nsec - t0.tv_nsec) >= 1000000000L) break;
        testSleepUs(10);
    }
    testSleepUs(50000);
    h.fork_hold_saw_restore.store(h.watch_restored.load(std::memory_order_seq_cst), std::memory_order_seq_cst);
}
}  // namespace smash
#endif
