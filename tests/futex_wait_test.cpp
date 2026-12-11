// A thread blocked on a pthread or semaphore object whose page goes cold
// must survive having its wait interrupted.
//
// An interrupted futex wait (a handled signal with SA_RESTART, a group stop
// from SIGSTOP/SIGCONT, a ptrace attach) is restarted by the kernel, and the
// restarted wait reads the futex word again in kernel mode. No instruction
// of the thread runs in between, so smash's fault handler never does: on a
// page smash has made inaccessible the read fails, futex returns EFAULT and
// glibc aborts ("The futex facility returned an unexpected error code").
// The wait wrappers pin the object's pages for the length of the wait
// (CompressorThread::pinWaitPage; upstream #146).
//
// One waiter per kind of wait, each on a page of its own in the middle of a
// 2 MiB block (the arena in both modes) and, in full mode, in a small
// object among other small objects. Nothing but the waiter touches those
// pages from here on: everything the main thread needs to steer a waiter
// (its thread handle, its state) is in static storage. Upstream's test kept
// the thread handle in the waiter's struct and read it to send the signal,
// which brought the page back just before the kernel needed it: it passed
// on a library without the pins.
//
// The pages' neighbours go cold and are reclaimed (mincore, which touches
// nothing). Then, per waiter page, one read from kernel mode (a raw write()
// of a byte of the page into a pipe): with the pins every one succeeds, and
// one that fails is a failure of this test whether or not the abort
// follows. Then the interruptions: a handled signal, which restarts an
// untimed wait in the kernel (a timed one returns to glibc, which reads the
// word itself and so brings the page back), and a group stop, which
// restarts both (a timed one through restart_syscall). Between the two the
// neighbour is read and the test waits until it is reclaimed again: by then
// a waiter's page that the first round brought back is gone again too.
//
// At the end the waiters are let go, and one more, which was waiting on a
// condition variable on a page of its own, is cancelled in its wait. Then
// every page a waiter was on must go cold and be reclaimed like its
// neighbours: a pin that outlives its wait is a page lost to compression.
//
// Waits that reach the kernel past every pthread and semaphore function
// (upstream #148) are kinds of their own: a futex wait through libc's
// syscall() (raw, raw_timed, waitv, and atomic, which is C++20's
// std::atomic::wait), one made with an inline system call (inline: no
// function of libc's is in it), a thread blocked on a stdio stream's lock
// (stdio: glibc's own lock, full mode only, where the FILE is a small
// object), and a robust mutex (robust): no thread waits on it, its holder
// exits while the mutex's page is cold, and the kernel has to mark the
// mutex itself, or the next thread to lock it waits for a dead owner.
//
//   futex_wait_test [kind|all|pthread|syscall|wrapped|scan] [signal|stop|both] [heap|map]
// pthread: the first 17 kinds; syscall: raw, raw_timed, waitv, atomic;
// scan: inline, stdio, robust (nothing of libsmash's runs in those: only
// the scan of blocked threads sees them); wrapped: all but scan, for a run
// with SMASH_WAIT_SCAN=0, where the wrappers must hold alone.
//
// A fork child has none of the parent's waiters, and its pages go cold
// like any. It gets one waiter of its own, inline, on the word the
// parent's inline waiter is on: the parent's scan holds that page, and the
// child's must pin it for itself.
// map: the block is a mapping of the program's own (tracked with
// SMASH_TRACK_EXTERNAL=1) instead of a malloc'd one.
// Run preloaded, SMASH_COLD_TIMEOUT_SEC=1, SMASH_LARGE_ONLY=0|1.

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <linux/futex.h>
#include <pthread.h>
#include <semaphore.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

const size_t kPage = static_cast<size_t>(sysconf(_SC_PAGESIZE));

