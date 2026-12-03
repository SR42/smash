// A thread blocked on a pthread condition variable whose page smash
// compresses must survive having its wait interrupted.
//
// When a futex wait is interrupted (a signal with a handler, a group stop
// from SIGSTOP/SIGCONT, a ptrace attach/detach), the kernel restarts it
// itself (ERESTARTSYS / restart_syscall), and the restarted futex_wait reads
// the futex word with get_user() before blocking again. No user-mode access
// happens in between, so smash's fault handler never runs: on a page smash
// has reclaimed (uffd MISSING with UFFD_FEATURE_SIGBUS / USER_MODE_ONLY, or
// PROT_NONE in the classic path) get_user() fails, futex returns EFAULT and
// glibc aborts with "The futex facility returned an unexpected error code".
// Valkey's idle bio threads hit this in full mode.
//
// The test parks waiters on condition variables in (a) a large (2 MiB,
// VmRegion in both modes) allocation and (b) in full mode, a small
// slab-allocated struct, lets their pages go cold (waits until smash has
// reclaimed a neighbor page of the same allocation, checked with mincore),
// then interrupts every waiter three ways:
// a SA_RESTART signal handler, a timed wait (restart_syscall path), and a
// SIGSTOP/SIGCONT group stop. It then wakes the waiters and checks they
// return normally. Before the fix the process aborts.
//
// Run under LD_PRELOAD / DYLD_INSERT_LIBRARIES with SMASH_COLD_TIMEOUT_SEC=1,
// SMASH_DEFER_PHASES_MS=0, SMASH_LARGE_ONLY=0|1.

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

const size_t kPage = static_cast<size_t>(sysconf(_SC_PAGESIZE));

struct Waiter {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool go;
    bool timed;
    int rc;
    std::atomic<int> state;  // 0 = starting, 1 = about to wait, 2 = done
    pthread_t th;
};

void* waitMain(void* arg) {
    auto* w = static_cast<Waiter*>(arg);
    pthread_mutex_lock(&w->mu);
    w->state.store(1);
    int rc = 0;
    while (!w->go && rc == 0) {
        if (w->timed) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 600;
            rc = pthread_cond_timedwait(&w->cv, &w->mu, &ts);
        } else {
            rc = pthread_cond_wait(&w->cv, &w->mu);
        }
    }
    w->rc = rc;
    pthread_mutex_unlock(&w->mu);
    w->state.store(2);
    return nullptr;
}

void initWaiter(Waiter* w, bool timed) {
    pthread_mutex_init(&w->mu, nullptr);
    pthread_cond_init(&w->cv, nullptr);
    w->go = false;
    w->timed = timed;
    w->rc = -1;
    w->state.store(0);
}

bool resident(const void* p) {
    auto a = reinterpret_cast<uintptr_t>(p) & ~(kPage - 1);
#ifdef __APPLE__
    char v = 0;
#else
    unsigned char v = 0;
#endif
    if (mincore(reinterpret_cast<void*>(a), kPage, &v) != 0) return true;
    return (v & 1) != 0;
}

// Has smash reclaimed this page? Linux: mincore. macOS reports pages
// released with MADV_FREE_REUSABLE as resident, so ask smash instead.
struct Stats { unsigned long long v[6]; };
bool reclaimed(const void* p) {
#ifdef __APPLE__
    (void)p;
    using fn_t = int (*)(Stats*);
    static auto fn = reinterpret_cast<fn_t>(dlsym(RTLD_DEFAULT, "smash_get_stats"));
    Stats st{};
    return fn && fn(&st) == 0 && st.v[1] > 0;  // compressed_pages
#else
    return !resident(p);
#endif
}

std::atomic<int> g_handled{0};
void onUsr1(int) { g_handled.fetch_add(1); }

}  // namespace

