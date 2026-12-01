// compressor_shutdown_test.cpp — the coordinator must never wait on a helper
// that has exited or does not exist.
//
// Mode "exit-race": dispatch() reads running_ == true and publishes a work
// generation; stop() then clears running_; a helper that wakes only now sees
// running_ == false and returns without acking the generation. Before the
// fix the coordinator spun in dispatch() forever and stop()'s pthread_join
// hung the process at exit (seen once in ~550 valkey + smash runs). The
// SMASH_TEST_HOOKS "hold_helpers" switch makes every helper skip its ack
// until running_ is false, so the coordinator is deterministically parked in
// dispatch() when stop() runs.
//
// Mode "no-helpers": start()'s helper pthread_create fails (EAGAIN under
// thread exhaustion). start() kept active_workers_ at kCompressorWorkers, so
// the first tick's dispatch(1) waited for helper 0's ack before
// adaptWorkerCount() could clamp the count: the coordinator never finished a
// tick and stop() hung the same way.
//
// A watchdog thread turns a hang into a FAIL after kWatchdogSec.
#include "vm/vm_region.h"
#include "vm/page_state.h"
#include "compress/compress_store.h"
#include "compress/compress_engine.h"
#include "compress/compressor_thread.h"
#include "core/page_map.h"
#include "smash/config.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <pthread.h>
#include <unistd.h>

#ifndef SMASH_TEST_HOOKS
#error "compressor_shutdown_test needs -DSMASH_TEST_HOOKS"
#endif

using namespace smash;

namespace {
constexpr int kWatchdogSec = 20;
std::atomic<bool> g_stop_returned{false};
const char* g_mode = "";

void* watchdog(void*) {
    for (int i = 0; i < kWatchdogSec * 10; ++i) {
        if (g_stop_returned.load()) return nullptr;
        usleep(100 * 1000);
    }
    fprintf(stderr, "FAIL [%s]: CompressorThread::stop() did not return within %d s "
            "(coordinator waiting on a helper ack that never comes)\n", g_mode, kWatchdogSec);
    _exit(1);
}

// Poll (never a fixed sleep: macOS coalesces background timers) until pred()
// or timeout_s elapses.
template <class P> bool waitFor(P pred, int timeout_s) {
    for (int i = 0; i < timeout_s * 100; ++i) {
        if (pred()) return true;
        usleep(10 * 1000);
    }
    return pred();
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s exit-race|no-helpers\n", argv[0]); return 2; }
    g_mode = argv[1];
    const bool exit_race = strcmp(g_mode, "exit-race") == 0;
    const bool no_helpers = strcmp(g_mode, "no-helpers") == 0;
    if (!exit_race && !no_helpers) { fprintf(stderr, "unknown mode %s\n", g_mode); return 2; }
    if (kCompressorWorkers < 2) {
        fprintf(stderr, "SKIP: kCompressorWorkers=%d, dispatch never waits on helpers\n",
                kCompressorWorkers);
        return 0;
    }

    VmRegion vm;
    if (!vm.init(256 * kPageSize)) { fprintf(stderr, "FAIL: vm init\n"); return 1; }
    PageStateTable states; states.init(vm.totalPages());
    PageLockTable locks;   locks.init(vm.totalPages());
    CompressStore store;   store.init();
    CompressEngine engine; engine.init();
    PageMap page_map;      page_map.init();
    auto owner = std::make_unique<CompressorThread>();   // several MB: heap
    CompressorThread& ct = *owner;
    ct.init(&vm, &states, &locks, &store, &engine, &page_map);
    // tick() returns before any dispatch while no page is committed.
    constexpr size_t kPages = 16;
    auto* base = static_cast<volatile uint8_t*>(vm.allocatePages(kPages));
    if (!base) { fprintf(stderr, "FAIL: page alloc\n"); return 1; }
    const size_t first = vm.pageIndex(reinterpret_cast<uintptr_t>(base));
    for (size_t p = 0; p < kPages; ++p) {
        states.set(first + p, PageState::ACTIVE);
        base[p * kPageSize] = static_cast<uint8_t>(p);
    }

    if (exit_race) CompressorThread::s_test_hold_helpers_.store(true);
    if (no_helpers) CompressorThread::s_test_fail_helper_create_.store(true);
    ct.start();

    int failures = 0;
    if (exit_race) {
        // The coordinator's first tick publishes dispatch(1) to the held
        // helper and spins on its ack until stop() runs.
        if (!waitFor([] { return CompressorThread::s_test_dispatch_waits_.load() >= 1; }, 30)) {
            fprintf(stderr, "FAIL [%s]: coordinator never dispatched to helpers\n", g_mode);
            ++failures;
        }
    } else {
        // With no helpers the coordinator must still complete ticks, and run
        // them single-threaded (never wait on a helper).
        if (!waitFor([] { return CompressorThread::s_test_ticks_.load() >= 2; }, 30)) {
            fprintf(stderr, "FAIL [%s]: coordinator completed %llu ticks in 30 s "
                    "(stuck in dispatch waiting on a helper that was never created)\n",
                    g_mode, (unsigned long long)CompressorThread::s_test_ticks_.load());
            ++failures;
        }
        if (CompressorThread::s_test_dispatch_waits_.load() != 0) {
            fprintf(stderr, "FAIL [%s]: %llu dispatches waited on helpers, but none exist\n",
                    g_mode, (unsigned long long)CompressorThread::s_test_dispatch_waits_.load());
            ++failures;
        }
    }

    pthread_t wd;
    pthread_create(&wd, nullptr, watchdog, nullptr);
    ct.stop();
    g_stop_returned.store(true);
    pthread_join(wd, nullptr);

    if (failures) { fprintf(stderr, "compressor_shutdown [%s]: %d failures\n", g_mode, failures); return 1; }
    fprintf(stderr, "compressor_shutdown [%s]: OK (ticks=%llu dispatch_waits=%llu)\n", g_mode,
            (unsigned long long)CompressorThread::s_test_ticks_.load(),
            (unsigned long long)CompressorThread::s_test_dispatch_waits_.load());
    return 0;
}
