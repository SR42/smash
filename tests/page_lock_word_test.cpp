// The page lock word (PageLockTable, src/vm/page_state.h): one 32-bit word
// per page that holds the owner's token and a bit for a parked waiter.
// Header only; no libsmash.
//
//   1. The word. A lock taken reads as held by the thread that took it and
//      by no other; unlock frees it; the token is the thread's id.
//   2. Mutual exclusion and no lost wake: 8 threads take one page's lock
//      200 000 times each around a counter that is not atomic, with a holder
//      that now and then keeps the lock past the spin so that waiters park.
//      The count must be exact and every thread must finish (a waiter left
//      asleep is the test's timeout).
//   3. A parked waiter costs no CPU: one thread holds the lock for 300 ms
//      while 4 wait; the process's CPU time over the hold stays under 150 ms
//      (spinning waiters: 1.2 s).
//   4. fork(). A helper thread holds a page's lock at the fork. In the child
//      resetForFork() reports it and clears it, the page can be locked with
//      and without waiting, the forking thread's token is its new thread id
//      (the parent's id can be given to a thread the child creates once the
//      parent's thread is gone, and then two threads of the child would hold
//      one token), and a thread the child creates does not see a lock the
//      forking thread holds as its own.
#include "../src/vm/page_state.h"

#include <atomic>
#include <cstdio>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

using namespace smash;

namespace {

int failures = 0;
#define CHECK(c, ...) \
    do { \
        if (!(c)) { \
            ++failures; \
            fprintf(stderr, "FAIL: " __VA_ARGS__); \
            fputc('\n', stderr); \
        } \
    } while (0)

constexpr size_t kPages = 4096;
PageLockTable g_locks;

double cpuSec() {
    rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    return ru.ru_utime.tv_sec + ru.ru_stime.tv_sec + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) * 1e-6;
}

// 1 ------------------------------------------------------------------------
std::atomic<int> g_other_saw{-1};
void* otherLooks(void*) {
    g_other_saw.store(g_locks.heldByThisThread(3) ? 1 : 0);
    return nullptr;
}

void testWord() {
    CHECK(!g_locks.heldByThisThread(3), "word: a free lock reads as held by this thread");
    g_locks.lock(3);
    CHECK(g_locks.heldByThisThread(3), "word: a lock this thread took does not read as its own");
    CHECK(!g_locks.heldByThisThread(4), "word: the next page's lock reads as held");
    CHECK(!g_locks.tryLock(3), "word: tryLock took a held lock");
    pthread_t th;
    pthread_create(&th, nullptr, otherLooks, nullptr);
    pthread_join(th, nullptr);
    CHECK(g_other_saw.load() == 0, "word: another thread sees this thread's lock as its own");
    g_locks.unlock(3);
    CHECK(!g_locks.heldByThisThread(3), "word: an unlocked lock still reads as held by this thread");
    CHECK(g_locks.tryLock(3), "word: tryLock did not take a free lock");
    CHECK(g_locks.heldByThisThread(3), "word: a lock taken by tryLock does not read as this thread's");
    g_locks.unlock(3);
    CHECK(pageLockToken() == static_cast<uint32_t>(syscall(SYS_gettid)),
          "word: the token is %u, the thread's id %ld", pageLockToken(), syscall(SYS_gettid));
}

// 2 ------------------------------------------------------------------------
constexpr int kThreads = 8;
constexpr int kRounds = 200000;
volatile long g_count = 0;
std::atomic<int> g_inside{0};
std::atomic<int> g_overlaps{0};

void* contend(void* arg) {
    const long id = reinterpret_cast<long>(arg);
    for (int i = 0; i < kRounds; ++i) {
        g_locks.lock(9);
        if (g_inside.fetch_add(1, std::memory_order_relaxed) != 0) g_overlaps.fetch_add(1);
        if (!g_locks.heldByThisThread(9)) g_overlaps.fetch_add(1000000);
        g_count = g_count + 1;
        // Now and then a hold longer than a waiter's spin, so waiters park.
        if (((i + id * 7919) & 0x3fff) == 0) usleep(200);
        g_inside.fetch_sub(1, std::memory_order_relaxed);
        g_locks.unlock(9);
    }
    return nullptr;
}

void testExclusion() {
    pthread_t th[kThreads];
    for (long i = 0; i < kThreads; ++i) pthread_create(&th[i], nullptr, contend, reinterpret_cast<void*>(i));
    for (auto& t : th) pthread_join(t, nullptr);
    CHECK(g_count == static_cast<long>(kThreads) * kRounds, "exclusion: counted %ld under the lock, want %ld",
          g_count, static_cast<long>(kThreads) * kRounds);
    CHECK(g_overlaps.load() == 0, "exclusion: %d (two holders at once count 1, a holder that does not read as "
          "the owner 1000000)", g_overlaps.load());
    CHECK(g_locks.tryLock(9), "exclusion: the lock is not free once every thread is done");
    g_locks.unlock(9);
}

