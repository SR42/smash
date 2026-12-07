// sysguard_mac_test.cpp — the generic syscall guard (src/sysguard) on macOS.
//
// Each case parks the user memory a call's kernel side touches on a smash
// page until smash has made it unwritable (compressed, PROT_NONE, or
// monitored, PROT_READ), then makes the call. The kernel never raises the
// fault smash restores pages on for its own copyin / copyout, so without
// the guard (SMASH_SYSGUARD=0) every case but the last two fails.
//
//   spawn_file_actions  posix_spawn whose addopen action (its path is inline
//                       in the malloc'd file-actions object) sits on such a
//                       page: the child's open would fail.
//   execve_argv         execve with argv strings on such a page.
//   ioctl_out           ioctl(FIONREAD) writing an int there.
//   generated           pipe(), getgroups(), getrlimit() writing there
//                       (generated wrappers, no hand-written one).
//   aio_buf             aio_read into a buffer there (a pointer nested in
//                       struct aiocb, derived from the SDK's struct layout).
//   bad_pointers        invalid nested pointers: EFAULT, no crash.
//   foreign_handler     the app replaced smash's SIGSEGV / SIGBUS handlers;
//                       an unmapped nested pointer must still be EFAULT.
//
// Runs under libsmash_testhooks (DYLD_INSERT_LIBRARIES). Exit 0 = pass.
#include <aio.h>
#include <mach-o/dyld.h>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <spawn.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char** environ;

namespace {

constexpr size_t kBig = 2u << 20;

// The child each spawn / exec case runs: this binary with "child" (exits 0).
// Not /usr/bin/true: system binaries are arm64e, and an arm64-only libsmash
// (CI builds one) inherited through DYLD_INSERT_LIBRARIES makes dyld kill them.
char g_self[4096];

double now() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}
void sleepMs(int ms) {
    timespec ts{ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, nullptr);
}
int protOf(const void* p) {
    mach_vm_address_t a = reinterpret_cast<uintptr_t>(p);
    mach_vm_size_t sz = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj;
    if (mach_vm_region(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64, reinterpret_cast<vm_region_info_t>(&info),
                       &cnt, &obj) != KERN_SUCCESS ||
        a > reinterpret_cast<uintptr_t>(p))
        return -1;
    return info.protection;
}
// Until the kernel could not write (or, with unreadable, read) the page under p.
bool waitProtected(const void* p, const char* what, bool unreadable = false, int secs = 60) {
    const double end = now() + secs;
    while (now() < end) {
        const int prot = protOf(p);
        if (prot >= 0 && (unreadable ? prot == VM_PROT_NONE : !(prot & VM_PROT_WRITE))) {
            printf("  %s: page protected (prot=%d)\n", what, prot);
            return true;
        }
        sleepMs(20);
    }
    printf("  %s: page never protected in %d s (prot=%d)\n", what, secs, protOf(p));
    return false;
}
char* bigBuffer() {
    auto* p = static_cast<char*>(malloc(kBig));
    if (!p) { perror("malloc"); exit(2); }
    memset(p, 0, 4096);
    return p;
}

int caseSpawnFileActions() {
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    if (posix_spawn_file_actions_addopen(&fa, 5, "/dev/null", O_RDONLY, 0) != 0) { perror("addopen"); return 2; }
    void* obj = *reinterpret_cast<void**>(&fa);  // the malloc'd actions; the path is inline
    printf("  file actions object at %p\n", obj);
    if (!waitProtected(obj, "file actions", true)) return 3;
    char* argv[] = {g_self, const_cast<char*>("child"), nullptr};
    pid_t pid = 0;
    int r = posix_spawn(&pid, g_self, &fa, nullptr, argv, environ);
    int st = 0;
    if (r == 0) waitpid(pid, &st, 0);
    printf("  posix_spawn: ret=%d (%s) status=%#x\n", r, r ? strerror(r) : "ok", st);
    if (r != 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) { printf("FAIL spawn_file_actions\n"); return 1; }
    printf("PASS spawn_file_actions\n");
    return 0;
}