enum Kind {
    kCond, kCondTimed, kCondClock,
    kMutex, kMutexTimed, kMutexClock, kMutexPi,
    kRd, kWr, kRdTimed, kWrTimed, kRdClock, kWrClock,
    kBarrier,
    kSem, kSemTimed, kSemClock,
    kPthreadKinds,
    kRaw = kPthreadKinds, kRawTimed, kWaitv, kAtomic,   // through libc's syscall()
    kInline,                                            // a system call made inline
    kStdio,                                             // a stream's lock: glibc's own
    kRobust,                                            // held, and the holder exits
    kKinds
};
const char* const kKindName[kKinds] = {
    "cond", "cond_timed", "cond_clock",
    "mutex", "mutex_timed", "mutex_clock", "mutex_pi",
    "rd", "wr", "rd_timed", "wr_timed", "rd_clock", "wr_clock",
    "barrier",
    "sem", "sem_timed", "sem_clock",
    "raw", "raw_timed", "waitv", "atomic", "inline", "stdio", "robust",
};

#ifndef SYS_futex_waitv
#define SYS_futex_waitv 449
#endif
#ifndef FUTEX_32
#define FUTEX_32 2
#endif
struct WaitvArg {   // struct futex_waitv (Linux 5.16)
    uint64_t val, uaddr;
    uint32_t flags, reserved;
};

// FUTEX_WAIT with no function of libc's in it: what a statically linked
// runtime or glibc's own locks do. The result, or -errno.
long inlineFutexWait(void* word, int val) {
#if defined(__x86_64__)
    long ret;
    register long r10 __asm__("r10") = 0;
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(static_cast<long>(SYS_futex)), "D"(word),
                       "S"(static_cast<long>(FUTEX_WAIT_PRIVATE)), "d"(static_cast<long>(val)), "r"(r10)
                     : "rcx", "r11", "memory");
    return ret;
#elif defined(__aarch64__)
    register long x8 __asm__("x8") = SYS_futex;
    register long x0 __asm__("x0") = reinterpret_cast<long>(word);
    register long x1 __asm__("x1") = FUTEX_WAIT_PRIVATE;
    register long x2 __asm__("x2") = val;
    register long x3 __asm__("x3") = 0;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0;
#else
    (void)word; (void)val;
    return -ENOSYS;
#endif
}
bool kindRuns(int k) {
#if !defined(__x86_64__) && !defined(__aarch64__)
    if (k == kInline) return false;
#endif
    if (k == kWaitv) {   // no futexes is EINVAL where the call exists
        const long r = syscall(SYS_futex_waitv, nullptr, 0, 0, nullptr, CLOCK_MONOTONIC);
        return !(r == -1 && errno == ENOSYS);
    }
    return true;
}

// What a waiter blocks on. Only the waiter's own wait touches it between
// the start of the cold wait and the release.
struct Obj {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_rwlock_t rw;
    pthread_barrier_t bar;
    sem_t sem;
    std::atomic<int> fx;       // a bare futex word: 0 = wait
};

// Everything else about a waiter, in static storage.
struct Ctl {
    Kind kind;
    Obj* o;
    const void* word;          // the object the wait sleeps on
    bool small;
    pthread_t th;
    std::atomic<int> state;    // 0 starting, 1 about to wait, 2 done
    std::atomic<bool> go;
    int rc;
    FILE* fp;                  // stdio
    sem_t hold;                // robust: the holder sleeps here, off its mutex's page
};
Ctl g_ctl[2 * kKinds + 1];
int g_n = 0;

timespec deadline(clockid_t clk) {
    timespec ts;
    clock_gettime(clk, &ts);
    ts.tv_sec += 600;
    return ts;
}

