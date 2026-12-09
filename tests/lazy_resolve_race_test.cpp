// lazy_resolve_race_test.cpp — concurrent first calls to smash's lazily
// resolved Linux wrappers must not fail.
//
// SMASH_LAZY_RESOLVE guarded its first dlsym with one process-wide flag
// (g_resolving_syscalls): while any thread was resolving one wrapper, another
// thread's first call to a different wrapper skipped resolution and failed
// with ENOSYS. Seen in the nightly: test_log_sinks' exec'd child, whose
// compressor thread was starting up, got ENOSYS from fopen ("pid.exec:
// Function not implemented").
//
// The parent forks kProcs children. Each starts kThreads threads that wait on
// a barrier and then make their FIRST call to a different wrapped function at
// the same moment; any ENOSYS fails the child.
// Run under libsmash (LD_PRELOAD). Exit 0 = pass.
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

namespace {
constexpr int kProcs = 200;
constexpr int kThreads = 8;
pthread_barrier_t g_barrier;
std::atomic<int> g_enosys{0};

void note(int r, const char* what) {
    if (r == -1 && errno == ENOSYS) {
        g_enosys.fetch_add(1);
        std::fprintf(stderr, "ENOSYS from %s\n", what);
    }
}

void* worker(void* arg) {
    const long k = reinterpret_cast<long>(arg);
    pthread_barrier_wait(&g_barrier);
    char buf[256];
    struct stat st;
    struct statvfs sv;
    switch (k) {
        case 0: { FILE* f = fopen("/proc/self/stat", "r"); if (!f) note(-1, "fopen"); else fclose(f); break; }
        case 1: note(stat("/", &st), "stat"); break;
        case 2: note(static_cast<int>(readlink("/proc/self/exe", buf, sizeof buf)), "readlink"); break;
        case 3: note(statvfs("/", &sv), "statvfs"); break;
        case 4: note(lstat("/", &st), "lstat"); break;
        case 5: { int fd = open("/dev/null", O_RDONLY); if (fd < 0) note(-1, "open"); else close(fd); break; }
        case 6: note(access("/", R_OK), "access"); break;
        case 7: note(static_cast<int>(getxattr("/", "user.none", buf, sizeof buf)), "getxattr"); break;
    }
    return nullptr;
}

int child() {
    pthread_barrier_init(&g_barrier, nullptr, kThreads);
    pthread_t t[kThreads];
    for (long k = 0; k < kThreads; ++k) pthread_create(&t[k], nullptr, worker, reinterpret_cast<void*>(k));
    for (auto& th : t) pthread_join(th, nullptr);
    return g_enosys.load() ? 1 : 0;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--child") == 0) return child();
    int failed = 0;
    for (int i = 0; i < kProcs; ++i) {
        pid_t p = fork();
        if (p == 0) {
            // exec a fresh image: lazily resolved pointers start NULL again
            execl(argv[0], argv[0], "--child", static_cast<char*>(nullptr));
            _exit(127);
        }
        int st = 0;
        waitpid(p, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) ++failed;
    }
    std::printf("%d of %d processes saw ENOSYS from a concurrent first call\n", failed, kProcs);
    if (failed) { std::printf("FAIL\n"); return 1; }
    std::printf("PASS\n");
    return 0;
}
