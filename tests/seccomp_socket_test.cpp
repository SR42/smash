// seccomp_socket_test.cpp - what smash does once the program is under a
// system call filter.
//
// From upstream #176 (the three cases and what each filter forbids; the
// checks are this branch's). A sandboxed process has the system calls its
// filter allows and is killed for any other, and it sandboxes itself at a
// time of its own choosing: Firefox's processes at the start of main, or,
// forked from its fork server, as soon as fork() returns. Three things the
// library did then, each of which killed every such process:
//
//   - the compressor's first tick probed for the smash-idled daemon with
//     socket(), which no policy allows;
//   - a fork child's first restore opened /proc/self/mem. The broker refuses
//     the open, the restore fell back to mremap(MREMAP_FIXED), and no policy
//     allows that;
//   - with /proc/self/mem open, the restore wrote with pwrite64, which the
//     RDD and utility policies do not allow (read, write and lseek they do).
//
// Cases (argv[1]), each in full and in large-only mode:
//   main     the filter goes on at the start of main, in the process the
//            library was loaded into, and refuses every openat with EACCES
//            as the broker does (upstream's allows it): what smash needs
//            under the filter it has opened before main
//   fork     the filter goes on in a fork child, first thing
//   restore  as fork, and the filter refuses every openat
// The filter traps socket, mremap, pwrite64 and prctl(PR_GET_SECCOMP) (a
// process cannot ask whether it is sandboxed: the utility policy kills on
// that too) for every thread. Under it the process lets 8 MiB go cold,
// waits until three quarters of it are compressed, and reads it back. That
// takes the compressor's ticks, a compressor started in the child, and a
// restore per page that faults.
//
// A trap, not a kill: the SIGSYS handler names the call before it ends the
// process. (smash's threads do not block SIGSYS: test_seccomp_trap.)
//
// Fails when: a forbidden call is made; nothing is compressed in 30 s; the
// data read back differs; no access decompressed a page; libsmash is not
// loaded. Exit 77 only where a seccomp filter cannot be installed.
// Linux only.
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <initializer_list>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_SECCOMP
#define SYS_SECCOMP 1  // si_code for a seccomp-generated SIGSYS
#endif

namespace {

struct Stats {
    unsigned long long managed_bytes, compressed_pages, compressed_bytes, stored_bytes, compressions,
        decompress_faults;
};
using GetStats = int (*)(Stats*);

// Exit codes of the sandboxed process.
enum { kOk = 0, kNoFilter = 2, kForbidden = 3, kMismatch = 4, kNothingCompressed = 5, kNoRestore = 6, kNoSmash = 7 };

const char* callName(int nr) {
    switch (nr) {
        case __NR_socket: return "socket";
        case __NR_mremap: return "mremap";
        case __NR_pwrite64: return "pwrite64";
        case __NR_prctl: return "prctl(PR_GET_SECCOMP)";
        default: return "?";
    }
}

// Async-signal-safe, and on whatever thread made the call: one of smash's,
// or the program's own inside smash's fault handler.
void onSigsys(int, siginfo_t* info, void*) {
    if (info->si_code != SYS_SECCOMP) return;
    char buf[160];
    char num[16];
    int n = 0, v = info->si_syscall;
    do { num[n++] = static_cast<char>('0' + v % 10); v /= 10; } while (v > 0 && n < 15);
    size_t len = 0;
    auto put = [&](const char* s) {
        while (*s && len < sizeof(buf) - 1) buf[len++] = *s++;
    };
    put("FAIL: under the filter, smash made system call ");
    while (n > 0 && len < sizeof(buf) - 1) buf[len++] = num[--n];
    put(" (");
    put(callName(info->si_syscall));
    put(syscall(SYS_gettid) == getpid() ? ") on the main thread\n" : ") on another thread\n");
    (void)!write(1, buf, len);
    _exit(kForbidden);
}

// 0, or -1 with errno set where the host does not let a filter be installed.
int sandbox(bool deny_open) {
    struct sigaction sa {};
    sa.sa_sigaction = onSigsys;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSYS, &sa, nullptr) != 0) return -1;

    struct sock_filter filter[24];
    unsigned short n = 0;
    auto add = [&](struct sock_filter f) { filter[n++] = f; };
    const struct sock_filter load_nr = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
    const struct sock_filter trap = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP);
    add(load_nr);
    for (int nr : {__NR_socket, __NR_mremap, __NR_pwrite64}) {
        add(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, static_cast<unsigned>(nr), 0, 1));
        add(trap);
    }
    add(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_prctl, 0, 4));
    add(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0])));
    add(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, PR_GET_SECCOMP, 0, 1));
    add(trap);
    add(load_nr);
    if (deny_open) {
        add(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_openat, 0, 1));
        add(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EACCES));
    }
    add(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
    struct sock_fprog prog = {n, filter};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return -1;
    // TSYNC: every thread there is, smash's included, as Firefox installs it.
    if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog) != 0) {
        if (errno == 0) errno = EBUSY;   // a thread could not be brought under it
        return -1;
    }
    return 0;
}