void* waitMain(void* arg) {
    auto* c = static_cast<Ctl*>(arg);
    Obj* o = c->o;
    int rc = 0;
    const timespec rt = deadline(CLOCK_REALTIME);
    const timespec mt = deadline(CLOCK_MONOTONIC);
    (void)mt;
    switch (c->kind) {
    case kCond: case kCondTimed: case kCondClock:
        pthread_mutex_lock(&o->mu);
        c->state.store(1);
        while (!c->go.load() && rc == 0) {
            if (c->kind == kCond) rc = pthread_cond_wait(&o->cv, &o->mu);
            else if (c->kind == kCondTimed) rc = pthread_cond_timedwait(&o->cv, &o->mu, &rt);
            else rc = pthread_cond_clockwait(&o->cv, &o->mu, CLOCK_MONOTONIC, &mt);
        }
        pthread_mutex_unlock(&o->mu);
        break;
    case kMutex: case kMutexTimed: case kMutexClock: case kMutexPi:   // the main thread holds it
        c->state.store(1);
        if (c->kind == kMutex || c->kind == kMutexPi) rc = pthread_mutex_lock(&o->mu);
        else if (c->kind == kMutexTimed) rc = pthread_mutex_timedlock(&o->mu, &rt);
        else rc = pthread_mutex_clocklock(&o->mu, CLOCK_MONOTONIC, &mt);
        if (rc == 0) pthread_mutex_unlock(&o->mu);
        break;
    case kRd: case kRdTimed: case kRdClock:            // the main thread holds it for writing
        c->state.store(1);
        if (c->kind == kRd) rc = pthread_rwlock_rdlock(&o->rw);
        else if (c->kind == kRdTimed) rc = pthread_rwlock_timedrdlock(&o->rw, &rt);
        else rc = pthread_rwlock_clockrdlock(&o->rw, CLOCK_MONOTONIC, &mt);
        if (rc == 0) pthread_rwlock_unlock(&o->rw);
        break;
    case kWr: case kWrTimed: case kWrClock:
        c->state.store(1);
        if (c->kind == kWr) rc = pthread_rwlock_wrlock(&o->rw);
        else if (c->kind == kWrTimed) rc = pthread_rwlock_timedwrlock(&o->rw, &rt);
        else rc = pthread_rwlock_clockwrlock(&o->rw, CLOCK_MONOTONIC, &mt);
        if (rc == 0) pthread_rwlock_unlock(&o->rw);
        break;
    case kBarrier:                                      // of two; the main thread is the other
        c->state.store(1);
        rc = pthread_barrier_wait(&o->bar);
        if (rc == PTHREAD_BARRIER_SERIAL_THREAD) rc = 0;
        break;
    case kSem: case kSemTimed: case kSemClock:
        c->state.store(1);
        do {
            if (c->kind == kSem) rc = sem_wait(&o->sem);
            else if (c->kind == kSemTimed) rc = sem_timedwait(&o->sem, &rt);
            else rc = sem_clockwait(&o->sem, CLOCK_MONOTONIC, &mt);
        } while (rc != 0 && errno == EINTR);
        if (rc != 0) rc = errno;
        break;
    case kRaw: case kRawTimed: case kWaitv: case kAtomic: case kInline:
        c->state.store(1);
        // (The word is read here only after a wait has come back.)
        do {
            long r = 0;
            if (c->kind == kRaw) {
                r = syscall(SYS_futex, &o->fx, FUTEX_WAIT_PRIVATE, 0, nullptr, nullptr, 0);
            } else if (c->kind == kRawTimed) {   // an absolute time: restarted through restart_syscall
                r = syscall(SYS_futex, &o->fx, FUTEX_WAIT_BITSET_PRIVATE, 0, &mt, nullptr,
                            FUTEX_BITSET_MATCH_ANY);
            } else if (c->kind == kWaitv) {
                // The list is read again by a restarted call. In the block
                // it is on a page of its own, two after the word's (the
                // objects are four apart); otherwise on the stack.
                WaitvArg on_stack;
                WaitvArg* v = c->small ? &on_stack
                                       : reinterpret_cast<WaitvArg*>((reinterpret_cast<uintptr_t>(o) & ~uintptr_t{4095}) +
                                                                     2 * 4096 + 128);
                *v = WaitvArg{0, reinterpret_cast<uintptr_t>(&o->fx), FUTEX_32 | FUTEX_PRIVATE_FLAG, 0};
                r = syscall(SYS_futex_waitv, v, 1, 0, nullptr, CLOCK_MONOTONIC);
            } else if (c->kind == kAtomic) {
                o->fx.wait(0);                    // throws on an error of the wait's
            } else {
                r = inlineFutexWait(&o->fx, 0);
                if (r < 0) { errno = static_cast<int>(-r); r = -1; }
            }
            if (r == -1 && errno != EAGAIN && errno != EINTR) rc = errno;
        } while (rc == 0 && o->fx.load() == 0);
        break;
    case kStdio:                                        // the main thread holds the stream
        c->state.store(1);
        flockfile(c->fp);
        funlockfile(c->fp);
        break;
    case kRobust:                                       // takes it, and exits with it
        rc = pthread_mutex_lock(&o->mu);
        c->state.store(1);
        while (sem_wait(&c->hold) != 0 && errno == EINTR) {}
        break;
    default:
        break;
    }
    c->rc = rc;
    c->state.store(2);
    return nullptr;
}