int caseExecveArgv() {
    char* buf = bigBuffer();
    strcpy(buf, g_self);
    strcpy(buf + 32768, "child");
    char** argv = reinterpret_cast<char**>(buf + 16384);
    argv[0] = buf;
    argv[1] = buf + 32768;
    argv[2] = nullptr;
    if (!waitProtected(buf, "argv strings", true)) return 3;
    pid_t pid = fork();
    if (pid == 0) {
        execve(buf, argv, environ);
        _exit(errno == EFAULT ? 14 : 99);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    printf("  child status=%#x\n", st);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        printf("FAIL execve_argv (child exit %d; 14 = EFAULT)\n", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
        return 1;
    }
    printf("PASS execve_argv\n");
    return 0;
}

int caseIoctlOut() {
    int p[2];
    if (pipe(p) != 0) { perror("pipe"); return 2; }
    if (write(p[1], "abc", 3) != 3) { perror("write"); return 2; }
    char* buf = bigBuffer();
    if (!waitProtected(buf, "ioctl output")) return 3;
    int* out = reinterpret_cast<int*>(buf + 128);
    int r = ioctl(p[0], FIONREAD, out);
    printf("  ioctl: ret=%d errno=%d value=%d\n", r, r < 0 ? errno : 0, r == 0 ? *out : -1);
    if (r != 0 || *out != 3) { printf("FAIL ioctl_out\n"); return 1; }
    printf("PASS ioctl_out\n");
    return 0;
}

int caseGenerated() {
    int fails = 0;
    {
        char* buf = bigBuffer();
        if (!waitProtected(buf, "pipe fds")) return 3;
        int* fds = reinterpret_cast<int*>(buf + 64);
        int r = pipe(fds);
        printf("  pipe: ret=%d errno=%d\n", r, r ? errno : 0);
        fails += r != 0;
    }
    {
        char* buf = bigBuffer();
        if (!waitProtected(buf, "getgroups list")) return 3;
        int r = getgroups(16, reinterpret_cast<gid_t*>(buf + 64));
        printf("  getgroups: ret=%d errno=%d\n", r, r < 0 ? errno : 0);
        fails += r < 0;
    }
    {
        char* buf = bigBuffer();
        if (!waitProtected(buf, "rlimit")) return 3;
        int r = getrlimit(RLIMIT_NOFILE, reinterpret_cast<struct rlimit*>(buf + 64));
        printf("  getrlimit: ret=%d errno=%d\n", r, r ? errno : 0);
        fails += r != 0;
    }
    if (fails) { printf("FAIL generated (%d calls failed)\n", fails); return 1; }
    printf("PASS generated\n");
    return 0;
}

int caseAioBuf() {
    char path[] = "/tmp/sysguard_aioXXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp"); return 2; }
    unlink(path);
    if (write(fd, "hello", 5) != 5) { perror("write"); return 2; }
    char* buf = bigBuffer();
    if (!waitProtected(buf, "aio_buf")) return 3;
    struct aiocb cb{};
    cb.aio_fildes = fd;
    cb.aio_offset = 0;
    cb.aio_buf = buf + 256;
    cb.aio_nbytes = 5;
    if (aio_read(&cb) != 0) { perror("aio_read"); return 2; }
    const struct aiocb* list[1] = {&cb};
    while (aio_error(&cb) == EINPROGRESS) aio_suspend(list, 1, nullptr);
    const int e = aio_error(&cb);
    const ssize_t n = aio_return(&cb);
    printf("  aio_read: error=%d return=%zd data='%.5s'\n", e, n, n == 5 ? buf + 256 : "");
    if (e != 0 || n != 5 || memcmp(buf + 256, "hello", 5) != 0) { printf("FAIL aio_buf\n"); return 1; }
    printf("PASS aio_buf\n");
    return 0;
}

int caseBadPointers() {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) { perror("socketpair"); return 2; }
    if (send(sv[0], "x", 1, 0) != 1) { perror("send"); return 2; }
    msghdr rm{};
    rm.msg_iov = reinterpret_cast<iovec*>(0x10);
    rm.msg_iovlen = 4;
    ssize_t r = recvmsg(sv[1], &rm, MSG_DONTWAIT);
    int e = errno;
    printf("  recvmsg(bad iov)=%zd/%d\n", r, e);
    if (r != -1 || e != EFAULT) { printf("FAIL bad_pointers\n"); return 1; }
    printf("PASS bad_pointers\n");
    return 0;
}

void appFault(int) { _exit(77); }
int caseForeignHandler() {
    struct sigaction sa{};
    sa.sa_handler = appFault;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    void* hole = mmap(nullptr, 1 << 20, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    munmap(hole, 1 << 20);
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) { perror("socketpair"); return 2; }
    if (send(sv[0], "x", 1, 0) != 1) { perror("send"); return 2; }
    msghdr rm{};
    rm.msg_iov = static_cast<iovec*>(hole);
    rm.msg_iovlen = 1;
    ssize_t r = recvmsg(sv[1], &rm, MSG_DONTWAIT);
    int e = errno;
    printf("  recvmsg(unmapped iov) = %zd errno=%d (app handler did not run)\n", r, e);
    if (r != -1 || e != EFAULT) { printf("FAIL foreign_handler\n"); return 1; }
    printf("PASS foreign_handler\n");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) { fprintf(stderr, "usage: %s <case>\n", argv[0]); return 2; }
    if (!strcmp(argv[1], "child")) return 0;
    uint32_t sz = sizeof g_self;
    if (_NSGetExecutablePath(g_self, &sz) != 0) return 2;
    const char* c = argv[1];
    printf("case %s (SMASH_SYSGUARD=%s)\n", c, getenv("SMASH_SYSGUARD") ? getenv("SMASH_SYSGUARD") : "default");
    if (!strcmp(c, "spawn_file_actions")) return caseSpawnFileActions();
    if (!strcmp(c, "execve_argv")) return caseExecveArgv();
    if (!strcmp(c, "ioctl_out")) return caseIoctlOut();
    if (!strcmp(c, "generated")) return caseGenerated();
    if (!strcmp(c, "aio_buf")) return caseAioBuf();
    if (!strcmp(c, "bad_pointers")) return caseBadPointers();
    if (!strcmp(c, "foreign_handler")) return caseForeignHandler();
    fprintf(stderr, "unknown case %s\n", c);
    return 2;
}
