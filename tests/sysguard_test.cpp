// sysguard_test.cpp — the generic syscall guard (src/sysguard).
//
// Each case parks user memory a syscall's kernel side will touch on a smash
// page until smash has compressed it, then makes the call and checks it
// worked. The kernel never raises the signal smash restores pages on for its
// own accesses (EFAULT instead; for consuming calls, the consumed data is
// lost), so without the guard every case fails. SMASH_SYSGUARD=0 is the
// negative control.
//
//   spawn_file_actions  posix_spawn with an addopen file action: glibc
//                       strdup()s the path into smash memory, and the child's
//                       open() reads it. No other code path warms it.
//   raw_execve          syscall(SYS_execve) with argv strings on a compressed
//                       page (Rust / Go style raw syscalls).
//   raw_recvmsg_control syscall(SYS_recvmsg) with msg_control on a compressed
//                       page: the data and its SCM_RIGHTS fd are consumed
//                       before msg_control is written.
//   raw_nested          syscall(SYS_recvmsg): msghdr and iovec on the stack,
//                       the data buffer on a compressed heap page (nested
//                       pointers through non-smash memory).
//   ioctl_out           ioctl(FIONREAD) writing an int on a compressed page.
//   bad_pointers        nested pointers that are invalid (msg_iov = 0x10):
//                       the call fails with EFAULT, the guard does not crash.
//
// Runs under libsmash_testhooks (smash_test_page_state). Exit 0 = pass.
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <spawn.h>
#include <sched.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char** environ;

namespace {

constexpr size_t kBig = 2u << 20;  // >= 1 MiB: smash's VmRegion in both modes
int (*page_state)(const void*) = nullptr;

double now() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}
void sleepMs(int ms) {
    timespec ts{ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, nullptr);
}

// Wait until smash has compressed the page under p. Nothing in this process
// may touch it meanwhile.
bool waitCompressed(const void* p, const char* what, int secs = 60) {
    const double end = now() + secs;
    int st = -1;
    while (now() < end) {
        st = page_state(p);
        if (st == 2) {  // COMPRESSED; give the deferred sweeper time to reclaim it
            sleepMs(1500);
            printf("  %s: page compressed (smash state=%d)\n", what, page_state(p));
            return true;
        }
        sleepMs(20);
    }
    printf("  %s: page never compressed in %d s (smash state=%d)\n", what, secs, st);
    return false;
}

char* bigBuffer() {
    auto* p = static_cast<char*>(malloc(kBig));
    if (!p) { perror("malloc"); exit(2); }
    memset(p, 0, 4096);
    return p;
}

// ── posix_spawn file action path (strdup'd by glibc) ─────────────────────
int caseSpawnFileActions() {
    static_assert(sizeof(posix_spawn_file_actions_t) == 80, "glibc layout the guard assumes");
    static_assert(sizeof(posix_spawnattr_t) == 336, "glibc layout the guard assumes");
    // glibc strdup()s the path into smash memory. A ~3000-byte path
    // ("/./" repeated, then "/dev/null"; under PATH_MAX) is one large object,
    // mostly alone on its page, which goes cold and compresses.
    const char* base = "/dev/null";
    const size_t blen = strlen(base);
    char buf[3000];
    size_t n = 0;
    while (n + 2 + blen + 1 < sizeof buf) { buf[n++] = '/'; buf[n++] = '.'; }
    memcpy(buf + n, base, blen + 1);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    if (posix_spawn_file_actions_addopen(&fa, 5, buf, O_RDONLY, 0) != 0) { perror("addopen"); return 2; }
    // glibc: posix_spawn_file_actions_t { int __allocated, __used; struct
    // __spawn_action* __actions; int __pad[16]; } and struct __spawn_action
    // { int tag; union { ...; struct { int fd; char* path; int oflag; mode_t
    // mode; } open_action; } } (glibc >= 2.29 strdup()s path): path at +16.
    char* copy = nullptr;
    {
        char* actions = nullptr;
        memcpy(&actions, reinterpret_cast<char*>(&fa) + 8, sizeof actions);
        if (actions) memcpy(&copy, actions + 16, sizeof copy);
        if (copy && strcmp(copy, buf) != 0) copy = nullptr;
    }
    if (!copy) { printf("  could not find glibc's copy of the path\n"); return 2; }
    printf("  file action path copy at %p (%zu bytes)\n", static_cast<void*>(copy), strlen(copy));
    if (!waitCompressed(copy, "file action path")) return 3;
    char* argv[] = {const_cast<char*>("/bin/true"), nullptr};
    pid_t pid = 0;
    int r = posix_spawn(&pid, "/bin/true", &fa, nullptr, argv, environ);
    int st = 0;
    if (r == 0) waitpid(pid, &st, 0);
    printf("  posix_spawn: ret=%d (%s) status=%#x\n", r, r ? strerror(r) : "ok", st);
    if (r != 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        printf("FAIL spawn_file_actions\n");
        return 1;
    }
    printf("PASS spawn_file_actions\n");
    return 0;
}