// 3 ------------------------------------------------------------------------
std::atomic<int> g_waiters_done{0};
void* waiter(void*) {
    g_locks.lock(11);
    g_locks.unlock(11);
    g_waiters_done.fetch_add(1);
    return nullptr;
}

void testPark() {
    g_locks.lock(11);
    pthread_t th[4];
    for (auto& t : th) pthread_create(&t, nullptr, waiter, nullptr);
    usleep(20 * 1000);   // every waiter is past its spin
    const double c0 = cpuSec();
    usleep(300 * 1000);
    const double used = cpuSec() - c0;
    CHECK(g_waiters_done.load() == 0, "park: %d waiters got past a held lock", g_waiters_done.load());
    g_locks.unlock(11);
    for (auto& t : th) pthread_join(t, nullptr);
    fprintf(stderr, "park: 4 waiters used %.0f ms of CPU over a 300 ms hold\n", used * 1e3);
    CHECK(used < 0.150, "park: 4 waiters used %.0f ms of CPU over a 300 ms hold; parked they use none", used * 1e3);
    CHECK(g_waiters_done.load() == 4, "park: %d of 4 waiters got the lock after the release", g_waiters_done.load());
}

// 4 ------------------------------------------------------------------------
constexpr size_t kForeign = 5;
std::atomic<bool> g_helper_locked{false}, g_helper_release{false};
void* helper(void*) {
    g_locks.lock(kForeign);
    g_helper_locked.store(true);
    while (!g_helper_release.load()) usleep(1000);
    g_locks.unlock(kForeign);
    return nullptr;
}

std::atomic<int> g_child_other_saw{-1};
void* childOther(void*) {
    g_child_other_saw.store(g_locks.heldByThisThread(kForeign) ? 1 : 0);
    return nullptr;
}

int childChecks(uint32_t parent_token) {
    alarm(10);   // a lock left held is a child that waits for ever
    int bad = 0;
#define CCHECK(c, ...) \
    do { \
        if (!(c)) { \
            ++bad; \
            fprintf(stderr, "FAIL (child): " __VA_ARGS__); \
            fputc('\n', stderr); \
        } \
    } while (0)
    const size_t reset = g_locks.resetForFork(kPages);
    CCHECK(reset == 1, "fork: resetForFork found %zu held locks, want 1", reset);
    CCHECK(!g_locks.heldByThisThread(kForeign), "fork: the helper's lock reads as the forking thread's");
    CCHECK(g_locks.tryLock(kForeign), "fork: the helper's lock was not cleared");
    g_locks.unlock(kForeign);
    g_locks.lock(kForeign);
    const uint32_t tid = static_cast<uint32_t>(syscall(SYS_gettid));
    CCHECK(pageLockToken() == tid && tid != parent_token,
           "fork: the forking thread's token is %u in the child; its id there is %u (%u in the parent)",
           pageLockToken(), tid, parent_token);
    CCHECK(g_locks.heldByThisThread(kForeign), "fork: a lock taken in the child does not read as its own");
    pthread_t th;
    pthread_create(&th, nullptr, childOther, nullptr);
    pthread_join(th, nullptr);
    CCHECK(g_child_other_saw.load() == 0, "fork: a thread of the child sees the forking thread's lock as its own");
    g_locks.unlock(kForeign);
    return bad ? 1 : 0;
}

void testFork() {
    pthread_t th;
    pthread_create(&th, nullptr, helper, nullptr);
    while (!g_helper_locked.load()) usleep(1000);
    const uint32_t parent_token = pageLockToken();
    const pid_t pid = fork();
    if (pid == 0) _exit(childChecks(parent_token));
    int status = 0;
    waitpid(pid, &status, 0);
    g_helper_release.store(true);
    pthread_join(th, nullptr);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "fork: the child failed (status 0x%x)", status);
    CHECK(pageLockToken() == parent_token, "fork: the parent's token changed");
}

}  // namespace

int main() {
    g_locks.init(kPages);
    testWord();
    testExclusion();
    testPark();
    testFork();
    if (failures) {
        fprintf(stderr, "page_lock_word: %d failures\n", failures);
        return 1;
    }
    fprintf(stderr, "page_lock_word: all tests passed\n");
    return 0;
}
