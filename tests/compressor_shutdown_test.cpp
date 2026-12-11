// compressor_shutdown_test.cpp — the coordinator never waits for a helper
// that will not answer, and stop() joins each thread once.
//
// From upstream #143, where a process hung at exit once in about 550 valkey
// runs: a helper that woke after stop() had cleared running_ left its loop
// without answering the dispatch in flight, the coordinator waited for it
// for ever, and stop()'s join of the coordinator never returned. This
// branch's helpers end on helpers_exit_, which stop() sets only after it has
// joined the coordinator, so the hang was not here; nothing showed that,
// though. The modes, each with the switch (SMASH_TEST_HOOKS, compiled into
// this binary only) that makes its moment arrive every time:
//
//   exit-race    a woken helper gets to its work only once stop() has
//                cleared running_ (test_hold_helpers_). It must still do the
//                work and answer: the coordinator is parked in dispatch().
//   no-helpers   start() creates no helper (test_fail_helper_create_, a
//                pthread_create that returns EAGAIN). The first tick runs
//                before adaptWorkerCount() has capped the worker count, so
//                start() must: ticks complete, and no dispatch wakes a
//                helper.
//   double-stop  two threads in stop() at once, both past the check of
//                running_ (test_hold_stop_). One joins; the other returns.
//   restart      stop() and then start() on the same compressor. The new
//                helpers must not find the old exit flag set: they would
//                leave at once, and the first dispatch would wait for them.
//
//   no-coordinator  start() cannot create the coordinator. It must end and
//                join the helpers and node threads it made (the process has
//                the threads it had before), and a later start() must run.
//
// A watchdog turns a hang into a FAIL after kWatchdogSec. Run with
// SMASH_NO_ATEXIT=1 (no exit hook pointing at this CompressorThread).
#include "vm/vm_region.h"
#include "vm/page_state.h"
#include "vm/fault_handler.h"
#include "compress/compress_store.h"
#include "compress/compress_engine.h"
#include "compress/compressor_thread.h"
#include "core/page_map.h"
#include "smash/config.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <memory>
#include <pthread.h>
#include <unistd.h>

#ifndef SMASH_TEST_HOOKS
#error "compressor_shutdown_test needs -DSMASH_TEST_HOOKS"
#endif

using namespace smash;

