// seccomp_socket_test.cpp - smash must make no new kind of syscall once the
// application may have sandboxed itself.
//
// smash's compressor probed for the optional smash-idled daemon lazily, on its
// first tick: socket(AF_UNIX, SOCK_STREAM|SOCK_CLOEXEC) + connect. Firefox
// Nightly forks its utility process from the fork server; the child installs
// a seccomp filter that KILLS on socket() right after fork, smash's fork-child
// reset re-armed the probe, and the respawned compressor's first tick killed
// the process: "seccomp sandbox violation: ... syscall 41, args 1 524289 ...
// Killing process" with smash's tick() on the stack, once per Nightly session.
//
// Three cases (fork and main install socket() -> SECCOMP_RET_KILL_PROCESS):
//   fork  the filter goes on in a fork child right after fork() returns
//         (the fork server pattern); the child then allocates and lets the
//         compressor run.
//   main  the filter goes on at the top of main (a sandbox applied at
//         startup), then the same.
//   restore  the fork child's filter denies openat (EACCES, as Firefox's
//         broker does for /proc/self/mem) and kills on mremap and pwrite64
//         (Firefox's RDD / utility policy); the child then
//         lets data compress and reads it back. smash's fork-child reset closed
//         /proc/self/mem and reopened it lazily on the first restore: denied,
//         so the restore fell back to mremap(MREMAP_FIXED) and the sandbox
//         killed the process (Nightly content processes, syscall 25); with
//         the fd open, the pwrite64 restore was killed in RDD / utility
//         (syscall 18).
// PASS = the process that installed the filter exits 0. Linux only.
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <dlfcn.h>
#include <cstring>

#ifndef SECCOMP_RET_KILL_PROCESS
#define SECCOMP_RET_KILL_PROCESS 0x80000000U
#endif

static int install(struct sock_filter* filter, unsigned short n) {
    struct sock_fprog prog = {n, filter};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return -1;
    return static_cast<int>(syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog));
}

// openat -> EACCES (a broker denying /proc/self/mem); mremap, pwrite64 and
// prctl(PR_GET_SECCOMP) -> kill (Firefox's RDD / utility policies allow
// read / write / lseek, none of those).
static int sandboxRestore() {
    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_mremap, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_pwrite64, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        // prctl(PR_GET_SECCOMP) -> kill (the utility policy omits it)
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_prctl, 0, 3),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0])),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 21 /* PR_GET_SECCOMP */, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_openat, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EACCES),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    return install(filter, sizeof(filter) / sizeof(filter[0]));
}

static int sandbox() {
    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_socket, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = {static_cast<unsigned short>(sizeof(filter) / sizeof(filter[0])), filter};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return -1;
    // TSYNC: every existing thread (smash's included), as Firefox does.
    return static_cast<int>(syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog));
}

// Allocate, touch, and give the compressor a few seconds of ticks.
static void work() {
    for (int i = 0; i < 30; ++i) {
        void* p = std::malloc(2 << 20);
        std::memset(p, i, 2 << 20);
        void* q = std::malloc(256);
        std::memset(q, i, 256);
        usleep(100 * 1000);
        std::free(q);
        std::free(p);
    }
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const char* mode = argc > 1 ? argv[1] : "fork";
    if (!std::strcmp(mode, "main")) {
        if (sandbox() != 0) { std::perror("seccomp"); return 2; }
        work();
        std::puts("PASS main: survived a socket()-killing sandbox installed at startup");
        return 0;
    }
    // fork: the parent runs smash normally first (compressor up and ticking).
    void* keep = std::malloc(8 << 20);
    std::memset(keep, 1, 8 << 20);
    sleep(1);
    const bool restore = !std::strcmp(mode, "restore");
    pid_t pid = fork();
    if (pid < 0) { std::perror("fork"); return 2; }
    if (pid == 0) {
        if (!getenv("SECCOMP_TEST_NO_FILTER") && (restore ? sandboxRestore() : sandbox()) != 0) _exit(2);
        if (!restore) { work(); _exit(0); }
        std::free(keep);  // only d below may count as compressed
        // Compressible data, left cold long enough to be compressed, then
        // read back (each touch of a compressed page is a restore).
        const size_t n = 8u << 20;
        auto* d = static_cast<unsigned char*>(std::malloc(n));
        for (size_t i = 0; i < n; ++i) d[i] = static_cast<unsigned char>(i % 61);
        // Wait until smash has compressed (and released) most of it.
        struct Stats { unsigned long long v[6]; } st0{}, st1{};
        auto get = reinterpret_cast<int (*)(Stats*)>(dlsym(RTLD_DEFAULT, "smash_get_stats"));
        if (!get) _exit(4);
        // (A fork child's compressor restarts on an allocation once the
        // child is 100 ms old: keep allocating while waiting.)
        for (int i = 0; i < 200 && (get(&st0) != 0 || st0.v[1] < n / 4096 * 3 / 4); ++i) {
            usleep(100 * 1000);
            std::free(std::malloc(64));
        }
        if (st0.v[1] == 0) _exit(5);  // nothing compressed: the case did not run
        for (size_t i = 0; i < n; ++i)
            if (d[i] != static_cast<unsigned char>(i % 61)) _exit(3);
        get(&st1);
        std::printf("  child: %llu pages compressed, %llu decompress faults on read-back\n", st0.v[1], st1.v[5] - st0.v[5]);
        _exit(st1.v[5] > st0.v[5] ? 0 : 6);  // 6: no restore happened
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) { std::perror("waitpid"); return 2; }
    std::free(keep);
    if (WIFSIGNALED(st)) {
        std::printf("FAIL %s: the sandboxed child died of signal %d%s\n", mode, WTERMSIG(st),
                    WTERMSIG(st) == SIGSYS ? " (SIGSYS: smash made a syscall the sandbox forbids)" : "");
        return 1;
    }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        const int ec = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        std::printf("FAIL %s: child exit status %d%s\n", mode, ec,
                    ec == 5 ? " (nothing was compressed)" : ec == 6 ? " (no page was restored)" : ec == 3 ? " (data mismatch)" : "");
        return 1;
    }
    std::printf("PASS %s: the sandboxed fork child survived\n", mode);
    return 0;
}
