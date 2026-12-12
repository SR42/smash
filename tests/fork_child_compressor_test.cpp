// A fork child gets its own compressor (run under LD_PRELOAD /
// DYLD_INSERT_LIBRARIES, both modes).
//
// fork() clones only the calling thread, so the parent's compressor threads
// do not exist in the child. smash restarts them in the child. This test
// checks that the restarted compressor really runs. The parent forks before
// it allocates any cold data, so every page the child sees compressed was
// compressed by the child's own compressor.
//
//   fork_child_compressor_test thread    the child creates and joins a thread
//                                        before it allocates anything
//   fork_child_compressor_test nothread  the child never creates a thread
//
// thread: the compressor must restart on the thread creation itself (alloc8's
// pthread_create interposer -> xxthread_init). On Linux the test requires
// compressor threads in /proc/self/task right after the join, counted with
// raw syscalls so the child has not allocated yet. (Upstream's test also asks
// the created thread for its alternate signal stack; on this branch
// sigaltstack() answers with the application's own, so that says nothing
// here, and pthread_create has been exported at GLIBC_2.34 for long.)
// nothread: the compressor must restart on an allocation (once the child is
// 100 ms old).
//
// Then the child allocates compressible chunks (>= 1 MiB, so both modes
// manage them) and the test requires that
//   - compressed_pages > 0 within the deadline (the child compresses),
//   - the data reads back byte-exact (decompress faults in the child), and
//   - smash_disable() is honored (disabled=1, inert=1): the kill switch is
//     driven by compressor ticks, so it proves the coordinator runs.
//
// From upstream #164. This branch's: not preloaded is a failure; a third
// form,
//   fork_child_compressor_test short     the child never creates a thread
//                                        and is asked, 30 ms old, whether a
//                                        compressor runs: it must not (a
//                                        child that execs or exits at once
//                                        pays for no thread), though it has
//                                        allocated all along
// and a fourth,
//   fork_child_compressor_test libc      the child never creates a thread;
//                                        150 ms old it allocates through
//                                        libc only (asprintf): no compressor,
//                                        since an allocation glibc makes may
//                                        be made under a lock pthread_create
//                                        needs. Its first allocation of its
//                                        own (a large calloc) then starts one.
#include <dlfcn.h>
#include <pthread.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <csignal>

#if defined(__linux__)
#include <fcntl.h>
#include <sys/syscall.h>
#endif

