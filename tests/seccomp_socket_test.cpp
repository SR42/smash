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
// Two cases, each installing socket() -> SECCOMP_RET_KILL_PROCESS:
//   fork  the filter goes on in a fork child right after fork() returns
//         (the fork server pattern); the child then allocates and lets the
//         compressor run.
//   main  the filter goes on at the top of main (a sandbox applied at
//         startup), then the same.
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
#include <cstring>

#ifndef SECCOMP_RET_KILL_PROCESS
#define SECCOMP_RET_KILL_PROCESS 0x80000000U
#endif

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
    pid_t pid = fork();
    if (pid < 0) { std::perror("fork"); return 2; }
    if (pid == 0) {
        if (sandbox() != 0) _exit(2);
        work();
        _exit(0);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) { std::perror("waitpid"); return 2; }
    std::free(keep);
    if (WIFSIGNALED(st)) {
        std::printf("FAIL fork: the sandboxed child died of signal %d%s\n", WTERMSIG(st),
                    WTERMSIG(st) == SIGSYS ? " (SIGSYS: a smash thread called socket())" : "");
        return 1;
    }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        std::printf("FAIL fork: child exit status %d\n", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
        return 1;
    }
    std::puts("PASS fork: the sandboxed fork child survived");
    return 0;
}
