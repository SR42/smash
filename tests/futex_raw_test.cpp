// Futex waiters that do not go through the pthread / semaphore wrappers
// (issue #147) must survive having their wait interrupted while the page
// holding the futex word is cold.
//
// An interrupted futex wait (SA_RESTART signal, SIGSTOP/SIGCONT group stop,
// ptrace attach/detach) is restarted by the kernel, which re-reads the futex
// word with get_user() before sleeping again. On a page smash reclaimed
// (uffd MISSING, or PROT_NONE) that read fails with EFAULT and no user-mode
// fault reaches smash's handler. #146 pins pages for the pthread / sem
// entry points; this test covers the rest:
//   raw     syscall(SYS_futex, FUTEX_WAIT_PRIVATE), untimed (ERESTARTSYS)
//   timed   syscall(SYS_futex, FUTEX_WAIT_BITSET_PRIVATE) with an absolute
//           timeout (ERESTART_RESTARTBLOCK -> restart_syscall)
//   waitv   syscall(SYS_futex_waitv) (Linux 5.16+)
//   atomic  C++20 std::atomic<int>::wait (libstdc++: syscall(SYS_futex))
// Each waiter's word is in a large (2 MiB) allocation, which is smash memory
// in both modes, and, in full mode, also in a small slab object.
//
// A waiter records every wait that returned EFAULT; std::atomic::wait throws
// (terminate) on one. The test waits until smash reclaims a neighbor page,
// interrupts every waiter with an SA_RESTART signal, a SIGSTOP/SIGCONT and a
// ptrace attach/detach, then wakes them and fails on any EFAULT.
//
// Usage: futex_raw_test [case,...]   (default: all cases). Linux only.
// Run under LD_PRELOAD with SMASH_COLD_TIMEOUT_SEC=1 SMASH_DEFER_PHASES_MS=0.

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <linux/futex.h>
#include <pthread.h>
#include <string>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_futex_waitv
#define SYS_futex_waitv 449
#endif
#ifndef FUTEX_32
#define FUTEX_32 2
#endif

namespace {

const size_t kPage = static_cast<size_t>(sysconf(_SC_PAGESIZE));

enum Kind { kRaw, kTimed, kWaitv, kAtomic };
const char* kNames[] = {"raw", "timed", "waitv", "atomic"};

struct futex_waitv_arg {
    uint64_t val;
    uint64_t uaddr;
    uint32_t flags;
    uint32_t reserved;
};

struct Waiter {
    std::atomic<int> word;     // the futex word; 0 = keep waiting
    Kind kind;
    std::atomic<int> efault;   // waits that returned EFAULT
    std::atomic<int> state;    // 1 = waiting, 2 = done
    std::atomic<pid_t> tid;
    pthread_t th;
};

void* waitMain(void* arg) {
    auto* w = static_cast<Waiter*>(arg);
    w->tid.store(static_cast<pid_t>(syscall(SYS_gettid)));
    w->state.store(1);
    while (w->word.load() == 0) {
        long r = 0;
        switch (w->kind) {
        case kRaw:
            r = syscall(SYS_futex, &w->word, FUTEX_WAIT_PRIVATE, 0, nullptr, nullptr, 0);
            break;
        case kTimed: {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ts.tv_sec += 600;
            r = syscall(SYS_futex, &w->word, FUTEX_WAIT_BITSET_PRIVATE, 0, &ts, nullptr,
                        FUTEX_BITSET_MATCH_ANY);
            break;
        }
        case kWaitv: {
            futex_waitv_arg v{};
            v.val = 0;
            v.uaddr = reinterpret_cast<uintptr_t>(&w->word);
            v.flags = FUTEX_32 | FUTEX_PRIVATE_FLAG;
            r = syscall(SYS_futex_waitv, &v, 1, 0, nullptr, CLOCK_MONOTONIC);
            break;
        }
        case kAtomic:
            w->word.wait(0);
            break;
        }
        if (r == -1 && errno == EFAULT) w->efault.fetch_add(1);
    }
    w->state.store(2);
    return nullptr;
}

bool resident(const void* p) {
    auto a = reinterpret_cast<uintptr_t>(p) & ~(kPage - 1);
    unsigned char v = 0;
    if (mincore(reinterpret_cast<void*>(a), kPage, &v) != 0) return true;
    return (v & 1) != 0;
}

std::atomic<int> g_handled{0};
void onUsr1(int) { g_handled.fetch_add(1); }

bool waitvSupported() {
    // nr_futexes == 0 is EINVAL on a kernel that has futex_waitv, ENOSYS otherwise.
    long r = syscall(SYS_futex_waitv, nullptr, 0, 0, nullptr, CLOCK_MONOTONIC);
    return !(r == -1 && errno == ENOSYS);
}

void settle(Waiter** ws, int n, int max_tenths) {
    for (int u = 0; u < max_tenths; ++u) {
        int g = 0;
        for (int k = 0; k < n; ++k) g += resident(&ws[k]->word) ? 0 : 1;
        if (g == n) return;
        usleep(100 * 1000);
    }
}

}  // namespace