// ── raw syscall(SYS_execve) with argv on a compressed page ───────────────
int caseRawExecve() {
    char* buf = bigBuffer();
    strcpy(buf, "/bin/true");
    char** argv = reinterpret_cast<char**>(buf + 64);
    argv[0] = buf;
    argv[1] = nullptr;
    if (!waitCompressed(buf, "argv strings")) return 3;
    pid_t pid = fork();
    if (pid == 0) {
        syscall(SYS_execve, buf, argv, environ);
        _exit(errno == EFAULT ? 14 : 99);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    printf("  child status=%#x\n", st);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        printf("FAIL raw_execve (child exit %d; 14 = EFAULT)\n", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
        return 1;
    }
    printf("PASS raw_execve\n");
    return 0;
}

// ── raw syscall(SYS_recvmsg), msg_control on a compressed page ────────────
int sendWithFd(int s, char fill) {
    int pass = dup(1);
    char payload[100];
    memset(payload, fill, sizeof payload);
    iovec siov{payload, sizeof payload};
    alignas(cmsghdr) char sc[CMSG_SPACE(sizeof(int))];
    msghdr sm{};
    sm.msg_iov = &siov;
    sm.msg_iovlen = 1;
    sm.msg_control = sc;
    sm.msg_controllen = sizeof sc;
    cmsghdr* c = CMSG_FIRSTHDR(&sm);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &pass, sizeof(int));
    return sendmsg(s, &sm, 0) == static_cast<ssize_t>(sizeof payload) ? 0 : -1;
}

int caseRawRecvmsgControl() {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) { perror("socketpair"); return 2; }
    char* cbuf = bigBuffer();
    if (!waitCompressed(cbuf, "msg_control")) return 3;
    if (sendWithFd(sv[0], 'A') != 0) { perror("sendmsg"); return 2; }
    char data[100];
    iovec riov{data, sizeof data};
    msghdr rm{};
    rm.msg_iov = &riov;
    rm.msg_iovlen = 1;
    rm.msg_control = cbuf;
    rm.msg_controllen = CMSG_SPACE(sizeof(int));
    long r = syscall(SYS_recvmsg, sv[1], &rm, MSG_DONTWAIT);
    int fds = 0;
    if (r > 0)
        for (cmsghdr* cc = CMSG_FIRSTHDR(&rm); cc; cc = CMSG_NXTHDR(&rm, cc))
            if (cc->cmsg_level == SOL_SOCKET && cc->cmsg_type == SCM_RIGHTS) ++fds;
    printf("  recvmsg: ret=%ld errno=%d fds=%d flags=%#x\n", r, r < 0 ? errno : 0, fds, rm.msg_flags);
    if (r != 100 || data[0] != 'A' || fds != 1 || (rm.msg_flags & MSG_CTRUNC)) {
        printf("FAIL raw_recvmsg_control: the message or its descriptor was lost\n");
        return 1;
    }
    printf("PASS raw_recvmsg_control\n");
    return 0;
}

