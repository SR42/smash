// test_start_stop_race.cpp — CompressorThread::stop() while start() is still
// under way on another thread.
//
// start() sets running_ in its first lines and creates the coordinator last,
// after the helpers and the node groups. A stop() in between saw running_,
// and joined a coordinator handle nothing had written yet: a null pthread_t,
// which glibc reads through. A process gets there when it exits while the
// thread that started compression is still in start(): exit()'s handlers
// call stop() on the main thread. (Found by the unit tests under
// ThreadSanitizer, eight at a time: test_integration, 75 of 192 runs.)
//
// Here one thread calls start(), and the main thread calls stop() the moment
// running() reads true. stop() must wait for start() and then stop what it
// started: afterwards the process has the threads it had before.
//
// Run with SMASH_NO_ATEXIT=1 (no exit hook pointing at this CompressorThread).
#include "vm/vm_region.h"
#include "vm/page_state.h"
#include "vm/fault_handler.h"
#include "compress/compress_store.h"
#include "compress/compress_engine.h"
#include "compress/compressor_thread.h"
#include "core/page_map.h"
#include "smash/config.h"

#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <memory>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

using namespace smash;

// Threads of this process, or -1 where there is no /proc to count them in.
static int threadCount() {
    DIR* d = opendir("/proc/self/task");
    if (!d) return -1;
    int n = 0;
    while (struct dirent* e = readdir(d))
        if (e->d_name[0] >= '0' && e->d_name[0] <= '9') ++n;
    closedir(d);
    return n;
}

// A joined thread stays in /proc for a moment after pthread_join returns
// (seen under load: 3 threads "before", 2 "after"). The count once it has
// read the same for 50 ms, or come down to `want`.
static int settledThreadCount(int want) {
    int n = threadCount(), same = 0;
    for (int i = 0; i < 500 && n >= 0 && n != want && same < 5; ++i) {   // at most 5 s
        usleep(10 * 1000);
        const int m = threadCount();
        same = m == n ? same + 1 : 0;
        n = m;
    }
    return n;
}

static void* starter(void* arg) {
    static_cast<CompressorThread*>(arg)->start();
    return nullptr;
}

int main() {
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

    // A thread made and joined before the count: a sanitizer's runtime
    // starts a thread of its own at the first pthread_create.
    pthread_t t;
    if (pthread_create(&t, nullptr, +[](void*) -> void* { return nullptr; }, nullptr) != 0) {
        fprintf(stderr, "FAIL: pthread_create\n");
        return 1;
    }
    pthread_join(t, nullptr);
    const int before = settledThreadCount(1);
    if (pthread_create(&t, nullptr, starter, &ct) != 0) { fprintf(stderr, "FAIL: pthread_create\n"); return 1; }
    while (!ct.running()) sched_yield();
    const int during = threadCount();
    ct.stop();                      // start() is some twenty pthread_creates from done
    pthread_join(t, nullptr);

    int failures = 0;
    if (ct.running()) {
        fprintf(stderr, "FAIL: still running after stop()\n");
        ++failures;
    }
    // Every thread start() made has been joined: a stop() that only returned
    // early would leave them (and the next stop() would be the one to join).
    const int after = settledThreadCount(before);
    if (before >= 0 && after != before) {
        fprintf(stderr, "FAIL: %d threads before start(), %d after stop()\n", before, after);
        ++failures;
    }
    ct.stop();                      // a second stop is a no-op
    if (failures) return 1;
    fprintf(stderr, "start_stop_race: stop() during start() OK (threads %d -> %d -> %d)\n",
            before, during, after);
    return 0;
}
