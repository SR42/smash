// A fork child faults on compressed pages of the heap before any atfork
// handler has run, and must get their contents.
//
// glibc's fork(), in the child and ahead of the atfork handlers, resets the
// lock of every stdio stream (fresetlockfiles). A FILE is a small object,
// so in full mode it is on a page of smash's, and a stream that has not
// been used for the cold timeout is compressed. The child's first touch of
// it is therefore a fault taken while smash's own state is still the
// parent's: the restore wrote the page through the parent's /proc/self/mem
// descriptor, which is the PARENT's address space, and made the child's
// page accessible with nothing in it. The child read zeros, and fork()
// itself died on the stream's null lock pointer (SIGSEGV at address 0 in
// fresetlockfiles).
//
// 65 streams are opened and left alone until their pages are reclaimed
// (mincore, which touches nothing). Then fork: the child must come back
// from fork(), find every stream's descriptor as it was recorded (in
// static storage) before the wait, and write through every stream. The
// parent then does the same.
//
// Run preloaded, SMASH_LARGE_ONLY=0, SMASH_COLD_TIMEOUT_SEC=1. In
// large-only mode a FILE is the system allocator's and nothing here is
// smash's: exit 77.

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

constexpr int kStreams = 65;
FILE* g_f[kStreams];
int g_fd[kStreams];

bool resident(const void* p) {
    const auto ps = static_cast<unsigned long>(sysconf(_SC_PAGESIZE));
    unsigned char v = 0;
    if (mincore(reinterpret_cast<void*>(reinterpret_cast<unsigned long>(p) & ~(ps - 1)), ps, &v) != 0) return true;
    return (v & 1) != 0;
}

// 0: every stream is what it was and takes a write.
int checkStreams() {
    for (int k = 0; k < kStreams; ++k) {
        if (fileno(g_f[k]) != g_fd[k]) return 10;
        if (std::fputc('x', g_f[k]) == EOF) return 11;
        if (std::fflush(g_f[k]) != 0) return 12;
    }
    return 0;
}

}  // namespace

int main() {
    if (!std::getenv("LD_PRELOAD")) {
        fprintf(stderr, "fork_cold_stdio_test: FAIL: not preloaded\n");
        return 1;
    }
    const char* lo = std::getenv("SMASH_LARGE_ONLY");
    if (lo && lo[0] == '1') {
        fprintf(stderr, "fork_cold_stdio_test: SKIP: in large-only mode a FILE is not smash's\n");
        return 77;
    }
    for (int k = 0; k < kStreams; ++k) {
        g_f[k] = std::fopen("/dev/null", "w");
        if (!g_f[k]) { perror("fopen"); return 1; }
        g_fd[k] = fileno(g_f[k]);
    }
    // A second thread: glibc's fork takes its multi-threaded path with one
    // thread too (smash has its own), but the program should look the part.
    pthread_t idle;
    if (pthread_create(&idle, nullptr, [](void*) -> void* { pause(); return nullptr; }, nullptr) != 0) return 1;

    int ms = 0, in = kStreams;
    for (; ms < 90000 && in > 0; ms += 100) {
        usleep(100 * 1000);
        in = 0;
        for (int k = 0; k < kStreams; ++k) in += resident(g_f[k]) ? 1 : 0;
    }
    if (in > 0) {
        fprintf(stderr, "fork_cold_stdio_test: FAIL: %d of %d streams' pages were never reclaimed\n", in, kStreams);
        return 1;
    }
    fprintf(stderr, "fork_cold_stdio_test: every stream's page reclaimed after %d ms\n", ms);

    const pid_t c = fork();
    if (c < 0) { perror("fork"); return 1; }
    if (c == 0) _exit(checkStreams());
    // The child may never come back from fork(): the restore needs a lock
    // the forking thread itself holds across the fork.
    int st = 0;
    bool done = false;
    for (int t = 0; t < 300 && !done; ++t) {
        const pid_t r = waitpid(c, &st, WNOHANG);
        done = r == c;
        if (!done) usleep(100 * 1000);
    }
    if (!done) {
        kill(c, SIGKILL);
        while (waitpid(c, &st, 0) < 0 && errno == EINTR) {}
        fprintf(stderr, "fork_cold_stdio_test: FAIL: the fork child hangs (30 s)\n");
        return 1;
    }
    if (WIFSIGNALED(st)) {
        fprintf(stderr, "fork_cold_stdio_test: FAIL: the fork child died of signal %d (%s)\n", WTERMSIG(st),
                strsignal(WTERMSIG(st)));
        return 1;
    }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        fprintf(stderr, "fork_cold_stdio_test: FAIL: in the fork child a stream is not what it was (%d)\n",
                WIFEXITED(st) ? WEXITSTATUS(st) : -1);
        return 1;
    }
    if (const int rc = checkStreams()) {
        fprintf(stderr, "fork_cold_stdio_test: FAIL: in the parent a stream is not what it was (%d)\n", rc);
        return 1;
    }
    fprintf(stderr, "fork_cold_stdio_test: PASS\n");
    return 0;
}