int main(int argc, char** argv) {
    const char* lo = std::getenv("SMASH_LARGE_ONLY");
    const bool large_only = lo && lo[0] == '1';
    bool want[4] = {true, true, true, true};
    if (argc > 1) {
        std::string list = argv[1];
        for (int k = 0; k < 4; ++k) want[k] = list.find(kNames[k]) != std::string::npos;
    }
    if (want[kWaitv] && !waitvSupported()) {
        fprintf(stderr, "futex_raw_test: futex_waitv unsupported; skipping that case\n");
        want[kWaitv] = false;
    }
    // Allow a forked child to ptrace our threads (Yama ptrace_scope 1).
    prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);

    struct sigaction sa{};
    sa.sa_handler = onUsr1;
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, nullptr);

    const size_t big_len = 2u << 20;
    auto* big = static_cast<unsigned char*>(std::malloc(big_len));
    if (!big) { fprintf(stderr, "FAIL: malloc\n"); return 1; }
    std::memset(big, 0x5a, big_len);

    Waiter* ws[16];
    int nw = 0;
    void* filler[1024];
    int nf = 0;
    for (int k = 0; k < 4; ++k) {
        if (!want[k]) continue;
        // One waiter per page in the large allocation.
        auto* w = reinterpret_cast<Waiter*>(big + big_len / 2 + static_cast<size_t>(4 * k) * kPage);
        new (w) Waiter{};
        w->kind = static_cast<Kind>(k);
        ws[nw++] = w;
        if (!large_only) {  // and one in a small object among others
            for (int j = 0; j < 64; ++j) {
                filler[nf] = std::malloc(sizeof(Waiter));
                std::memset(filler[nf], 0, sizeof(Waiter));
                ++nf;
            }
            auto* s = static_cast<Waiter*>(std::malloc(sizeof(Waiter)));
            new (s) Waiter{};
            s->kind = static_cast<Kind>(k);
            ws[nw++] = s;
        }
    }
    for (int k = 0; k < nw; ++k) {
        if (pthread_create(&ws[k]->th, nullptr, waitMain, ws[k]) != 0) {
            fprintf(stderr, "FAIL: pthread_create\n");
            return 1;
        }
    }
    for (int k = 0; k < nw; ++k)
        while (ws[k]->state.load() != 1) usleep(1000);
    usleep(100 * 1000);

    // Wait until smash reclaims a neighbor page of the large allocation,
    // then give the waiters' pages a few more seconds to follow.
    const unsigned char* neighbor = big + big_len / 4;
    int t = 0;
    for (; t < 600 && resident(neighbor); ++t) usleep(100 * 1000);
    if (resident(neighbor)) {
        fprintf(stderr, "FAIL: the compressor never reclaimed the test allocation; nothing exercised\n");
        return 1;
    }
    settle(ws, nw, 50);
    auto reclaimedCount = [&] {
        int g = 0;
        for (int k = 0; k < nw; ++k) g += resident(&ws[k]->word) ? 0 : 1;
        return g;
    };
    fprintf(stderr, "futex_raw_test: neighbor reclaimed after %d ms; %d/%d waiter pages reclaimed (large_only=%d)\n",
            t * 100, reclaimedCount(), nw, large_only ? 1 : 0);

    // 1) SA_RESTART signal.
    for (int k = 0; k < nw; ++k) pthread_kill(ws[k]->th, SIGUSR1);
    usleep(300 * 1000);
    settle(ws, nw, 50);
    fprintf(stderr, "futex_raw_test: after signal: %d/%d reclaimed\n", reclaimedCount(), nw);

    // 2) SIGSTOP/SIGCONT group stop.
    const pid_t me = getpid();
    pid_t child = fork();
    if (child == 0) {
        kill(me, SIGSTOP);
        usleep(200 * 1000);
        kill(me, SIGCONT);
        _exit(0);
    }
    int st = 0;
    while (waitpid(child, &st, 0) < 0 && errno == EINTR) {}
    usleep(300 * 1000);
    settle(ws, nw, 50);
    fprintf(stderr, "futex_raw_test: after stop: %d/%d reclaimed\n", reclaimedCount(), nw);

    // 3) ptrace attach/detach of every waiter, from a child.
    pid_t tids[16];
    for (int k = 0; k < nw; ++k) tids[k] = ws[k]->tid.load();
    child = fork();
    if (child == 0) {
        int bad = 0;
        for (int k = 0; k < nw; ++k) {
            if (ptrace(PTRACE_ATTACH, tids[k], nullptr, nullptr) != 0) { ++bad; continue; }
            int s = 0;
            waitpid(tids[k], &s, __WALL);
            ptrace(PTRACE_DETACH, tids[k], nullptr, nullptr);
        }
        _exit(bad ? 3 : 0);
    }
    while (waitpid(child, &st, 0) < 0 && errno == EINTR) {}
    const bool ptraced = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    usleep(300 * 1000);
    fprintf(stderr, "futex_raw_test: ptrace %s\n", ptraced ? "done" : "NOT PERMITTED (skipped)");

    // Wake everyone.
    for (int k = 0; k < nw; ++k) {
        ws[k]->word.store(1);
        if (ws[k]->kind == kAtomic) ws[k]->word.notify_all();
        else syscall(SYS_futex, &ws[k]->word, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
    }
    int bad = 0;
    for (int k = 0; k < nw; ++k) {
        pthread_join(ws[k]->th, nullptr);
        const int e = ws[k]->efault.load();
        if (e) {
            fprintf(stderr, "FAIL: %s waiter %d (%s object) got EFAULT %d time(s)\n", kNames[ws[k]->kind], k,
                    reinterpret_cast<unsigned char*>(ws[k]) >= big &&
                            reinterpret_cast<unsigned char*>(ws[k]) < big + big_len
                        ? "large" : "small",
                    e);
            ++bad;
        }
    }
    for (int j = 0; j < nf; ++j) std::free(filler[j]);
    if (bad) return 1;
    fprintf(stderr, "futex_raw_test: PASS (%d waiters, signals=%d)\n", nw, g_handled.load());
    return 0;
}