double now() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

// The compiler must not see that these blocks are never used: at -O2 it
// removes a malloc whose block is only written and freed, and a fork child
// that allocates nothing starts no compressor.
void* volatile g_block;
void churn() {
    g_block = std::malloc(2u << 20);
    if (void* p = g_block) std::memset(p, 0x5a, 2u << 20);
    void* volatile small = std::malloc(256);
    if (void* q = small) std::memset(q, 0x5b, 256);
    usleep(100 * 1000);
    std::free(small);
    std::free(g_block);
}

// 8 MiB that go cold, are compressed and are read back. An exit code.
int coldCycle(GetStats get) {
    const size_t n = 8u << 20;
    auto* d = static_cast<unsigned char*>(std::malloc(n));
    if (!d) return kNoSmash;
    for (size_t i = 0; i < n; ++i) d[i] = static_cast<unsigned char>(i % 61);
    Stats before{}, after{};
    const unsigned long long want = n / 4096 * 3 / 4;
    // (A fork child's compressor starts again at a thread's start or at an
    // allocation: the churn is both.)
    const double t0 = now();
    for (;;) {
        if (get(&before) != 0) return kNoSmash;
        if (before.compressed_pages >= want) break;
        if (now() - t0 > 30.0) {
            std::printf("  %llu of %zu pages compressed after 30 s\n", before.compressed_pages, n / 4096);
            return kNothingCompressed;
        }
        churn();
    }
    const double t1 = now();
    for (size_t i = 0; i < n; ++i) {
        if (d[i] != static_cast<unsigned char>(i % 61)) {
            std::printf("  byte %zu reads %u, written %u\n", i, static_cast<unsigned>(d[i]),
                        static_cast<unsigned>(i % 61));
            return kMismatch;
        }
    }
    if (get(&after) != 0) return kNoSmash;
    std::printf("  %llu pages compressed after %.1f s; %llu accesses decompressed a page on the way back\n",
                before.compressed_pages, t1 - t0, after.decompress_faults - before.decompress_faults);
    std::free(d);
    return after.decompress_faults > before.decompress_faults ? kOk : kNoRestore;
}

const char* why(int code) {
    switch (code) {
        case kForbidden: return "smash made a system call the filter forbids";
        case kMismatch: return "the data read back differs";
        case kNothingCompressed: return "the 8 MiB were not compressed: no compressor ran under the filter";
        case kNoRestore: return "no access decompressed a page";
        case kNoSmash: return "smash_get_stats failed";
        default: return "unexpected exit status";
    }
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const char* mode = argc > 1 ? argv[1] : "fork";
    const bool in_main = !std::strcmp(mode, "main");
    const bool restore = !std::strcmp(mode, "restore");
    if (!in_main && !restore && std::strcmp(mode, "fork") != 0) {
        std::printf("usage: %s main|fork|restore\n", argv[0]);
        return 2;
    }
    const auto get = reinterpret_cast<GetStats>(dlsym(RTLD_DEFAULT, "smash_get_stats"));
    Stats st{};
    if (!get || get(&st) != 0) {
        std::puts("FAIL: not running under libsmash (smash_get_stats is missing or reports no compressor)");
        return 1;
    }

    if (in_main) {
        if (sandbox(true) != 0) { std::perror("SKIP: seccomp filter"); return 77; }
        const int code = coldCycle(get);
        if (code != kOk) { std::printf("FAIL main: %s\n", why(code)); return 1; }
        std::puts("PASS main: compressed and restored under a filter installed at the start of main");
        return 0;
    }

    // The parent first runs as any process does, its compressor ticking.
    void* keep = std::malloc(8u << 20);
    if (!keep) { std::puts("FAIL: malloc"); return 1; }
    std::memset(keep, 1, 8u << 20);
    sleep(1);
    const pid_t pid = fork();
    if (pid < 0) { std::perror("FAIL: fork"); return 1; }
    if (pid == 0) {
        if (sandbox(restore) != 0) {
            std::perror("SKIP: seccomp filter");
            _exit(kNoFilter);
        }
        std::free(keep);   // only the child's own block counts as compressed
        _exit(coldCycle(get));
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid) { std::perror("FAIL: waitpid"); return 1; }
    std::free(keep);
    if (WIFSIGNALED(status)) {
        std::printf("FAIL %s: the sandboxed child died of signal %d%s\n", mode, WTERMSIG(status),
                    WTERMSIG(status) == SIGSYS ? " (SIGSYS with no handler run: a thread had it blocked)" : "");
        return 1;
    }
    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (code == kNoFilter) return 77;
    if (code != kOk) { std::printf("FAIL %s: %s\n", mode, why(code)); return 1; }
    std::printf("PASS %s: the sandboxed fork child compressed and restored\n", mode);
    return 0;
}
