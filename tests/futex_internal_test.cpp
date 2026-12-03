// Futex words the kernel touches with no interposed call in the picture
// (issue #147); smash's per-tick futex-waiter scan has to keep their pages
// resident.
//
//   stdio   a thread blocked on a stdio FILE lock (glibc's internal
//           lll_lock, an inline futex syscall: no pthread / syscall()
//           wrapper sees it) while the FILE's page is cold, interrupted by
//           an SA_RESTART signal, SIGSTOP/SIGCONT and ptrace. glibc aborts
//           ("The futex facility returned an unexpected error code") if the
//           restarted wait reads a reclaimed page. Full mode only (in
//           large-only mode the FILE is system memory).
//   robust  a robust mutex in a large allocation, held by a thread that
//           exits while the mutex's page is cold. The kernel marks it
//           FUTEX_OWNER_DIED from handle_futex_death(); on a reclaimed page
//           its get_user() fails, it gives up, and the next locker waits
//           forever instead of getting EOWNERDEAD. Both modes.
//
// Usage: futex_internal_test [stdio,robust]. Linux only. Run under
// LD_PRELOAD with SMASH_COLD_TIMEOUT_SEC=1 SMASH_DEFER_PHASES_MS=0.
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <pthread.h>
#include <string>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

const size_t kPage = static_cast<size_t>(sysconf(_SC_PAGESIZE));

bool resident(const void* p) {
    auto a = reinterpret_cast<uintptr_t>(p) & ~(kPage - 1);
    unsigned char v = 0;
    if (mincore(reinterpret_cast<void*>(a), kPage, &v) != 0) return true;
    return (v & 1) != 0;
}
// Until smash reclaims `neighbor` (proof the compressor reclaims this
// memory), then up to 5 s more for `target` to follow.
bool coolDown(const void* neighbor, const void* target, const char* what) {
    int t = 0;
    for (; t < 600 && resident(neighbor); ++t) usleep(100 * 1000);
    if (resident(neighbor)) {
        fprintf(stderr, "FAIL: [%s] the compressor never reclaimed the test memory; nothing exercised\n", what);
        return false;
    }
    for (int u = 0; u < 50 && resident(target); ++u) usleep(100 * 1000);
    fprintf(stderr, "futex_internal_test: [%s] neighbor reclaimed after %d ms; target page %s\n", what,
            t * 100, resident(target) ? "resident" : "reclaimed");
    return true;
}

void onUsr1(int) {}

FILE* g_file;
std::atomic<int> g_put{0};
std::atomic<pid_t> g_put_tid{0};
void* putter(void*) {
    g_put_tid.store(static_cast<pid_t>(syscall(SYS_gettid)));
    fputc('x', g_file);  // blocks on the FILE lock main holds
    g_put.store(1);
    return nullptr;
}

int stdioCase() {
    // Neighbor: a large allocation that goes cold at the same time.
    const size_t big_len = 2u << 20;
    auto* big = static_cast<unsigned char*>(std::malloc(big_len));
    std::memset(big, 0x5a, big_len);
    g_file = fopen("/dev/null", "w");
    if (!g_file) { fprintf(stderr, "FAIL: fopen\n"); return 1; }
    setvbuf(g_file, nullptr, _IONBF, 0);
    flockfile(g_file);
    pthread_t th;
    pthread_create(&th, nullptr, putter, nullptr);
    while (!g_put_tid.load()) usleep(1000);
    usleep(200 * 1000);
    if (!coolDown(big + big_len / 4, g_file, "stdio")) return 1;
    pthread_kill(th, SIGUSR1);
    usleep(300 * 1000);
    coolDown(big + big_len / 4, g_file, "stdio after signal");
    const pid_t me = getpid();
    pid_t c = fork();
    if (c == 0) { kill(me, SIGSTOP); usleep(200 * 1000); kill(me, SIGCONT); _exit(0); }
    int st = 0;
    while (waitpid(c, &st, 0) < 0 && errno == EINTR) {}
    usleep(300 * 1000);
    coolDown(big + big_len / 4, g_file, "stdio after stop");
    const pid_t tid = g_put_tid.load();
    c = fork();
    if (c == 0) {
        if (ptrace(PTRACE_ATTACH, tid, nullptr, nullptr) != 0) _exit(3);
        int s = 0;
        waitpid(tid, &s, __WALL);
        ptrace(PTRACE_DETACH, tid, nullptr, nullptr);
        _exit(0);
    }
    while (waitpid(c, &st, 0) < 0 && errno == EINTR) {}
    usleep(300 * 1000);
    funlockfile(g_file);
    pthread_join(th, nullptr);
    fclose(g_file);
    std::free(big);
    if (!g_put.load()) { fprintf(stderr, "FAIL: [stdio] blocked fputc never completed\n"); return 1; }
    fprintf(stderr, "futex_internal_test: [stdio] PASS\n");
    return 0;
}

pthread_mutex_t* g_rm;
const void* g_neighbor;
void* owner(void*) {
    pthread_mutex_lock(g_rm);
    coolDown(g_neighbor, g_rm, "robust (held)");
    return nullptr;  // exits holding the mutex
}

int robustCase() {
    const size_t big_len = 2u << 20;
    auto* big = static_cast<unsigned char*>(std::malloc(big_len));
    std::memset(big, 0x5a, big_len);
    g_rm = reinterpret_cast<pthread_mutex_t*>(big + big_len / 2);
    g_neighbor = big + big_len / 4;
    pthread_mutexattr_t at;
    pthread_mutexattr_init(&at);
    pthread_mutexattr_setrobust(&at, PTHREAD_MUTEX_ROBUST);
    pthread_mutex_init(g_rm, &at);
    pthread_t th;
    pthread_create(&th, nullptr, owner, nullptr);
    pthread_join(th, nullptr);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 10;
    const int r = pthread_mutex_timedlock(g_rm, &ts);
    if (r != EOWNERDEAD) {
        fprintf(stderr, "FAIL: [robust] lock after the owner died returned %d (%s), want EOWNERDEAD\n", r,
                std::strerror(r));
        return 1;
    }
    pthread_mutex_consistent(g_rm);
    pthread_mutex_unlock(g_rm);
    std::free(big);
    fprintf(stderr, "futex_internal_test: [robust] PASS\n");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const char* lo = std::getenv("SMASH_LARGE_ONLY");
    const bool large_only = lo && lo[0] == '1';
    const std::string list = argc > 1 ? argv[1] : "stdio,robust";
    prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
    struct sigaction sa{};
    sa.sa_handler = onUsr1;
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, nullptr);
    int bad = 0;
    if (list.find("stdio") != std::string::npos && !large_only) bad += stdioCase();
    if (list.find("robust") != std::string::npos) bad += robustCase();
    return bad ? 1 : 0;
}
