// futex_interrupt_driver <idle_sec> <prog> [args...]
//
// Runs prog with a pipe on its stdin, lets it idle (so smash reclaims its
// waiters' pages), then interrupts every one of its threads' futex waits
// with no user-mode code running in them: a SIGSTOP/SIGCONT group stop, and
// after another idle period a ptrace attach/detach of each thread (we are
// the parent, so Yama ptrace_scope 1 allows it). Then writes "go\n" to the
// program's stdin and exits with its status. Used for programs that cannot
// interrupt themselves (tests/rust/condvar_wait.rs). Linux only.
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <signal.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <idle_sec> <prog> [args...]\n", argv[0]);
        return 2;
    }
    const unsigned idle = static_cast<unsigned>(std::atoi(argv[1]));
    int fds[2];
    if (pipe(fds) != 0) return 2;
    const pid_t pid = fork();
    if (pid == 0) {
        dup2(fds[0], 0);
        close(fds[0]);
        close(fds[1]);
        execv(argv[2], argv + 2);
        _exit(127);
    }
    close(fds[0]);
    sleep(idle);
    kill(pid, SIGSTOP);
    usleep(200 * 1000);
    kill(pid, SIGCONT);
    fprintf(stderr, "driver: stop/cont done\n");
    sleep(idle);
    int attached = 0, failed = 0;
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/task", pid);
    if (DIR* d = opendir(path)) {
        while (dirent* e = readdir(d)) {
            const pid_t tid = static_cast<pid_t>(std::atoi(e->d_name));
            if (tid <= 0) continue;
            if (ptrace(PTRACE_ATTACH, tid, nullptr, nullptr) != 0) { ++failed; continue; }
            int s = 0;
            waitpid(tid, &s, __WALL);
            ptrace(PTRACE_DETACH, tid, nullptr, nullptr);
            ++attached;
        }
        closedir(d);
    }
    fprintf(stderr, "driver: ptrace attach/detach %d thread(s), %d refused\n", attached, failed);
    usleep(500 * 1000);
    if (write(fds[1], "go\n", 3) != 3) fprintf(stderr, "driver: write failed\n");
    close(fds[1]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (WIFSIGNALED(st)) {
        fprintf(stderr, "driver: program killed by signal %d\n", WTERMSIG(st));
        return 1;
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}