namespace {
constexpr int kWatchdogSec = 30;
std::atomic<bool> g_done{false};
std::atomic<const char*> g_stage{"setup"};
const char* g_mode = "";

void* watchdog(void*) {
    for (int i = 0; i < kWatchdogSec * 10; ++i) {
        if (g_done.load()) return nullptr;
        usleep(100 * 1000);
    }
    fprintf(stderr, "FAIL [%s]: hung in \"%s\" for %d s\n", g_mode, g_stage.load(), kWatchdogSec);
    _exit(1);
}

// Poll, never one fixed sleep (macOS coalesces background timers), until
// pred() or timeout_s.
template <class P> bool waitFor(P pred, int timeout_s) {
    for (int i = 0; i < timeout_s * 100; ++i) {
        if (pred()) return true;
        usleep(10 * 1000);
    }
    return pred();
}

// Threads of this process, or -1 where there is no /proc to count them in;
// once the count has read the same for 50 ms or come down to `want` (a
// joined thread stays listed for a moment).
int threadCount() {
    DIR* d = opendir("/proc/self/task");
    if (!d) return -1;
    int n = 0;
    while (struct dirent* e = readdir(d))
        if (e->d_name[0] >= '0' && e->d_name[0] <= '9') ++n;
    closedir(d);
    return n;
}
int settledThreadCount(int want) {
    int n = threadCount(), same = 0;
    for (int i = 0; i < 500 && n >= 0 && n != want && same < 5; ++i) {
        usleep(10 * 1000);
        const int m = threadCount();
        same = m == n ? same + 1 : 0;
        n = m;
    }
    return n;
}

void* stopper(void* arg) {
    static_cast<CompressorThread*>(arg)->stop();
    return nullptr;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s exit-race|no-helpers|double-stop|restart|no-coordinator\n",
                argv[0]);
        return 2;
    }
    g_mode = argv[1];
    const bool exit_race = strcmp(g_mode, "exit-race") == 0;
    const bool no_helpers = strcmp(g_mode, "no-helpers") == 0;
    const bool double_stop = strcmp(g_mode, "double-stop") == 0;
    const bool restart = strcmp(g_mode, "restart") == 0;
    const bool no_coord = strcmp(g_mode, "no-coordinator") == 0;
    if (!exit_race && !no_helpers && !double_stop && !restart && !no_coord) {
        fprintf(stderr, "unknown mode %s\n", g_mode);
        return 2;
    }
    if (kCompressorWorkers < 2 && !double_stop) {
        fprintf(stderr, "SKIP: kCompressorWorkers=%d, a dispatch never wakes a helper\n",
                kCompressorWorkers);
        return 77;
    }

    // Two workers in every tick: left to itself the count settles at one
    // for a heap this small, and no dispatch after the first tick would
    // wake a helper (the restart would then prove nothing).
    if (restart || no_coord) setenv("SMASH_TEST_WORKERS", "2", 1);

    VmRegion vm;
    if (!vm.init(256 * kPageSize)) { fprintf(stderr, "FAIL: vm init\n"); return 1; }
    PageStateTable states; states.init(vm.totalPages());
    PageLockTable locks;   locks.init(vm.totalPages());
    CompressStore store;   store.init();
    CompressEngine engine; engine.init();
    PageMap page_map;      page_map.init();
    vm::FaultHandler fault_handler;
    auto owner = std::make_unique<CompressorThread>();   // several MB: heap
    CompressorThread& ct = *owner;
    ct.init(&vm, &states, &locks, &store, &engine, &page_map, &fault_handler);
    // A tick with no committed page returns before any dispatch.
    constexpr size_t kPages = 16;
    auto* base = static_cast<volatile uint8_t*>(vm.allocatePages(kPages));
    if (!base) { fprintf(stderr, "FAIL: page alloc\n"); return 1; }
    const size_t first = vm.pageIndex(reinterpret_cast<uintptr_t>(base));
    for (size_t p = 0; p < kPages; ++p) {
        states.set(first + p, PageState::ACTIVE);
        base[p * kPageSize] = static_cast<uint8_t>(p);
    }

    pthread_t wd;
    if (pthread_create(&wd, nullptr, watchdog, nullptr) != 0) {
        fprintf(stderr, "FAIL: pthread_create\n");
        return 1;
    }

    if (exit_race) ct.test_hold_helpers_.store(true);
    if (no_helpers) ct.test_fail_helper_create_.store(true);
    if (no_coord) ct.test_fail_coord_create_.store(true);
    const int threads_before = settledThreadCount(2);   // main and the watchdog
    g_stage.store("start()");
    ct.start();

    int failures = 0;
    auto waits = [&] { return (unsigned long long)ct.test_dispatch_waits_.load(); };
    auto ticks = [&] { return (unsigned long long)ct.test_ticks_.load(); };
    if (exit_race) {
        // The first tick's dispatch wakes the held helper and the
        // coordinator parks until it answers, which is after stop() below.
        g_stage.store("waiting for the first dispatch");
        if (!waitFor([&] { return waits() >= 1; }, 20)) {
            fprintf(stderr, "FAIL [%s]: no dispatch woke a helper in 20 s\n", g_mode);
            ++failures;
        }
        if (ticks() != 0) {
            fprintf(stderr, "FAIL [%s]: a tick completed with its helper held "
                    "(the scenario did not arise)\n", g_mode);
            ++failures;
        }
        g_stage.store("stop() with a dispatch waiting for a helper");
        ct.stop();
    } else if (no_helpers) {
        g_stage.store("waiting for two ticks with no helper");
        if (!waitFor([&] { return ticks() >= 2; }, 20)) {
            fprintf(stderr, "FAIL [%s]: %llu ticks completed in 20 s "
                    "(a dispatch is waiting for a helper that was never created)\n",
                    g_mode, ticks());
            ++failures;
        }
        if (waits() != 0) {
            fprintf(stderr, "FAIL [%s]: %llu dispatches woke helpers, and there are none\n",
                    g_mode, waits());
            ++failures;
        }
        g_stage.store("stop()");
        ct.stop();
    } else if (double_stop) {
        g_stage.store("waiting for a tick");
        if (!waitFor([&] { return ticks() >= 1; }, 20)) {
            fprintf(stderr, "FAIL [%s]: no tick in 20 s\n", g_mode);
            ++failures;
        }
        ct.test_hold_stop_.store(true);
        pthread_t a, b;
        if (pthread_create(&a, nullptr, stopper, &ct) != 0 ||
            pthread_create(&b, nullptr, stopper, &ct) != 0) {
            fprintf(stderr, "FAIL: pthread_create\n");
            return 1;
        }
        // Both have read running_ set and stand before the claim.
        g_stage.store("waiting for both stop() calls");
        if (!waitFor([&] { return ct.test_stop_waiting_.load() == 2; }, 20)) {
            fprintf(stderr, "FAIL [%s]: %u of 2 stop() calls got past the check of running_ "
                    "(the scenario did not arise)\n", g_mode, ct.test_stop_waiting_.load());
            ++failures;
        }
        ct.test_hold_stop_.store(false);
        g_stage.store("two stop() calls at once");
        pthread_join(a, nullptr);
        pthread_join(b, nullptr);
        if (ct.test_stop_joins_.load() != 1) {
            fprintf(stderr, "FAIL [%s]: %u stop() calls went on to join the threads, want 1\n",
                    g_mode, ct.test_stop_joins_.load());
            ++failures;
        }
    } else if (no_coord) {
        if (ct.running()) {
            fprintf(stderr, "FAIL [%s]: running with no coordinator\n", g_mode);
            ++failures;
        }
        const int after = settledThreadCount(threads_before);
        if (threads_before >= 0 && after != threads_before) {
            fprintf(stderr, "FAIL [%s]: %d threads before start(), %d after it failed\n",
                    g_mode, threads_before, after);
            ++failures;
        }
        ct.stop();   // nothing to stop
        ct.test_fail_coord_create_.store(false);
        g_stage.store("start() after the failed one");
        ct.start();
        g_stage.store("waiting for ticks after the failed start()");
        if (!waitFor([&] { return ticks() >= 2 && waits() >= 1; }, 20)) {
            fprintf(stderr, "FAIL [%s]: after the failed start(): %llu ticks, %llu dispatches "
                    "that woke a helper\n", g_mode, ticks(), waits());
            ++failures;
        }
        g_stage.store("stop()");
        ct.stop();
        const int end = settledThreadCount(threads_before);
        if (threads_before >= 0 && end != threads_before) {
            fprintf(stderr, "FAIL [%s]: %d threads before start(), %d after stop()\n",
                    g_mode, threads_before, end);
            ++failures;
        }
    } else {
        g_stage.store("waiting for a tick");
        if (!waitFor([&] { return ticks() >= 1 && waits() >= 1; }, 20)) {
            fprintf(stderr, "FAIL [%s]: before the restart: %llu ticks, %llu dispatches "
                    "that woke a helper\n", g_mode, ticks(), waits());
            ++failures;
        }
        g_stage.store("first stop()");
        ct.stop();
        const unsigned long long t0 = ticks(), w0 = waits();
        g_stage.store("second start()");
        ct.start();
        g_stage.store("waiting for ticks after the restart");
        if (!waitFor([&] { return ticks() >= t0 + 2 && waits() > w0; }, 20)) {
            fprintf(stderr, "FAIL [%s]: after the restart: %llu ticks (%llu before), %llu "
                    "dispatches that woke a helper (%llu before)\n",
                    g_mode, ticks(), t0, waits(), w0);
            ++failures;
        }
        g_stage.store("second stop()");
        ct.stop();
    }
    if (ct.running()) {
        fprintf(stderr, "FAIL [%s]: still running after stop()\n", g_mode);
        ++failures;
    }
    g_done.store(true);
    pthread_join(wd, nullptr);

    if (failures) {
        fprintf(stderr, "compressor_shutdown [%s]: %d failures\n", g_mode, failures);
        return 1;
    }
    fprintf(stderr, "compressor_shutdown [%s]: OK (ticks=%llu, dispatches that woke a helper=%llu)\n",
            g_mode, ticks(), waits());
    return 0;
}
