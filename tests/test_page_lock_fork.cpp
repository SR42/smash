// test_page_lock_fork.cpp - page locks across fork() when owner tokens collide
//
// PageLockTable stores the holder's token in each lock word. In a fork child
// only the forking thread survives, and on macOS its token (the Mach port
// name) is new and can equal the token of a parent thread that held a lock at
// fork. releaseForeignForFork must still clear that lock and keep the forking
// thread's own. The collision is forced deterministically with the
// SMASH_TEST_HOOKS token override: in the child, the surviving thread's token
// is set to the token of the parent thread that held page kForeign.
#define SMASH_TEST_HOOKS 1
#include "../src/vm/page_state.h"

#include <atomic>
#include <cstdio>
#include <pthread.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace smash;

namespace {
constexpr size_t kPages = 64;
constexpr size_t kForeign = 5;   // held by a parent helper thread at fork
constexpr size_t kOwn = 7;       // held by the forking thread at fork

PageLockTable g_locks;
std::atomic<uint32_t> g_helper_token{0};
std::atomic<bool> g_helper_locked{false}, g_helper_release{false};

void* helper(void*) {
    g_locks.lock(kForeign);
    g_helper_token.store(pageLockToken());
    g_helper_locked.store(true);
    while (!g_helper_release.load()) usleep(1000);
    g_locks.unlock(kForeign);
    return nullptr;
}

int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { ++fails; fprintf(stderr, "child FAIL: " __VA_ARGS__); fputc('\n', stderr); } } while (0)

// Child side, after fork: the fork child handler's step, then the checks.
int childChecks(bool collide) {
    alarm(10);  // a regression may spin in lock(); fail instead of hanging
    if (collide) g_test_page_lock_token.store(g_helper_token.load());
    g_locks.releaseForeignForFork(0, kPages);
    CHECK(!g_locks.heldByThisThread(kForeign), "foreign lock still looks held by this thread (collide=%d)", collide);
    CHECK(g_locks.tryLock(kForeign), "foreign lock not released (collide=%d)", collide);
    g_locks.unlock(kForeign);
    g_locks.lock(kForeign);  // blocking path too (spins until alarm() on a stale word)
    g_locks.unlock(kForeign);
    CHECK(g_locks.heldByThisThread(kOwn), "forking thread's own lock lost (collide=%d)", collide);
    CHECK(!g_locks.tryLock(kOwn), "forking thread's own lock became free (collide=%d)", collide);
    g_locks.unlock(kOwn);
    CHECK(g_locks.tryLock(kOwn), "own lock not reacquirable after unlock (collide=%d)", collide);
    return fails ? 1 : 0;
}

int runCase(bool collide) {
    g_locks.init(kPages);
    g_helper_locked.store(false);
    g_helper_release.store(false);
    pthread_t t;
    pthread_create(&t, nullptr, helper, nullptr);
    while (!g_helper_locked.load()) usleep(1000);
    g_locks.lock(kOwn);
    if (g_helper_token.load() == pageLockToken()) {
        fprintf(stderr, "page_lock_fork: helper and main share a token\n");
        return 1;
    }
    g_locks.noteForkPrepare();  // what the atfork prepare handler does
    pid_t pid = fork();
    // Before the fix, collide=1 kept the foreign lock (heldByThisThread true,
    // lock() spinning) and released the forking thread's own.
    if (pid == 0) _exit(childChecks(collide));
    int status = 0;
    waitpid(pid, &status, 0);
    g_locks.unlock(kOwn);
    g_helper_release.store(true);
    pthread_join(t, nullptr);
    const bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    fprintf(stderr, "page_lock_fork: collide=%d child %s (status 0x%x)\n", collide, ok ? "ok" : "FAILED", status);
    return ok ? 0 : 1;
}
}  // namespace

int main() {
    int rc = 0;
    rc |= runCase(false);
    rc |= runCase(true);
    fprintf(stderr, rc ? "page_lock_fork: FAILED\n" : "page_lock_fork: all tests passed\n");
    return rc;
}