// ── nested: msghdr + iovec on the stack, data on a compressed heap page ───
int caseRawNested() {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) { perror("socketpair"); return 2; }
    char* data = bigBuffer();
    if (!waitCompressed(data, "data buffer")) return 3;
    if (send(sv[0], "hello", 5, 0) != 5) { perror("send"); return 2; }
    iovec riov{data, 64};
    msghdr rm{};
    rm.msg_iov = &riov;
    rm.msg_iovlen = 1;
    long r = syscall(SYS_recvmsg, sv[1], &rm, MSG_DONTWAIT);
    printf("  recvmsg: ret=%ld errno=%d data='%.5s'\n", r, r < 0 ? errno : 0, r > 0 ? data : "");
    if (r != 5 || memcmp(data, "hello", 5) != 0) {
        printf("FAIL raw_nested\n");
        return 1;
    }
    printf("PASS raw_nested\n");
    return 0;
}

// ── ioctl(FIONREAD) into a compressed int ─────────────────────────────────
int caseIoctlOut() {
    int p[2];
    if (pipe(p) != 0) { perror("pipe"); return 2; }
    if (write(p[1], "abc", 3) != 3) { perror("write"); return 2; }
    char* buf = bigBuffer();
    if (!waitCompressed(buf, "ioctl output")) return 3;
    int* out = reinterpret_cast<int*>(buf + 128);
    int r = ioctl(p[0], FIONREAD, out);
    printf("  ioctl: ret=%d errno=%d value=%d\n", r, r < 0 ? errno : 0, r == 0 ? *out : -1);
    if (r != 0 || *out != 3) {
        printf("FAIL ioctl_out\n");
        return 1;
    }
    printf("PASS ioctl_out\n");
    return 0;
}

// ── the app replaced smash's SIGSEGV handler ─────────────────────────────
// The guard's probe loads of foreign memory need smash's handler to turn a
// fault into a failed load. An app that installs its own SIGSEGV handler
// after smash (perf does, at startup) would get the guard's probe fault
// instead: perf died in its crash dumper. The guard re-claims the handler
// before its first foreign probe; the app's handler must never run here.
void appSegv(int) { _exit(77); }
int caseForeignHandler() {
    struct sigaction sa{};
    sa.sa_handler = appSegv;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, nullptr) != 0) { perror("sigaction"); return 2; }
    // A plausible address with nothing mapped there.
    void* hole = mmap(nullptr, 1 << 20, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    munmap(hole, 1 << 20);
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) { perror("socketpair"); return 2; }
    if (send(sv[0], "x", 1, 0) != 1) { perror("send"); return 2; }
    msghdr rm{};
    rm.msg_iov = static_cast<iovec*>(hole);  // the guard probes it for iov_base
    rm.msg_iovlen = 1;
    long r = syscall(SYS_recvmsg, sv[1], &rm, MSG_DONTWAIT);
    int e = errno;
    printf("  recvmsg(unmapped iov) = %ld errno=%d (app handler did not run)\n", r, e);
    if (r != -1 || e != EFAULT) {
        printf("FAIL foreign_handler\n");
        return 1;
    }
    printf("PASS foreign_handler\n");
    return 0;
}