namespace {

struct Stats {  // mirrors SmashStats (include/smash/smash.h)
    unsigned long long managed_bytes, compressed_pages, compressed_bytes, stored_bytes, compressions,
        decompress_faults;
};
struct Status {  // mirrors SmashSafetyStatus
    int disabled, inert;
    unsigned long long compressed_pages, reclaimed_pages, faults, decompress_faults, decompress_failures,
        watchdog_trips;
    unsigned cold_floor_ticks, slo_multiplier_x256;
    unsigned long long fault_rate, fault_p99_us;
    char reason[128];
};
using stats_fn = int (*)(Stats*);
using status_fn = int (*)(Status*);
using toggle_fn = int (*)();
stats_fn g_stats;
status_fn g_status;
toggle_fn g_disable;

constexpr size_t kChunk = 2u << 20;
constexpr size_t kChunks = 8;
unsigned char* g_chunk[kChunks];

unsigned char pat(size_t c, size_t off) { return static_cast<unsigned char>(1 + ((c * 7 + off / 64) % 251)); }

double nowSec() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

// Threads in this process. Raw syscalls and a stack buffer: no allocation.
int taskCount() {
#if defined(__linux__)
    const int fd = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/task", O_RDONLY | O_DIRECTORY));
    if (fd < 0) return -1;
    alignas(8) char buf[4096];
    int n = 0;
    for (;;) {
        const long got = syscall(SYS_getdents64, fd, buf, sizeof(buf));
        if (got <= 0) break;
        for (long off = 0; off < got;) {
            const unsigned short reclen = *reinterpret_cast<unsigned short*>(buf + off + 16);
            const char* name = buf + off + 19;
            if (name[0] != '.') ++n;
            off += reclen;
        }
    }
    syscall(SYS_close, fd);
    return n;
#else
    return -1;
#endif
}

void* probe(void*) { return nullptr; }

// The child that is gone again at once: it allocates, small and large, for
// 30 ms and must still be alone.
int shortChild() {
    // No large block is freed: that starts the thread that takes freed
    // pages back, and a thread's start is the compressor's too.
    for (int i = 0; i < 4; ++i) {
        void* volatile large = malloc(2u << 20);
        (void)large;
    }
    const double until = nowSec() + 0.030;
    while (nowSec() < until) {
        void* volatile small = malloc(64);
        free(small);
    }
    const int tasks = taskCount();
    fprintf(stderr, "child: 30 ms old, tasks=%d\n", tasks);
    if (tasks != 1) {
        fprintf(stderr, "FAIL: a compressor was started in a fork child 30 ms old\n");
        return 19;
    }
    return 0;
}

// The child whose allocations are libc's for a while.
int libcChild() {
    usleep(150 * 1000);
    // asprintf: libc's own call to malloc. (strdup and getcwd(NULL) would
    // not do: the preloaded library defines both, the allocation is made
    // from its wrapper on the application's behalf, and counts as ours.)
    for (int i = 0; i < 200; ++i) {
        char* s = nullptr;
        if (asprintf(&s, "an allocation made from inside libc, %d", i) < 0) return 22;
        free(s);
    }
    const int before = taskCount();
    // A large calloc: the one allocation that reaches the slow path without
    // passing malloc()'s look at the flag. Not freed (see shortChild).
    void* volatile own = calloc(1, 2u << 20);
    (void)own;
    const int after = taskCount();
    fprintf(stderr, "child: tasks after libc's allocations %d, after its own %d\n", before, after);
    if (before != 1) {
        fprintf(stderr, "FAIL: an allocation made by libc started the compressor\n");
        return 20;
    }
    if (after <= 1) {
        fprintf(stderr, "FAIL: the child's own allocation did not start the compressor\n");
        return 21;
    }
    return 0;
}

// Child body. Returns the exit code.
int child(bool make_thread) {
    if (make_thread) {
        pthread_t t;
        if (pthread_create(&t, nullptr, probe, nullptr) != 0) return 11;
        pthread_join(t, nullptr);
        const int tasks = taskCount();  // before the child's first allocation
        fprintf(stderr, "child: after join tasks=%d\n", tasks);
#if defined(__linux__)
        if (tasks <= 1) {
            fprintf(stderr, "FAIL: no compressor threads after the child's pthread_create\n");
            return 17;
        }
#endif
    }
    for (size_t c = 0; c < kChunks; ++c) {
        g_chunk[c] = static_cast<unsigned char*>(malloc(kChunk));
        if (!g_chunk[c]) return 10;
        for (size_t j = 0; j < kChunk; ++j) g_chunk[c][j] = pat(c, j);
    }
    // Wait for the child's compressor to compress some of the cold chunks.
    Stats s{};
    const double deadline = nowSec() + 20;
    while (nowSec() < deadline) {
        if (g_stats(&s) != 0) return 12;
        if (s.compressed_pages > 0) break;
        // A live worker keeps allocating; the no-thread restart happens on an
        // allocation once the child is 100 ms old. Recycle one small object,
        // as a BGSAVE child does: a thread-cache hit every time, which must
        // still restart the compressor (it once only reached mallocSlow()).
        void* volatile small = malloc(64);
        free(small);
        usleep(50 * 1000);
    }
    fprintf(stderr, "child: tasks=%d compressed_pages=%llu compressions=%llu\n", taskCount(),
            s.compressed_pages, s.compressions);
    if (s.compressed_pages == 0) {
        fprintf(stderr, "FAIL: nothing compressed in the fork child (no compressor)\n");
        return 13;
    }
    for (size_t c = 0; c < kChunks; ++c)
        for (size_t j = 0; j < kChunk; ++j)
            if (g_chunk[c][j] != pat(c, j)) {
                fprintf(stderr, "FAIL: chunk %zu byte %zu corrupt\n", c, j);
                return 14;
            }
    // The kill switch is taken up by the coordinator's tick.
    const int r = g_disable();
    Status st{};
    if (g_status(&st) != 0) return 15;
    fprintf(stderr, "child: smash_disable()=%d disabled=%d inert=%d\n", r, st.disabled, st.inert);
    if (r != 0 || !st.disabled || !st.inert) {
        fprintf(stderr, "FAIL: smash_disable() not honored in the fork child\n");
        return 16;
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const bool brief = argc > 1 && strcmp(argv[1], "short") == 0;
    const bool libc = argc > 1 && strcmp(argv[1], "libc") == 0;
    const bool make_thread = !brief && !libc && !(argc > 1 && strcmp(argv[1], "nothread") == 0);
    g_stats = reinterpret_cast<stats_fn>(dlsym(RTLD_DEFAULT, "smash_get_stats"));
    g_status = reinterpret_cast<status_fn>(dlsym(RTLD_DEFAULT, "smash_safety_status"));
    g_disable = reinterpret_cast<toggle_fn>(dlsym(RTLD_DEFAULT, "smash_disable"));
    if (!g_stats || !g_status || !g_disable) {
        fprintf(stderr, "FAIL: smash not preloaded\n");
        return 1;
    }
    // Give the parent's compressor time to come up, so the fork happens with
    // it running (the case that matters: its threads vanish in the child).
    for (int i = 0; i < 1000; ++i) free(malloc(64 + i));
    usleep(200 * 1000);
    fprintf(stderr, "parent: tasks=%d\n", taskCount());

    const pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) _exit(brief ? shortChild() : libc ? libcChild() : child(make_thread));
    int status = 0;
    if (waitpid(pid, &status, 0) != pid) {
        perror("waitpid");
        return 1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "FAIL: child status 0x%x\n", status);
        return 1;
    }
    printf("PASS (%s)\n", brief ? "short" : libc ? "libc" : make_thread ? "thread" : "nothread");
    return 0;
}