// Before the waiter starts: the object, and for a lock the main thread's
// hold on it.
void prepare(Ctl* c, Kind kind, Obj* o, bool small) {
    c->kind = kind;
    c->o = o;
    c->small = small;
    c->rc = -1;
    if (kind == kStdio) {
        // The stream's lock is in the FILE, a small object: one in the
        // middle of others of its size. The lock's address is read now;
        // nothing here reads the FILE again before the release.
        static FILE* files[65];
        for (auto& f : files)
            if (!(f = std::fopen("/dev/null", "w"))) { perror("fopen"); _exit(1); }
        c->fp = files[32];
        c->word = c->fp->_lock;
        flockfile(c->fp);
        return;
    }
    new (&o->fx) std::atomic<int>(0);
    sem_init(&c->hold, 0, 0);
    if (kind == kRobust) {
        pthread_mutexattr_t a;
        pthread_mutexattr_init(&a);
        pthread_mutexattr_setrobust(&a, PTHREAD_MUTEX_ROBUST);
        pthread_mutex_init(&o->mu, &a);
        pthread_mutexattr_destroy(&a);
    } else if (kind == kMutexPi) {
        // A priority-inheritance lock: the kernel keeps the word itself, so
        // the wait needs the page writable, not only readable.
        pthread_mutexattr_t a;
        pthread_mutexattr_init(&a);
        pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT);
        pthread_mutex_init(&o->mu, &a);
        pthread_mutexattr_destroy(&a);
    } else {
        pthread_mutex_init(&o->mu, nullptr);
    }
    pthread_cond_init(&o->cv, nullptr);
    pthread_rwlock_init(&o->rw, nullptr);
    pthread_barrier_init(&o->bar, nullptr, 2);
    sem_init(&o->sem, 0, 0);
    switch (kind) {
    case kCond: case kCondTimed: case kCondClock: c->word = &o->cv; break;
    case kMutex: case kMutexTimed: case kMutexClock: case kMutexPi:
        c->word = &o->mu;
        pthread_mutex_lock(&o->mu);
        break;
    case kRd: case kRdTimed: case kRdClock: case kWr: case kWrTimed: case kWrClock:
        c->word = &o->rw;
        pthread_rwlock_wrlock(&o->rw);
        break;
    case kBarrier: c->word = &o->bar; break;
    case kRaw: case kRawTimed: case kWaitv: case kAtomic: case kInline: c->word = &o->fx; break;
    case kRobust: c->word = &o->mu; break;
    default: c->word = &o->sem; break;
    }
}

