// Workload for test_log_sinks / test_log_sinks_large_only
// (tests/check_log_sinks.sh). Run under LD_PRELOAD / DYLD_INSERT_LIBRARIES
// with SMASH_PRESSURE_LOG, SMASH_REPORT and SMASH_METRICS_FILE all set to
// plain paths (no %p), the way a user points them at one file.
//
//   log_sinks_test <dir>               parent: fork a child (like Redis'
//                                      BGSAVE) and fork+exec a second copy
//                                      of itself with the same environment
//                                      (like a helper process that inherits
//                                      LD_PRELOAD)
//   log_sinks_test --child <dir> <tag> one of those children
//   log_sinks_test --quick <dir>       no children (same-path / stderr runs)
//
// Every process writes its pid to <dir>/pid.<tag>; the parent and the exec'd
// child wait (polling, with a deadline) until the pressure log holds a tick
// line of their own, so the processes' log lifetimes overlap. While the children run, the parent polls
// SMASH_METRICS_FILE and records in <dir>/clobbered any snapshot written by
// another process (smash_info's pid label). The checker script asserts on
// the files; this program only drives the scenario.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

static std::string g_dir;

static void writePid(const char* tag) {
    std::string p = g_dir + "/pid." + tag;
    FILE* f = fopen(p.c_str(), "w");
    if (!f) { perror(p.c_str()); exit(3); }
    fprintf(f, "%d\n", static_cast<int>(getpid()));
    fclose(f);
}

static std::string slurp(const char* path) {
    std::string s;
    FILE* f = fopen(path, "r");
    if (!f) return s;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) s.append(buf, n);
    fclose(f);
    return s;
}

// Wait until the pressure log has a "tick pid=<me> " line (or the deadline).
static void waitOwnTick(int secs) {
    const char* log = getenv("SMASH_PRESSURE_LOG");
    if (!log || strcmp(log, "stderr") == 0) { sleep(2); return; }
    char want[64];
    snprintf(want, sizeof(want), "tick pid=%d ", static_cast<int>(getpid()));
    const time_t deadline = time(nullptr) + secs;
    while (time(nullptr) < deadline) {
        if (slurp(log).find(want) != std::string::npos) return;
        usleep(100 * 1000);
    }
    fprintf(stderr, "log_sinks_test: pid %d: no tick line in %s after %d s\n",
            static_cast<int>(getpid()), log, secs);
}

// Some heap traffic so every process has smash-managed pages.
static void touchHeap(unsigned char seed) {
    for (int i = 0; i < 64; ++i) {
        auto* p = static_cast<unsigned char*>(malloc(64 * 1024));
        if (!p) exit(2);
        memset(p, seed + i, 64 * 1024);
        if (i % 2) free(p);
    }
}

static void checkMetricsOwner() {
    const char* m = getenv("SMASH_METRICS_FILE");
    if (!m) return;
    std::string s = slurp(m);
    size_t at = s.find("pid=\"");
    if (at == std::string::npos) return;
    int pid = atoi(s.c_str() + at + 5);
    if (pid != 0 && pid != static_cast<int>(getpid())) {
        std::string p = g_dir + "/clobbered";
        if (FILE* f = fopen(p.c_str(), "a")) { fprintf(f, "%d\n", pid); fclose(f); }
    }
}

int main(int argc, char** argv) {
    if (argc == 4 && strcmp(argv[1], "--child") == 0) {
        g_dir = argv[2];
        writePid(argv[3]);
        touchHeap(7);
        waitOwnTick(20);
        sleep(2);  // overlap the parent's metrics polling
        return 0;
    }
    if (argc == 3 && strcmp(argv[1], "--quick") == 0) {
        g_dir = argv[2];
        writePid("quick");
        touchHeap(3);
        waitOwnTick(20);
        usleep(500 * 1000);
        return 0;
    }
    if (argc != 2) {
        fprintf(stderr, "usage: %s <dir> | --child <dir> <tag> | --quick <dir>\n", argv[0]);
        return 64;
    }
    g_dir = argv[1];
    writePid("parent");
    touchHeap(1);
    waitOwnTick(20);
    // Let the parent take the metrics path before any child exists.
    if (const char* m = getenv("SMASH_METRICS_FILE")) {
        const time_t deadline = time(nullptr) + 20;
        while (time(nullptr) < deadline && access(m, F_OK) != 0) usleep(100 * 1000);
    }

    fflush(nullptr);
    pid_t fk = fork();
    if (fk < 0) { perror("fork"); return 3; }
    if (fk == 0) {
        // Like a BGSAVE child, but it allocates only in its first
        // milliseconds and creates no thread, so smash doesn't restart its
        // compressor here (that waits for an allocation 100 ms after fork):
        // no periodic ticks; its records are the meta line written at fork,
        // the exit-time tick + hist lines and the report.
        writePid("fork");
        touchHeap(5);
        sleep(2);
        exit(0);  // exit, not _exit: the SMASH_REPORT atexit hook must run
    }
    pid_t ex = fork();
    if (ex < 0) { perror("fork"); return 3; }
    if (ex == 0) {
        char* args[] = {argv[0], const_cast<char*>("--child"), argv[1],
                        const_cast<char*>("exec"), nullptr};
        execv(argv[0], args);
        perror("execv");
        _exit(127);
    }

    int left = 2, rc = 0;
    while (left > 0) {
        int st = 0;
        pid_t w = waitpid(-1, &st, WNOHANG);
        if (w > 0) {
            --left;
            if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
                fprintf(stderr, "log_sinks_test: child %d status 0x%x\n", static_cast<int>(w), st);
                rc = 1;
            }
            continue;
        }
        checkMetricsOwner();
        usleep(100 * 1000);
    }
    sleep(1);
    return rc;
}