int main() {
    const char* lo = std::getenv("SMASH_LARGE_ONLY");
    const bool large_only = lo && lo[0] == '1';

    struct sigaction sa{};
    sa.sa_handler = onUsr1;
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, nullptr);

    // (a) Two waiters in the middle of a large compressible allocation, on
    // separate pages: one untimed, one timed.
    const size_t big_len = 2u << 20;
    auto* big = static_cast<unsigned char*>(std::malloc(big_len));
    if (!big) { fprintf(stderr, "FAIL: malloc\n"); return 1; }
    std::memset(big, 0x5a, big_len);
    Waiter* waiters[8];
    int nw = 0;
    waiters[nw] = reinterpret_cast<Waiter*>(big + big_len / 2);
    initWaiter(waiters[nw++], false);
    waiters[nw] = reinterpret_cast<Waiter*>(big + big_len / 2 + 4 * kPage);
    initWaiter(waiters[nw++], true);

    // (b) Full mode: waiters in small malloc'd structs among other small
    // objects (the Valkey bio-thread layout).
    void* filler[512];
    int nf = 0;
    if (!large_only) {
        for (int k = 0; k < 2; ++k) {
            for (int j = 0; j < 64; ++j) {
                filler[nf] = std::malloc(sizeof(Waiter));
                std::memset(filler[nf], 0, sizeof(Waiter));
                ++nf;
            }
            auto* w = static_cast<Waiter*>(std::malloc(sizeof(Waiter)));
            std::memset(static_cast<void*>(w), 0, sizeof(Waiter));
            initWaiter(w, k == 1);
            waiters[nw++] = w;
        }
    }

    for (int k = 0; k < nw; ++k)
        fprintf(stderr, "futex_wait_test: waiter %d cv=%p mu=%p\n", k,
                static_cast<void*>(&waiters[k]->cv), static_cast<void*>(&waiters[k]->mu));
    for (int k = 0; k < nw; ++k) {
        if (pthread_create(&waiters[k]->th, nullptr, waitMain, waiters[k]) != 0) {
            fprintf(stderr, "FAIL: pthread_create\n");
            return 1;
        }
    }
    for (int k = 0; k < nw; ++k)
        while (waiters[k]->state.load() != 1) usleep(1000);
    usleep(100 * 1000);  // let every waiter reach the futex

    // Wait until smash reclaims a neighbor page of the same allocation (the
    // compressor is reclaiming this memory), then give the waiters' pages a
    // few more seconds. Without pinning they are reclaimed too (measured:
    // all of them); with it they stay resident. mincore never touches them.
    const unsigned char* neighbor = big + big_len / 4;
    int t = 0;
    for (; t < 600 && !reclaimed(neighbor); ++t) usleep(100 * 1000);
    if (!reclaimed(neighbor)) {
        fprintf(stderr, "FAIL: the compressor never reclaimed the test allocation; nothing exercised\n");
        return 1;
    }
    int gone = 0;
    for (int u = 0; u < 50 && gone < nw; ++u) {
        usleep(100 * 1000);
        gone = 0;
        for (int k = 0; k < nw; ++k) gone += resident(&waiters[k]->cv) ? 0 : 1;
    }
    fprintf(stderr, "futex_wait_test: neighbor reclaimed after %d ms; %d/%d waiter pages reclaimed (large_only=%d)\n",
            t * 100, gone, nw, large_only ? 1 : 0);

    // 1) A handled signal (SA_RESTART): the kernel restarts the futex wait.
    for (int k = 0; k < nw; ++k) pthread_kill(waiters[k]->th, SIGUSR1);
    usleep(300 * 1000);
    fprintf(stderr, "futex_wait_test: signals delivered=%d\n", g_handled.load());

    // Let the pages go cold again, then 2) a group stop (SIGSTOP/SIGCONT),
    // which restarts every interrupted wait with no user-mode code running,
    // like a ptrace attach/detach.
    for (int u = 0; u < 50; ++u) {
        usleep(100 * 1000);
        int g = 0;
        for (int k = 0; k < nw; ++k) g += resident(&waiters[k]->cv) ? 0 : 1;
        if (g >= gone && gone > 0) break;
    }
    pid_t me = getpid();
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

    // Wake everyone; each must return from its wait normally.
    for (int k = 0; k < nw; ++k) {
        pthread_mutex_lock(&waiters[k]->mu);
        waiters[k]->go = true;
        pthread_cond_signal(&waiters[k]->cv);
        pthread_mutex_unlock(&waiters[k]->mu);
    }
    int bad = 0;
    for (int k = 0; k < nw; ++k) {
        pthread_join(waiters[k]->th, nullptr);
        if (waiters[k]->rc != 0) {
            fprintf(stderr, "FAIL: waiter %d returned %d\n", k, waiters[k]->rc);
            ++bad;
        }
    }
    for (int j = 0; j < nf; ++j) std::free(filler[j]);
    if (bad) return 1;
    fprintf(stderr, "futex_wait_test: PASS (%d waiters)\n", nw);
    return 0;
}