void release(Ctl* c) {
    Obj* o = c->o;
    switch (c->kind) {
    case kCond: case kCondTimed: case kCondClock:
        pthread_mutex_lock(&o->mu);
        c->go.store(true);
        pthread_cond_signal(&o->cv);
        pthread_mutex_unlock(&o->mu);
        break;
    case kMutex: case kMutexTimed: case kMutexClock: case kMutexPi: pthread_mutex_unlock(&o->mu); break;
    case kRd: case kRdTimed: case kRdClock: case kWr: case kWrTimed: case kWrClock:
        pthread_rwlock_unlock(&o->rw);
        break;
    case kBarrier: pthread_barrier_wait(&o->bar); break;
    case kRaw: case kRawTimed: case kWaitv: case kInline:
        o->fx.store(1);
        syscall(SYS_futex, &o->fx, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
        break;
    case kAtomic:
        o->fx.store(1);
        o->fx.notify_all();
        break;
    case kStdio: funlockfile(c->fp); break;
    case kRobust: sem_post(&c->hold); break;
    default: sem_post(&o->sem); break;
    }
}

bool resident(const void* p) {
    const auto a = reinterpret_cast<uintptr_t>(p) & ~(kPage - 1);
    unsigned char v = 0;
    if (mincore(reinterpret_cast<void*>(a), kPage, &v) != 0) return true;
    return (v & 1) != 0;
}

// Can the kernel read this byte, and write it? What a restarted wait does
// (a priority-inheritance lock writes the word too), done here through a
// raw write() of the byte into a pipe and a read() of it back into its
// place: no instruction of this process touches the page, no wrapper of
// smash's retries the call, and the byte keeps its value (nothing else
// changes it while its waiter is blocked). 2: both, 1: read only, 0: neither.
int g_pipe[2];
int kernelReach(const void* p) {
    if (syscall(SYS_write, g_pipe[1], p, 1) != 1) return 0;
    if (syscall(SYS_read, g_pipe[0], const_cast<void*>(p), 1) == 1) return 2;
    char c;
    (void)!syscall(SYS_read, g_pipe[0], &c, 1);
    return 1;
}

std::atomic<int> g_handled{0};
void onUsr1(int) { g_handled.fetch_add(1); }

[[noreturn]] void die(const char* what) {
    fprintf(stderr, "futex_wait_test: FAIL: %s\n", what);
    _exit(1);
}

}  // namespace

