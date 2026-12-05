// seccomp_trap_test.cpp - smash's threads must not block SIGSYS.
//
// Sandboxes (Firefox's content sandbox, Chromium's) install a seccomp filter
// that answers some syscalls with SECCOMP_RET_TRAP and a SIGSYS handler that
// emulates them (Firefox brokers openat). A trapped syscall on a thread that
// has SIGSYS BLOCKED cannot be handled: the kernel force-delivers SIGSYS with
// the default action and the whole process dies. smash's compressor threads
// blocked every signal except SEGV/BUS/ABRT/FPE/ILL and open files on their
// own (/proc/self/maps, ...), so every Firefox content process under
// LD_PRELOAD=libsmash died with "exited on signal 31" (measured: ~50 per
// session, syscall 257 = openat).
//
// This installs the same kind of filter (openat -> TRAP), a SIGSYS handler
// that emulates the call by returning -EACCES, and then lets smash's
// compressor run for a few seconds. PASS = the process survived. Linux only.
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

static void onSigsys(int, siginfo_t* info, void* uc) {
    if (info->si_code != SYS_SECCOMP) return;
    g_trapped = g_trapped + 1;
    // Emulate the denied syscall: return -EACCES to the caller.
    auto* u = static_cast<ucontext_t*>(uc);
#if defined(__x86_64__)
    u->uc_mcontext.gregs[REG_RAX] = -EACCES;
#elif defined(__aarch64__)
    u->uc_mcontext.regs[0] = static_cast<unsigned long long>(-EACCES);
#endif
}

int main() {
    // Let smash start its compressor threads (they inherit nothing from us).
    void* keep = std::malloc(8 << 20);
    std::memset(keep, 1, 8 << 20);
    sleep(1);

    struct sigaction sa {};
    sa.sa_sigaction = onSigsys;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSYS, &sa, nullptr) != 0) { std::perror("sigaction"); return 2; }

    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_openat, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = {static_cast<unsigned short>(sizeof(filter) / sizeof(filter[0])), filter};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) { std::perror("no_new_privs"); return 77; }
    // TSYNC: apply to every thread, smash's included (as Firefox does).
    if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog) != 0) {
        std::perror("seccomp");
        return 77;
    }
    // smash's compressor ticks every few ms; give it time to open files.
    for (int i = 0; i < 40; ++i) usleep(100 * 1000);
    std::printf("trapped openat calls handled: %d\n", (int)g_trapped);
    std::free(keep);
    if (g_trapped == 0) { std::puts("SKIP: no thread opened a file"); return 77; }
    std::puts("PASS");
    return 0;
}
