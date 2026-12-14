// seccomp_trap_test.cpp - smash's threads must not block SIGSYS.
//
// From upstream #163. Sandboxes (Firefox's content sandbox, Chromium's)
// install a seccomp filter that answers some system calls with
// SECCOMP_RET_TRAP, and a SIGSYS handler that emulates them (Firefox brokers
// openat). A trapped call on a thread that has SIGSYS blocked cannot be
// handled: the kernel delivers SIGSYS with the default action and the process
// dies. smash's threads blocked every signal except SEGV/BUS/ABRT/FPE/ILL,
// and they open files (/proc/self/task/<tid>/syscall once a tick, ...), so
// every Firefox content process under the preload "exited on signal 31"
// (upstream's measurement: about 50 a session, system call 257 = openat).
//
// Two parts:
//  1. This branch's. Every thread's blocked set is read from
//     /proc/self/task/<tid>/status. No thread may block a synchronous signal
//     (SEGV, BUS, ABRT, FPE, ILL, TRAP, SYS), and every thread but the main
//     one (they are all smash's: the test creates none) must block SIGTERM
//     and SIGUSR2, which is what the mask is for. The trap in part 2 only
//     proves the mask of a thread that opens a file; a decommit thread does
//     not, and is started here by a large free.
//  2. Upstream's. openat -> SECCOMP_RET_TRAP for every thread (TSYNC), a
//     SIGSYS handler that makes the call return -EACCES, and 4 s of the
//     compressor running. The process must survive, and at least one trap
//     must have come from a thread that is not the main one: none means that
//     smash's threads no longer open files and this part tests nothing,
//     which fails.
// Linux only. Exit 77 where seccomp filters cannot be installed.
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef SYS_SECCOMP
#define SYS_SECCOMP 1  // si_code for a seccomp-generated SIGSYS
#endif

static volatile sig_atomic_t g_trapped = 0;
static volatile sig_atomic_t g_trapped_other = 0;
static long g_main_tid = 0;

static void onSigsys(int, siginfo_t* info, void* uc) {
    if (info->si_code != SYS_SECCOMP) return;
    g_trapped = g_trapped + 1;
    // Emulate the denied call: return -EACCES to the caller.
    auto* u = static_cast<ucontext_t*>(uc);
#if defined(__x86_64__)
    u->uc_mcontext.gregs[REG_RAX] = -EACCES;
    const long self = [] { long r; __asm__ volatile("syscall" : "=a"(r) : "a"(SYS_gettid) : "rcx", "r11", "memory"); return r; }();
#elif defined(__aarch64__)
    u->uc_mcontext.regs[0] = static_cast<unsigned long long>(-EACCES);
    const long self = [] {
        register long x8 __asm__("x8") = SYS_gettid;
        register long x0 __asm__("x0");
        __asm__ volatile("svc 0" : "=r"(x0) : "r"(x8) : "memory");
        return x0;
    }();
#else
    const long self = g_main_tid;
#endif
    if (self != g_main_tid) g_trapped_other = g_trapped_other + 1;
}

// Part 1. Returns the number of failures; *others = threads besides main.
static int checkMasks(int* others) {
    static const int kSync[] = {SIGSEGV, SIGBUS, SIGABRT, SIGFPE, SIGILL, SIGTRAP, SIGSYS};
    static const int kAsync[] = {SIGTERM, SIGUSR2};
    int failures = 0;
    *others = 0;
    DIR* d = opendir("/proc/self/task");
    if (!d) { std::perror("FAIL: /proc/self/task"); return 1; }
    while (dirent* e = readdir(d)) {
        const long tid = std::strtol(e->d_name, nullptr, 10);
        if (tid <= 0) continue;
        char path[64], line[256], comm[32] = "?";
        std::snprintf(path, sizeof(path), "/proc/self/task/%ld/status", tid);
        FILE* f = std::fopen(path, "r");
        if (!f) continue;   // the thread ended
        unsigned long long blocked = 0;
        bool have = false;
        while (std::fgets(line, sizeof(line), f)) {
            if (std::strncmp(line, "Name:", 5) == 0) std::sscanf(line + 5, " %31[^\n]", comm);
            if (std::strncmp(line, "SigBlk:", 7) == 0) {
                blocked = std::strtoull(line + 7, nullptr, 16);
                have = true;
            }
        }
        std::fclose(f);
        if (!have) { std::printf("FAIL: no SigBlk line for thread %ld\n", tid); ++failures; continue; }
        const bool is_main = tid == g_main_tid;
        if (!is_main) ++*others;
        for (int sig : kSync) {
            if (blocked & (1ull << (sig - 1))) {
                std::printf("FAIL: thread %ld (%s) blocks signal %d (blocked set %016llx)\n", tid, comm, sig, blocked);
                ++failures;
            }
        }
        if (!is_main) {
            for (int sig : kAsync) {
                if (!(blocked & (1ull << (sig - 1)))) {
                    std::printf("FAIL: smash's thread %ld (%s) does not block signal %d (blocked set %016llx)\n", tid,
                                comm, sig, blocked);
                    ++failures;
                }
            }
        }
    }
    closedir(d);
    return failures;
}

int main() {
    g_main_tid = syscall(SYS_gettid);
    // Let smash start its threads: the compressor's at the first tick, a
    // decommit thread at a large free.
    void* keep = std::malloc(8 << 20);
    std::memset(keep, 1, 8 << 20);
    void* gone = std::malloc(4 << 20);
    std::memset(gone, 2, 4 << 20);
    std::free(gone);
    sleep(1);

    int others = 0;
    const int mask_failures = checkMasks(&others);
    std::printf("threads besides the main one: %d\n", others);
    if (others == 0) { std::puts("FAIL: smash has no thread running"); return 1; }
    if (mask_failures) return 1;

    struct sigaction sa {};
    sa.sa_sigaction = onSigsys;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSYS, &sa, nullptr) != 0) { std::perror("FAIL: sigaction"); return 1; }

    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_openat, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = {static_cast<unsigned short>(sizeof(filter) / sizeof(filter[0])), filter};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) { std::perror("SKIP: no_new_privs"); return 77; }
    // TSYNC: the filter applies to every thread, smash's included (as
    // Firefox installs it).
    if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog) != 0) {
        std::perror("SKIP: seccomp");
        return 77;
    }
    for (int i = 0; i < 40; ++i) usleep(100 * 1000);
    std::printf("trapped openat calls handled: %d, on smash's threads: %d\n", static_cast<int>(g_trapped),
                static_cast<int>(g_trapped_other));
    std::free(keep);
    if (g_trapped_other == 0) {
        std::puts("FAIL: no thread of smash's made an openat in 4 s: the trap tests nothing");
        return 1;
    }
    std::puts("PASS");
    return 0;
}
