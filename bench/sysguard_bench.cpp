// sysguard_bench.cpp — per-call cost of the syscall guard (src/sysguard).
// Run under libsmash with SMASH_SYSGUARD=1 and =0 and compare.
//
//   write_stack   write(pipe, 64-byte stack buffer)          not smash memory
//   write_heap    write(pipe, 64-byte heap buffer)           one pinned page
//   recvmsg_heap  sendmsg + recvmsg, msghdr on the stack, iov -> heap buffer
//   fstat_heap    fstat into a heap struct stat
//   getpid        a syscall with no user memory (table: known, nothing to pin)
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

template <class F>
double nsPerCall(const char* name, int n, F f) {
    for (int i = 0; i < n / 10; ++i) f();
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < n; ++i) f();
    auto t1 = std::chrono::steady_clock::now();
    double ns = std::chrono::duration<double, std::nano>(t1 - t0).count() / n;
    printf("%-14s %8.1f ns/call\n", name, ns);
    return ns;
}

int main(int argc, char** argv) {
    const int n = argc > 1 ? atoi(argv[1]) : 1000000;
    int p[2];
    if (pipe(p) != 0) return 1;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) return 1;
    char stackbuf[64];
    memset(stackbuf, 'x', sizeof stackbuf);
    char* heap = static_cast<char*>(malloc(64));
    memset(heap, 'y', 64);
    auto* st = static_cast<struct stat*>(malloc(sizeof(struct stat)));
    char drain[4096];
    nsPerCall("write_stack", n, [&] {
        (void)!write(p[1], stackbuf, sizeof stackbuf);
        (void)!read(p[0], drain, sizeof stackbuf);
    });
    nsPerCall("write_heap", n, [&] {
        (void)!write(p[1], heap, 64);
        (void)!read(p[0], heap, 64);
    });
    nsPerCall("recvmsg_heap", n, [&] {
        (void)!send(sv[0], stackbuf, 32, 0);
        iovec iov{heap, 64};
        msghdr m{};
        m.msg_iov = &iov;
        m.msg_iovlen = 1;
        (void)!recvmsg(sv[1], &m, 0);
    });
    nsPerCall("fstat_heap", n, [&] { (void)fstat(p[0], st); });
    nsPerCall("getpid", n, [&] { (void)syscall(SYS_getpid); });
    return 0;
}
