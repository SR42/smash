// spawn_cold_test.cpp - posix_spawn with arguments on pages that have gone
// cold.
//
// This branch's (2026-12-14). glibc's posix_spawn runs the file actions and
// reads the attributes in the child, which shares the parent's memory, has
// every signal blocked and sets every handler to the default first: a fault
// there is not smash's to handle, and the kernel kills the child. The
// parent writes *pid with every signal blocked too. So a list of file
// actions built once and used for every spawn (what a supervisor does), once
// its page had been compressed, gave a child that died of SIGSEGV before it
// ran anything, with posix_spawn returning 0. The wrapper holds those pages
// (a wait pin) for the length of the call.
//
// Cases (argv[1]), each in full and in large-only mode. The child is this
// program with "child": it writes a line to descriptor 1 and exits 7.
//   actions  a list of 40 002 actions (1.3 MiB); the last one puts a pipe
//            on descriptor 1. Every page of the list is compressed first.
//   attr     the attributes object in the middle of a 2 MiB block that is
//            compressed first. Through posix_spawnp.
//   pid      the pid_t that posix_spawn fills, likewise.
//   busy     a list of 500 002 actions (16 MiB, the child takes a good tenth
//            of a second over it) used for one spawn after another for 10 s,
//            with the cold floor at 1 s: the list's pages are read by the
//            children only, so they reach the floor and the read check wants
//            to make them inaccessible while a child is in the middle of
//            them. (This is the case that tells holding the pages from
//            touching them before the call.)
//
//   pidfd    pidfd_spawn (glibc 2.39) with the list of actions and the int
//            it fills both compressed first. Exit 77 where glibc has none.
//
// And the calls that hand a caller's string to execve unread, which the
// kernel then cannot read (EFAULT: "command not found", or the exec fails):
//   system   system() with its command line on a compressed page
//   popen    popen() likewise
//   exec     execl, execlp, execle, fexecve and execveat, each in a fork
//            child, with the path and an argument on compressed pages
//
// Fails when: posix_spawn fails; a child does not exit 7 (signal 11 before
// the fix); the line does not arrive through the pipe; *pid is not the
// child; system() does not return the command's exit code; popen()'s
// stream does not deliver the command's output; an exec returns; the pages
// are not compressed within 30 s (not in busy); libsmash is not loaded.
// Linux, glibc.
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace {

using PageInfoFn = int (*)(const void*, int*, int*, int*);
using HintFn = void (*)(void*, size_t);
PageInfoFn g_info;
HintFn g_cold;
char g_self[4096];

constexpr size_t kPage = 4096;
constexpr int kCompressed = 2;

double now() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

// Every page of [p, p+len) compressed, within 30 s.
bool waitCompressed(const void* p, size_t len, const char* what) {
    const auto lo = reinterpret_cast<uintptr_t>(p) & ~(kPage - 1);
    const auto hi = (reinterpret_cast<uintptr_t>(p) + len - 1) & ~(kPage - 1);
    const size_t pages = (hi - lo) / kPage + 1;
    {
        int st = 0, cold = 0, rc = 0;
        if (g_info(reinterpret_cast<void*>(lo), &st, &cold, &rc) != 0) {
            std::printf("FAIL: %s is not on a page smash manages\n", what);
            return false;
        }
    }
    g_cold(reinterpret_cast<void*>(lo), pages * kPage);
    const double t0 = now();
    for (;;) {
        size_t done = 0;
        for (uintptr_t a = lo; a <= hi; a += kPage) {
            int st = 0, cold = 0, rc = 0;
            done += g_info(reinterpret_cast<void*>(a), &st, &cold, &rc) == 0 && st == kCompressed;
        }
        if (done == pages) {
            std::printf("  %s: %zu pages compressed\n", what, pages);
            return true;
        }
        if (now() - t0 > 30.0) {
            std::printf("FAIL: %s: %zu of %zu pages compressed after 30 s\n", what, done, pages);
            return false;
        }
        usleep(50 * 1000);
    }
}

// Spawns the child; its descriptor 1 is `out` where the actions say so.
// Returns 0 when the child exited 7 and (with a pipe) its line arrived.
int spawnAndCheck(posix_spawn_file_actions_t* fa, posix_spawnattr_t* attr, pid_t* pid_out, int pipe_r,
                  bool search_path = false) {
    char arg0[] = "spawn_cold_test", arg1[] = "child";
    char* const av[] = {arg0, arg1, nullptr};
    pid_t local = 0;
    pid_t* const pidp = pid_out ? pid_out : &local;
    // (A name with a slash in it is not searched for: the same program.)
    const int r = search_path ? posix_spawnp(pidp, g_self, fa, attr, av, environ)
                              : posix_spawn(pidp, g_self, fa, attr, av, environ);
    if (r != 0) {
        std::printf("  posix_spawn failed: %s\n", std::strerror(r));
        return 1;
    }
    int status = 0;
    const pid_t got = waitpid(-1, &status, 0);
    if (got != *pidp) {
        std::printf("  *pid is %d, the child was %d\n", static_cast<int>(*pidp), static_cast<int>(got));
        return 1;
    }
    if (WIFSIGNALED(status)) {
        std::printf("  the child died of signal %d before it ran\n", WTERMSIG(status));
        return 1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 7) {
        std::printf("  the child ended with status 0x%x, not exit code 7\n", status);
        return 1;
    }
    if (pipe_r >= 0) {
        char line[32] = {};
        const ssize_t n = read(pipe_r, line, sizeof(line) - 1);
        if (n != 8 || std::memcmp(line, "spawned\n", 8) != 0) {
            std::printf("  the child's line did not arrive through the pipe (read returned %zd)\n", n);
            return 1;
        }
    }
    return 0;
}

// A list of `filler` + 2 actions whose last one puts `pipe_w` on descriptor 1.
bool buildActions(posix_spawn_file_actions_t* fa, int filler, int pipe_w) {
    if (posix_spawn_file_actions_init(fa) != 0) return false;
    if (posix_spawn_file_actions_addopen(fa, 0, "/dev/null", O_RDONLY, 0) != 0) return false;
    for (int i = 0; i < filler; ++i)
        if (posix_spawn_file_actions_adddup2(fa, 2, 2) != 0) return false;
    return posix_spawn_file_actions_adddup2(fa, pipe_w, 1) == 0;
}

// glibc's posix_spawn_file_actions_t: allocated, used, the list.
void* actionList(posix_spawn_file_actions_t* fa) { return *reinterpret_cast<void**>(reinterpret_cast<char*>(fa) + 8); }

// A copy of `text` in the middle of a 2 MiB block, its page compressed.
char* coldString(const char* text, const char* what) {
    char* block = static_cast<char*>(std::malloc(2u << 20));
    if (!block) return nullptr;
    std::memset(block, 0x43, 2u << 20);
    char* s = block + (1u << 20) + 100;
    std::strcpy(s, text);
    return waitCompressed(s, std::strlen(s) + 1, what) ? s : nullptr;
}

bool stillCompressed(const void* p) {
    int st = 0, cold = 0, rc = 0;
    return g_info(p, &st, &cold, &rc) == 0 && st == kCompressed;
}

// One exec call in a fork child whose descriptor 1 is the pipe.
int execCase(const char* name, int which, char* path, char* arg, int pipe_w, int pipe_r) {
    if (!stillCompressed(path) || !stillCompressed(arg)) {
        std::printf("  %s: the strings are no longer compressed in the parent\n", name);
        return 1;
    }
    const pid_t pid = fork();
    if (pid < 0) { std::perror("  fork"); return 1; }
    if (pid == 0) {
        if (dup2(pipe_w, 1) != 1) _exit(99);
        char arg0[] = "spawn_cold_test";
        char* av[] = {arg0, arg, nullptr};
        switch (which) {
            case 0: execl(path, arg0, arg, static_cast<char*>(nullptr)); break;
            case 1: execlp(path, arg0, arg, static_cast<char*>(nullptr)); break;
            case 2: execle(path, arg0, arg, static_cast<char*>(nullptr), environ); break;
            case 3: {
                const int fd = open(g_self, O_RDONLY | O_CLOEXEC);
                fexecve(fd, av, environ);
                break;
            }
#if defined(__GLIBC__) && __GLIBC_PREREQ(2, 34)
            case 4: execveat(AT_FDCWD, path, av, environ, 0); break;
#endif
            default: _exit(98);
        }
        _exit(100 + (errno > 100 ? 100 : errno));
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 7) {
        if (WIFEXITED(status) && WEXITSTATUS(status) >= 100)
            std::printf("  %s returned: %s\n", name, std::strerror(WEXITSTATUS(status) - 100));
        else
            std::printf("  %s: the child ended with status 0x%x\n", name, status);
        return 1;
    }
    char line[32] = {};
    const ssize_t n = read(pipe_r, line, sizeof(line) - 1);
    if (n != 8 || std::memcmp(line, "spawned\n", 8) != 0) {
        std::printf("  %s: the program's line did not arrive (read returned %zd)\n", name, n);
        return 1;
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && !std::strcmp(argv[1], "child")) {
        const ssize_t n = write(1, "spawned\n", 8);
        _exit(n == 8 ? 7 : 8);
    }
    setvbuf(stdout, nullptr, _IONBF, 0);
    const char* mode = argc > 1 ? argv[1] : "actions";
    g_info = reinterpret_cast<PageInfoFn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    g_cold = reinterpret_cast<HintFn>(dlsym(RTLD_DEFAULT, "smash_hint_cold"));
    if (!g_info || !g_cold) {
        std::puts("FAIL: not running under libsmash (smash_page_info or smash_hint_cold is missing)");
        return 1;
    }
    const ssize_t len = readlink("/proc/self/exe", g_self, sizeof(g_self) - 1);
    if (len <= 0) { std::perror("FAIL: readlink(/proc/self/exe)"); return 1; }
    g_self[len] = 0;
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0) { std::perror("FAIL: pipe2"); return 1; }

    int failures = 0;
    if (!std::strcmp(mode, "actions")) {
        constexpr int kFiller = 40000;
        posix_spawn_file_actions_t fa;
        if (!buildActions(&fa, kFiller, pfd[1])) { std::puts("FAIL: could not build the actions"); return 1; }
        if (!waitCompressed(actionList(&fa), static_cast<size_t>(kFiller + 2) * 32, "the list of file actions")) return 1;
        failures += spawnAndCheck(&fa, nullptr, nullptr, pfd[0]);
    } else if (!std::strcmp(mode, "attr")) {
        char* block = static_cast<char*>(std::malloc(2u << 20));
        if (!block) { std::puts("FAIL: malloc"); return 1; }
        std::memset(block, 0x41, 2u << 20);
        auto* attr = reinterpret_cast<posix_spawnattr_t*>(block + (1u << 20));
        if (posix_spawnattr_init(attr) != 0) { std::puts("FAIL: posix_spawnattr_init"); return 1; }
        // A flag the child must act on: the signal mask it starts with.
        sigset_t none;
        sigemptyset(&none);
        posix_spawnattr_setsigmask(attr, &none);
        posix_spawnattr_setflags(attr, POSIX_SPAWN_SETSIGMASK);
        posix_spawn_file_actions_t fa;
        if (!buildActions(&fa, 0, pfd[1])) { std::puts("FAIL: could not build the actions"); return 1; }
        if (!waitCompressed(attr, sizeof(*attr), "the attributes")) return 1;
        failures += spawnAndCheck(&fa, attr, nullptr, pfd[0], true);
    } else if (!std::strcmp(mode, "pid")) {
        char* block = static_cast<char*>(std::malloc(2u << 20));
        if (!block) { std::puts("FAIL: malloc"); return 1; }
        std::memset(block, 0x42, 2u << 20);
        auto* pid = reinterpret_cast<pid_t*>(block + (1u << 20));
        posix_spawn_file_actions_t fa;
        if (!buildActions(&fa, 0, pfd[1])) { std::puts("FAIL: could not build the actions"); return 1; }
        if (!waitCompressed(pid, sizeof(*pid), "the pid_t")) return 1;
        failures += spawnAndCheck(&fa, nullptr, pid, pfd[0]);
    } else if (!std::strcmp(mode, "busy")) {
        constexpr int kFiller = 500000;
        posix_spawn_file_actions_t fa;
        if (!buildActions(&fa, kFiller, pfd[1])) { std::puts("FAIL: could not build the actions"); return 1; }
        int st = 0, cold = 0, rc = 0;
        if (g_info(actionList(&fa), &st, &cold, &rc) != 0) {
            std::puts("FAIL: the list of file actions is not on a page smash manages");
            return 1;
        }
        const double t0 = now();
        int spawns = 0;
        while (now() - t0 < 10.0 && !failures) {
            failures += spawnAndCheck(&fa, nullptr, nullptr, pfd[0]);
            ++spawns;
        }
        std::printf("  %d spawns in %.1f s\n", spawns, now() - t0);
    } else if (!std::strcmp(mode, "pidfd")) {
        using PidfdSpawnFn = int (*)(int*, const char*, const posix_spawn_file_actions_t*, const posix_spawnattr_t*,
                                     char* const[], char* const[]);
        const auto fn = reinterpret_cast<PidfdSpawnFn>(dlsym(RTLD_DEFAULT, "pidfd_spawn"));
        if (!fn) { std::puts("SKIP: this glibc has no pidfd_spawn (2.39)"); return 77; }
        constexpr int kFiller = 40000;
        posix_spawn_file_actions_t fa;
        if (!buildActions(&fa, kFiller, pfd[1])) { std::puts("FAIL: could not build the actions"); return 1; }
        char* block = static_cast<char*>(std::malloc(2u << 20));
        if (!block) { std::puts("FAIL: malloc"); return 1; }
        std::memset(block, 0x44, 2u << 20);
        int* const pidfd = reinterpret_cast<int*>(block + (1u << 20));
        *pidfd = -1;
        if (!waitCompressed(actionList(&fa), static_cast<size_t>(kFiller + 2) * 32, "the list of file actions")) return 1;
        if (!waitCompressed(pidfd, sizeof(*pidfd), "the int for the pidfd")) return 1;
        char arg0[] = "spawn_cold_test", arg1[] = "child";
        char* const av[] = {arg0, arg1, nullptr};
        const int r = fn(pidfd, g_self, &fa, nullptr, av, environ);
        if (r != 0) {
            std::printf("  pidfd_spawn failed: %s\n", std::strerror(r));
            ++failures;
        } else {
            siginfo_t si{};
            if (waitid(P_PIDFD, static_cast<id_t>(*pidfd), &si, WEXITED) != 0 || si.si_code != CLD_EXITED ||
                si.si_status != 7) {
                std::printf("  the child: si_code %d, si_status %d (want exited, 7)\n", si.si_code, si.si_status);
                ++failures;
            }
            char line[32] = {};
            const ssize_t n = failures ? 0 : read(pfd[0], line, sizeof(line) - 1);
            if (!failures && (n != 8 || std::memcmp(line, "spawned\n", 8) != 0)) {
                std::printf("  the child's line did not arrive through the pipe (read returned %zd)\n", n);
                ++failures;
            }
        }
    } else if (!std::strcmp(mode, "system")) {
        char* cmd = coldString("exit 7", "the command line");
        if (!cmd) return 1;
        const int r = system(cmd);
        if (!WIFEXITED(r) || WEXITSTATUS(r) != 7) {
            std::printf("  system() returned 0x%x, not exit code 7 (127: the shell was not started)\n", r);
            ++failures;
        }
    } else if (!std::strcmp(mode, "popen")) {
        char* cmd = coldString("echo spawned", "the command line");
        if (!cmd) return 1;
        FILE* f = popen(cmd, "r");
        char line[32] = {};
        if (!f || !std::fgets(line, sizeof(line), f) || std::strcmp(line, "spawned\n") != 0) {
            std::printf("  popen(): %s, read \"%s\"\n", f ? "a stream" : std::strerror(errno), line);
            ++failures;
        }
        const int r = f ? pclose(f) : -1;
        if (r != 0) { std::printf("  pclose() returned 0x%x\n", r); ++failures; }
    } else if (!std::strcmp(mode, "exec")) {
        char* path = coldString(g_self, "the path");
        char* arg = coldString("child", "the argument");
        if (!path || !arg) return 1;
        const char* const names[] = {"execl", "execlp", "execle", "fexecve", "execveat"};
#if defined(__GLIBC__) && __GLIBC_PREREQ(2, 34)
        constexpr int kCalls = 5;
#else
        constexpr int kCalls = 4;   // glibc has execveat from 2.34
#endif
        for (int which = 0; which < kCalls; ++which) failures += execCase(names[which], which, path, arg, pfd[1], pfd[0]);
    } else {
        std::printf("usage: %s actions|attr|pid|busy|pidfd|system|popen|exec\n", argv[0]);
        return 2;
    }
    if (failures) { std::printf("FAIL %s\n", mode); return 1; }
    std::printf("PASS %s\n", mode);
    return 0;
}