int main(int argc, char** argv) {
    const char* lo = std::getenv("SMASH_LARGE_ONLY");
    const bool large_only = lo && lo[0] == '1';
    const char* sel = argc > 1 ? argv[1] : "all";
    const bool all = std::strcmp(sel, "all") == 0;
    // Which kinds: all of them, a group, or one by name (which is then
    // alone: the control run).
    bool want[kKinds];
    int n_want = 0;
    for (int k = 0; k < kKinds; ++k) {
        // "wrapped": a function of libsmash's makes the wait (the pthread
        // and semaphore functions, syscall()), so the pin does not need the
        // scan; "scan": nothing of libsmash's runs, only the scan sees it.
        const bool by_syscall = k >= kRaw && k <= kAtomic;
        const bool by_scan = k >= kInline;
        want[k] = all || std::strcmp(sel, kKindName[k]) == 0 ||
                  (std::strcmp(sel, "pthread") == 0 && k < kPthreadKinds) ||
                  (std::strcmp(sel, "syscall") == 0 && by_syscall) ||
                  (std::strcmp(sel, "wrapped") == 0 && !by_scan) ||
                  (std::strcmp(sel, "scan") == 0 && by_scan);
        n_want += want[k] ? 1 : 0;
    }
    if (n_want == 0) {
        fprintf(stderr, "futex_wait_test: FAIL: no such kind: %s\n", sel);
        return 1;
    }
    const bool one = n_want == 1;
    const char* rounds = argc > 2 ? argv[2] : "both";
    const bool do_signal = std::strcmp(rounds, "stop") != 0;
    const bool do_stop = std::strcmp(rounds, "signal") != 0;
    const bool mapped = argc > 3 && std::strcmp(argv[3], "map") == 0;
    if (!std::getenv("LD_PRELOAD")) die("not preloaded");
    if (pipe(g_pipe) != 0) die("pipe");

    struct sigaction sa{};
    sa.sa_handler = onUsr1;
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, nullptr);

    // (a) In the middle of a large block, four pages apart.
    const size_t big_len = 2u << 20;
    auto* big = static_cast<unsigned char*>(
        mapped ? mmap(nullptr, big_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)
               : std::malloc(big_len));
    if (!big || big == MAP_FAILED) die("malloc");
    std::memset(big, 0x5a, big_len);
    for (int k = 0; k < kKinds; ++k) {
        if (!want[k]) continue;
        if (!kindRuns(k)) {
            fprintf(stderr, "futex_wait_test: %s: not on this host\n", kKindName[k]);
            want[k] = false;
            continue;
        }
        if (k == kStdio) continue;   // a FILE is a small object
        auto* o = reinterpret_cast<Obj*>(big + big_len / 2 + static_cast<size_t>(k) * 4 * kPage);
        prepare(&g_ctl[g_n++], static_cast<Kind>(k), o, false);
    }
    // (b) Full mode: in small objects among other small objects.
    static void* filler[kKinds * 64];
    int nf = 0;
    if (!large_only && !mapped) {
        for (int k = 0; k < kKinds; ++k) {
            if (!want[k]) continue;
            if (k == kStdio) {
                prepare(&g_ctl[g_n++], kStdio, nullptr, true);
                continue;
            }
            for (int j = 0; j < 64; ++j) {
                filler[nf] = std::malloc(sizeof(Obj));
                std::memset(filler[nf], 0x33, sizeof(Obj));
                ++nf;
            }
            auto* o = static_cast<Obj*>(std::malloc(sizeof(Obj)));
            std::memset(static_cast<void*>(o), 0, sizeof(Obj));
            prepare(&g_ctl[g_n++], static_cast<Kind>(k), o, true);
        }
    }
    if (g_n == 0) {
        // (stdio in a mode where a FILE is not smash's; a kind this host lacks.)
        fprintf(stderr, "futex_wait_test: SKIP: %s has no waiter in this mode\n", sel);
        return 77;
    }
    // The one that is cancelled, not released (with one kind chosen, that
    // kind is alone).
    Ctl* cancelled = nullptr;
    const int n_rel = g_n;
    if (!one) {
        cancelled = &g_ctl[g_n++];
        prepare(cancelled, kCond,
                reinterpret_cast<Obj*>(big + big_len / 2 + static_cast<size_t>(kKinds) * 4 * kPage), false);
    }

    for (int k = 0; k < g_n; ++k)
        if (pthread_create(&g_ctl[k].th, nullptr, waitMain, &g_ctl[k]) != 0) die("pthread_create");
    for (int k = 0; k < g_n; ++k)
        while (g_ctl[k].state.load() != 1) usleep(1000);
    usleep(200 * 1000);   // every waiter is in its wait

    // The block goes cold. A neighbour page nobody waits on is reclaimed;
    // the waiters' pages are given five more seconds.
    const unsigned char* neighbour = big + big_len / 4;
    int t = 0;
    for (; t < 600 && resident(neighbour); ++t) usleep(100 * 1000);
    if (resident(neighbour)) die("the block was never reclaimed: nothing was tested");
    usleep(5000 * 1000);
    int gone = 0, blind = 0;
    for (int k = 0; k < g_n; ++k) {
        const bool r = resident(g_ctl[k].word);
        const int kr = kernelReach(g_ctl[k].word);
        gone += r ? 0 : 1;
        if (kr != 2) {
            ++blind;
            fprintf(stderr, "futex_wait_test: %s%s: the kernel cannot %s the waiter's page (%s)\n",
                    kKindName[g_ctl[k].kind], g_ctl[k].small ? " (small)" : "", kr ? "write" : "read",
                    r ? "in memory" : "not in memory");
        }
    }
    fprintf(stderr, "futex_wait_test: neighbour reclaimed after %d ms; %d waiters, %d pages reclaimed, "
                    "%d out of the kernel's reach (large_only=%d)\n",
            t * 100, g_n, gone, blind, large_only ? 1 : 0);

    // 1) A handled signal: the kernel restarts the wait.
    if (do_signal) {
        for (int k = 0; k < g_n; ++k) pthread_kill(g_ctl[k].th, SIGUSR1);
        usleep(300 * 1000);
        fprintf(stderr, "futex_wait_test: signals handled=%d\n", g_handled.load());
        if (g_handled.load() < g_n) die("a waiter did not take its signal");
    }

    // 2) A group stop, like a ptrace attach: every wait is restarted with
    // none of the process's code running. After a page that came back in
    // the first round has had the time to go again.
    if (do_stop) {
        if (do_signal) {
            volatile unsigned char sink = *neighbour;
            (void)sink;
            usleep(200 * 1000);
            for (t = 0; t < 600 && resident(neighbour); ++t) usleep(100 * 1000);
            if (resident(neighbour)) die("the block was not reclaimed a second time");
            usleep(2000 * 1000);
            fprintf(stderr, "futex_wait_test: neighbour reclaimed again after %d ms\n", t * 100);
        }
        const pid_t me = getpid();
        const pid_t child = fork();
        if (child == 0) {
            kill(me, SIGSTOP);
            usleep(200 * 1000);
            kill(me, SIGCONT);
            _exit(0);
        }
        int st = 0;
        while (waitpid(child, &st, 0) < 0 && errno == EINTR) {}
        usleep(300 * 1000);
    }

    // A fork child has none of these threads: the pages they wait on are
    // any pages there, and go like their neighbours. Except one: a thread
    // of the child's own waits, inline, on the word the parent's inline
    // waiter is on. The parent's scan holds that page; the child's scan
    // must not take that for a pin of its own.
    {
        const pid_t fc = fork();
        if (fc == 0) {
            // (A child's compressor starts with the child's first thread.)
            pthread_t idle;
            if (pthread_create(&idle, nullptr, [](void*) -> void* { pause(); return nullptr; }, nullptr) != 0)
                _exit(2);
            Ctl* ci = nullptr;
            for (int k = 0; k < g_n; ++k)
                if (g_ctl[k].kind == kInline && !g_ctl[k].small) ci = &g_ctl[k];
            static std::atomic<int> child_rc{0};
            pthread_t cw{};
            if (ci && pthread_create(&cw, nullptr, [](void* p) -> void* {
                    auto* o = static_cast<Obj*>(p);
                    for (;;) {
                        const long r = inlineFutexWait(&o->fx, 0);
                        if (r < 0 && r != -EAGAIN && r != -EINTR) { child_rc.store(static_cast<int>(-r)); break; }
                        if (o->fx.load() != 0) break;
                    }
                    return nullptr;
                }, ci->o) != 0)
                _exit(2);
            for (int u = 0; u < 600; ++u) {
                usleep(100 * 1000);
                int in = 0;
                for (int k = 0; k < g_n; ++k)
                    in += !g_ctl[k].small && &g_ctl[k] != ci && resident(g_ctl[k].word) ? 1 : 0;
                if (in != 0) continue;
                if (ci) {
                    if (!resident(ci->word)) _exit(3);
                    pthread_kill(cw, SIGUSR1);        // the kernel starts the wait again
                    usleep(200 * 1000);
                    ci->o->fx.store(1);
                    syscall(SYS_futex, &ci->o->fx, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, nullptr, nullptr, 0);
                    pthread_join(cw, nullptr);
                    if (child_rc.load() != 0) _exit(4);
                }
                _exit(0);
            }
            _exit(1);
        }
        int fst = 0;
        while (waitpid(fc, &fst, 0) < 0 && errno == EINTR) {}
        if (WIFEXITED(fst) && WEXITSTATUS(fst) == 3)
            die("in a fork child the page a thread of the child's waits on was reclaimed");
        if (WIFEXITED(fst) && WEXITSTATUS(fst) == 4)
            die("in a fork child an interrupted wait returned an error");
        if (!WIFEXITED(fst) || WEXITSTATUS(fst) != 0)
            die("in a fork child the pages the parent's threads wait on are never reclaimed");
    }

    for (int k = 0; k < g_n; ++k)
        if (g_ctl[k].state.load() != 1) {
            fprintf(stderr, "futex_wait_test: %s%s returned from its wait by itself (%d)\n",
                    kKindName[g_ctl[k].kind], g_ctl[k].small ? " (small)" : "", g_ctl[k].rc);
            die("a wait ended before it was let go");
        }
    for (int k = 0; k < n_rel; ++k) release(&g_ctl[k]);
    if (cancelled) pthread_cancel(cancelled->th);
    int bad = 0;
    for (int k = 0; k < g_n; ++k) {
        void* ret = nullptr;
        pthread_join(g_ctl[k].th, &ret);
        if (&g_ctl[k] == cancelled) {
            if (ret != PTHREAD_CANCELED) die("the cancelled waiter was not cancelled");
            continue;
        }
        if (g_ctl[k].rc != 0) {
            fprintf(stderr, "futex_wait_test: FAIL: %s%s returned %d\n", kKindName[g_ctl[k].kind],
                    g_ctl[k].small ? " (small)" : "", g_ctl[k].rc);
            ++bad;
        }
        if (g_ctl[k].kind == kRobust) {
            // The holder is gone with the mutex. The kernel marked it at
            // the thread's exit if it could reach the word; if not, the
            // mutex still names the dead thread and this times out.
            timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 5;
            const int rc = pthread_mutex_timedlock(&g_ctl[k].o->mu, &ts);
            if (rc != EOWNERDEAD) {
                fprintf(stderr, "futex_wait_test: FAIL: robust%s: locking after the holder's exit returned %d (%s), "
                                "not EOWNERDEAD\n",
                        g_ctl[k].small ? " (small)" : "", rc, std::strerror(rc));
                ++bad;
            }
            if (rc == EOWNERDEAD) pthread_mutex_consistent(&g_ctl[k].o->mu);
            if (rc == 0 || rc == EOWNERDEAD) pthread_mutex_unlock(&g_ctl[k].o->mu);
        }
    }
    if (bad) return 1;
    if (blind) die("a waiter's page was out of the kernel's reach");

    // The waits are over: the pages are any pages again.
    int left = g_n;
    for (t = 0; t < 900 && left > 0; ++t) {
        usleep(100 * 1000);
        left = 0;
        for (int k = 0; k < g_n; ++k) left += resident(g_ctl[k].word) ? 1 : 0;
    }
    if (left > 0) {
        for (int k = 0; k < g_n; ++k)
            if (resident(g_ctl[k].word))
                fprintf(stderr, "futex_wait_test: %s%s%s: the page stays in memory after the wait\n",
                        kKindName[g_ctl[k].kind], g_ctl[k].small ? " (small)" : "",
                        &g_ctl[k] == cancelled ? " (cancelled)" : "");
        die("a page a waiter was on is not reclaimed after its wait");
    }
    fprintf(stderr, "futex_wait_test: every waiter's page reclaimed %d ms after the waits\n", t * 100);
    for (int j = 0; j < nf; ++j) std::free(filler[j]);
    fprintf(stderr, "futex_wait_test: PASS (%d waiters)\n", g_n);
    return 0;
}