// ── generated wrappers (tools/sysguard/linux_bindings.txt) ───────────────
// Outputs of uname, pipe2 (binary references pipe2@GLIBC_2.9) and
// sched_getaffinity (@GLIBC_2.3.4 on x86-64): each on a compressed page,
// each written by the kernel. Checks the versioned aliases bind too.
int caseGenerated() {
    int fails = 0;
    {
        char* buf = bigBuffer();
        if (!waitCompressed(buf, "uname output")) return 3;
        int r = uname(reinterpret_cast<struct utsname*>(buf));
        printf("  uname: ret=%d errno=%d sysname='%s'\n", r, r ? errno : 0, r ? "" : buf);
        fails += r != 0;
    }
    {
        char* buf = bigBuffer();
        if (!waitCompressed(buf, "pipe2 fds")) return 3;
        int* fds = reinterpret_cast<int*>(buf + 64);
        int r = pipe2(fds, O_CLOEXEC);
        printf("  pipe2: ret=%d errno=%d fds=%d,%d\n", r, r ? errno : 0, r ? -1 : fds[0], r ? -1 : fds[1]);
        fails += r != 0;
    }
    {
        char* buf = bigBuffer();
        if (!waitCompressed(buf, "affinity mask")) return 3;
        auto* set = reinterpret_cast<cpu_set_t*>(buf + 256);
        int r = sched_getaffinity(0, sizeof(cpu_set_t), set);
        printf("  sched_getaffinity: ret=%d errno=%d cpus=%d\n", r, r ? errno : 0, r ? -1 : CPU_COUNT(set));
        fails += r != 0;
    }
    if (fails) {
        printf("FAIL generated (%d calls failed)\n", fails);
        return 1;
    }
    printf("PASS generated\n");
    return 0;
}

// ── invalid nested pointers: EFAULT, never a crash ────────────────────────
int caseBadPointers() {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) { perror("socketpair"); return 2; }
    if (send(sv[0], "x", 1, 0) != 1) { perror("send"); return 2; }
    msghdr rm{};
    rm.msg_iov = reinterpret_cast<iovec*>(0x10);
    rm.msg_iovlen = 4;
    rm.msg_control = reinterpret_cast<void*>(0x20);
    rm.msg_controllen = 64;
    long r1 = syscall(SYS_recvmsg, sv[1], &rm, MSG_DONTWAIT);
    int e1 = errno;
    long r2 = syscall(SYS_recvmsg, sv[1], reinterpret_cast<msghdr*>(0x1000), MSG_DONTWAIT);
    int e2 = errno;
    char* argv[] = {reinterpret_cast<char*>(0x30), nullptr};
    long r3 = syscall(SYS_execve, "/nonexistent/x", argv, reinterpret_cast<char**>(0x40));
    int e3 = errno;
    printf("  recvmsg(bad iov)=%ld/%d recvmsg(bad msghdr)=%ld/%d execve(bad argv)=%ld/%d\n", r1, e1, r2, e2, r3, e3);
    if (r1 != -1 || e1 != EFAULT || r2 != -1 || e2 != EFAULT || r3 != -1) {
        printf("FAIL bad_pointers\n");
        return 1;
    }
    printf("PASS bad_pointers\n");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) { fprintf(stderr, "usage: %s <case>\n", argv[0]); return 2; }
    page_state = reinterpret_cast<int (*)(const void*)>(dlsym(RTLD_DEFAULT, "smash_test_page_state"));
    if (!page_state) {
        printf("FAIL: smash_test_page_state not found (run under libsmash_testhooks)\n");
        return 2;
    }
    const char* c = argv[1];
    printf("case %s (SMASH_SYSGUARD=%s)\n", c, getenv("SMASH_SYSGUARD") ? getenv("SMASH_SYSGUARD") : "default");
    if (!strcmp(c, "spawn_file_actions")) return caseSpawnFileActions();
    if (!strcmp(c, "raw_execve")) return caseRawExecve();
    if (!strcmp(c, "raw_recvmsg_control")) return caseRawRecvmsgControl();
    if (!strcmp(c, "raw_nested")) return caseRawNested();
    if (!strcmp(c, "ioctl_out")) return caseIoctlOut();
    if (!strcmp(c, "bad_pointers")) return caseBadPointers();
    if (!strcmp(c, "generated")) return caseGenerated();
    if (!strcmp(c, "foreign_handler")) return caseForeignHandler();
    fprintf(stderr, "unknown case %s\n", c);
    return 2;
}
