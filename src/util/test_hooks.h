// smash/src/util/test_hooks.h — fork / restore fault injection for
// tests/fork_restore_race_test.cpp.
//
// The struct is plain shared state; the test reaches the library's instance
// through the exported smash_test_hooks() (smash_heap.cpp), which exists only
// in libsmash_testhooks (-DSMASH_TEST_HOOKS). The shipped libsmash compiles
// none of the hook call sites.
#pragma once

#include <atomic>
#include <cstdint>

#ifdef SMASH_TEST_HOOKS
#include <unistd.h>
#endif

struct SmashTestHooks {
    // Restorer stall: a restore of page `stall_page` at site `stall_where`
    // (kWhereFault: handleFault, kWherePrefetch: prefetchPage) parks at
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
    // tests/guard_settle_retry_test.cpp: the syscall guard's window. Right
    // after the guard's SECOND `settled` check of page `guard_window_page`
    // (the one after its read-touch; smash_heap.h), with the check's answer
    // already taken, `guard_window_cb(page)` runs once (the test frees and
    // decommits the page there), then the guard goes on with that answer.
    std::atomic<uintptr_t> guard_window_page{0};
    std::atomic<void (*)(uintptr_t)> guard_window_cb{nullptr};
    std::atomic<int> guard_window_checks{0};
    std::atomic<int> guard_window_fired{0};
    // tests/ext_eagain_test.cpp: an ioctl on ext_uffd_ fails EAGAIN while an
    // event (a raw discard) is unread.
    //   rm_delay_us:    the event reader sleeps this long after its poll
    //                   wakes, before it takes the gate and reads: the
    //                   discarding thread stays blocked and every ext ioctl
    //                   meanwhile fails EAGAIN.
    //   ext_mismatch:   the reclaim's shadow verify of an ext page always
    //                   reports a write (the frame must be MOVEd back).
    //   ext_moved_cb:   called (page lock held) once an ext page's frame has
    //                   been MOVEd out by a reclaim, before the verify.
    std::atomic<uint32_t> rm_delay_us{0};
    std::atomic<int> ext_mismatch{0};
    std::atomic<void (*)(uintptr_t)> ext_moved_cb{nullptr};
    //   twin_reg_fail:  the next this-many re-registers of a twin range
    //                   after its drop "fail" (compressor_thread.h dropTwin):
    //                   the range stays unregistered.
    std::atomic<int> twin_reg_fail{0};
};

#ifdef SMASH_TEST_HOOKS
namespace smash {
inline SmashTestHooks& testHooks() {
    static SmashTestHooks h;
    return h;
}
enum : int { kWhereFault = 1, kWherePrefetch = 2 };
enum : int { kPointRestored = 1, kPointReleased = 2 };

inline void testNoteRestored(uintptr_t page) {
    auto& h = testHooks();
    if (h.watch_page.load(std::memory_order_relaxed) == page)
        h.watch_restored.fetch_add(1, std::memory_order_seq_cst);
}
// Async-signal-safe (atomics + usleep): called from the fault handler.
inline void testStall(int where, int point, uintptr_t page) {
    auto& h = testHooks();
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
        usleep(10);
    }
}
// End of SmashHeap::lock().
inline void testForkHold() {
    auto& h = testHooks();
    if (!h.fork_hold.exchange(0)) return;
    h.fork_held.store(1, std::memory_order_seq_cst);
    for (int i = 0; i < 100000 && !h.watch_restored.load(std::memory_order_seq_cst); ++i)
        usleep(10);  // 1 s cap
    usleep(50000);
    h.fork_hold_saw_restore.store(h.watch_restored.load(std::memory_order_seq_cst), std::memory_order_seq_cst);
}
}  // namespace smash
#endif
