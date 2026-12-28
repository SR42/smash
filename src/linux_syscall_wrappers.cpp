// smash/src/linux_syscall_wrappers.cpp - Linux LD_PRELOAD syscall interposition
//
// On Linux, kernel syscalls access userspace buffers directly without
// triggering SIGSEGV. When Smash marks pages PROT_NONE (compressed) or
// PROT_READ (monitoring), kernel syscalls on those buffers return EFAULT.
//
// We interpose on syscalls that read/write userspace buffers and warm+pin
// each Smash-managed page before calling the real syscall.
//
// Real function pointers are resolved lazily via dlsym(RTLD_NEXT) on
// first call. This avoids the early-init crash where glibc calls
// read/write/poll before constructors run. A recursion guard falls
// back to raw syscall() if dlsym itself triggers our wrappers — safe
// because Smash hasn't started yet during early init.

#ifdef __linux__

// _GNU_SOURCE is needed for `struct statx` in <sys/stat.h>.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include "smash_heap.h"
#include "vm/syscall_compat.h"
#include "external_track.h"
#include "wait_pin.h"

#include <atomic>
#include <new>
#include <type_traits>
#include <dlfcn.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/syscall.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/random.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/xattr.h>
#include <sys/mman.h>
#include <linux/userfaultfd.h>
#include <linux/types.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <pthread.h>
#include <semaphore.h>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <unistd.h>
#include <limits.h>
#include <malloc.h>

// Recursion guard: if dlsym triggers one of our wrappers, skip the
// dlsym attempt and let the wrapper fall through to raw syscall().
// This is safe because during early init no pages are compressed.
// Per THREAD: recursion is a thread re-entering itself. A process-wide flag
// made another thread's first call to a different wrapper skip resolution
// while one thread was resolving, and fail with ENOSYS (the nightly's
// test_log_sinks: fopen in an exec'd child whose compressor thread was
// starting; tests/lazy_resolve_race_test.cpp: 92-95 of 200 processes).
// initial-exec: libsmash is loaded at startup (static TLS), so this is a
// plain %fs-relative access with no __tls_get_addr.
static __attribute__((tls_model("initial-exec"))) thread_local bool g_resolving_syscalls = false;

// Global disable: SMASH_NO_SYSCALL_WRAP=1 makes all wrappers pass-through
static const bool g_syscall_wrap_disabled = [] {
    const char* v = std::getenv("SMASH_NO_SYSCALL_WRAP");
    return v && v[0] == '1';
}();

// Lazy-resolve a real function pointer via dlsym(RTLD_NEXT).
// If we're in a dlsym recursion, leaves the pointer as nullptr
// so the caller falls through to its raw syscall() path.
#define SMASH_LAZY_RESOLVE(fn_type, name) \
    static fn_type real_##name = nullptr; \
    if (__builtin_expect(!real_##name, 0)) { \
        if (!g_resolving_syscalls && \
            !smash::g_heap_constructing.load(std::memory_order_relaxed)) { \
            g_resolving_syscalls = true; \
            real_##name = reinterpret_cast<fn_type>(dlsym(RTLD_NEXT, #name)); \
            g_resolving_syscalls = false; \
        } \
    }

// Passthrough macro: if syscall wrapping disabled or real not resolved, call through
#define SMASH_PASSTHROUGH_IF_DISABLED(name, ...) \
    if (g_syscall_wrap_disabled && real_##name) return real_##name(__VA_ARGS__)

// Check if ANY part of a buffer range is in Smash-managed memory.
// Only return true if the buffer actually needs warming.
static inline bool bufferInHeap(const void* buf, size_t len, smash::VmRegion* vm) {
    if (!vm || !buf || !len) return false;
    auto base = reinterpret_cast<uintptr_t>(buf);
    // Check first and last page of buffer
    return vm->contains(base) || vm->contains(base + len - 1);
}

// Helper: check if any iovec buffer is in Smash-managed memory
static inline bool iovecInHeap(const struct iovec* iov, int iovcnt, smash::VmRegion* vm) {
    if (!vm || !iov || iovcnt <= 0) return false;
    for (int i = 0; i < iovcnt; ++i) {
        if (bufferInHeap(iov[i].iov_base, iov[i].iov_len, vm))
            return true;
    }
    return false;
}

// Use explicit visibility attribute - pragma doesn't work with -fvisibility=hidden
#define SMASH_VISIBLE __attribute__((visibility("default")))

// Syscall numbers for the guards below; -1 (the guard's fallback) where this
// architecture has no such syscall (aarch64 has no stat, open, poll, ...).
#ifdef SYS_accept
#define SGNR_accept SYS_accept
#else
#define SGNR_accept -1L
#endif
#ifdef SYS_accept4
#define SGNR_accept4 SYS_accept4
#else
#define SGNR_accept4 -1L
#endif
#ifdef SYS_access
#define SGNR_access SYS_access
#else
#define SGNR_access -1L
#endif
#ifdef SYS_chdir
#define SGNR_chdir SYS_chdir
#else
#define SGNR_chdir -1L
#endif
#ifdef SYS_chmod
#define SGNR_chmod SYS_chmod
#else
#define SGNR_chmod -1L
#endif
#ifdef SYS_creat
#define SGNR_creat SYS_creat
#else
#define SGNR_creat -1L
#endif
#ifdef SYS_epoll_pwait
#define SGNR_epoll_pwait SYS_epoll_pwait
#else
#define SGNR_epoll_pwait -1L
#endif
#ifdef SYS_epoll_wait
#define SGNR_epoll_wait SYS_epoll_wait
#else
#define SGNR_epoll_wait -1L
#endif
#ifdef SYS_fgetxattr
#define SGNR_fgetxattr SYS_fgetxattr
#else
#define SGNR_fgetxattr -1L
#endif
#ifdef SYS_flistxattr
#define SGNR_flistxattr SYS_flistxattr
#else
#define SGNR_flistxattr -1L
#endif
#ifdef SYS_fstat
#define SGNR_fstat SYS_fstat
#else
#define SGNR_fstat -1L
#endif
#ifdef SYS_fstatfs
#define SGNR_fstatfs SYS_fstatfs
#else
#define SGNR_fstatfs -1L
#endif
#ifdef SYS_getcwd
#define SGNR_getcwd SYS_getcwd
#else
#define SGNR_getcwd -1L
#endif
#ifdef SYS_getdents64
#define SGNR_getdents64 SYS_getdents64
#else
#define SGNR_getdents64 -1L
#endif
#ifdef SYS_getpeername
#define SGNR_getpeername SYS_getpeername
#else
#define SGNR_getpeername -1L
#endif
#ifdef SYS_getrandom
#define SGNR_getrandom SYS_getrandom
#else
#define SGNR_getrandom -1L
#endif
#ifdef SYS_getrusage
#define SGNR_getrusage SYS_getrusage
#else
#define SGNR_getrusage -1L
#endif
#ifdef SYS_getsockname
#define SGNR_getsockname SYS_getsockname
#else
#define SGNR_getsockname -1L
#endif
#ifdef SYS_getsockopt
#define SGNR_getsockopt SYS_getsockopt
#else
#define SGNR_getsockopt -1L
#endif
#ifdef SYS_getxattr
#define SGNR_getxattr SYS_getxattr
#else
#define SGNR_getxattr -1L
#endif
#ifdef SYS_lgetxattr
#define SGNR_lgetxattr SYS_lgetxattr
#else
#define SGNR_lgetxattr -1L
#endif
#ifdef SYS_link
#define SGNR_link SYS_link
#else
#define SGNR_link -1L
#endif
#ifdef SYS_listxattr
#define SGNR_listxattr SYS_listxattr
#else
#define SGNR_listxattr -1L
#endif
#ifdef SYS_llistxattr
#define SGNR_llistxattr SYS_llistxattr
#else
#define SGNR_llistxattr -1L
#endif
#ifdef SYS_lstat
#define SGNR_lstat SYS_lstat
#else
#define SGNR_lstat -1L
#endif
#ifdef SYS_mkdir
#define SGNR_mkdir SYS_mkdir
#else
#define SGNR_mkdir -1L
#endif
#ifdef SYS_mkdirat
#define SGNR_mkdirat SYS_mkdirat
#else
#define SGNR_mkdirat -1L
#endif
#ifdef SYS_newfstatat
#define SGNR_newfstatat SYS_newfstatat
#else
#define SGNR_newfstatat -1L
#endif
#ifdef SYS_open
#define SGNR_open SYS_open
#else
#define SGNR_open -1L
#endif
#ifdef SYS_openat
#define SGNR_openat SYS_openat
#else
#define SGNR_openat -1L
#endif
#ifdef SYS_poll
#define SGNR_poll SYS_poll
#else
#define SGNR_poll -1L
#endif
#ifdef SYS_ppoll
#define SGNR_ppoll SYS_ppoll
#else
#define SGNR_ppoll -1L
#endif
#ifdef SYS_pread64
#define SGNR_pread64 SYS_pread64
#else
#define SGNR_pread64 -1L
#endif
#ifdef SYS_preadv
#define SGNR_preadv SYS_preadv
#else
#define SGNR_preadv -1L
#endif
#ifdef SYS_preadv2
#define SGNR_preadv2 SYS_preadv2
#else
#define SGNR_preadv2 -1L
#endif
#ifdef SYS_prlimit64
#define SGNR_prlimit64 SYS_prlimit64
#else
#define SGNR_prlimit64 -1L
#endif
#ifdef SYS_pwrite64
#define SGNR_pwrite64 SYS_pwrite64
#else
#define SGNR_pwrite64 -1L
#endif
#ifdef SYS_pwritev
#define SGNR_pwritev SYS_pwritev
#else
#define SGNR_pwritev -1L
#endif
#ifdef SYS_pwritev2
#define SGNR_pwritev2 SYS_pwritev2
#else
#define SGNR_pwritev2 -1L
#endif
#ifdef SYS_read
#define SGNR_read SYS_read
#else
#define SGNR_read -1L
#endif
#ifdef SYS_readlink
#define SGNR_readlink SYS_readlink
#else
#define SGNR_readlink -1L
#endif
#ifdef SYS_readlinkat
#define SGNR_readlinkat SYS_readlinkat
#else
#define SGNR_readlinkat -1L
#endif
#ifdef SYS_readv
#define SGNR_readv SYS_readv
#else
#define SGNR_readv -1L
#endif
#ifdef SYS_recvfrom
#define SGNR_recvfrom SYS_recvfrom
#else
#define SGNR_recvfrom -1L
#endif
#ifdef SYS_recvmmsg
#define SGNR_recvmmsg SYS_recvmmsg
#else
#define SGNR_recvmmsg -1L
#endif
#ifdef SYS_recvmsg
#define SGNR_recvmsg SYS_recvmsg
#else
#define SGNR_recvmsg -1L
#endif
#ifdef SYS_rename
#define SGNR_rename SYS_rename
#else
#define SGNR_rename -1L
#endif
#ifdef SYS_renameat
#define SGNR_renameat SYS_renameat
#else
#define SGNR_renameat -1L
#endif
#ifdef SYS_renameat2
#define SGNR_renameat2 SYS_renameat2
#else
#define SGNR_renameat2 -1L
#endif
#ifdef SYS_rmdir
#define SGNR_rmdir SYS_rmdir
#else
#define SGNR_rmdir -1L
#endif
#ifdef SYS_select
#define SGNR_select SYS_select
#else
#define SGNR_select -1L
#endif
#ifdef SYS_sendmmsg
#define SGNR_sendmmsg SYS_sendmmsg
#else
#define SGNR_sendmmsg -1L
#endif
#ifdef SYS_sendmsg
#define SGNR_sendmsg SYS_sendmsg
#else
#define SGNR_sendmsg -1L
#endif
#ifdef SYS_sendto
#define SGNR_sendto SYS_sendto
#else
#define SGNR_sendto -1L
#endif
#ifdef SYS_stat
#define SGNR_stat SYS_stat
#else
#define SGNR_stat -1L
#endif
#ifdef SYS_statx
#define SGNR_statx SYS_statx
#else
#define SGNR_statx -1L
#endif
#ifdef SYS_symlink
#define SGNR_symlink SYS_symlink
#else
#define SGNR_symlink -1L
#endif
#ifdef SYS_truncate
#define SGNR_truncate SYS_truncate
#else
#define SGNR_truncate -1L
#endif
#ifdef SYS_unlink
#define SGNR_unlink SYS_unlink
#else
#define SGNR_unlink -1L
#endif
#ifdef SYS_unlinkat
#define SGNR_unlinkat SYS_unlinkat
#else
#define SGNR_unlinkat -1L
#endif
#ifdef SYS_wait4
#define SGNR_wait4 SYS_wait4
#else
#define SGNR_wait4 -1L
#endif
#ifdef SYS_waitid
#define SGNR_waitid SYS_waitid
#else
#define SGNR_waitid -1L
#endif
#ifdef SYS_write
#define SGNR_write SYS_write
#else
#define SGNR_write -1L
#endif
#ifdef SYS_writev
#define SGNR_writev SYS_writev
#else
#define SGNR_writev -1L
#endif

// The syscall guard (src/sysguard) for the hand-written wrappers: pins the
// user memory the call's description says the kernel touches, for the
// duration of the wrapper. smash's own calls (return address inside
// libsmash) are never guarded. errno is preserved.
namespace {
template <class T>
inline uint64_t sgU(T* p) { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p)); }
template <class T, class = std::enable_if_t<std::is_integral_v<T> || std::is_enum_v<T>>>
inline uint64_t sgU(T v) { return static_cast<uint64_t>(v); }
template <class... T>
inline void sgGuard(smash::sysguard::Guard& g, long nr, const void* ra, T... v) {
    if (!smash::g_smash_vm_region || smash::sysguard::fromSmash(ra)) return;
    static_assert(sizeof...(T) <= 6, "at most six syscall arguments");
    uint64_t a[8] = {sgU(v)...};
    const int saved = errno;
    g.enter(nr, a);
    errno = saved;
}
}  // namespace
#define SG_GUARD(nr, ...) \
    smash::sysguard::Guard sg_guard_; \
    sgGuard(sg_guard_, (nr), __builtin_return_address(0), ##__VA_ARGS__)

extern "C" {

SMASH_VISIBLE ssize_t read(int fd, void* buf, size_t count) {
    SG_GUARD(SGNR_read, fd, buf, count);
    using fn_t = ssize_t(*)(int, void*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, read);
    if (!real_read) return syscall(SYS_read, fd, buf, count);
    SMASH_PASSTHROUGH_IF_DISABLED(read, fd, buf, count);
    return smash::vm::retryWith1Buf(
        [&] { return real_read(fd, buf, count); },
        buf, count);
}

SMASH_VISIBLE ssize_t write(int fd, const void* buf, size_t count) {
    SG_GUARD(SGNR_write, fd, buf, count);
    using fn_t = ssize_t(*)(int, const void*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, write);
    if (!real_write) return syscall(SYS_write, fd, buf, count);
    SMASH_PASSTHROUGH_IF_DISABLED(write, fd, buf, count);
    return smash::vm::retryWith1Buf(
        [&] { return real_write(fd, buf, count); },
        buf, count);
}

SMASH_VISIBLE ssize_t pread(int fd, void* buf, size_t count, off_t offset) {
    SG_GUARD(SGNR_pread64, fd, buf, count, offset);
    using fn_t = ssize_t(*)(int, void*, size_t, off_t);
    SMASH_LAZY_RESOLVE(fn_t, pread);
    if (!real_pread) return syscall(SYS_pread64, fd, buf, count, offset);
    return smash::vm::retryWith1Buf(
        [&] { return real_pread(fd, buf, count, offset); },
        buf, count);
}

SMASH_VISIBLE ssize_t pwrite(int fd, const void* buf, size_t count, off_t offset) {
    SG_GUARD(SGNR_pwrite64, fd, buf, count, offset);
    using fn_t = ssize_t(*)(int, const void*, size_t, off_t);
    SMASH_LAZY_RESOLVE(fn_t, pwrite);
    if (!real_pwrite) return syscall(SYS_pwrite64, fd, buf, count, offset);
    return smash::vm::retryWith1Buf(
        [&] { return real_pwrite(fd, buf, count, offset); },
        buf, count);
}

SMASH_VISIBLE ssize_t readv(int fd, const struct iovec* iov, int iovcnt) {
    SG_GUARD(SGNR_readv, fd, iov, iovcnt);
    using fn_t = ssize_t(*)(int, const struct iovec*, int);
    SMASH_LAZY_RESOLVE(fn_t, readv);
    if (!real_readv) return syscall(SYS_readv, fd, iov, iovcnt);
    return smash::vm::retryWithIovec(
        [&] { return real_readv(fd, iov, iovcnt); },
        iov, iovcnt);
}

SMASH_VISIBLE ssize_t writev(int fd, const struct iovec* iov, int iovcnt) {
    SG_GUARD(SGNR_writev, fd, iov, iovcnt);
    using fn_t = ssize_t(*)(int, const struct iovec*, int);
    SMASH_LAZY_RESOLVE(fn_t, writev);
    if (!real_writev) return syscall(SYS_writev, fd, iov, iovcnt);
    return smash::vm::retryWithIovec(
        [&] { return real_writev(fd, iov, iovcnt); },
        iov, iovcnt);
}

SMASH_VISIBLE ssize_t recv(int s, void* buf, size_t len, int flags) {
    SG_GUARD(SGNR_recvfrom, s, buf, len, flags, 0, 0);
    using fn_t = ssize_t(*)(int, void*, size_t, int);
    SMASH_LAZY_RESOLVE(fn_t, recv);
    if (!real_recv) return syscall(SYS_recvfrom, s, buf, len, flags, nullptr, nullptr);
    return smash::vm::retryWith1Buf(
        [&] { return real_recv(s, buf, len, flags); },
        buf, len);
}

SMASH_VISIBLE ssize_t send(int s, const void* buf, size_t len, int flags) {
    SG_GUARD(SGNR_sendto, s, buf, len, flags, 0, 0);
    using fn_t = ssize_t(*)(int, const void*, size_t, int);
    SMASH_LAZY_RESOLVE(fn_t, send);
    if (!real_send) return syscall(SYS_sendto, s, buf, len, flags, nullptr, 0);
    return smash::vm::retryWith1Buf(
        [&] { return real_send(s, buf, len, flags); },
        buf, len);
}

SMASH_VISIBLE ssize_t recvfrom(int s, void* buf, size_t len, int flags,
                 struct sockaddr* from, socklen_t* fromlen) {
    SG_GUARD(SGNR_recvfrom, s, buf, len, flags, from, fromlen);
    using fn_t = ssize_t(*)(int, void*, size_t, int, struct sockaddr*, socklen_t*);
    SMASH_LAZY_RESOLVE(fn_t, recvfrom);
    if (!real_recvfrom) return syscall(SYS_recvfrom, s, buf, len, flags, from, fromlen);
    smash::waitpin::KernelGuard kpin;  // source address: written after the datagram is consumed
    smash::waitpin::pinRecvFrom(kpin, from, fromlen);
    return smash::vm::retryWith1Buf(
        [&] { return real_recvfrom(s, buf, len, flags, from, fromlen); },
        buf, len);
}

SMASH_VISIBLE ssize_t sendto(int s, const void* buf, size_t len, int flags,
               const struct sockaddr* to, socklen_t tolen) {
    SG_GUARD(SGNR_sendto, s, buf, len, flags, to, tolen);
    using fn_t = ssize_t(*)(int, const void*, size_t, int, const struct sockaddr*, socklen_t);
    SMASH_LAZY_RESOLVE(fn_t, sendto);
    if (!real_sendto) return syscall(SYS_sendto, s, buf, len, flags, to, tolen);
    return smash::vm::retryWith1Buf(
        [&] { return real_sendto(s, buf, len, flags, to, tolen); },
        buf, len);
}

SMASH_VISIBLE ssize_t recvmsg(int s, struct msghdr* msg, int flags) {
    SG_GUARD(SGNR_recvmsg, s, msg, flags);
    using fn_t = ssize_t(*)(int, struct msghdr*, int);
    SMASH_LAZY_RESOLVE(fn_t, recvmsg);
    if (!real_recvmsg) return syscall(SYS_recvmsg, s, msg, flags);
    auto* vm = smash::g_smash_vm_region;
    // msg_control / msg_name / the msghdr are written after the data and its
    // descriptors are consumed: a fault there loses both (wait_pin.h).
    smash::waitpin::KernelGuard kpin;
    smash::waitpin::KernelGuardIo kio;
    smash::waitpin::pinRecvMsg(kpin, kio, msg);
    bool in_heap = msg && iovecInHeap(msg->msg_iov, static_cast<int>(msg->msg_iovlen), vm);
    ssize_t ret = smash::vm::retryWithDecompress(
        [&] { return real_recvmsg(s, msg, flags); },
        [&] { if (in_heap) smash::vm::walkIovecForFault(msg->msg_iov, static_cast<int>(msg->msg_iovlen), vm); });
    return ret;
}

SMASH_VISIBLE ssize_t sendmsg(int s, const struct msghdr* msg, int flags) {
    SG_GUARD(SGNR_sendmsg, s, msg, flags);
    using fn_t = ssize_t(*)(int, const struct msghdr*, int);
    SMASH_LAZY_RESOLVE(fn_t, sendmsg);
    if (!real_sendmsg) return syscall(SYS_sendmsg, s, msg, flags);
    auto* vm = smash::g_smash_vm_region;
    bool in_heap = msg && iovecInHeap(msg->msg_iov, static_cast<int>(msg->msg_iovlen), vm);
    ssize_t ret = smash::vm::retryWithDecompress(
        [&] { return real_sendmsg(s, msg, flags); },
        [&] { if (in_heap) smash::vm::walkIovecForFault(msg->msg_iov, static_cast<int>(msg->msg_iovlen), vm); });
    return ret;
}

// poll/ppoll - GLib (used by GTK/Firefox) heap-allocates pollfd arrays in its
// main loop. The kernel writes revents back into the array, so if those pages
// are PROT_NONE or PROT_READ, the kernel returns EFAULT.
SMASH_VISIBLE int poll(struct pollfd* fds, nfds_t nfds, int timeout) {
    SG_GUARD(SGNR_poll, fds, nfds, timeout);
    using fn_t = int(*)(struct pollfd*, nfds_t, int);
    SMASH_LAZY_RESOLVE(fn_t, poll);
    if (!real_poll) {
#ifdef SYS_poll
        return syscall(SYS_poll, fds, nfds, timeout);
#else
        // arm64 / riscv have no SYS_poll; route via ppoll.
        struct timespec ts, *tsp = nullptr;
        if (timeout >= 0) {
            ts.tv_sec  = timeout / 1000;
            ts.tv_nsec = static_cast<long>(timeout % 1000) * 1000000;
            tsp = &ts;
        }
        return syscall(SYS_ppoll, fds, nfds, tsp, nullptr, 0);
#endif
    }
    auto* vm = smash::g_smash_vm_region;
    size_t size = static_cast<size_t>(nfds) * sizeof(struct pollfd);
    bool in_heap = bufferInHeap(fds, size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_poll(fds, nfds, timeout); },
        [&] { if (in_heap) smash::vm::walkPagesForFault(fds, size, vm); });
    return ret;
}

SMASH_VISIBLE int ppoll(struct pollfd* fds, nfds_t nfds,
                        const struct timespec* tmo_p, const sigset_t* sigmask) {
    SG_GUARD(SGNR_ppoll, fds, nfds, tmo_p, sigmask, 8);
    using fn_t = int(*)(struct pollfd*, nfds_t, const struct timespec*, const sigset_t*);
    SMASH_LAZY_RESOLVE(fn_t, ppoll);
    if (!real_ppoll) return syscall(SYS_ppoll, fds, nfds, tmo_p, sigmask);
    auto* vm = smash::g_smash_vm_region;
    size_t size = static_cast<size_t>(nfds) * sizeof(struct pollfd);
    bool in_heap = bufferInHeap(fds, size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_ppoll(fds, nfds, tmo_p, sigmask); },
        [&] { if (in_heap) smash::vm::walkPagesForFault(fds, size, vm); });
    return ret;
}

// ── select/pselect6 ─────────────────────────────────────────────────────────
// Firefox/GLib and many event loops use select(). The kernel reads/writes
// fd_set buffers; if those pages are protected we get EFAULT.
// fd_set is typically stack-allocated but may be heap-allocated for large sets.
SMASH_VISIBLE int select(int nfds, fd_set* readfds, fd_set* writefds,
                         fd_set* exceptfds, struct timeval* timeout) {
    SG_GUARD(SGNR_select, nfds, readfds, writefds, exceptfds, timeout);
    using fn_t = int(*)(int, fd_set*, fd_set*, fd_set*, struct timeval*);
    SMASH_LAZY_RESOLVE(fn_t, select);
    if (!real_select) {
#ifdef SYS_select
        return syscall(SYS_select, nfds, readfds, writefds, exceptfds, timeout);
#else
        // arm64 / riscv have no SYS_select; route via pselect6.
        struct timespec ts, *tsp = nullptr;
        if (timeout) {
            ts.tv_sec  = timeout->tv_sec;
            ts.tv_nsec = timeout->tv_usec * 1000;
            tsp = &ts;
        }
        return syscall(SYS_pselect6, nfds, readfds, writefds, exceptfds, tsp, nullptr);
#endif
    }
    auto* vm = smash::g_smash_vm_region;
    // fd_set size depends on nfds but is bounded by sizeof(fd_set)
    size_t set_size = sizeof(fd_set);
    bool pin_r = readfds && bufferInHeap(readfds, set_size, vm);
    bool pin_w = writefds && bufferInHeap(writefds, set_size, vm);
    bool pin_e = exceptfds && bufferInHeap(exceptfds, set_size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_select(nfds, readfds, writefds, exceptfds, timeout); },
        [&] {
            if (pin_r) smash::vm::walkPagesForFault(readfds, set_size, vm);
            if (pin_w) smash::vm::walkPagesForFault(writefds, set_size, vm);
            if (pin_e) smash::vm::walkPagesForFault(exceptfds, set_size, vm);
        });
    return ret;
}

SMASH_VISIBLE int pselect(int nfds, fd_set* readfds, fd_set* writefds,
                          fd_set* exceptfds, const struct timespec* timeout,
                          const sigset_t* sigmask) {
    SG_GUARD(-1L, nfds, readfds, writefds, exceptfds, timeout, sigmask);
    using fn_t = int(*)(int, fd_set*, fd_set*, fd_set*, const struct timespec*, const sigset_t*);
    SMASH_LAZY_RESOLVE(fn_t, pselect);
    if (!real_pselect) return syscall(SYS_pselect6, nfds, readfds, writefds, exceptfds, timeout, sigmask);
    auto* vm = smash::g_smash_vm_region;
    size_t set_size = sizeof(fd_set);
    bool pin_r = readfds && bufferInHeap(readfds, set_size, vm);
    bool pin_w = writefds && bufferInHeap(writefds, set_size, vm);
    bool pin_e = exceptfds && bufferInHeap(exceptfds, set_size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_pselect(nfds, readfds, writefds, exceptfds, timeout, sigmask); },
        [&] {
            if (pin_r) smash::vm::walkPagesForFault(readfds, set_size, vm);
            if (pin_w) smash::vm::walkPagesForFault(writefds, set_size, vm);
            if (pin_e) smash::vm::walkPagesForFault(exceptfds, set_size, vm);
        });
    return ret;
}

// ── accept/accept4 ──────────────────────────────────────────────────────────
// The kernel writes the peer address into a heap-allocated sockaddr buffer.
SMASH_VISIBLE int accept(int sockfd, struct sockaddr* addr, socklen_t* addrlen) {
    SG_GUARD(SGNR_accept, sockfd, addr, addrlen);
    using fn_t = int(*)(int, struct sockaddr*, socklen_t*);
    SMASH_LAZY_RESOLVE(fn_t, accept);
    if (!real_accept) return syscall(SYS_accept, sockfd, addr, addrlen);
    auto* vm = smash::g_smash_vm_region;
    size_t addr_size = (addr && addrlen) ? static_cast<size_t>(*addrlen) : 0;
    bool in_heap = addr_size && bufferInHeap(addr, addr_size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_accept(sockfd, addr, addrlen); },
        [&] { if (in_heap) smash::vm::walkPagesForFault(addr, addr_size, vm); });
    return ret;
}

SMASH_VISIBLE int accept4(int sockfd, struct sockaddr* addr, socklen_t* addrlen, int flags) {
    SG_GUARD(SGNR_accept4, sockfd, addr, addrlen, flags);
    using fn_t = int(*)(int, struct sockaddr*, socklen_t*, int);
    SMASH_LAZY_RESOLVE(fn_t, accept4);
    if (!real_accept4) return syscall(SYS_accept4, sockfd, addr, addrlen, flags);
    auto* vm = smash::g_smash_vm_region;
    size_t addr_size = (addr && addrlen) ? static_cast<size_t>(*addrlen) : 0;
    bool in_heap = addr_size && bufferInHeap(addr, addr_size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_accept4(sockfd, addr, addrlen, flags); },
        [&] { if (in_heap) smash::vm::walkPagesForFault(addr, addr_size, vm); });
    return ret;
}

// ── recvmmsg/sendmmsg ───────────────────────────────────────────────────────
// Batch message I/O. Each mmsghdr contains a msghdr with iovecs.
SMASH_VISIBLE int recvmmsg(int sockfd, struct mmsghdr* msgvec, unsigned int vlen,
                           int flags, struct timespec* timeout) {
    SG_GUARD(SGNR_recvmmsg, sockfd, msgvec, vlen, flags, timeout);
    using fn_t = int(*)(int, struct mmsghdr*, unsigned int, int, struct timespec*);
    SMASH_LAZY_RESOLVE(fn_t, recvmmsg);
    if (!real_recvmmsg) return syscall(SYS_recvmmsg, sockfd, msgvec, vlen, flags, timeout);
    auto* vm = smash::g_smash_vm_region;
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_recvmmsg(sockfd, msgvec, vlen, flags, timeout); },
        [&] {
            for (unsigned i = 0; i < vlen; ++i) {
                struct msghdr* msg = &msgvec[i].msg_hdr;
                if (msg->msg_iov && msg->msg_iovlen > 0)
                    smash::vm::walkIovecForFault(msg->msg_iov, static_cast<int>(msg->msg_iovlen), vm);
            }
        });
    return ret;
}

SMASH_VISIBLE int sendmmsg(int sockfd, struct mmsghdr* msgvec, unsigned int vlen,
                           int flags) {
    SG_GUARD(SGNR_sendmmsg, sockfd, msgvec, vlen, flags);
    using fn_t = int(*)(int, struct mmsghdr*, unsigned int, int);
    SMASH_LAZY_RESOLVE(fn_t, sendmmsg);
    if (!real_sendmmsg) return syscall(SYS_sendmmsg, sockfd, msgvec, vlen, flags);
    auto* vm = smash::g_smash_vm_region;
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_sendmmsg(sockfd, msgvec, vlen, flags); },
        [&] {
            for (unsigned i = 0; i < vlen; ++i) {
                struct msghdr* msg = &msgvec[i].msg_hdr;
                if (msg->msg_iov && msg->msg_iovlen > 0)
                    smash::vm::walkIovecForFault(msg->msg_iov, static_cast<int>(msg->msg_iovlen), vm);
            }
        });
    return ret;
}

// ── Socket address query syscalls ───────────────────────────────────────────
// getsockopt writes into a heap-allocated buffer; getsockname/getpeername
// write into a sockaddr buffer. All can EFAULT on protected pages.
SMASH_VISIBLE int getsockopt(int sockfd, int level, int optname,
                             void* optval, socklen_t* optlen) {
    SG_GUARD(SGNR_getsockopt, sockfd, level, optname, optval, optlen);
    using fn_t = int(*)(int, int, int, void*, socklen_t*);
    SMASH_LAZY_RESOLVE(fn_t, getsockopt);
    if (!real_getsockopt) return syscall(SYS_getsockopt, sockfd, level, optname, optval, optlen);
    auto* vm = smash::g_smash_vm_region;
    size_t val_size = (optval && optlen) ? static_cast<size_t>(*optlen) : 0;
    bool in_heap = val_size && bufferInHeap(optval, val_size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_getsockopt(sockfd, level, optname, optval, optlen); },
        [&] { if (in_heap) smash::vm::walkPagesForFault(optval, val_size, vm); });
    return ret;
}

SMASH_VISIBLE int getsockname(int sockfd, struct sockaddr* addr, socklen_t* addrlen) {
    SG_GUARD(SGNR_getsockname, sockfd, addr, addrlen);
    using fn_t = int(*)(int, struct sockaddr*, socklen_t*);
    SMASH_LAZY_RESOLVE(fn_t, getsockname);
    if (!real_getsockname) return syscall(SYS_getsockname, sockfd, addr, addrlen);
    auto* vm = smash::g_smash_vm_region;
    size_t addr_size = (addr && addrlen) ? static_cast<size_t>(*addrlen) : 0;
    bool in_heap = addr_size && bufferInHeap(addr, addr_size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_getsockname(sockfd, addr, addrlen); },
        [&] { if (in_heap) smash::vm::walkPagesForFault(addr, addr_size, vm); });
    return ret;
}

SMASH_VISIBLE int getpeername(int sockfd, struct sockaddr* addr, socklen_t* addrlen) {
    SG_GUARD(SGNR_getpeername, sockfd, addr, addrlen);
    using fn_t = int(*)(int, struct sockaddr*, socklen_t*);
    SMASH_LAZY_RESOLVE(fn_t, getpeername);
    if (!real_getpeername) return syscall(SYS_getpeername, sockfd, addr, addrlen);
    auto* vm = smash::g_smash_vm_region;
    size_t addr_size = (addr && addrlen) ? static_cast<size_t>(*addrlen) : 0;
    bool in_heap = addr_size && bufferInHeap(addr, addr_size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_getpeername(sockfd, addr, addrlen); },
        [&] { if (in_heap) smash::vm::walkPagesForFault(addr, addr_size, vm); });
    return ret;
}

// ── fstat family / fstatfs ──────────────────────────────────────────────────
// glibc's fstat ABI is a moving target:
//   - glibc < 2.33: <sys/stat.h> declares `fstat` as a static inline that
//     calls `__fxstat(_STAT_VER, fd, buf)`. Linker only sees __fxstat.
//   - glibc ≥ 2.33: `fstat` is a real exported symbol, no inline stub.
//   - With _FILE_OFFSET_BITS=64 (Ubuntu's default for C++ programs):
//       <sys/stat.h> does `#define fstat fstat64`, so callers actually
//       link against `fstat64` (or `__fxstat64` on old glibc).
// To intercept reliably across all combinations, wrap every variant. Each
// is a one-line shell over retryWith1Buf with the appropriate struct size.

SMASH_VISIBLE int fstat(int fd, struct stat* st) {
    SG_GUARD(SGNR_fstat, fd, st);
    using fn_t = int(*)(int, struct stat*);
    SMASH_LAZY_RESOLVE(fn_t, fstat);
    if (!real_fstat) return syscall(SYS_fstat, fd, st);
    return smash::vm::retryWith1Buf(
        [&] { return real_fstat(fd, st); },
        st, sizeof(struct stat));
}

// fstat64 path: with _FILE_OFFSET_BITS=64 + LFS, glibc's preprocessor
// rewrites fstat→fstat64 at the call site. The signature must match
// glibc's declaration in <sys/stat.h>; struct stat64 has the same layout
// as struct stat on x86_64 modern glibc.
SMASH_VISIBLE int fstat64(int fd, struct stat64* st) {
    SG_GUARD(SGNR_fstat, fd, st);
    using fn_t = int(*)(int, struct stat64*);
    SMASH_LAZY_RESOLVE(fn_t, fstat64);
    if (!real_fstat64) return syscall(SYS_fstat, fd, st);
    return smash::vm::retryWith1Buf(
        [&] { return real_fstat64(fd, st); },
        st, sizeof(struct stat64));
}

// __fxstat(version, fd, buf) — glibc < 2.33 internal symbol that the old
// inline `fstat` calls into. Modern glibc still exports a deprecated stub
// for ABI compatibility.
SMASH_VISIBLE int __fxstat(int ver, int fd, struct stat* st) {
    SG_GUARD(SGNR_fstat, fd, st);
    using fn_t = int(*)(int, int, struct stat*);
    SMASH_LAZY_RESOLVE(fn_t, __fxstat);
    if (!real___fxstat) return syscall(SYS_fstat, fd, st);
    return smash::vm::retryWith1Buf(
        [&] { return real___fxstat(ver, fd, st); },
        st, sizeof(struct stat));
}

SMASH_VISIBLE int __fxstat64(int ver, int fd, struct stat64* st) {
    SG_GUARD(SGNR_fstat, fd, st);
    using fn_t = int(*)(int, int, struct stat64*);
    SMASH_LAZY_RESOLVE(fn_t, __fxstat64);
    if (!real___fxstat64) return syscall(SYS_fstat, fd, st);
    return smash::vm::retryWith1Buf(
        [&] { return real___fxstat64(ver, fd, st); },
        st, sizeof(struct stat64));
}

SMASH_VISIBLE int fstatfs(int fd, struct statfs* st) {
    SG_GUARD(SGNR_fstatfs, fd, st);
    using fn_t = int(*)(int, struct statfs*);
    SMASH_LAZY_RESOLVE(fn_t, fstatfs);
    if (!real_fstatfs) return syscall(SYS_fstatfs, fd, st);
    return smash::vm::retryWith1Buf(
        [&] { return real_fstatfs(fd, st); },
        st, sizeof(struct statfs));
}

// ── stat / lstat / fstatat / statx ──────────────────────────────────────────
// Same hazard as fstat: kernel writes a struct (stat / statx) into a
// userspace buffer that may be heap-allocated and compressed. Cover the
// same ABI surface — modern symbol, _64 LFS variant, and the legacy
// __xstat / __lxstat / __fxstatat pre-2.33 entry points.

// Fall back via SYS_newfstatat (works on every modern arch including
// arm64/riscv where SYS_stat doesn't exist).
SMASH_VISIBLE int stat(const char* path, struct stat* st) {
    SG_GUARD(SGNR_stat, path, st);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = int(*)(const char*, struct stat*);
    SMASH_LAZY_RESOLVE(fn_t, stat);
    if (!real_stat) return syscall(SYS_newfstatat, AT_FDCWD, path, st, 0);
    return smash::vm::retryWith1Buf(
        [&] { return real_stat(path, st); },
        st, sizeof(struct stat));
}

SMASH_VISIBLE int lstat(const char* path, struct stat* st) {
    SG_GUARD(SGNR_lstat, path, st);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = int(*)(const char*, struct stat*);
    SMASH_LAZY_RESOLVE(fn_t, lstat);
    if (!real_lstat) return syscall(SYS_newfstatat, AT_FDCWD, path, st, AT_SYMLINK_NOFOLLOW);
    return smash::vm::retryWith1Buf(
        [&] { return real_lstat(path, st); },
        st, sizeof(struct stat));
}

SMASH_VISIBLE int fstatat(int dirfd, const char* path, struct stat* st, int flags) {
    SG_GUARD(SGNR_newfstatat, dirfd, path, st, flags);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = int(*)(int, const char*, struct stat*, int);
    SMASH_LAZY_RESOLVE(fn_t, fstatat);
    if (!real_fstatat) return syscall(SYS_newfstatat, dirfd, path, st, flags);
    return smash::vm::retryWith1Buf(
        [&] { return real_fstatat(dirfd, path, st, flags); },
        st, sizeof(struct stat));
}

SMASH_VISIBLE int stat64(const char* path, struct stat64* st) {
    SG_GUARD(SGNR_stat, path, st);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = int(*)(const char*, struct stat64*);
    SMASH_LAZY_RESOLVE(fn_t, stat64);
    if (!real_stat64) return syscall(SYS_newfstatat, AT_FDCWD, path, st, 0);
    return smash::vm::retryWith1Buf(
        [&] { return real_stat64(path, st); },
        st, sizeof(struct stat64));
}

SMASH_VISIBLE int lstat64(const char* path, struct stat64* st) {
    SG_GUARD(SGNR_lstat, path, st);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = int(*)(const char*, struct stat64*);
    SMASH_LAZY_RESOLVE(fn_t, lstat64);
    if (!real_lstat64) return syscall(SYS_newfstatat, AT_FDCWD, path, st, AT_SYMLINK_NOFOLLOW);
    return smash::vm::retryWith1Buf(
        [&] { return real_lstat64(path, st); },
        st, sizeof(struct stat64));
}

SMASH_VISIBLE int fstatat64(int dirfd, const char* path, struct stat64* st, int flags) {
    SG_GUARD(SGNR_newfstatat, dirfd, path, st, flags);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = int(*)(int, const char*, struct stat64*, int);
    SMASH_LAZY_RESOLVE(fn_t, fstatat64);
    if (!real_fstatat64) return syscall(SYS_newfstatat, dirfd, path, st, flags);
    return smash::vm::retryWith1Buf(
        [&] { return real_fstatat64(dirfd, path, st, flags); },
        st, sizeof(struct stat64));
}

// __xstat / __lxstat / __fxstatat (and _64 variants): glibc < 2.33 internal
// symbols that the old stat / lstat / fstatat inlines forwarded to.
SMASH_VISIBLE int __xstat(int ver, const char* path, struct stat* st) {
    SG_GUARD(SGNR_stat, path, st);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = int(*)(int, const char*, struct stat*);
    SMASH_LAZY_RESOLVE(fn_t, __xstat);
    if (!real___xstat) return syscall(SYS_newfstatat, AT_FDCWD, path, st, 0);
    return smash::vm::retryWith1Buf(
        [&] { return real___xstat(ver, path, st); },
        st, sizeof(struct stat));
}

SMASH_VISIBLE int __lxstat(int ver, const char* path, struct stat* st) {
    SG_GUARD(SGNR_lstat, path, st);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = int(*)(int, const char*, struct stat*);
    SMASH_LAZY_RESOLVE(fn_t, __lxstat);
    if (!real___lxstat) return syscall(SYS_newfstatat, AT_FDCWD, path, st, AT_SYMLINK_NOFOLLOW);
    return smash::vm::retryWith1Buf(
        [&] { return real___lxstat(ver, path, st); },
        st, sizeof(struct stat));
}

SMASH_VISIBLE int __fxstatat(int ver, int dirfd, const char* path, struct stat* st, int flags) {
    SG_GUARD(SGNR_newfstatat, dirfd, path, st, flags);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = int(*)(int, int, const char*, struct stat*, int);
    SMASH_LAZY_RESOLVE(fn_t, __fxstatat);
    if (!real___fxstatat) return syscall(SYS_newfstatat, dirfd, path, st, flags);
    return smash::vm::retryWith1Buf(
        [&] { return real___fxstatat(ver, dirfd, path, st, flags); },
        st, sizeof(struct stat));
}

SMASH_VISIBLE int __xstat64(int ver, const char* path, struct stat64* st) {
    SG_GUARD(SGNR_stat, path, st);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = int(*)(int, const char*, struct stat64*);
    SMASH_LAZY_RESOLVE(fn_t, __xstat64);
    if (!real___xstat64) return syscall(SYS_newfstatat, AT_FDCWD, path, st, 0);
    return smash::vm::retryWith1Buf(
        [&] { return real___xstat64(ver, path, st); },
        st, sizeof(struct stat64));
}

SMASH_VISIBLE int __lxstat64(int ver, const char* path, struct stat64* st) {
    SG_GUARD(SGNR_lstat, path, st);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = int(*)(int, const char*, struct stat64*);
    SMASH_LAZY_RESOLVE(fn_t, __lxstat64);
    if (!real___lxstat64) return syscall(SYS_newfstatat, AT_FDCWD, path, st, AT_SYMLINK_NOFOLLOW);
    return smash::vm::retryWith1Buf(
        [&] { return real___lxstat64(ver, path, st); },
        st, sizeof(struct stat64));
}

SMASH_VISIBLE int __fxstatat64(int ver, int dirfd, const char* path, struct stat64* st, int flags) {
    SG_GUARD(SGNR_newfstatat, dirfd, path, st, flags);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = int(*)(int, int, const char*, struct stat64*, int);
    SMASH_LAZY_RESOLVE(fn_t, __fxstatat64);
    if (!real___fxstatat64) return syscall(SYS_newfstatat, dirfd, path, st, flags);
    return smash::vm::retryWith1Buf(
        [&] { return real___fxstatat64(ver, dirfd, path, st, flags); },
        st, sizeof(struct stat64));
}

// statx — modern stat replacement (glibc 2.28+). Single-version symbol,
// no GLIBC_2.33 aliasing dance needed.
SMASH_VISIBLE int statx(int dirfd, const char* path, int flags,
                         unsigned int mask, struct statx* buf) {
    SG_GUARD(SGNR_statx, dirfd, path, flags, mask, buf);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = int(*)(int, const char*, int, unsigned int, struct statx*);
    SMASH_LAZY_RESOLVE(fn_t, statx);
    if (!real_statx) return syscall(SYS_statx, dirfd, path, flags, mask, buf);
    return smash::vm::retryWith1Buf(
        [&] { return real_statx(dirfd, path, flags, mask, buf); },
        buf, sizeof(struct statx));
}

// ── getdents64 / readlink / readlinkat ──────────────────────────────────────
// getdents64: kernel writes a sequence of struct linux_dirent64 entries into
//   a userspace buffer (typically 32 KiB). readdir() callers in glibc go
//   through __getdents64 internally (not interposable), but direct callers
//   exist. Wrap the public symbol.
// readlink / readlinkat: kernel writes the symlink target string into the
//   user buffer.

SMASH_VISIBLE ssize_t getdents64(int fd, void* dirp, size_t count) {
    SG_GUARD(SGNR_getdents64, fd, dirp, count);
    using fn_t = ssize_t(*)(int, void*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, getdents64);
    if (!real_getdents64) return syscall(SYS_getdents64, fd, dirp, count);
    return smash::vm::retryWith1Buf(
        [&] { return real_getdents64(fd, dirp, count); },
        dirp, count);
}

SMASH_VISIBLE ssize_t readlink(const char* path, char* buf, size_t bufsize) {
    SG_GUARD(SGNR_readlink, path, buf, bufsize);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = ssize_t(*)(const char*, char*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, readlink);
    if (!real_readlink) return syscall(SYS_readlinkat, AT_FDCWD, path, buf, bufsize);
    return smash::vm::retryWith1Buf(
        [&] { return real_readlink(path, buf, bufsize); },
        buf, bufsize);
}

SMASH_VISIBLE ssize_t readlinkat(int dirfd, const char* path,
                                  char* buf, size_t bufsize) {
    SG_GUARD(SGNR_readlinkat, dirfd, path, buf, bufsize);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = ssize_t(*)(int, const char*, char*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, readlinkat);
    if (!real_readlinkat) return syscall(SYS_readlinkat, dirfd, path, buf, bufsize);
    return smash::vm::retryWith1Buf(
        [&] { return real_readlinkat(dirfd, path, buf, bufsize); },
        buf, bufsize);
}

// ── preadv / pwritev / preadv2 / pwritev2 ───────────────────────────────────
// Positioned vectored I/O. preadv / pwritev added in glibc 2.10 (2009);
// preadv2 / pwritev2 added in glibc 2.26 (2017). The kernel reads from /
// writes to each iovec entry; on a compressed page the syscall returns
// EFAULT exactly like read/writev.

SMASH_VISIBLE ssize_t preadv(int fd, const struct iovec* iov, int iovcnt, off_t offset) {
    SG_GUARD(SGNR_preadv, fd, iov, iovcnt, offset);
    using fn_t = ssize_t(*)(int, const struct iovec*, int, off_t);
    SMASH_LAZY_RESOLVE(fn_t, preadv);
    if (!real_preadv) return syscall(SYS_preadv, fd, iov, iovcnt, offset);
    return smash::vm::retryWithIovec(
        [&] { return real_preadv(fd, iov, iovcnt, offset); },
        iov, iovcnt);
}

SMASH_VISIBLE ssize_t pwritev(int fd, const struct iovec* iov, int iovcnt, off_t offset) {
    SG_GUARD(SGNR_pwritev, fd, iov, iovcnt, offset);
    using fn_t = ssize_t(*)(int, const struct iovec*, int, off_t);
    SMASH_LAZY_RESOLVE(fn_t, pwritev);
    if (!real_pwritev) return syscall(SYS_pwritev, fd, iov, iovcnt, offset);
    return smash::vm::retryWithIovec(
        [&] { return real_pwritev(fd, iov, iovcnt, offset); },
        iov, iovcnt);
}

SMASH_VISIBLE ssize_t preadv2(int fd, const struct iovec* iov, int iovcnt,
                               off_t offset, int flags) {
    SG_GUARD(SGNR_preadv2, fd, iov, iovcnt, offset, flags);
    using fn_t = ssize_t(*)(int, const struct iovec*, int, off_t, int);
    SMASH_LAZY_RESOLVE(fn_t, preadv2);
    if (!real_preadv2) return syscall(SYS_preadv2, fd, iov, iovcnt, offset, flags);
    return smash::vm::retryWithIovec(
        [&] { return real_preadv2(fd, iov, iovcnt, offset, flags); },
        iov, iovcnt);
}

SMASH_VISIBLE ssize_t pwritev2(int fd, const struct iovec* iov, int iovcnt,
                                off_t offset, int flags) {
    SG_GUARD(SGNR_pwritev2, fd, iov, iovcnt, offset, flags);
    using fn_t = ssize_t(*)(int, const struct iovec*, int, off_t, int);
    SMASH_LAZY_RESOLVE(fn_t, pwritev2);
    if (!real_pwritev2) return syscall(SYS_pwritev2, fd, iov, iovcnt, offset, flags);
    return smash::vm::retryWithIovec(
        [&] { return real_pwritev2(fd, iov, iovcnt, offset, flags); },
        iov, iovcnt);
}

// ── waitid / wait4 (process management) ─────────────────────────────────────
// waitid writes a 128-byte siginfo_t into *infop; wait4 writes int wstatus
// AND struct rusage. wstatus is usually stack (4 bytes); rusage may be heap
// for long-lived accumulating perf counters.

SMASH_VISIBLE int waitid(idtype_t idtype, id_t id, siginfo_t* info, int options) {
    SG_GUARD(SGNR_waitid, idtype, id, info, options, 0);
    using fn_t = int(*)(idtype_t, id_t, siginfo_t*, int);
    SMASH_LAZY_RESOLVE(fn_t, waitid);
    if (!real_waitid) return syscall(SYS_waitid, idtype, id, info, options, nullptr);
    return smash::vm::retryWith1Buf(
        [&] { return real_waitid(idtype, id, info, options); },
        info, sizeof(siginfo_t));
}

SMASH_VISIBLE pid_t wait4(pid_t pid, int* wstatus, int options, struct rusage* rusage) {
    SG_GUARD(SGNR_wait4, pid, wstatus, options, rusage);
    using fn_t = pid_t(*)(pid_t, int*, int, struct rusage*);
    SMASH_LAZY_RESOLVE(fn_t, wait4);
    if (!real_wait4) return syscall(SYS_wait4, pid, wstatus, options, rusage);
    auto* vm = smash::g_smash_vm_region;
    return smash::vm::retryWithDecompress(
        [&] { return real_wait4(pid, wstatus, options, rusage); },
        [&] {
            if (vm) {
                if (wstatus) smash::vm::walkPagesForFault(wstatus, sizeof(int), vm);
                if (rusage) smash::vm::walkPagesForFault(rusage, sizeof(struct rusage), vm);
            }
        });
}

// ── statvfs / fstatvfs ──────────────────────────────────────────────────────
// POSIX path-form statfs. struct statvfs is similar in size to statfs (~112B);
// heap-allocated when callers track multiple filesystems.
SMASH_VISIBLE int statvfs(const char* path, struct statvfs* st) {
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = int(*)(const char*, struct statvfs*);
    SMASH_LAZY_RESOLVE(fn_t, statvfs);
    if (!real_statvfs) {
        errno = ENOSYS;
        return -1;
    }
    return smash::vm::retryWith1Buf(
        [&] { return real_statvfs(path, st); },
        st, sizeof(struct statvfs));
}

SMASH_VISIBLE int fstatvfs(int fd, struct statvfs* st) {
    using fn_t = int(*)(int, struct statvfs*);
    SMASH_LAZY_RESOLVE(fn_t, fstatvfs);
    if (!real_fstatvfs) {
        errno = ENOSYS;
        return -1;
    }
    return smash::vm::retryWith1Buf(
        [&] { return real_fstatvfs(fd, st); },
        st, sizeof(struct statvfs));
}

// ── xattr family ────────────────────────────────────────────────────────────
// getxattr / lgetxattr / fgetxattr write attribute value into user buffer.
// listxattr / llistxattr / flistxattr write a NUL-separated name list.
// Used by SELinux/AppArmor labels, cap_net_raw, mac sandbox metadata, etc.
SMASH_VISIBLE ssize_t getxattr(const char* path, const char* name,
                                void* value, size_t size) {
    SG_GUARD(SGNR_getxattr, path, name, value, size);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = ssize_t(*)(const char*, const char*, void*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, getxattr);
    if (!real_getxattr) return syscall(SYS_getxattr, path, name, value, size);
    return smash::vm::retryWith1Buf(
        [&] { return real_getxattr(path, name, value, size); },
        value, size);
}

SMASH_VISIBLE ssize_t lgetxattr(const char* path, const char* name,
                                 void* value, size_t size) {
    SG_GUARD(SGNR_lgetxattr, path, name, value, size);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = ssize_t(*)(const char*, const char*, void*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, lgetxattr);
    if (!real_lgetxattr) return syscall(SYS_lgetxattr, path, name, value, size);
    return smash::vm::retryWith1Buf(
        [&] { return real_lgetxattr(path, name, value, size); },
        value, size);
}

SMASH_VISIBLE ssize_t fgetxattr(int fd, const char* name,
                                 void* value, size_t size) {
    SG_GUARD(SGNR_fgetxattr, fd, name, value, size);
    using fn_t = ssize_t(*)(int, const char*, void*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, fgetxattr);
    if (!real_fgetxattr) return syscall(SYS_fgetxattr, fd, name, value, size);
    return smash::vm::retryWith1Buf(
        [&] { return real_fgetxattr(fd, name, value, size); },
        value, size);
}

SMASH_VISIBLE ssize_t listxattr(const char* path, char* list, size_t size) {
    SG_GUARD(SGNR_listxattr, path, list, size);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = ssize_t(*)(const char*, char*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, listxattr);
    if (!real_listxattr) return syscall(SYS_listxattr, path, list, size);
    return smash::vm::retryWith1Buf(
        [&] { return real_listxattr(path, list, size); },
        list, size);
}

SMASH_VISIBLE ssize_t llistxattr(const char* path, char* list, size_t size) {
    SG_GUARD(SGNR_llistxattr, path, list, size);
    smash::vm::warmString(path, smash::g_smash_vm_region);
    using fn_t = ssize_t(*)(const char*, char*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, llistxattr);
    if (!real_llistxattr) return syscall(SYS_llistxattr, path, list, size);
    return smash::vm::retryWith1Buf(
        [&] { return real_llistxattr(path, list, size); },
        list, size);
}

SMASH_VISIBLE ssize_t flistxattr(int fd, char* list, size_t size) {
    SG_GUARD(SGNR_flistxattr, fd, list, size);
    using fn_t = ssize_t(*)(int, char*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, flistxattr);
    if (!real_flistxattr) return syscall(SYS_flistxattr, fd, list, size);
    return smash::vm::retryWith1Buf(
        [&] { return real_flistxattr(fd, list, size); },
        list, size);
}

// ── getrusage / prlimit64 ───────────────────────────────────────────────────
// getrusage writes struct rusage; prlimit64 writes (and optionally reads)
// struct rlimit. Both can be heap-allocated when callers persist them.
SMASH_VISIBLE int getrusage(int who, struct rusage* usage) {
    SG_GUARD(SGNR_getrusage, who, usage);
    using fn_t = int(*)(int, struct rusage*);
    SMASH_LAZY_RESOLVE(fn_t, getrusage);
    if (!real_getrusage) return syscall(SYS_getrusage, who, usage);
    return smash::vm::retryWith1Buf(
        [&] { return real_getrusage(who, usage); },
        usage, sizeof(struct rusage));
}

// glibc declares prlimit64's resource arg as `enum __rlimit_resource`,
// not plain `int`, so the C-linkage signature must match exactly.
SMASH_VISIBLE int prlimit64(pid_t pid, enum __rlimit_resource resource,
                             const struct rlimit64* new_limit,
                             struct rlimit64* old_limit) {
    SG_GUARD(SGNR_prlimit64, pid, resource, new_limit, old_limit);
    using fn_t = int(*)(pid_t, enum __rlimit_resource,
                         const struct rlimit64*, struct rlimit64*);
    SMASH_LAZY_RESOLVE(fn_t, prlimit64);
    if (!real_prlimit64) return syscall(SYS_prlimit64, pid, resource, new_limit, old_limit);
    auto* vm = smash::g_smash_vm_region;
    return smash::vm::retryWithDecompress(
        [&] { return real_prlimit64(pid, resource, new_limit, old_limit); },
        [&] {
            if (vm) {
                if (new_limit)
                    smash::vm::walkPagesForFault(new_limit, sizeof(struct rlimit64), vm);
                if (old_limit)
                    smash::vm::walkPagesForFault(old_limit, sizeof(struct rlimit64), vm);
            }
        });
}

// ── getrandom ───────────────────────────────────────────────────────────────
// The kernel fills a userspace buffer with random bytes. NSS/OpenSSL/Firefox
// use this for cryptographic initialization.
SMASH_VISIBLE ssize_t getrandom(void* buf, size_t buflen, unsigned int flags) {
    SG_GUARD(SGNR_getrandom, buf, buflen, flags);
    using fn_t = ssize_t(*)(void*, size_t, unsigned int);
    SMASH_LAZY_RESOLVE(fn_t, getrandom);
    if (!real_getrandom) return syscall(SYS_getrandom, buf, buflen, flags);
    return smash::vm::retryWith1Buf(
        [&] { return real_getrandom(buf, buflen, flags); },
        buf, buflen);
}

// ── getcwd wrapper ──────────────────────────────────────────────────────────
// getcwd writes the current working directory path into a user-provided buffer.
// Uses the standard EFAULT-retry pattern like other syscall wrappers.

SMASH_VISIBLE char* getcwd(char* buf, size_t size) {
    SG_GUARD(SGNR_getcwd, buf, size);
    using fn_t = char*(*)(char*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, getcwd);

    // For the buf==NULL case, glibc allocates a buffer internally that may
    // land in a smash-managed page. The kernel can't take a SIGSEGV when
    // copy_to_user hits a protected page during the syscall — it returns
    // EFAULT instead. Without a buf to walk, we can't proactively warm.
    //
    // Workaround: use a stack buffer ourselves, then strdup the result so
    // the C++ filesystem layer's getcwd(NULL,0) idiom keeps working. The
    // stack page is already PROT_RW and unmanaged by smash. Apply the
    // standard EFAULT-retry pattern in case the stack itself is somehow
    // protected (shouldn't happen, but harmless).
    auto* vm = smash::g_smash_vm_region;
    if (!buf) {
        char tmp[PATH_MAX];
        auto do_getcwd_tmp = [&]() -> char* {
            if (!real_getcwd) {
                return (syscall(SYS_getcwd, tmp, sizeof(tmp)) < 0) ? nullptr : tmp;
            }
            return real_getcwd(tmp, sizeof(tmp));
        };
        char* ret = do_getcwd_tmp();
        long backoff_ns = 1000;
        for (int attempt = 0; ret == nullptr && errno == EFAULT && attempt < 8; ++attempt) {
            if (vm) smash::vm::walkPagesForFault(tmp, sizeof(tmp), vm);
            if (attempt > 0) {
                struct timespec ts = {0, backoff_ns};
                nanosleep(&ts, nullptr);
                backoff_ns *= 2;
            }
            ret = do_getcwd_tmp();
        }
        if (!ret) return nullptr;
        return strdup(ret);
    }

    // Standard retry pattern when caller supplied a buffer.
    auto do_getcwd = [&]() -> char* {
        if (!real_getcwd) {
            return (syscall(SYS_getcwd, buf, size) < 0) ? nullptr : buf;
        }
        return real_getcwd(buf, size);
    };

    char* ret = do_getcwd();
    long backoff_ns = 1000;
    for (int attempt = 0; ret == nullptr && errno == EFAULT && attempt < 8; ++attempt) {
        if (vm && size) smash::vm::walkPagesForFault(buf, size, vm);
        if (attempt > 0) {
            struct timespec ts = {0, backoff_ns};
            nanosleep(&ts, nullptr);
            backoff_ns *= 2;
        }
        ret = do_getcwd();
    }
    return ret;
}

// Legacy getcwd hooks removed - the direct wrapper above handles everything.

// ── Buffered I/O (glibc stdio) ──────────────────────────────────────────────
// glibc moves stream data to and from the kernel with its own internal
// read() / write(), which smash's read() / write() wrappers never see, from
// every stdio entry point (fscanf, fprintf, getline, exit()'s flush, ...).
// The kernel's copy happens whenever the data or the pipe space is there,
// which can be long after the call started; if smash reclaimed the page in
// the meantime the copy fails with EFAULT (clangd under smash: fgets on stdin
// waiting for the next LSP request, "Transport error: Bad address").
//
// What the kernel can touch, and how each is kept accessible:
//   - the FILE's buffer and the FILE itself (an unbuffered stream's buffer is
//     the 1-byte _shortbuf inside it): glibc mallocs them in
//     _IO_file_doallocate, fopen, fdopen and popen. Those allocations come
//     from the system allocator (fromStdioAllocSite, smash_heap.h), so they
//     are never compressed, whatever stdio function uses them.
//   - a buffer the application gives setvbuf / setbuf / setbuffer: pinned
//     from that call until the stream stops using it (fclose, freopen, the
//     next setvbuf, fcloseall). BufPins below; model/SmashStdioBufPin.tla.
//   - the caller's own memory, which glibc hands to the kernel directly: a
//     fread of at least the buffer size reads straight into it
//     (_IO_file_xsgetn), and output of at least the buffer size, or any
//     output to an unbuffered stream, is written straight from it
//     (_IO_new_file_xsputn): fread, fread_unlocked, fwrite, fwrite_unlocked,
//     fputs, fputs_unlocked, puts. Pinned for the call (CallerPin).
//     Not covered: glibc < 2.37's vfprintf passes a long %s argument down the
//     same path (2.37 and later copy through their own buffer).
// The pins are the syscall guard's (CompressorThread::pinWaitPage,
// model/SmashKernelPin.tla). tests/stdio_blocked_read_test.cpp.
//
// glibc FILE struct: _IO_buf_base .. _IO_buf_end is the reserve area.

namespace {
constexpr int kIoUnbuffered = 0x0002;  // libio's _IO_UNBUFFERED flag (stable ABI)

// Is an n-byte transfer on f passed to the kernel straight from / into the
// caller's memory? glibc's xsputn / xsgetn bypass the buffer for whole
// blocks when n is at least the buffer size, and always when the buffer is
// smaller than 128 bytes (an unbuffered stream). Conservative when the
// stream has no buffer yet.
inline bool directIo(FILE* f, size_t n) {
    if (!f) return false;
    if (f->_flags & kIoUnbuffered) return true;
    const size_t bs = f->_IO_buf_base ? static_cast<size_t>(f->_IO_buf_end - f->_IO_buf_base) : 0;
    return bs < 128 || n >= bs;
}

// Length of a string argument, but only when it is smash memory (otherwise
// nothing is pinned and the scan would be wasted).
inline size_t smashStrlen(const char* s) {
    smash::VmRegion* vm = smash::g_smash_vm_region;
    if (!s || !vm || !vm->contains(reinterpret_cast<uintptr_t>(s))) return 0;
    return std::strlen(s);
}

// Pins the caller's buffer for one call when glibc may hand it to the kernel.
class CallerPin {
public:
    CallerPin(FILE* f, const void* p, size_t n, const void* ra) {
        smash::VmRegion* vm = smash::g_smash_vm_region;
        if (!vm || !p || !n || !bufferInHeap(p, n, vm) || !directIo(f, n) || smash::sysguard::fromSmash(ra))
            return;
        const int saved = errno;
        g_.pinRange(reinterpret_cast<uintptr_t>(p), n);
        smash::vm::warmPages(p, n, vm);  // SMASH_SYSGUARD=0: no pins, touch only
        errno = saved;
    }
    CallerPin(const CallerPin&) = delete;
    CallerPin& operator=(const CallerPin&) = delete;

private:
    smash::sysguard::Guard g_;
};

// Application buffers given to setvbuf / setbuf / setbuffer, pinned while
// their stream may use them. One Guard per stream; a full table falls back
// to a touch (counted).
class BufPins {
public:
    static constexpr int kMax = 128;
    // Pin [buf, buf + n) for f; returns the slot, or -1 (nothing to pin, or full).
    static int pin(FILE* f, void* buf, size_t n, const void* ra) {
        smash::VmRegion* vm = smash::g_smash_vm_region;
        if (!vm || !f || !buf || !n || !bufferInHeap(buf, n, vm) || smash::sysguard::fromSmash(ra)) return -1;
        const int saved = errno;
        int slot = -1;
        lock();
        for (int i = 0; i < kMax; ++i)
            if (!used_[i]) { used_[i] = true; slot = i; break; }
        unlock();
        if (slot < 0) {
            overflow_.fetch_add(1, std::memory_order_relaxed);
            smash::vm::warmPages(buf, n, vm);
        } else {
            guard(slot).pinRange(reinterpret_cast<uintptr_t>(buf), n);
            smash::vm::warmPages(buf, n, vm);
        }
        errno = saved;
        return slot;
    }
    // Publish slot as f's buffer pin (after the libc call accepted it).
    static void attach(FILE* f, int slot) {
        lock();
        owner_[slot] = f;
        unlock();
    }
    // Take f's current pin out of the table (before a call that ends its use
    // of the buffer); -1 if none. The caller releases it after the call.
    static int detach(FILE* f) {
        int slot = -1;
        lock();
        for (int i = 0; i < kMax; ++i)
            if (used_[i] && owner_[i] == f) { owner_[i] = nullptr; slot = i; break; }
        unlock();
        return slot;
    }
    static void release(int slot) {
        if (slot < 0) return;
        const int saved = errno;
        guard(slot).release();
        lock();
        used_[slot] = false;
        owner_[slot] = nullptr;
        unlock();
        errno = saved;
    }
    // fcloseall: every stream's pin.
    static int detachAll(int* out) {
        int n = 0;
        lock();
        for (int i = 0; i < kMax; ++i)
            if (used_[i] && owner_[i]) { owner_[i] = nullptr; out[n++] = i; }
        unlock();
        return n;
    }

private:
    static void lock() { while (lock_.test_and_set(std::memory_order_acquire)) {} }
    static void unlock() { lock_.clear(std::memory_order_release); }
    static inline std::atomic_flag lock_ = ATOMIC_FLAG_INIT;
    static inline bool used_[kMax] = {};
    static inline FILE* owner_[kMax] = {};
    // Raw storage, constructed on first use and never destroyed: a static
    // destructor would drop the pins before exit() flushes the streams.
    static smash::sysguard::Guard& guard(int slot) {
        if (!built_[slot]) {
            new (storage_[slot]) smash::sysguard::Guard();
            built_[slot] = true;
        }
        return *std::launder(reinterpret_cast<smash::sysguard::Guard*>(storage_[slot]));
    }
    alignas(smash::sysguard::Guard) static inline unsigned char storage_[kMax][sizeof(smash::sysguard::Guard)];
    static inline bool built_[kMax] = {};
    static inline std::atomic<uint64_t> overflow_{0};
};
}  // namespace

// ── Fail-closed fallback: the probe did not find the stream allocation sites
// When smash's startup probe (probeStdioAllocSites, smash_heap.cpp) did not
// match fopen's FILE, its buffer and fdopen's FILE, or a stream that existed
// before the probe has its FILE or buffer in smash's heap, those buffers are
// smash memory and nothing above keeps them resident: a blocked call would
// get EFAULT again, silently. smash::stdioFallback() is then set (decided at
// the constructors, before the compressor starts, and never changed), and
// every wrapper below pins the stream's buffer for the call (StreamPin), as
// #183 did. When the probe succeeded each wrapper costs one load and a
// branch on top of the call.
//
// Which entry points: glibc reaches the kernel from inside each one through
// internal (hidden) calls, so no single lower-level function can be
// interposed for all of them; __uflow / __underflow / __overflow are only the
// slow paths of the getc / putc macros compiled into the application. Covered
// are the byte-oriented calls that fill the buffer (read) or drain it (write)
// and so can block on a pipe, socket or terminal:
//   read:  fgetc getc _IO_getc getchar fgetc_unlocked getc_unlocked
//          getchar_unlocked __uflow __underflow fgets fgets_unlocked
//          __fgets_chk __fgets_unlocked_chk fread fread_unlocked __fread_chk
//          __fread_unlocked_chk getline getdelim __getdelim getw
//          fscanf scanf vfscanf vscanf and their __isoc99_ / __isoc23_ forms
//   write: fputc putc _IO_putc putchar fputc_unlocked putc_unlocked
//          putchar_unlocked __overflow fputs fputs_unlocked puts fwrite
//          fwrite_unlocked putw fprintf printf vfprintf vprintf
//          __fprintf_chk __printf_chk __vfprintf_chk __vprintf_chk
//          fflush(stream) fflush_unlocked, and the final flush of fclose /
//          freopen (flushed first under a pin, so the pin never outlives the
//          buffer the close frees)
// Not covered in the fallback: wide-character stdio (fgetwc, fwprintf, ...),
// fflush(NULL), fcloseall and exit()'s flush of every stream, the flush in
// fseek / fsetpos / rewind, and libc's own internal streams (getpass,
// getpwent, ...).
//
// Wrappers whose name glibc defines `extern inline` (getchar, getc_unlocked,
// putchar, getline, vprintf, ...) or fortifies (printf, fgets, fread, ...)
// cannot be redefined under clang at -O: all of these are defined under a
// smash_stdio_ C++ name with the libc symbol name as an asm label.

extern "C" int _IO_doallocbuf(FILE*);

namespace {
constexpr int kIoNoWrites = 0x0008;          // libio's _IO_NO_WRITES
constexpr int kIoCurrentlyPutting = 0x0800;  // libio's _IO_CURRENTLY_PUTTING

// The stream's buffer, pinned for one call (fallback only).
class StreamPin {
public:
    // alloc: the call will fill or drain the buffer, so allocate it first if
    // the stream has none (glibc's own _IO_doallocbuf, the call's first step
    // otherwise), so the first fill is pinned too. locked: take the FILE lock
    // for that allocation (false for the *_unlocked entry points, whose caller
    // holds it).
    StreamPin(FILE* f, const void* ra, bool locked, bool alloc) {
        smash::VmRegion* vm = smash::g_smash_vm_region;
        if (!vm || !f || smash::sysguard::fromSmash(ra)) return;
        const int saved = errno;
        if (alloc && !f->_IO_buf_base) {
            if (locked) flockfile(f);
            if (!f->_IO_buf_base) _IO_doallocbuf(f);
            if (locked) funlockfile(f);
        }
        char* base = f->_IO_buf_base;
        char* end = f->_IO_buf_end;
        if (base && end > base) {
            const size_t n = static_cast<size_t>(end - base);
            if (bufferInHeap(base, n, vm)) {
                g_.pinRange(reinterpret_cast<uintptr_t>(base), n);
                smash::vm::warmPages(base, n, vm);  // SMASH_SYSGUARD=0: no pins, touch only
            }
        }
        errno = saved;
    }
    StreamPin(const StreamPin&) = delete;
    StreamPin& operator=(const StreamPin&) = delete;

private:
    smash::sysguard::Guard g_;
};

// The real functions the wrappers below call, resolved at a constructor
// (smash_resolve_stdio_reals) and lazily if a call comes first.
#define SMASH_STDIO_REALS(X)                                                          \
    X(fgetc) X(getc) X(_IO_getc) X(getchar) X(fgetc_unlocked) X(getc_unlocked)        \
    X(getchar_unlocked) X(__uflow) X(__underflow) X(fgets) X(fgets_unlocked)          \
    X(__fgets_chk) X(__fgets_unlocked_chk) X(__fread_chk) X(__fread_unlocked_chk)     \
    X(getline) X(getdelim) X(__getdelim) X(getw) X(vfscanf) X(__isoc99_vfscanf)       \
    X(__isoc23_vfscanf) X(fputc) X(putc) X(_IO_putc) X(putchar) X(fputc_unlocked)     \
    X(putc_unlocked) X(putchar_unlocked) X(__overflow) X(putw) X(vfprintf)            \
    X(__vfprintf_chk) X(fflush) X(fflush_unlocked)
enum StdioRealId {
#define X(n) kSR_##n,
    SMASH_STDIO_REALS(X)
#undef X
    kSR_count
};
const char* const kStdioRealNames[kSR_count] = {
#define X(n) #n,
    SMASH_STDIO_REALS(X)
#undef X
};
void* g_stdio_real[kSR_count];

[[gnu::noinline]] void* stdioResolve(int i) {
    // As SMASH_LAZY_RESOLVE: not while this thread is inside dlsym, nor while
    // the heap is being constructed (dlsym allocates).
    if (g_resolving_syscalls || smash::g_heap_constructing.load(std::memory_order_relaxed)) return nullptr;
    g_resolving_syscalls = true;
    void* p = dlsym(RTLD_NEXT, kStdioRealNames[i]);
    g_resolving_syscalls = false;
    __atomic_store_n(&g_stdio_real[i], p, __ATOMIC_RELAXED);
    return p;
}
[[gnu::always_inline]] inline void* stdioRealPtr(int i) {
    void* p = __atomic_load_n(&g_stdio_real[i], __ATOMIC_RELAXED);
    if (__builtin_expect(!p, 0)) p = stdioResolve(i);
    return p;
}
#define SMASH_STDIO_REAL(fn_t, id) reinterpret_cast<fn_t>(stdioRealPtr(id))
}  // namespace

// After the stdio probe (102), before the compressor (201).
__attribute__((constructor(103))) static void smash_resolve_stdio_reals() {
    for (int i = 0; i < kSR_count; ++i)
        if (!g_stdio_real[i]) (void)stdioResolve(i);
}

// Call real (libc's function id) with args, pinning stream's buffer in the
// fallback. The caller's return address is this wrapper's: a call smash makes
// itself (fromSmash) pins nothing.
#define SMASH_STDIO_CALL(fnty, id, stream, locked, alloc, fail, args)                \
    using smash_fn_t = fnty;                                                          \
    const smash_fn_t real = SMASH_STDIO_REAL(smash_fn_t, id);                                \
    if (__builtin_expect(!real, 0)) { errno = ENOSYS; return fail; }                  \
    if (__builtin_expect(!smash::stdioFallback(), 1)) return real args;               \
    StreamPin pin(stream, __builtin_return_address(0), locked, alloc);                \
    return real args;

// `ret name params`, calling libc's name.
#define SMASH_STDIO_WRAP(ret, name, params, args, stream, locked, alloc, fail) \
    SMASH_VISIBLE ret smash_stdio_##name params __asm__(#name);                 \
    SMASH_VISIBLE ret smash_stdio_##name params {                               \
        SMASH_STDIO_CALL(ret(*) params, kSR_##name, stream, locked, alloc, fail, args) \
    }

// `ret name params`, calling libc's v-form vname (what libc does inside):
// vprintf -> vfprintf(stdout, ...), and so on.
#define SMASH_STDIO_VWRAP(ret, name, params, vname, vparams, vargs, stream, fail) \
    SMASH_VISIBLE ret smash_stdio_##name params __asm__(#name);                   \
    SMASH_VISIBLE ret smash_stdio_##name params {                                 \
        SMASH_STDIO_CALL(ret(*) vparams, kSR_##vname, stream, true, true, fail, vargs) \
    }

// The variadic forms: `ret name(params, ...)` through the v-form vname.
#define SMASH_STDIO_VARARGS(ret, name, params, last, vname, vparams, vargs, stream, fail) \
    SMASH_VISIBLE ret smash_stdio_##name params __asm__(#name);                           \
    SMASH_VISIBLE ret smash_stdio_##name params {                                         \
        using fn_t = ret(*) vparams;                                                      \
        const fn_t real = SMASH_STDIO_REAL(fn_t, kSR_##vname);                                   \
        if (__builtin_expect(!real, 0)) { errno = ENOSYS; return fail; }                  \
        va_list ap;                                                                       \
        va_start(ap, last);                                                               \
        ret r;                                                                            \
        if (__builtin_expect(!smash::stdioFallback(), 1)) {                               \
            r = real vargs;                                                               \
        } else {                                                                          \
            StreamPin pin(stream, __builtin_return_address(0), true, true);              \
            r = real vargs;                                                               \
        }                                                                                 \
        va_end(ap);                                                                       \
        return r;                                                                         \
    }

// Readers.
SMASH_STDIO_WRAP(int, fgetc, (FILE* f), (f), f, true, true, EOF)
SMASH_STDIO_WRAP(int, getc, (FILE* f), (f), f, true, true, EOF)
SMASH_STDIO_WRAP(int, _IO_getc, (FILE* f), (f), f, true, true, EOF)
SMASH_STDIO_WRAP(int, getchar, (void), (), stdin, true, true, EOF)
SMASH_STDIO_WRAP(int, fgetc_unlocked, (FILE* f), (f), f, false, true, EOF)
SMASH_STDIO_WRAP(int, getc_unlocked, (FILE* f), (f), f, false, true, EOF)
SMASH_STDIO_WRAP(int, getchar_unlocked, (void), (), stdin, false, true, EOF)
SMASH_STDIO_WRAP(int, __uflow, (FILE* f), (f), f, false, true, EOF)
SMASH_STDIO_WRAP(int, __underflow, (FILE* f), (f), f, false, true, EOF)
SMASH_STDIO_WRAP(char*, fgets, (char* s, int n, FILE* f), (s, n, f), f, true, true, nullptr)
SMASH_STDIO_WRAP(char*, fgets_unlocked, (char* s, int n, FILE* f), (s, n, f), f, false, true, nullptr)
SMASH_STDIO_WRAP(char*, __fgets_chk, (char* s, size_t sz, int n, FILE* f), (s, sz, n, f), f, true, true, nullptr)
SMASH_STDIO_WRAP(char*, __fgets_unlocked_chk, (char* s, size_t sz, int n, FILE* f), (s, sz, n, f), f, false,
                 true, nullptr)
SMASH_STDIO_WRAP(ssize_t, getline, (char** l, size_t* n, FILE* f), (l, n, f), f, true, true, -1)
SMASH_STDIO_WRAP(ssize_t, getdelim, (char** l, size_t* n, int d, FILE* f), (l, n, d, f), f, true, true, -1)
SMASH_STDIO_WRAP(ssize_t, __getdelim, (char** l, size_t* n, int d, FILE* f), (l, n, d, f), f, true, true, -1)
SMASH_STDIO_WRAP(int, getw, (FILE* f), (f), f, true, true, EOF)
SMASH_STDIO_WRAP(int, vfscanf, (FILE* f, const char* fmt, va_list ap), (f, fmt, ap), f, true, true, EOF)
SMASH_STDIO_WRAP(int, __isoc99_vfscanf, (FILE* f, const char* fmt, va_list ap), (f, fmt, ap), f, true, true, EOF)
SMASH_STDIO_WRAP(int, __isoc23_vfscanf, (FILE* f, const char* fmt, va_list ap), (f, fmt, ap), f, true, true, EOF)
SMASH_STDIO_VWRAP(int, vscanf, (const char* fmt, va_list ap), vfscanf, (FILE*, const char*, va_list),
                  (stdin, fmt, ap), stdin, EOF)
SMASH_STDIO_VWRAP(int, __isoc99_vscanf, (const char* fmt, va_list ap), __isoc99_vfscanf,
                  (FILE*, const char*, va_list), (stdin, fmt, ap), stdin, EOF)
SMASH_STDIO_VWRAP(int, __isoc23_vscanf, (const char* fmt, va_list ap), __isoc23_vfscanf,
                  (FILE*, const char*, va_list), (stdin, fmt, ap), stdin, EOF)
SMASH_STDIO_VARARGS(int, fscanf, (FILE* f, const char* fmt, ...), fmt, vfscanf, (FILE*, const char*, va_list),
                    (f, fmt, ap), f, EOF)
SMASH_STDIO_VARARGS(int, scanf, (const char* fmt, ...), fmt, vfscanf, (FILE*, const char*, va_list),
                    (stdin, fmt, ap), stdin, EOF)
SMASH_STDIO_VARARGS(int, __isoc99_fscanf, (FILE* f, const char* fmt, ...), fmt, __isoc99_vfscanf,
                    (FILE*, const char*, va_list), (f, fmt, ap), f, EOF)
SMASH_STDIO_VARARGS(int, __isoc99_scanf, (const char* fmt, ...), fmt, __isoc99_vfscanf,
                    (FILE*, const char*, va_list), (stdin, fmt, ap), stdin, EOF)
SMASH_STDIO_VARARGS(int, __isoc23_fscanf, (FILE* f, const char* fmt, ...), fmt, __isoc23_vfscanf,
                    (FILE*, const char*, va_list), (f, fmt, ap), f, EOF)
SMASH_STDIO_VARARGS(int, __isoc23_scanf, (const char* fmt, ...), fmt, __isoc23_vfscanf,
                    (FILE*, const char*, va_list), (stdin, fmt, ap), stdin, EOF)

// Writers.
SMASH_STDIO_WRAP(int, fputc, (int c, FILE* f), (c, f), f, true, true, EOF)
SMASH_STDIO_WRAP(int, putc, (int c, FILE* f), (c, f), f, true, true, EOF)
SMASH_STDIO_WRAP(int, _IO_putc, (int c, FILE* f), (c, f), f, true, true, EOF)
SMASH_STDIO_WRAP(int, putchar, (int c), (c), stdout, true, true, EOF)
SMASH_STDIO_WRAP(int, fputc_unlocked, (int c, FILE* f), (c, f), f, false, true, EOF)
SMASH_STDIO_WRAP(int, putc_unlocked, (int c, FILE* f), (c, f), f, false, true, EOF)
SMASH_STDIO_WRAP(int, putchar_unlocked, (int c), (c), stdout, false, true, EOF)
SMASH_STDIO_WRAP(int, __overflow, (FILE* f, int c), (f, c), f, false, true, EOF)
SMASH_STDIO_WRAP(int, putw, (int w, FILE* f), (w, f), f, true, true, EOF)
SMASH_STDIO_WRAP(int, vfprintf, (FILE* f, const char* fmt, va_list ap), (f, fmt, ap), f, true, true, -1)
SMASH_STDIO_WRAP(int, __vfprintf_chk, (FILE* f, int fl, const char* fmt, va_list ap), (f, fl, fmt, ap), f, true,
                 true, -1)
SMASH_STDIO_VWRAP(int, vprintf, (const char* fmt, va_list ap), vfprintf, (FILE*, const char*, va_list),
                  (stdout, fmt, ap), stdout, -1)
SMASH_STDIO_VWRAP(int, __vprintf_chk, (int fl, const char* fmt, va_list ap), __vfprintf_chk,
                  (FILE*, int, const char*, va_list), (stdout, fl, fmt, ap), stdout, -1)
SMASH_STDIO_VARARGS(int, fprintf, (FILE* f, const char* fmt, ...), fmt, vfprintf, (FILE*, const char*, va_list),
                    (f, fmt, ap), f, -1)
SMASH_STDIO_VARARGS(int, printf, (const char* fmt, ...), fmt, vfprintf, (FILE*, const char*, va_list),
                    (stdout, fmt, ap), stdout, -1)
SMASH_STDIO_VARARGS(int, __fprintf_chk, (FILE* f, int fl, const char* fmt, ...), fmt, __vfprintf_chk,
                    (FILE*, int, const char*, va_list), (f, fl, fmt, ap), f, -1)
SMASH_STDIO_VARARGS(int, __printf_chk, (int fl, const char* fmt, ...), fmt, __vfprintf_chk,
                    (FILE*, int, const char*, va_list), (stdout, fl, fmt, ap), stdout, -1)
#undef SMASH_STDIO_VARARGS
#undef SMASH_STDIO_VWRAP
#undef SMASH_STDIO_WRAP

// fflush(NULL) flushes every stream: not covered (see above). No buffer is
// allocated for a flush.
SMASH_VISIBLE int smash_stdio_fflush(FILE* f) __asm__("fflush");
SMASH_VISIBLE int smash_stdio_fflush(FILE* f) {
    SMASH_STDIO_CALL(int (*)(FILE*), kSR_fflush, f, true, false, EOF, (f))
}
SMASH_VISIBLE int smash_stdio_fflush_unlocked(FILE* f) __asm__("fflush_unlocked");
SMASH_VISIBLE int smash_stdio_fflush_unlocked(FILE* f) {
    SMASH_STDIO_CALL(int (*)(FILE*), kSR_fflush_unlocked, f, false, false, EOF, (f))
}

// Fortified fread: the caller's buffer as fread's (CallerPin), plus the
// stream's in the fallback.
SMASH_VISIBLE size_t smash_stdio___fread_chk(void* p, size_t sz, size_t size, size_t n, FILE* f)
    __asm__("__fread_chk");
SMASH_VISIBLE size_t smash_stdio___fread_chk(void* p, size_t sz, size_t size, size_t n, FILE* f) {
    CallerPin cpin(f, p, size * n, __builtin_return_address(0));
    SMASH_STDIO_CALL(size_t (*)(void*, size_t, size_t, size_t, FILE*), kSR___fread_chk, f, true, true, 0,
                     (p, sz, size, n, f))
}
SMASH_VISIBLE size_t smash_stdio___fread_unlocked_chk(void* p, size_t sz, size_t size, size_t n, FILE* f)
    __asm__("__fread_unlocked_chk");
SMASH_VISIBLE size_t smash_stdio___fread_unlocked_chk(void* p, size_t sz, size_t size, size_t n, FILE* f) {
    CallerPin cpin(f, p, size * n, __builtin_return_address(0));
    SMASH_STDIO_CALL(size_t (*)(void*, size_t, size_t, size_t, FILE*), kSR___fread_unlocked_chk, f, false, true,
                     0, (p, sz, size, n, f))
}

// fclose / freopen free the buffer they flush from: in the fallback, a
// stream with pending output is flushed first, under a pin, so the pin is
// released before the buffer is freed (the close's own flush then has
// nothing left to write). Returns false if that flush failed.
namespace {
bool fallbackPreFlush(FILE* f, const void* ra) {
    if (__builtin_expect(!smash::stdioFallback(), 1) || !f) return true;
    if ((f->_flags & kIoNoWrites) || !(f->_flags & kIoCurrentlyPutting)) return true;
    const auto real = SMASH_STDIO_REAL(int (*)(FILE*), kSR_fflush);
    if (!real) return true;
    StreamPin pin(f, ra, true, false);
    return real(f) == 0;
}
}  // namespace

SMASH_VISIBLE size_t fread(void* ptr, size_t size, size_t nmemb, FILE* stream) {
    using fn_t = size_t(*)(void*, size_t, size_t, FILE*);
    SMASH_LAZY_RESOLVE(fn_t, fread);
    if (!real_fread) return 0;
    CallerPin pin(stream, ptr, size * nmemb, __builtin_return_address(0));
    if (__builtin_expect(!smash::stdioFallback(), 1)) return real_fread(ptr, size, nmemb, stream);
    StreamPin spin(stream, __builtin_return_address(0), true, true);
    return real_fread(ptr, size, nmemb, stream);
}

SMASH_VISIBLE size_t fread_unlocked(void* ptr, size_t size, size_t nmemb, FILE* stream) {
    using fn_t = size_t(*)(void*, size_t, size_t, FILE*);
    SMASH_LAZY_RESOLVE(fn_t, fread_unlocked);
    if (!real_fread_unlocked) return 0;
    CallerPin pin(stream, ptr, size * nmemb, __builtin_return_address(0));
    if (__builtin_expect(!smash::stdioFallback(), 1)) return real_fread_unlocked(ptr, size, nmemb, stream);
    StreamPin spin(stream, __builtin_return_address(0), false, true);
    return real_fread_unlocked(ptr, size, nmemb, stream);
}

SMASH_VISIBLE size_t fwrite(const void* ptr, size_t size, size_t nmemb, FILE* stream) {
    using fn_t = size_t(*)(const void*, size_t, size_t, FILE*);
    SMASH_LAZY_RESOLVE(fn_t, fwrite);
    if (!real_fwrite) return 0;
    CallerPin pin(stream, ptr, size * nmemb, __builtin_return_address(0));
    if (__builtin_expect(!smash::stdioFallback(), 1)) return real_fwrite(ptr, size, nmemb, stream);
    StreamPin spin(stream, __builtin_return_address(0), true, true);
    return real_fwrite(ptr, size, nmemb, stream);
}

SMASH_VISIBLE size_t fwrite_unlocked(const void* ptr, size_t size, size_t nmemb, FILE* stream) {
    using fn_t = size_t(*)(const void*, size_t, size_t, FILE*);
    SMASH_LAZY_RESOLVE(fn_t, fwrite_unlocked);
    if (!real_fwrite_unlocked) return 0;
    CallerPin pin(stream, ptr, size * nmemb, __builtin_return_address(0));
    if (__builtin_expect(!smash::stdioFallback(), 1)) return real_fwrite_unlocked(ptr, size, nmemb, stream);
    StreamPin spin(stream, __builtin_return_address(0), false, true);
    return real_fwrite_unlocked(ptr, size, nmemb, stream);
}

SMASH_VISIBLE int fputs(const char* s, FILE* stream) {
    using fn_t = int(*)(const char*, FILE*);
    SMASH_LAZY_RESOLVE(fn_t, fputs);
    if (!real_fputs) return EOF;
    CallerPin pin(stream, s, smashStrlen(s), __builtin_return_address(0));
    if (__builtin_expect(!smash::stdioFallback(), 1)) return real_fputs(s, stream);
    StreamPin spin(stream, __builtin_return_address(0), true, true);
    return real_fputs(s, stream);
}

SMASH_VISIBLE int fputs_unlocked(const char* s, FILE* stream) {
    using fn_t = int(*)(const char*, FILE*);
    SMASH_LAZY_RESOLVE(fn_t, fputs_unlocked);
    if (!real_fputs_unlocked) return EOF;
    CallerPin pin(stream, s, smashStrlen(s), __builtin_return_address(0));
    if (__builtin_expect(!smash::stdioFallback(), 1)) return real_fputs_unlocked(s, stream);
    StreamPin spin(stream, __builtin_return_address(0), false, true);
    return real_fputs_unlocked(s, stream);
}

SMASH_VISIBLE int puts(const char* s) {
    using fn_t = int(*)(const char*);
    SMASH_LAZY_RESOLVE(fn_t, puts);
    if (!real_puts) return EOF;
    CallerPin pin(stdout, s, smashStrlen(s), __builtin_return_address(0));
    if (__builtin_expect(!smash::stdioFallback(), 1)) return real_puts(s);
    StreamPin spin(stdout, __builtin_return_address(0), true, true);
    return real_puts(s);
}

SMASH_VISIBLE int setvbuf(FILE* stream, char* buf, int mode, size_t size) {
    using fn_t = int(*)(FILE*, char*, int, size_t);
    SMASH_LAZY_RESOLVE(fn_t, setvbuf);
    if (!real_setvbuf) { errno = ENOSYS; return -1; }
    // Pin the new buffer before the stream can use it; drop the old one
    // once the stream has switched.
    const int slot = (mode != _IONBF) ? BufPins::pin(stream, buf, size, __builtin_return_address(0)) : -1;
    const int ret = real_setvbuf(stream, buf, mode, size);
    if (ret != 0) {
        BufPins::release(slot);
        return ret;
    }
    BufPins::release(BufPins::detach(stream));
    if (slot >= 0) BufPins::attach(stream, slot);
    return ret;
}

SMASH_VISIBLE void setbuffer(FILE* stream, char* buf, size_t size) {
    using fn_t = void(*)(FILE*, char*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, setbuffer);
    if (!real_setbuffer) return;
    const int slot = BufPins::pin(stream, buf, size, __builtin_return_address(0));
    real_setbuffer(stream, buf, size);
    BufPins::release(BufPins::detach(stream));
    if (slot >= 0) BufPins::attach(stream, slot);
}

SMASH_VISIBLE void setbuf(FILE* stream, char* buf) {
    // glibc: setbuffer(stream, buf, BUFSIZ), through an internal call.
    setbuffer(stream, buf, BUFSIZ);
}

SMASH_VISIBLE int fclose(FILE* stream) {
    using fn_t = int(*)(FILE*);
    SMASH_LAZY_RESOLVE(fn_t, fclose);
    if (!real_fclose) { errno = ENOSYS; return EOF; }
    // fclose flushes from the buffer: release the pin only after it returns.
    // Detach first, so a stream that reuses this FILE* address cannot have
    // its own pin dropped here.
    const int slot = BufPins::detach(stream);
    const bool flushed = fallbackPreFlush(stream, __builtin_return_address(0));
    const int ret = real_fclose(stream);
    BufPins::release(slot);
    return flushed ? ret : EOF;
}

SMASH_VISIBLE int fcloseall(void) {
    using fn_t = int(*)(void);
    SMASH_LAZY_RESOLVE(fn_t, fcloseall);
    if (!real_fcloseall) return EOF;
    int slots[BufPins::kMax];
    const int n = BufPins::detachAll(slots);
    const int ret = real_fcloseall();
    for (int i = 0; i < n; ++i) BufPins::release(slots[i]);
    return ret;
}

// NOTE: ioctl is NOT interposed. The variadic signature makes it impossible
// to know whether the third argument is a pointer or integer, and guessing
// wrong corrupts warmPages/pinPages calls. Most ioctls use stack buffers
// or non-heap memory anyway.

// epoll_wait/epoll_pwait - libevent allocates event buffers via malloc,
// so they ARE Smash-managed and need warming before kernel access.
// NOTE: Some apps (libevent) may mmap their own buffers, so we warm
// unconditionally if events is non-null to avoid EFAULT from kernel.
SMASH_VISIBLE int epoll_wait(int epfd, struct epoll_event* events, int maxevents, int timeout) {
    SG_GUARD(SGNR_epoll_wait, epfd, events, maxevents, timeout);
    using fn_t = int(*)(int, struct epoll_event*, int, int);
    SMASH_LAZY_RESOLVE(fn_t, epoll_wait);
    if (!real_epoll_wait) {
#ifdef SYS_epoll_wait
        return syscall(SYS_epoll_wait, epfd, events, maxevents, timeout);
#else
        // arm64 / riscv have no SYS_epoll_wait; route via epoll_pwait
        // with NULL sigmask. _NSIG/8 = 8 (kernel sigset_t size).
        return syscall(SYS_epoll_pwait, epfd, events, maxevents, timeout, nullptr, 8);
#endif
    }
    auto* vm = smash::g_smash_vm_region;
    size_t size = static_cast<size_t>(maxevents) * sizeof(struct epoll_event);
    bool in_heap = bufferInHeap(events, size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_epoll_wait(epfd, events, maxevents, timeout); },
        [&] { if (in_heap) smash::vm::walkPagesForFault(events, size, vm); });
    return ret;
}

SMASH_VISIBLE int epoll_pwait(int epfd, struct epoll_event* events, int maxevents, int timeout, const sigset_t* sigmask) {
    SG_GUARD(SGNR_epoll_pwait, epfd, events, maxevents, timeout, sigmask, 8);
    using fn_t = int(*)(int, struct epoll_event*, int, int, const sigset_t*);
    SMASH_LAZY_RESOLVE(fn_t, epoll_pwait);
    if (!real_epoll_pwait) return syscall(SYS_epoll_pwait, epfd, events, maxevents, timeout, sigmask);
    auto* vm = smash::g_smash_vm_region;
    size_t size = static_cast<size_t>(maxevents) * sizeof(struct epoll_event);
    bool in_heap = bufferInHeap(events, size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_epoll_pwait(epfd, events, maxevents, timeout, sigmask); },
        [&] { if (in_heap) smash::vm::walkPagesForFault(events, size, vm); });
    return ret;
}

// Versioned symbol aliases for epoll_wait/epoll_pwait
// libevent requests epoll_wait@GLIBC_2.3.2, glibc uses 2.2.5 internally
// We export both versions pointing to the same implementation


// ── fstat versioned aliases (GLIBC_2.33) ────────────────────────────────────
// glibc 2.34 re-versioned fstat/fstat64 from GLIBC_2.2.5 to GLIBC_2.33 to
// carry y2038-safe struct stat. C++ binaries on Ubuntu 22.04+ reference
// fstat@GLIBC_2.33 specifically; without these aliases the dynamic linker
// won't match our LD_PRELOAD'd fstat (which lives at GLIBC_2.2.5) and
// goes to glibc directly.
// statx was introduced in glibc 2.28 — binaries reference statx@GLIBC_2.28.
// getdents64 userspace function added in glibc 2.30 — binaries built
// against glibc 2.30+ reference getdents64@GLIBC_2.30.
// preadv / pwritev introduced in glibc 2.10.
// preadv2 / pwritev2 introduced in glibc 2.26.

// ── Path-argument syscalls ──────────────────────────────────────────────────
//
// A path that lives on a compressed page makes the kernel's
// strncpy_from_user fail with EFAULT; no signal is raised, so the fault
// handler never gets a chance. Warm the string first (syscall_compat.h
// warmString). These are thin wrappers over the raw syscalls (the *at forms,
// which exist on every arch), so they never need dlsym — they can be reached
// before the lazy resolver is usable. open/openat keep glibc's function (a
// pthread cancellation point), resolved via dlsym.
#define SMASH_WARM(path) smash::vm::warmString((path), smash::g_smash_vm_region)

SMASH_VISIBLE int open(const char* path, int flags, ...) {
    SG_GUARD(SGNR_open, path, flags);
    mode_t mode = 0;
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap);
    }
    SMASH_WARM(path);
    using fn_t = int(*)(const char*, int, ...);
    SMASH_LAZY_RESOLVE(fn_t, open);
    if (!real_open) return static_cast<int>(syscall(SYS_openat, AT_FDCWD, path, flags, mode));
    return real_open(path, flags, mode);
}
SMASH_VISIBLE int open64(const char* path, int flags, ...) {
    SG_GUARD(SGNR_open, path, flags);
    mode_t mode = 0;
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap);
    }
    SMASH_WARM(path);
    using fn_t = int(*)(const char*, int, ...);
    SMASH_LAZY_RESOLVE(fn_t, open64);
    if (!real_open64) return static_cast<int>(syscall(SYS_openat, AT_FDCWD, path, flags | O_LARGEFILE, mode));
    return real_open64(path, flags, mode);
}
SMASH_VISIBLE int openat(int dirfd, const char* path, int flags, ...) {
    SG_GUARD(SGNR_openat, dirfd, path, flags);
    mode_t mode = 0;
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap);
    }
    SMASH_WARM(path);
    using fn_t = int(*)(int, const char*, int, ...);
    SMASH_LAZY_RESOLVE(fn_t, openat);
    if (!real_openat) return static_cast<int>(syscall(SYS_openat, dirfd, path, flags, mode));
    return real_openat(dirfd, path, flags, mode);
}
SMASH_VISIBLE int openat64(int dirfd, const char* path, int flags, ...) {
    SG_GUARD(SGNR_openat, dirfd, path, flags);
    mode_t mode = 0;
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap);
    }
    SMASH_WARM(path);
    using fn_t = int(*)(int, const char*, int, ...);
    SMASH_LAZY_RESOLVE(fn_t, openat64);
    if (!real_openat64) return static_cast<int>(syscall(SYS_openat, dirfd, path, flags | O_LARGEFILE, mode));
    return real_openat64(dirfd, path, flags, mode);
}
SMASH_VISIBLE int creat(const char* path, mode_t mode) {
    SG_GUARD(SGNR_creat, path, mode);
    SMASH_WARM(path);
    return static_cast<int>(syscall(SYS_openat, AT_FDCWD, path, O_CREAT | O_WRONLY | O_TRUNC, mode));
}
// arm64 has no renameat syscall, only renameat2.
#ifdef SYS_renameat
#define SMASH_SYS_RENAMEAT(f1, a, f2, b) syscall(SYS_renameat, f1, a, f2, b)
#else
#define SMASH_SYS_RENAMEAT(f1, a, f2, b) syscall(SYS_renameat2, f1, a, f2, b, 0)
#endif
SMASH_VISIBLE int rename(const char* from, const char* to) {
    SG_GUARD(SGNR_rename, from, to);
    SMASH_WARM(from); SMASH_WARM(to);
    return static_cast<int>(SMASH_SYS_RENAMEAT(AT_FDCWD, from, AT_FDCWD, to));
}
SMASH_VISIBLE int renameat(int fd1, const char* from, int fd2, const char* to) {
    SG_GUARD(SGNR_renameat, fd1, from, fd2, to);
    SMASH_WARM(from); SMASH_WARM(to);
    return static_cast<int>(SMASH_SYS_RENAMEAT(fd1, from, fd2, to));
}
#ifdef SYS_renameat2
SMASH_VISIBLE int renameat2(int fd1, const char* from, int fd2, const char* to, unsigned int flags) {
    SG_GUARD(SGNR_renameat2, fd1, from, fd2, to, flags);
    SMASH_WARM(from); SMASH_WARM(to);
    return static_cast<int>(syscall(SYS_renameat2, fd1, from, fd2, to, flags));
}
#endif
SMASH_VISIBLE int unlink(const char* path) {
    SG_GUARD(SGNR_unlink, path);
    SMASH_WARM(path);
    return static_cast<int>(syscall(SYS_unlinkat, AT_FDCWD, path, 0));
}
SMASH_VISIBLE int unlinkat(int dirfd, const char* path, int flags) {
    SG_GUARD(SGNR_unlinkat, dirfd, path, flags);
    SMASH_WARM(path);
    return static_cast<int>(syscall(SYS_unlinkat, dirfd, path, flags));
}
SMASH_VISIBLE int rmdir(const char* path) {
    SG_GUARD(SGNR_rmdir, path);
    SMASH_WARM(path);
    return static_cast<int>(syscall(SYS_unlinkat, AT_FDCWD, path, AT_REMOVEDIR));
}
SMASH_VISIBLE int mkdir(const char* path, mode_t mode) {
    SG_GUARD(SGNR_mkdir, path, mode);
    SMASH_WARM(path);
    return static_cast<int>(syscall(SYS_mkdirat, AT_FDCWD, path, mode));
}
SMASH_VISIBLE int mkdirat(int dirfd, const char* path, mode_t mode) {
    SG_GUARD(SGNR_mkdirat, dirfd, path, mode);
    SMASH_WARM(path);
    return static_cast<int>(syscall(SYS_mkdirat, dirfd, path, mode));
}
SMASH_VISIBLE int access(const char* path, int mode) {
    SG_GUARD(SGNR_access, path, mode);
    SMASH_WARM(path);
    return static_cast<int>(syscall(SYS_faccessat, AT_FDCWD, path, mode));
}
SMASH_VISIBLE int chdir(const char* path) {
    SG_GUARD(SGNR_chdir, path);
    SMASH_WARM(path);
    return static_cast<int>(syscall(SYS_chdir, path));
}
SMASH_VISIBLE int truncate(const char* path, off_t len) {
    SG_GUARD(SGNR_truncate, path, len);
    SMASH_WARM(path);
    return static_cast<int>(syscall(SYS_truncate, path, len));
}
SMASH_VISIBLE int link(const char* from, const char* to) {
    SG_GUARD(SGNR_link, from, to);
    SMASH_WARM(from); SMASH_WARM(to);
    return static_cast<int>(syscall(SYS_linkat, AT_FDCWD, from, AT_FDCWD, to, 0));
}
SMASH_VISIBLE int symlink(const char* target, const char* path) {
    SG_GUARD(SGNR_symlink, target, path);
    SMASH_WARM(target); SMASH_WARM(path);
    return static_cast<int>(syscall(SYS_symlinkat, target, AT_FDCWD, path));
}
SMASH_VISIBLE int chmod(const char* path, mode_t mode) {
    SG_GUARD(SGNR_chmod, path, mode);
    SMASH_WARM(path);
    return static_cast<int>(syscall(SYS_fchmodat, AT_FDCWD, path, mode));
}
// fopen opens through glibc's internal __open, which no wrapper sees: warm
// the path here (Valkey's DEBUG RELOAD fopen()s its heap-held RDB path).
SMASH_VISIBLE FILE* fopen(const char* path, const char* mode) {
    SG_GUARD(-1L, path, mode);
    SMASH_WARM(path);
    using fn_t = FILE*(*)(const char*, const char*);
    SMASH_LAZY_RESOLVE(fn_t, fopen);
    if (!real_fopen) { errno = ENOSYS; return nullptr; }
    return real_fopen(path, mode);
}
SMASH_VISIBLE FILE* fopen64(const char* path, const char* mode) {
    SG_GUARD(-1L, path, mode);
    SMASH_WARM(path);
    using fn_t = FILE*(*)(const char*, const char*);
    SMASH_LAZY_RESOLVE(fn_t, fopen64);
    if (!real_fopen64) { errno = ENOSYS; return nullptr; }
    return real_fopen64(path, mode);
}
SMASH_VISIBLE FILE* freopen(const char* path, const char* mode, FILE* f) {
    SG_GUARD(-1L, path, mode, f);
    SMASH_WARM(path);
    using fn_t = FILE*(*)(const char*, const char*, FILE*);
    SMASH_LAZY_RESOLVE(fn_t, freopen);
    if (!real_freopen) { errno = ENOSYS; return nullptr; }
    // freopen closes the old file (flushing from the buffer) and forgets an
    // application setvbuf buffer: release its pin afterwards (see BufPins).
    const int slot = BufPins::detach(f);
    (void)fallbackPreFlush(f, __builtin_return_address(0));  // freopen ignores flush errors too
    FILE* ret = real_freopen(path, mode, f);
    BufPins::release(slot);
    return ret;
}
SMASH_VISIBLE FILE* freopen64(const char* path, const char* mode, FILE* f) {
    SG_GUARD(-1L, path, mode, f);
    SMASH_WARM(path);
    using fn_t = FILE*(*)(const char*, const char*, FILE*);
    SMASH_LAZY_RESOLVE(fn_t, freopen64);
    if (!real_freopen64) { errno = ENOSYS; return nullptr; }
    const int slot = BufPins::detach(f);
    (void)fallbackPreFlush(f, __builtin_return_address(0));  // freopen ignores flush errors too
    FILE* ret = real_freopen64(path, mode, f);
    BufPins::release(slot);
    return ret;
}
#undef SMASH_WARM

// ── External-mapping interposers (mmap / munmap / madvise / mprotect / mremap)
//
// Application-direct mmap calls (bundled jemalloc / mimalloc arenas, CPython
// obmalloc arenas, FFmpeg frame pools) bypass smash's malloc and so escape
// compression. With SMASH_TRACK_EXTERNAL=1, private anonymous RW mappings are
// registered with VmRegion's external-page hash so the compressor's tick sees
// them (policy: ext::eligibleMapping in external_track.h), and every later
// call that changes such memory first settles smash's state for it
// (ext::detachRange → CompressorThread::detachExternalRange).
//
// smash's own mmap/madvise/mprotect go through raw syscalls (platform_mem.h),
// so none of these wrappers ever sees smash-internal memory.

// Direct-syscall stand-ins for the libc functions, used while dlsym can't be
// called (the glibc functions are thin wrappers over these syscalls).
static void* rawMmapSyscall(void* addr, size_t len, int prot, int flags, int fd, off_t off) {
    return reinterpret_cast<void*>(syscall(SYS_mmap, addr, len, prot, flags, fd, off));
}
static void* rawMmap64Syscall(void* addr, size_t len, int prot, int flags, int fd, off64_t off) {
    return reinterpret_cast<void*>(syscall(SYS_mmap, addr, len, prot, flags, fd, off));
}
static int rawMunmapSyscall(void* addr, size_t len) {
    return static_cast<int>(syscall(SYS_munmap, addr, len));
}
static void* rawMremapSyscall(void* old_addr, size_t old_size, size_t new_size, int flags, ...) {
    void* new_addr = nullptr;
    if (flags & MREMAP_FIXED) {
        va_list ap;
        va_start(ap, flags);
        new_addr = va_arg(ap, void*);
        va_end(ap);
    }
    return reinterpret_cast<void*>(syscall(SYS_mremap, old_addr, old_size, new_size, flags, new_addr));
}

SMASH_VISIBLE void* mmap(void* addr, size_t len, int prot, int flags, int fd, off_t offset) {
    using fn_t = void*(*)(void*, size_t, int, int, int, off_t);
    SMASH_LAZY_RESOLVE(fn_t, mmap);
    // Unresolved (dlsym is skipped while the heap is being constructed or
    // another resolution is in flight): issue the syscall rather than fail
    // without one. Returning MAP_FAILED here silently disabled
    // SMASH_PRESSURE_LOG, whose table is mapped during heap construction.
    const fn_t mmap_fn = real_mmap ? real_mmap : &rawMmapSyscall;
    auto* vm = smash::g_smash_vm_region;
    // MAP_FIXED replaces whatever was mapped there: settle tracked pages
    // first. Restore (not discard): if the mmap fails, the old mapping may
    // survive and must still hold its data.
    if (vm && (flags & MAP_FIXED) && addr && len)
        smash::ext::detachRange(vm, addr, len, smash::ext::kRestore);
    void* ret = mmap_fn(addr, len, prot, flags, fd, offset);
    if (ret == MAP_FAILED || len == 0) return ret;
    if (vm && smash::ext::eligibleMapping(prot, flags) && smash::ext::trackCaller(__builtin_return_address(0)))
        smash::ext::registerRange(vm, ret, len);
    return ret;
}

// mmap64 is the LFS (Large File Support) version used internally by glibc
SMASH_VISIBLE void* mmap64(void* addr, size_t len, int prot, int flags, int fd, off64_t offset) {
    using fn_t = void*(*)(void*, size_t, int, int, int, off64_t);
    SMASH_LAZY_RESOLVE(fn_t, mmap64);
    const fn_t mmap64_fn = real_mmap64 ? real_mmap64 : &rawMmap64Syscall;
    auto* vm = smash::g_smash_vm_region;
    if (vm && (flags & MAP_FIXED) && addr && len)
        smash::ext::detachRange(vm, addr, len, smash::ext::kRestore);
    void* ret = mmap64_fn(addr, len, prot, flags, fd, offset);
    if (ret == MAP_FAILED || len == 0) return ret;
    if (vm && smash::ext::eligibleMapping(prot, flags) && smash::ext::trackCaller(__builtin_return_address(0)))
        smash::ext::registerRange(vm, ret, len);
    return ret;
}

SMASH_VISIBLE int munmap(void* addr, size_t len) {
    using fn_t = int(*)(void*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, munmap);
    const fn_t munmap_fn = real_munmap ? real_munmap : &rawMunmapSyscall;
    auto* vm = smash::g_smash_vm_region;
    // Untrack + free blobs under the per-page lock BEFORE the real munmap, so
    // a compressor worker mid-snapshot can't read an unmapped page
    // (model/SmashExternalRace.{lean,tla}); no syscall runs under the lock.
    if (vm && addr && len) smash::ext::detachRange(vm, addr, len, smash::ext::kUnmap);
    return munmap_fn(addr, len);
}

// sbrk / __sbrk: bundled allocators that grow the program break themselves
// (gperftools tcmalloc's SbrkSysAllocator calls __sbrk) get private anonymous
// RW heap. glibc malloc's own break growth is an internal call and never
// reaches these wrappers.
namespace {
using sbrk_fn = void* (*)(intptr_t);
void* trackedSbrk(sbrk_fn real, intptr_t inc) {
    auto* vm = smash::g_smash_vm_region;
    if (vm && inc < 0) {
        // Shrink: [brk+inc, brk) goes away. Drop smash's state first (same
        // ordering as munmap, so no worker is mid-snapshot on it).
        char* cur = static_cast<char*>(real(0));
        if (cur != reinterpret_cast<char*>(-1))
            smash::ext::detachRange(vm, cur + inc, static_cast<size_t>(-inc), smash::ext::kUnmap);
    }
    void* old = real(inc);
    if (vm && inc > 0 && old != reinterpret_cast<void*>(-1))
        smash::ext::registerRange(vm, old, static_cast<size_t>(inc));
    return old;
}
}  // namespace

SMASH_VISIBLE void* sbrk(intptr_t inc) {
    using fn_t = void*(*)(intptr_t);
    SMASH_LAZY_RESOLVE(fn_t, sbrk);
    if (!real_sbrk) { errno = ENOMEM; return reinterpret_cast<void*>(-1); }
    return trackedSbrk(real_sbrk, inc);
}

SMASH_VISIBLE void* __sbrk(intptr_t inc) {
    using fn_t = void*(*)(intptr_t);
    SMASH_LAZY_RESOLVE(fn_t, __sbrk);
    if (!real___sbrk) { errno = ENOMEM; return reinterpret_cast<void*>(-1); }
    return trackedSbrk(real___sbrk, inc);
}

// pthread_sigmask / sigprocmask: never let a thread block SIGSEGV / SIGBUS.
// smash decompresses on the fault; a synchronous fault on a thread that has
// them blocked is not delivered — the kernel resets the action to SIG_DFL and
// kills the process. jemalloc's background purge thread is created with
// every signal blocked (background_thread_create_signals_masked) and then
// walks extent metadata smash may have compressed: under
// SMASH_TRACK_EXTERNAL=1 bundled-jemalloc Valkey died this way within
// seconds. Blocking a synchronous fault signal has no useful effect anyway
// (it can't be postponed), so the only observable change is that an
// asynchronous kill(SIGSEGV/SIGBUS) is no longer held pending.
namespace {
inline const sigset_t* keepFaultSignals(int how, const sigset_t* set, sigset_t* copy) {
    if (!set || how == SIG_UNBLOCK) return set;
    if (sigismember(set, SIGSEGV) != 1 && sigismember(set, SIGBUS) != 1) return set;
    *copy = *set;
    sigdelset(copy, SIGSEGV);
    sigdelset(copy, SIGBUS);
    return copy;
}

// Fallback before dlsym resolves: raw rt_sigprocmask, also stripping glibc's
// internal SIGCANCEL / SIGSETXID (32, 33) as glibc itself does — blocking
// SIGSETXID would hang setuid() in multithreaded processes.
inline int rawSigmask(int how, const sigset_t* set, sigset_t* old) {
    sigset_t copy;
    if (set && how != SIG_UNBLOCK) {
        copy = *set;
        sigdelset(&copy, 32);
        sigdelset(&copy, 33);
        set = &copy;
    }
    return static_cast<int>(syscall(SYS_rt_sigprocmask, how, set, old, _NSIG / 8));
}
}  // namespace

SMASH_VISIBLE int pthread_sigmask(int how, const sigset_t* set, sigset_t* old) {
    using fn_t = int(*)(int, const sigset_t*, sigset_t*);
    SMASH_LAZY_RESOLVE(fn_t, pthread_sigmask);
    sigset_t copy;
    set = keepFaultSignals(how, set, &copy);
    if (!real_pthread_sigmask) return rawSigmask(how, set, old) == 0 ? 0 : errno;
    return real_pthread_sigmask(how, set, old);
}
SMASH_VISIBLE int pthread_sigmask_232(int how, const sigset_t* set, sigset_t* old) {
    return pthread_sigmask(how, set, old);
}

SMASH_VISIBLE int sigprocmask(int how, const sigset_t* set, sigset_t* old) {
    using fn_t = int(*)(int, const sigset_t*, sigset_t*);
    SMASH_LAZY_RESOLVE(fn_t, sigprocmask);
    sigset_t copy;
    set = keepFaultSignals(how, set, &copy);
    if (!real_sigprocmask) return rawSigmask(how, set, old);
    return real_sigprocmask(how, set, old);
}

// sigaction: the same rule for the mask a handler runs with. The kernel adds
// sa_mask to the thread's mask while the handler runs, so a handler installed
// with SIGSEGV / SIGBUS in sa_mask that touches a compressed page is killed
// exactly like a thread that blocked them: Go installs every handler with a
// full sa_mask (through cgo's _cgo_sigaction -> sigaction), and its SIGURG
// preemption handler reads the M struct, which lives in the Go heap. go-ycsb
// (SQLite through cgo) died of SIGBUS (uffd, exit 135) or SIGSEGV (classic)
// there. Only sa_mask is changed; the kernel still blocks the handled signal
// itself unless SA_NODEFER. signal(), sigset() and bsd_signal() call glibc's
// internal __sigaction with a mask of at most the signal itself, so they need
// no wrapper (measured on glibc 2.34: no call reaches an interposed
// sigaction; signal()/bsd_signal() install {sig}, sigset() {}). glibc exports sigaction as a weak alias of __sigaction, which
// is the fallback while dlsym can't be called.
extern "C" int __sigaction(int, const struct sigaction*, struct sigaction*) __attribute__((weak));
namespace smash::sigwrap {
// SMASH_SIGACTION_MASK=0 keeps the app's sa_mask as given (negative test only).
inline bool sigactionMaskEnabled() {
    static const bool on = [] {
        const char* e = getenv("SMASH_SIGACTION_MASK");
        return !(e && e[0] == '0');
    }();
    return on;
}
inline const struct sigaction* keepFaultSignalsInMask(const struct sigaction* act,
                                                      struct sigaction* copy) {
    if (!act || !sigactionMaskEnabled()) return act;
    if (sigismember(&act->sa_mask, SIGSEGV) != 1 && sigismember(&act->sa_mask, SIGBUS) != 1)
        return act;
    *copy = *act;
    sigdelset(&copy->sa_mask, SIGSEGV);
    sigdelset(&copy->sa_mask, SIGBUS);
    return copy;
}
}  // namespace smash::sigwrap

SMASH_VISIBLE int sigaction(int sig, const struct sigaction* act, struct sigaction* old) {
    using fn_t = int(*)(int, const struct sigaction*, struct sigaction*);
    SMASH_LAZY_RESOLVE(fn_t, sigaction);
    struct sigaction copy;
    act = smash::sigwrap::keepFaultSignalsInMask(act, &copy);
    // Then a SIGSEGV/SIGBUS handler is recorded, not installed, and the app
    // is never told smash's handler is the old one (FaultHandler::appSigaction:
    // an app that chains to the old handler, like HotSpot, and smash's take-back
    // of SIGSEGV chained to each other forever on a fault neither owns).
    if (smash::vm::FaultHandler::appSigaction(sig, act, old)) return 0;
    if (real_sigaction) return real_sigaction(sig, act, old);
    if (__sigaction) return __sigaction(sig, act, old);
    errno = ENOSYS;
    return -1;
}

// sigaltstack: signal handlers (smash's included, SA_ONSTACK) run on the
// alternate stack, so it must never be compressed: untrack it if it is an
// external mapping (restoring any compressed page), and pin it while it is
// registered if it is smash heap memory (an app's malloc'd stack: see
// AltStackPins in smash_heap.h), before the kernel starts using it.
SMASH_VISIBLE int sigaltstack(const stack_t* ss, stack_t* old) {
    auto* vm = smash::g_smash_vm_region;
    if (vm && ss && !(ss->ss_flags & SS_DISABLE) && ss->ss_sp && ss->ss_size)
        smash::ext::detachRange(vm, ss->ss_sp, ss->ss_size, smash::ext::kRestore);
    return smash::sigaltstackPinned(ss, old, smash::vm::rawSigaltstack);
}

// mlock / mlock2 / mlockall: locked memory must stay resident (and may hold
// secrets kept out of swap), so it must not be compressed. Untrack the range,
// restoring any compressed page, before locking it. mlockall untracks every
// external page; with MCL_FUTURE no later mapping is tracked either.
SMASH_VISIBLE int mlock(const void* addr, size_t len) {
    auto* vm = smash::g_smash_vm_region;
    if (vm && addr && len)
        smash::ext::detachRange(vm, const_cast<void*>(addr), len, smash::ext::kRestore);
    return static_cast<int>(syscall(SYS_mlock, addr, len));
}
SMASH_VISIBLE int mlock2(const void* addr, size_t len, unsigned int flags) {
    auto* vm = smash::g_smash_vm_region;
    if (vm && addr && len)
        smash::ext::detachRange(vm, const_cast<void*>(addr), len, smash::ext::kRestore);
#ifdef SYS_mlock2
    return static_cast<int>(syscall(SYS_mlock2, addr, len, flags));
#else
    (void)flags;
    errno = ENOSYS;
    return -1;
#endif
}
SMASH_VISIBLE int mlockall(int flags) {
    if (flags & MCL_FUTURE) smash::ext::g_no_new_tracking.store(true, std::memory_order_relaxed);
    smash::ext::detachAll(smash::g_smash_vm_region);
    return static_cast<int>(syscall(SYS_mlockall, flags));
}

// madvise: allocators purge freed extents with DONTNEED / FREE. Drop smash's
// blob for those pages first, or a later access would decompress stale data
// over memory the allocator believes is zero (jemalloc's calloc fast path).
//
// Pages smash reclaims through its userfaultfd stay registered for MISSING
// faults, where an empty PTE turns a kernel-mode access into EFAULT: after a
// discard the purged pages are mapped to the zero page (refill), and
// MADV_FREE on them becomes MADV_DONTNEED (a lazily freed page the kernel
// reclaims later would become such an empty PTE at an unknowable time;
// DONTNEED is a valid implementation of FREE's contract).
SMASH_VISIBLE int madvise(void* addr, size_t len, int advice) {
    // Direct syscall (glibc's madvise is a bare syscall wrapper): no dlsym
    // resolution window in which the call could fail.
    auto* vm = smash::g_smash_vm_region;
    if (!vm || !addr || !len) return static_cast<int>(syscall(SYS_madvise, addr, len, advice));
    if (smash::ext::discardAdvice(advice)) {
        const size_t tracked = smash::ext::detachRange(vm, addr, len, smash::ext::kPurge);
        int adv = advice;
#ifdef MADV_FREE
        // Not only once the uffd is on: a page lazily freed before the
        // compressor registers its range (with uffd init still to come, or
        // in flight on another thread) is reclaimed by the kernel later,
        // registered, and left MISSING for good (EFAULT on a kernel-mode
        // access). Until smash knows it will never register (g_uffd_off),
        // FREE of a tracked page is DONTNEED.
        if (tracked && advice == MADV_FREE && !smash::vm::g_uffd_off.load(std::memory_order_acquire))
            adv = MADV_DONTNEED;
#endif
        const int rc = static_cast<int>(syscall(SYS_madvise, addr, len, adv));
        if (tracked) smash::ext::refillRange(vm, addr, len);
        return rc;
    }
    if (smash::ext::untrackAdvice(advice))
        smash::ext::detachRange(vm, addr, len, smash::ext::kRestore);
    if (smash::ext::populateAdvice(advice) && vm->externalLivePages()) {
        // Prefaulting a compressed page fails (EFAULT for a uffd-MISSING one,
        // ENOMEM for PROT_NONE): the app asked for the range to be resident,
        // so decompress its tracked pages first (a read faults them in).
        const uintptr_t end = smash::ext::pageUp(addr, len);
        for (uintptr_t p = smash::ext::pageDown(addr); p < end; p += smash::kPageSize)
            if (vm->contains(p)) (void)*reinterpret_cast<volatile const char*>(p);
    }
    return static_cast<int>(syscall(SYS_madvise, addr, len, advice));
}

// mprotect: the app takes over the protection of these pages (guard pages,
// read-only freezing, W^X). Put compressed contents back and untrack them,
// then re-register if the range ends up plain RW again.
SMASH_VISIBLE int mprotect(void* addr, size_t len, int prot) {
    auto* vm = smash::g_smash_vm_region;
    size_t tracked = 0;
    if (vm && addr && len)
        tracked = smash::ext::detachRange(vm, addr, len, smash::ext::kRestore);
    int rc = static_cast<int>(syscall(SYS_mprotect, addr, len, prot));
    // Only re-track a range that was wholly tracked before (so it is known
    // private anonymous memory).
    if (rc == 0 && tracked && prot == (PROT_READ | PROT_WRITE) &&
        tracked == (smash::ext::pageUp(addr, len) - smash::ext::pageDown(addr)) / smash::kPageSize)
        smash::ext::registerRange(vm, addr, len);
    return rc;
}

// mremap can grow / shrink / move a mapping, carrying its (possibly PROT_NONE
// compressed) pages along. Restore + untrack the old range first, re-register
// the result.
SMASH_VISIBLE void* mremap(void* old_addr, size_t old_size, size_t new_size, int flags, ...) {
    using fn_t = void*(*)(void*, size_t, size_t, int, ...);
    SMASH_LAZY_RESOLVE(fn_t, mremap);
    const fn_t mremap_fn = real_mremap ? real_mremap : &rawMremapSyscall;

    void* new_addr = nullptr;
    if (flags & MREMAP_FIXED) {
        va_list ap;
        va_start(ap, flags);
        new_addr = va_arg(ap, void*);
        va_end(ap);
    }

    auto* vm = smash::g_smash_vm_region;
    size_t tracked = 0;
    if (vm && old_addr && old_size)
        tracked = smash::ext::detachRange(vm, old_addr, old_size, smash::ext::kRestore);
    if (vm && (flags & MREMAP_FIXED) && new_addr && new_size)
        smash::ext::detachRange(vm, new_addr, new_size, smash::ext::kRestore);

    void* ret = (flags & MREMAP_FIXED)
        ? mremap_fn(old_addr, old_size, new_size, flags, new_addr)
        : mremap_fn(old_addr, old_size, new_size, flags);
    if (vm && tracked) {
        if (ret != MAP_FAILED) smash::ext::registerRange(vm, ret, new_size);
        else smash::ext::registerRange(vm, old_addr, old_size);  // unchanged
    }
    return ret;
}

// ioctl: an application that uses userfaultfd itself (live migration,
// GC barriers, checkpointing) registers its ranges with UFFDIO_REGISTER.
// A range smash's own uffd already covers would fail that with EBUSY, and a
// range smash compresses the classic way would have its pages dropped under
// the app's MISSING handler. Untrack (restore, unregister) the range first;
// the app owns it from then on. (A REGISTER that comes first makes smash's
// own registration fail with EBUSY: never compressed, see
// registerExternalRun.) Raw syscall: no dlsym, and smash's own ioctls use
// SYS_ioctl directly, so they never come through here.
SMASH_VISIBLE int ioctl(int fd, unsigned long req, ...) {
    va_list ap;
    va_start(ap, req);
    void* arg = va_arg(ap, void*);
    va_end(ap);
    if (req == UFFDIO_REGISTER && arg && fd != smash::vm::uffdFd() &&
        fd != smash::vm::g_uffd_ext_fd.load(std::memory_order_acquire)) {
        auto* vm = smash::g_smash_vm_region;
        const auto* r = static_cast<const uffdio_register*>(arg);
        if (vm && r->range.len)
            smash::ext::detachRange(vm, reinterpret_cast<void*>(r->range.start),
                                    static_cast<size_t>(r->range.len), smash::ext::kRestore);
    }
    smash::sysguard::Guard sg;
    if (smash::g_smash_vm_region && !smash::sysguard::fromSmash(__builtin_return_address(0))) {
        const uint64_t a[8] = {static_cast<uint64_t>(fd), static_cast<uint64_t>(req),
                               static_cast<uint64_t>(reinterpret_cast<uintptr_t>(arg)), 0, 0, 0};
        sg.enter(SYS_ioctl, a);
    }
    return static_cast<int>(syscall(SYS_ioctl, fd, req, arg));
}

// liburing fixed buffers: IORING_REGISTER_BUFFERS pins the pages
// (FOLL_LONGTERM) and the kernel then reads and writes the pinned frames
// directly, with no access through the app's page tables. A pinned page
// smash later reclaims the classic way (PROT_NONE + MADV_DONTNEED) drops
// the app's mapping while the kernel keeps writing the old frame: I/O
// completions vanish. (The uffd path refuses pinned pages: UFFDIO_MOVE
// fails with EBUSY on a maybe-DMA-pinned folio, and the shadow copy is
// discarded.) Registering a range that holds a compressed page fails with
// EFAULT. So untrack (restore, unregister) every registered buffer first.
// liburing makes the io_uring_register syscall itself (no libc wrapper), so
// only these exported entry points can be seen, and only when liburing is a
// shared library. Versioned like liburing's own symbols, so references
// bound to LIBURING_2.x resolve here.
namespace {
void untrackIovecs(const struct iovec* iov, unsigned nr) {
    auto* vm = smash::g_smash_vm_region;
    if (!vm || !iov) return;
    for (unsigned k = 0; k < nr; ++k)
        if (iov[k].iov_base && iov[k].iov_len)
            smash::ext::detachRange(vm, iov[k].iov_base, iov[k].iov_len, smash::ext::kRestore);
}
void* liburingNext(const char* name, const char* ver) { return dlvsym(RTLD_NEXT, name, ver); }
}  // namespace

struct io_uring;
SMASH_VISIBLE int io_uring_register_buffers(struct io_uring* ring, const struct iovec* iov, unsigned nr) {
    using fn_t = int (*)(struct io_uring*, const struct iovec*, unsigned);
    static fn_t real = reinterpret_cast<fn_t>(liburingNext("io_uring_register_buffers", "LIBURING_2.0"));
    if (!real) return -ENOSYS;
    untrackIovecs(iov, nr);
    return real(ring, iov, nr);
}
SMASH_VISIBLE int io_uring_register_buffers_tags(struct io_uring* ring, const struct iovec* iov,
                                                 const __u64* tags, unsigned nr) {
    using fn_t = int (*)(struct io_uring*, const struct iovec*, const __u64*, unsigned);
    static fn_t real = reinterpret_cast<fn_t>(liburingNext("io_uring_register_buffers_tags", "LIBURING_2.1"));
    if (!real) return -ENOSYS;
    untrackIovecs(iov, nr);
    return real(ring, iov, tags, nr);
}
SMASH_VISIBLE int io_uring_register_buffers_update_tag(struct io_uring* ring, unsigned off,
                                                       const struct iovec* iov, const __u64* tags,
                                                       unsigned nr) {
    using fn_t = int (*)(struct io_uring*, unsigned, const struct iovec*, const __u64*, unsigned);
    static fn_t real = reinterpret_cast<fn_t>(liburingNext("io_uring_register_buffers_update_tag", "LIBURING_2.1"));
    if (!real) return -ENOSYS;
    untrackIovecs(iov, nr);
    return real(ring, off, iov, tags, nr);
}


// ── Blocking waits on pthread / semaphore objects ──────────────────────────
// An interrupted futex wait is restarted by the kernel, whose get_user() of
// the futex word fails with EFAULT on a page smash reclaimed or protected
// (there is no user-mode access for the fault handler to catch, and glibc
// aborts on the EFAULT). Each wrapper pins the sync object's pages for the
// duration of the wait (src/wait_pin.h). Lock-type waits try the
// non-blocking variant first, so an uncontended lock pins nothing.
//
// The real functions come from dlvsym(RTLD_NEXT) with an explicit version:
// a plain dlsym(RTLD_NEXT, "pthread_cond_wait") returns the pre-NPTL
// GLIBC_2.2.5 compat function, which treats the cond as a pointer to a
// separately malloc'd one (seen: the waiters blocked on malloc'd futex words
// smash then reclaimed). A thread-local guard turns a (theoretical) re-entry
// from dlvsym into an error instead of recursion.
// pthread_mutex_lock / rwlock rd/wr use glibc's exported __pthread_* aliases
// instead, so the hottest entry points never wait on dlsym.
extern "C" int __pthread_mutex_lock(pthread_mutex_t*);
extern "C" int __pthread_mutex_trylock(pthread_mutex_t*);
extern "C" int __pthread_rwlock_rdlock(pthread_rwlock_t*);
extern "C" int __pthread_rwlock_wrlock(pthread_rwlock_t*);
extern "C" int __pthread_rwlock_tryrdlock(pthread_rwlock_t*);
extern "C" int __pthread_rwlock_trywrlock(pthread_rwlock_t*);

namespace {
thread_local bool t_wait_resolving = false;
#if defined(__aarch64__)
constexpr const char* kWaitBaseVer = "GLIBC_2.17";
constexpr const char* kWaitCondVer = "GLIBC_2.17";
#else
constexpr const char* kWaitBaseVer = "GLIBC_2.2.5";
constexpr const char* kWaitCondVer = "GLIBC_2.3.2";
#endif
constexpr const char* kWaitClockVer = "GLIBC_2.30";
void* waitReal(std::atomic<void*>& slot, const char* name, const char* ver) {
    void* f = slot.load(std::memory_order_acquire);
    if (__builtin_expect(f != nullptr, 1) || t_wait_resolving) return f;
    t_wait_resolving = true;
    f = dlvsym(RTLD_NEXT, name, ver);
    t_wait_resolving = false;
    slot.store(f, std::memory_order_release);
    return f;
}
#define SMASH_WAIT_REAL(fn_t, name, ver) \
    static std::atomic<void*> slot_##name{nullptr}; \
    fn_t real = reinterpret_cast<fn_t>(waitReal(slot_##name, #name, ver)); \
    if (!real) return EAGAIN
using smash::waitpin::Guard;
}  // namespace

SMASH_VISIBLE int pthread_cond_wait(pthread_cond_t* c, pthread_mutex_t* m) {
    using fn_t = int (*)(pthread_cond_t*, pthread_mutex_t*);
    SMASH_WAIT_REAL(fn_t, pthread_cond_wait, kWaitCondVer);
    Guard g(c, sizeof(*c), m, sizeof(*m));
    return real(c, m);
}
SMASH_VISIBLE int pthread_cond_timedwait(pthread_cond_t* c, pthread_mutex_t* m,
                                         const struct timespec* t) {
    using fn_t = int (*)(pthread_cond_t*, pthread_mutex_t*, const struct timespec*);
    SMASH_WAIT_REAL(fn_t, pthread_cond_timedwait, kWaitCondVer);
    Guard g(c, sizeof(*c), m, sizeof(*m));
    return real(c, m, t);
}
SMASH_VISIBLE int pthread_cond_clockwait(pthread_cond_t* c, pthread_mutex_t* m, clockid_t clk,
                                         const struct timespec* t) {
    using fn_t = int (*)(pthread_cond_t*, pthread_mutex_t*, clockid_t, const struct timespec*);
    SMASH_WAIT_REAL(fn_t, pthread_cond_clockwait, kWaitClockVer);
    Guard g(c, sizeof(*c), m, sizeof(*m));
    return real(c, m, clk, t);
}
SMASH_VISIBLE int pthread_mutex_lock(pthread_mutex_t* m) {
    const int rc = __pthread_mutex_trylock(m);
    if (rc != EBUSY) return rc;
    Guard g(m, sizeof(*m));
    return __pthread_mutex_lock(m);
}
SMASH_VISIBLE int pthread_mutex_timedlock(pthread_mutex_t* m, const struct timespec* t) {
    using fn_t = int (*)(pthread_mutex_t*, const struct timespec*);
    SMASH_WAIT_REAL(fn_t, pthread_mutex_timedlock, kWaitBaseVer);
    const int rc = __pthread_mutex_trylock(m);
    if (rc != EBUSY) return rc;
    Guard g(m, sizeof(*m));
    return real(m, t);
}
SMASH_VISIBLE int pthread_mutex_clocklock(pthread_mutex_t* m, clockid_t clk, const struct timespec* t) {
    using fn_t = int (*)(pthread_mutex_t*, clockid_t, const struct timespec*);
    SMASH_WAIT_REAL(fn_t, pthread_mutex_clocklock, kWaitClockVer);
    const int rc = __pthread_mutex_trylock(m);
    if (rc != EBUSY) return rc;
    Guard g(m, sizeof(*m));
    return real(m, clk, t);
}
SMASH_VISIBLE int pthread_rwlock_rdlock(pthread_rwlock_t* l) {
    const int rc = __pthread_rwlock_tryrdlock(l);
    if (rc != EBUSY) return rc;
    Guard g(l, sizeof(*l));
    return __pthread_rwlock_rdlock(l);
}
SMASH_VISIBLE int pthread_rwlock_wrlock(pthread_rwlock_t* l) {
    const int rc = __pthread_rwlock_trywrlock(l);
    if (rc != EBUSY) return rc;
    Guard g(l, sizeof(*l));
    return __pthread_rwlock_wrlock(l);
}
SMASH_VISIBLE int pthread_rwlock_timedrdlock(pthread_rwlock_t* l, const struct timespec* t) {
    using fn_t = int (*)(pthread_rwlock_t*, const struct timespec*);
    SMASH_WAIT_REAL(fn_t, pthread_rwlock_timedrdlock, kWaitBaseVer);
    Guard g(l, sizeof(*l));
    return real(l, t);
}
SMASH_VISIBLE int pthread_rwlock_timedwrlock(pthread_rwlock_t* l, const struct timespec* t) {
    using fn_t = int (*)(pthread_rwlock_t*, const struct timespec*);
    SMASH_WAIT_REAL(fn_t, pthread_rwlock_timedwrlock, kWaitBaseVer);
    Guard g(l, sizeof(*l));
    return real(l, t);
}
SMASH_VISIBLE int pthread_rwlock_clockrdlock(pthread_rwlock_t* l, clockid_t clk, const struct timespec* t) {
    using fn_t = int (*)(pthread_rwlock_t*, clockid_t, const struct timespec*);
    SMASH_WAIT_REAL(fn_t, pthread_rwlock_clockrdlock, kWaitClockVer);
    Guard g(l, sizeof(*l));
    return real(l, clk, t);
}
SMASH_VISIBLE int pthread_rwlock_clockwrlock(pthread_rwlock_t* l, clockid_t clk, const struct timespec* t) {
    using fn_t = int (*)(pthread_rwlock_t*, clockid_t, const struct timespec*);
    SMASH_WAIT_REAL(fn_t, pthread_rwlock_clockwrlock, kWaitClockVer);
    Guard g(l, sizeof(*l));
    return real(l, clk, t);
}
SMASH_VISIBLE int pthread_barrier_wait(pthread_barrier_t* b) {
    using fn_t = int (*)(pthread_barrier_t*);
    SMASH_WAIT_REAL(fn_t, pthread_barrier_wait, kWaitBaseVer);
    Guard g(b, sizeof(*b));
    return real(b);
}
// sem_* report errors through errno.
#undef SMASH_WAIT_REAL
#define SMASH_WAIT_REAL(fn_t, name, ver) \
    static std::atomic<void*> slot_##name{nullptr}; \
    fn_t real = reinterpret_cast<fn_t>(waitReal(slot_##name, #name, ver)); \
    if (!real) { errno = EAGAIN; return -1; }
SMASH_VISIBLE int sem_wait(sem_t* s) {
    using fn_t = int (*)(sem_t*);
    SMASH_WAIT_REAL(fn_t, sem_wait, kWaitBaseVer);
    Guard g(s, sizeof(*s));
    return real(s);
}
SMASH_VISIBLE int sem_timedwait(sem_t* s, const struct timespec* t) {
    using fn_t = int (*)(sem_t*, const struct timespec*);
    SMASH_WAIT_REAL(fn_t, sem_timedwait, kWaitBaseVer);
    Guard g(s, sizeof(*s));
    return real(s, t);
}
SMASH_VISIBLE int sem_clockwait(sem_t* s, clockid_t clk, const struct timespec* t) {
    using fn_t = int (*)(sem_t*, clockid_t, const struct timespec*);
    SMASH_WAIT_REAL(fn_t, sem_clockwait, kWaitClockVer);
    Guard g(s, sizeof(*s));
    return real(s, clk, t);
}
#undef SMASH_WAIT_REAL

// Version aliases (see the .symver block below and smash_version_script.map.in).
SMASH_VISIBLE int pthread_cond_clockwait_234(pthread_cond_t* c, pthread_mutex_t* m, clockid_t k,
                                             const struct timespec* t) {
    return pthread_cond_clockwait(c, m, k, t);
}
SMASH_VISIBLE int pthread_mutex_timedlock_234(pthread_mutex_t* m, const struct timespec* t) {
    return pthread_mutex_timedlock(m, t);
}
SMASH_VISIBLE int pthread_mutex_clocklock_234(pthread_mutex_t* m, clockid_t k, const struct timespec* t) {
    return pthread_mutex_clocklock(m, k, t);
}
SMASH_VISIBLE int pthread_rwlock_rdlock_234(pthread_rwlock_t* l) { return pthread_rwlock_rdlock(l); }
SMASH_VISIBLE int pthread_rwlock_wrlock_234(pthread_rwlock_t* l) { return pthread_rwlock_wrlock(l); }
SMASH_VISIBLE int pthread_rwlock_timedrdlock_234(pthread_rwlock_t* l, const struct timespec* t) {
    return pthread_rwlock_timedrdlock(l, t);
}
SMASH_VISIBLE int pthread_rwlock_timedwrlock_234(pthread_rwlock_t* l, const struct timespec* t) {
    return pthread_rwlock_timedwrlock(l, t);
}
SMASH_VISIBLE int pthread_rwlock_clockrdlock_234(pthread_rwlock_t* l, clockid_t k, const struct timespec* t) {
    return pthread_rwlock_clockrdlock(l, k, t);
}
SMASH_VISIBLE int pthread_rwlock_clockwrlock_234(pthread_rwlock_t* l, clockid_t k, const struct timespec* t) {
    return pthread_rwlock_clockwrlock(l, k, t);
}
SMASH_VISIBLE int pthread_barrier_wait_234(pthread_barrier_t* b) { return pthread_barrier_wait(b); }
SMASH_VISIBLE int sem_wait_234(sem_t* s) { return sem_wait(s); }
SMASH_VISIBLE int sem_timedwait_234(sem_t* s, const struct timespec* t) { return sem_timedwait(s, t); }
SMASH_VISIBLE int sem_clockwait_234(sem_t* s, clockid_t k, const struct timespec* t) {
    return sem_clockwait(s, k, t);
}
// pthread_create@GLIBC_2.34 is exported by alloc8 (linux_threads_glibc234.cpp,
// enabled by ALLOC8_GLIBC_SYMVER_DEFINITIONS in CMakeLists.txt): glibc >= 2.34
// binaries reference that version, and without it application threads
// bypassed the interposer (no xxthread_init/xxthread_cleanup).

// ── syscall(): raw futex waits (#147) ──────────────────────────────────────
// Rust std (Mutex / Condvar / Once / park), libstdc++ and libc++
// std::atomic::wait, abseil and folly call libc's syscall(SYS_futex, ...) or
// syscall(SYS_futex_waitv, ...) directly; the pthread wrappers never see
// those waits. Pin the futex word(s) for the duration of a blocking futex
// op, as the pthread wrappers do.
//
// The wrapper never calls glibc's syscall(): it issues the system call
// itself with the same contract (6 long arguments, -1 + errno for results
// in [-4095, -1]). No dlsym, so it is safe from any context, including
// smash's own syscall() calls inside the fault handler, which now bind here.
#if defined(__x86_64__) || defined(__aarch64__)
namespace {
inline long rawSyscall6(long n, long a, long b, long c, long d, long e, long f) {
#if defined(__x86_64__)
    long ret;
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return ret;
#else
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    register long x5 __asm__("x5") = f;
    __asm__ volatile("svc 0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory");
    return x0;
#endif
}
inline long syscallResult(long r) {
    if (static_cast<unsigned long>(r) > static_cast<unsigned long>(-4096L)) {
        errno = static_cast<int>(-r);
        return -1;
    }
    return r;
}
#ifndef SYS_futex_waitv
#define SYS_futex_waitv 449
#endif
// futex ops that block (so the kernel may restart them) and their words.
// FUTEX_WAIT_REQUEUE_PI also sleeps toward the PI futex at uaddr2.
inline bool futexBlockingOp(int cmd) {
    switch (cmd) {
    case 0:   // FUTEX_WAIT
    case 6:   // FUTEX_LOCK_PI
    case 9:   // FUTEX_WAIT_BITSET
    case 11:  // FUTEX_WAIT_REQUEUE_PI
    case 13:  // FUTEX_LOCK_PI2
        return true;
    default:
        return false;
    }
}
struct FutexWaitv {  // struct futex_waitv (linux/futex.h, 5.16)
    uint64_t val;
    uint64_t uaddr;
    uint32_t flags;
    uint32_t reserved;
};
}  // namespace

SMASH_VISIBLE long syscall(long nr, ...) {
    va_list ap;
    va_start(ap, nr);
    const long a = va_arg(ap, long), b = va_arg(ap, long), c = va_arg(ap, long);
    const long d = va_arg(ap, long), e = va_arg(ap, long), f = va_arg(ap, long);
    va_end(ap);
    if (__builtin_expect(nr == SYS_futex, 0) && smash::g_smash_vm_region) {
        const int cmd = static_cast<int>(b) & 127;  // FUTEX_CMD_MASK
        if (futexBlockingOp(cmd)) {
            smash::waitpin::Guard g(reinterpret_cast<const void*>(a), sizeof(uint32_t),
                                    cmd == 11 ? reinterpret_cast<const void*>(e) : nullptr,
                                    sizeof(uint32_t));
            return syscallResult(rawSyscall6(nr, a, b, c, d, e, f));
        }
    } else if (__builtin_expect(nr == SYS_futex_waitv, 0) && smash::g_smash_vm_region) {
        // Up to 128 waiters (FUTEX_WAITV_MAX), two pages each at most.
        auto* v = reinterpret_cast<const FutexWaitv*>(a);
        const unsigned long nv = static_cast<unsigned long>(b);
        if (v && nv && nv <= 128) {
            smash::waitpin::GuardN<256> g;
            for (unsigned long k = 0; k < nv; ++k)
                g.add(reinterpret_cast<const void*>(static_cast<uintptr_t>(v[k].uaddr)),
                      (v[k].flags & 3) == 3 ? 8 : 4);
            return syscallResult(rawSyscall6(nr, a, b, c, d, e, f));
        }
    }
    // Every other raw syscall: the generic guard (src/sysguard) pins the user
    // memory the description of nr says the kernel will touch.
    // smash's own raw syscalls (the compressor's mprotect / uffd ioctls, the
    // fault handler's restores) bind here too and are never guarded.
    smash::sysguard::Guard sg;
    if (smash::g_smash_vm_region && !smash::sysguard::fromSmash(__builtin_return_address(0))) {
        // Memory-map changes take the libc wrappers' path (above), which
        // settle tracked external pages first: a raw syscall(SYS_mremap) of
        // a mapping with compressed pages moved MISSING PTEs to an address
        // smash did not know, where they read zero (classic: PROT_NONE pages
        // there faulted into an unknown address, SIGSEGV).
        // SMASH_RAW_MAP_DISPATCH=0 turns this off (negative tests only).
        static int dispatch = -1;
        if (__builtin_expect(dispatch < 0, 0) &&
            (nr == SYS_mmap || nr == SYS_munmap || nr == SYS_mremap || nr == SYS_madvise || nr == SYS_mprotect)) {
            const char* v = getenv("SMASH_RAW_MAP_DISPATCH");
            __atomic_store_n(&dispatch, (v && v[0] == '0') ? 0 : 1, __ATOMIC_RELAXED);
        }
        if (dispatch != 0) switch (nr) {
        case SYS_mmap:
            return reinterpret_cast<long>(mmap(reinterpret_cast<void*>(a), static_cast<size_t>(b),
                                               static_cast<int>(c), static_cast<int>(d),
                                               static_cast<int>(e), static_cast<off_t>(f)));
        case SYS_munmap:
            return munmap(reinterpret_cast<void*>(a), static_cast<size_t>(b));
        case SYS_mremap:
            return reinterpret_cast<long>(mremap(reinterpret_cast<void*>(a), static_cast<size_t>(b),
                                                 static_cast<size_t>(c), static_cast<int>(d),
                                                 reinterpret_cast<void*>(e)));
        case SYS_madvise:
            return madvise(reinterpret_cast<void*>(a), static_cast<size_t>(b), static_cast<int>(c));
        case SYS_mprotect:
            return mprotect(reinterpret_cast<void*>(a), static_cast<size_t>(b), static_cast<int>(c));
        default:
            break;
        }
        const uint64_t args[8] = {static_cast<uint64_t>(a), static_cast<uint64_t>(b), static_cast<uint64_t>(c),
                                  static_cast<uint64_t>(d), static_cast<uint64_t>(e), static_cast<uint64_t>(f)};
        sg.enter(nr, args);
    }
    return syscallResult(rawSyscall6(nr, a, b, c, d, e, f));
}
#endif  // x86_64 || aarch64

} // extern "C"

// Version aliases. (epoll_wait / fstat / stat / statx / preadv / ... at their
// newer glibc versions are generated tail-jump aliases: src/sysguard/gen/linux_wrappers.inc.)
__asm__(".symver pthread_sigmask_232,pthread_sigmask@GLIBC_2.32");
// Futex-wait pin wrappers: these gained a GLIBC_2.34 version when libpthread
// merged into libc. (pthread_cond_{wait,timedwait} take their arch-specific
// version from the version script node they are listed in; see CMakeLists.)
__asm__(".symver pthread_cond_clockwait_234,pthread_cond_clockwait@GLIBC_2.34");
__asm__(".symver pthread_mutex_timedlock_234,pthread_mutex_timedlock@GLIBC_2.34");
__asm__(".symver pthread_mutex_clocklock_234,pthread_mutex_clocklock@GLIBC_2.34");
__asm__(".symver pthread_rwlock_rdlock_234,pthread_rwlock_rdlock@GLIBC_2.34");
__asm__(".symver pthread_rwlock_wrlock_234,pthread_rwlock_wrlock@GLIBC_2.34");
__asm__(".symver pthread_rwlock_timedrdlock_234,pthread_rwlock_timedrdlock@GLIBC_2.34");
__asm__(".symver pthread_rwlock_timedwrlock_234,pthread_rwlock_timedwrlock@GLIBC_2.34");
__asm__(".symver pthread_rwlock_clockrdlock_234,pthread_rwlock_clockrdlock@GLIBC_2.34");
__asm__(".symver pthread_rwlock_clockwrlock_234,pthread_rwlock_clockwrlock@GLIBC_2.34");
__asm__(".symver pthread_barrier_wait_234,pthread_barrier_wait@GLIBC_2.34");
__asm__(".symver sem_wait_234,sem_wait@GLIBC_2.34");
__asm__(".symver sem_timedwait_234,sem_timedwait@GLIBC_2.34");
__asm__(".symver sem_clockwait_234,sem_clockwait@GLIBC_2.34");

// ══════════════════════════════════════════════════════════════════════════════
// TBB scalable_allocator interposition
// ══════════════════════════════════════════════════════════════════════════════
//
// Intel TBB (Thread Building Blocks) uses its own memory allocator that bypasses
// malloc and allocates 64MB arenas directly via mmap. By interposing TBB's
// scalable_malloc family, we redirect those allocations through smash's malloc,
// making them eligible for compression.
//
// This is critical for walrus (neuronx-cc backend) which uses TBB and can have
// 15-20GB of TBB-managed memory that would otherwise escape compression.
//
// Note: These symbols are weak to allow linking even when TBB is not present.
// When TBB IS present and linked dynamically, LD_PRELOAD ensures our wrappers
// take precedence.

// TBB interposition call counters (for debugging)
static std::atomic<uint64_t> g_scalable_malloc_count{0};
static std::atomic<uint64_t> g_scalable_malloc_bytes{0};

extern "C" {

// Core allocation functions
SMASH_VISIBLE void* scalable_malloc(size_t size) {
    g_scalable_malloc_count.fetch_add(1, std::memory_order_relaxed);
    g_scalable_malloc_bytes.fetch_add(size, std::memory_order_relaxed);
    return malloc(size);
}

SMASH_VISIBLE void scalable_free(void* ptr) {
    free(ptr);
}

SMASH_VISIBLE void* scalable_realloc(void* ptr, size_t size) {
    return realloc(ptr, size);
}

SMASH_VISIBLE void* scalable_calloc(size_t nobj, size_t size) {
    return calloc(nobj, size);
}

// Aligned allocation functions
SMASH_VISIBLE int scalable_posix_memalign(void** memptr, size_t alignment, size_t size) {
    return posix_memalign(memptr, alignment, size);
}

SMASH_VISIBLE void* scalable_aligned_malloc(size_t size, size_t alignment) {
    void* ptr = nullptr;
    if (posix_memalign(&ptr, alignment, size) != 0) {
        return nullptr;
    }
    return ptr;
}

SMASH_VISIBLE void scalable_aligned_free(void* ptr) {
    free(ptr);
}

SMASH_VISIBLE void* scalable_aligned_realloc(void* ptr, size_t size, size_t alignment) {
    // TBB's aligned_realloc: allocate new, copy, free old
    if (!ptr) {
        return scalable_aligned_malloc(size, alignment);
    }
    if (size == 0) {
        free(ptr);
        return nullptr;
    }
    void* new_ptr = nullptr;
    if (posix_memalign(&new_ptr, alignment, size) != 0) {
        return nullptr;
    }
    // We don't know the old size, so we copy `size` bytes (safe if growing)
    // For shrinking, this may read past end but won't write past new allocation
    size_t old_size = malloc_usable_size(ptr);
    size_t copy_size = (old_size < size) ? old_size : size;
    memcpy(new_ptr, ptr, copy_size);
    free(ptr);
    return new_ptr;
}

// Size query
SMASH_VISIBLE size_t scalable_msize(void* ptr) {
    if (!ptr) return 0;
    return malloc_usable_size(ptr);
}

// TBB memory pool allocation (route to regular malloc)
// These are used by TBB's memory_pool<scalable_allocator>
SMASH_VISIBLE void* pool_malloc(void* /*pool*/, size_t size) {
    return malloc(size);
}

SMASH_VISIBLE void pool_free(void* /*pool*/, void* ptr) {
    free(ptr);
}

SMASH_VISIBLE void* pool_realloc(void* /*pool*/, void* ptr, size_t size) {
    return realloc(ptr, size);
}

SMASH_VISIBLE void* pool_aligned_malloc(void* /*pool*/, size_t size, size_t alignment) {
    return scalable_aligned_malloc(size, alignment);
}

SMASH_VISIBLE void pool_aligned_free(void* /*pool*/, void* ptr) {
    free(ptr);
}

}  // extern "C"

// Report TBB interposition stats at process exit
namespace {
void reportTbbStatsAtExit() {
    uint64_t sc_count = g_scalable_malloc_count.load(std::memory_order_relaxed);
    uint64_t sc_bytes = g_scalable_malloc_bytes.load(std::memory_order_relaxed);
    if (sc_count > 0 && std::getenv("SMASH_STATS")) {
        // Use safe_snprintf + write(2): glibc's fprintf can call malloc
        // for stream lock acquisition, and atexit can fire after the
        // allocator is in a quiescing state where that recurses.
        char buf[160];
        int n = smash::safe_snprintf(buf, sizeof(buf),
            "[smash tbb] scalable_malloc: %lu calls, %.1f MB\n",
            (unsigned long)sc_count, sc_bytes / (1024.0 * 1024.0));
        if (n > 0) (void)!::write(2, buf, (size_t)n);
    }
}

struct TbbStatsRegistrar {
    TbbStatsRegistrar() { std::atexit(reportTbbStatsAtExit); }
} g_tbb_stats_registrar;
}  // namespace

// TBB cache_aligned_{allocate,deallocate} interposition: REMOVED.
// libtbb dispatches its allocate/deallocate through internal function-pointer
// handlers (`cache_aligned_allocate_handler`, `cache_aligned_deallocate_handler`).
// LD_PRELOAD interposes the public symbols only, which catches cross-DSO calls
// (libwalrus -> libtbb) but NOT libtbb-internal calls (which jump directly
// through the handler pointers in libtbb's data segment). The resulting
// allocate/deallocate-via-different-allocator mismatch corrupts the heap with
// "double free or corruption (out)" / "munmap_chunk(): invalid pointer" inside
// neuron-cc's Tensorizer subprocesses. Letting TBB manage its own cache-aligned
// allocations is the only safe option — we lose visibility into a few hundred
// MB of TBB-internal memory but gain correctness.

extern "C" {

// ── execve / execvp ─────────────────────────────────────────────────────────
//
// execve() doesn't return on success, so we can't use the EFAULT-retry
// pattern. Instead we proactively warm every smash-managed page that
// could appear in argv/envp strings, then call the real syscall.
//
// Production trigger: subprocess.run(['/path/to/binary', ...]) from
// Python under full smash, where the path string ended up in a
// smash-managed page that got compressed before subprocess fork+exec.
// Without this wrapper, execve returns EFAULT and Python surfaces it
// as `[Errno 14] Bad address: '<path>'`.

static inline void warm_str(const char* s) {
    auto* vm = smash::g_smash_vm_region;
    if (!vm || !s) return;
    if (!vm->contains(reinterpret_cast<uintptr_t>(s))) return;
    // Walk the string until NUL, touching each page.
    smash::vm::warmPages(s, strlen(s) + 1, vm);
}

static inline void warm_argv(char* const* arr) {
    if (!arr) return;
    auto* vm = smash::g_smash_vm_region;
    if (!vm) return;
    // Touch the array itself (pointers).
    size_t n = 0;
    while (arr[n]) ++n;
    if (n > 0) {
        smash::vm::warmPages(arr, (n + 1) * sizeof(char*), vm);
    }
    for (size_t i = 0; i < n; ++i) warm_str(arr[i]);
}

// The syscall guard pins the path, the argv / envp arrays and every string
// they point to for the call (src/sysguard), so the kernel's copy cannot
// fault however long it takes to get there. warm_* stays as the fallback
// when the guard is off (SMASH_SYSGUARD=0).
static inline void sgEnter(smash::sysguard::Guard& g, long nr, uint64_t a0, uint64_t a1 = 0, uint64_t a2 = 0,
                           uint64_t a3 = 0, uint64_t a4 = 0, uint64_t a5 = 0) {
    const uint64_t a[8] = {a0, a1, a2, a3, a4, a5, 0, 0};
    g.enter(nr, a);
}
#define SG_U(x) static_cast<uint64_t>(reinterpret_cast<uintptr_t>(x))

SMASH_VISIBLE int execve(const char* pathname, char* const argv[], char* const envp[]) {
    using fn_t = int(*)(const char*, char* const[], char* const[]);
    SMASH_LAZY_RESOLVE(fn_t, execve);
    smash::sysguard::Guard sg;
    sgEnter(sg, SYS_execve, SG_U(pathname), SG_U(argv), SG_U(envp));
    warm_str(pathname);
    warm_argv(argv);
    warm_argv(envp);
    if (std::getenv("SMASH_TRACE_EXEC")) {
        const char* msg = "[smash exec] execve called\n";
        (void)!write(2, msg, strlen(msg));
    }
    if (!real_execve) return syscall(SYS_execve, pathname, argv, envp);
    return real_execve(pathname, argv, envp);
}

SMASH_VISIBLE int execv(const char* pathname, char* const argv[]) {
    using fn_t = int(*)(const char*, char* const[]);
    SMASH_LAZY_RESOLVE(fn_t, execv);
    if (std::getenv("SMASH_TRACE_EXEC")) {
        const char* msg = "[smash exec] execv called\n";
        (void)!write(2, msg, strlen(msg));
    }
    extern char** environ;
    smash::sysguard::Guard sg;
    sgEnter(sg, SYS_execve, SG_U(pathname), SG_U(argv), SG_U(environ));
    warm_str(pathname);
    warm_argv(argv);
    if (!real_execv) {
        extern char **environ;
        return syscall(SYS_execve, pathname, argv, environ);
    }
    return real_execv(pathname, argv);
}

SMASH_VISIBLE int execvp(const char* file, char* const argv[]) {
    using fn_t = int(*)(const char*, char* const[]);
    SMASH_LAZY_RESOLVE(fn_t, execvp);
    extern char** environ;
    smash::sysguard::Guard sg;
    sgEnter(sg, SYS_execve, SG_U(file), SG_U(argv), SG_U(environ));
    warm_str(file);
    warm_argv(argv);
    if (!real_execvp) return -1;  // PATH search needs libc
    return real_execvp(file, argv);
}

SMASH_VISIBLE int execvpe(const char* file, char* const argv[], char* const envp[]) {
    using fn_t = int(*)(const char*, char* const[], char* const[]);
    SMASH_LAZY_RESOLVE(fn_t, execvpe);
    smash::sysguard::Guard sg;
    sgEnter(sg, SYS_execve, SG_U(file), SG_U(argv), SG_U(envp));
    warm_str(file);
    warm_argv(argv);
    warm_argv(envp);
    if (!real_execvpe) return -1;
    return real_execvpe(file, argv, envp);
}

// posix_spawn / posix_spawnp — Python's subprocess uses these by default
// since 3.8 when close_fds is True. Same warming pattern as execve.
struct posix_spawn_file_actions_t_opaque;
struct posix_spawnattr_t_opaque;

// posix_spawn is a libc function, not a syscall: glibc clones a child that
// shares the parent's memory (CLONE_VM | CLONE_VFORK) and runs the file
// actions and execve there, while the parent waits. Everything the child's
// kernel calls read is the parent's memory, so the parent's guard covers it:
// the path / argv / envp as for execve, the pid output, and the file
// actions. posix_spawn_file_actions_t is opaque (glibc keeps a malloc'd
// action array holding malloc'd paths): scanned conservatively, two levels.
// The attributes hold no pointers (a sigset and scalars).
static inline void sgSpawn(smash::sysguard::Guard& g, pid_t* pid, const char* path, const void* file_actions,
                           const void* attrp, char* const argv[], char* const envp[]) {
    sgEnter(g, SYS_execve, SG_U(path), SG_U(argv), SG_U(envp));
    g.pinRange(SG_U(pid), sizeof(pid_t));
    // glibc sizes (x86-64 and aarch64): posix_spawn_file_actions_t is
    // {int, int, ptr, int[16]} = 80, posix_spawnattr_t 336. <spawn.h> cannot
    // be included here (the wrappers declare these as void*);
    // tests/sysguard_test.cpp checks the sizes.
    if (file_actions) g.scan(SG_U(file_actions), 80, 2);
    if (attrp) g.pinRange(SG_U(attrp), 336);
}

SMASH_VISIBLE int posix_spawn(pid_t* pid, const char* path,
                               const void* file_actions,
                               const void* attrp,
                               char* const argv[], char* const envp[]) {
    using fn_t = int(*)(pid_t*, const char*, const void*, const void*,
                        char* const[], char* const[]);
    SMASH_LAZY_RESOLVE(fn_t, posix_spawn);
    smash::sysguard::Guard sg;
    sgSpawn(sg, pid, path, file_actions, attrp, argv, envp);
    warm_str(path);
    warm_argv(argv);
    warm_argv(envp);
    if (!real_posix_spawn) return ENOSYS;
    return real_posix_spawn(pid, path, file_actions, attrp, argv, envp);
}

SMASH_VISIBLE int posix_spawnp(pid_t* pid, const char* file,
                                const void* file_actions,
                                const void* attrp,
                                char* const argv[], char* const envp[]) {
    using fn_t = int(*)(pid_t*, const char*, const void*, const void*,
                        char* const[], char* const[]);
    SMASH_LAZY_RESOLVE(fn_t, posix_spawnp);
    smash::sysguard::Guard sg;
    sgSpawn(sg, pid, file, file_actions, attrp, argv, envp);
    warm_str(file);
    warm_argv(argv);
    warm_argv(envp);
    if (!real_posix_spawnp) return ENOSYS;
    return real_posix_spawnp(pid, file, file_actions, attrp, argv, envp);
}

// Versioned exports. On x86-64, binaries built since glibc 2.15 reference
// posix_spawn@GLIBC_2.15 / posix_spawnp@GLIBC_2.15, and execvpe@GLIBC_2.11:
// with only the base-version export those references bound straight to libc
// and the wrappers above never ran (tests/sysguard_test.cpp
// spawn_file_actions). The real function is resolved by dlsym, which returns
// the default (newest) version. On aarch64 these are all at the base
// version; the extra nodes are harmless there.

} // extern "C"


// ─── C++ OPERATOR NEW/DELETE VERSIONED ALIASES ─────────────────────────────────
// libBIR.so and other walrus libraries request operator new/delete with
// GLIBCXX_3.4 and CXXABI_1.3.x symbol versions, not GLIBC_2.2.5.
// Without these versioned aliases, LD_PRELOAD fails to capture C++ allocations,
// and walrus's statically-linked tcmalloc wins the symbol resolution.
// Result: allocations through smash, deallocations through tcmalloc → crash.
//
// We create aliases for the GLIBCXX/CXXABI-versioned symbols that call
// alloc8's xxmalloc/xxfree directly (NOT through the operator symbols, which
// would create infinite recursion via PLT).

// External declarations for alloc8's core allocation functions
extern "C" {
extern void* xxmalloc(size_t);
extern void  xxfree(void*);
extern void  xxfree_sized(void*, size_t);
extern void  xxfree_aligned_sized(void*, size_t, size_t);
extern void* xxmemalign(size_t, size_t);
}

// Aliased wrapper functions for GLIBCXX_3.4 versions
// These directly call xxmalloc/xxfree, matching alloc8's operator new/delete
// Like alloc8's, each allocating one must record its caller first
// (ALLOC8_SET_CALLER_RA): these are the versions every C++ program binds to,
// and without it smash used the return address of the thread's previous malloc.
// All of a program's `new` sites then shared one arena, and after an
// allocation by ld.so (a new thread, dlopen) they went to the system
// allocator and were never compressed (fromDynamicLinker in smash_heap.h).
// tests/operator_new_routing_test.cpp.
extern "C" {
SMASH_VISIBLE void* _Znwm_GLIBCXX_3_4(size_t sz) {
    ALLOC8_SET_CALLER_RA();
    void* ptr = xxmalloc(sz);
    if (!ptr) throw std::bad_alloc();
    return ptr;
}
SMASH_VISIBLE void* _Znam_GLIBCXX_3_4(size_t sz) {
    ALLOC8_SET_CALLER_RA();
    void* ptr = xxmalloc(sz);
    if (!ptr) throw std::bad_alloc();
    return ptr;
}
SMASH_VISIBLE void  _ZdlPv_GLIBCXX_3_4(void* p)  { if (p) xxfree(p); }
SMASH_VISIBLE void  _ZdaPv_GLIBCXX_3_4(void* p)  { if (p) xxfree(p); }
SMASH_VISIBLE void* _ZnwmRKSt9nothrow_t_GLIBCXX_3_4(size_t sz, const void*)
    { ALLOC8_SET_CALLER_RA(); return xxmalloc(sz); }
SMASH_VISIBLE void* _ZnamRKSt9nothrow_t_GLIBCXX_3_4(size_t sz, const void*)
    { ALLOC8_SET_CALLER_RA(); return xxmalloc(sz); }
SMASH_VISIBLE void  _ZdlPvRKSt9nothrow_t_GLIBCXX_3_4(void* p, const void*)
    { if (p) xxfree(p); }
SMASH_VISIBLE void  _ZdaPvRKSt9nothrow_t_GLIBCXX_3_4(void* p, const void*)
    { if (p) xxfree(p); }
}

// CXXABI_1.3.9 versions (sized delete)
extern "C" {
SMASH_VISIBLE void _ZdlPvm_CXXABI_1_3_9(void* p, size_t sz)  { if (p) xxfree_sized(p, sz); }
SMASH_VISIBLE void _ZdaPvm_CXXABI_1_3_9(void* p, size_t sz)  { if (p) xxfree_sized(p, sz); }
}

// CXXABI_1.3.11 versions (aligned)
extern "C" {
SMASH_VISIBLE void* _ZnwmSt11align_val_t_CXXABI_1_3_11(size_t sz, size_t al) {
    ALLOC8_SET_CALLER_RA();
    void* ptr = xxmemalign(al, sz);
    if (!ptr) throw std::bad_alloc();
    return ptr;
}
SMASH_VISIBLE void* _ZnamSt11align_val_t_CXXABI_1_3_11(size_t sz, size_t al) {
    ALLOC8_SET_CALLER_RA();
    void* ptr = xxmemalign(al, sz);
    if (!ptr) throw std::bad_alloc();
    return ptr;
}
SMASH_VISIBLE void  _ZdlPvSt11align_val_t_CXXABI_1_3_11(void* p, size_t)
    { if (p) xxfree(p); }
SMASH_VISIBLE void  _ZdaPvSt11align_val_t_CXXABI_1_3_11(void* p, size_t)
    { if (p) xxfree(p); }
SMASH_VISIBLE void  _ZdlPvmSt11align_val_t_CXXABI_1_3_11(void* p, size_t sz, size_t al)
    { if (p) xxfree_aligned_sized(p, al, sz); }
SMASH_VISIBLE void  _ZdaPvmSt11align_val_t_CXXABI_1_3_11(void* p, size_t sz, size_t al)
    { if (p) xxfree_aligned_sized(p, al, sz); }
SMASH_VISIBLE void* _ZnwmSt11align_val_tRKSt9nothrow_t_CXXABI_1_3_11(
        size_t sz, size_t al, const void*)
    { ALLOC8_SET_CALLER_RA(); return xxmemalign(al, sz); }
SMASH_VISIBLE void* _ZnamSt11align_val_tRKSt9nothrow_t_CXXABI_1_3_11(
        size_t sz, size_t al, const void*)
    { ALLOC8_SET_CALLER_RA(); return xxmemalign(al, sz); }
SMASH_VISIBLE void  _ZdlPvSt11align_val_tRKSt9nothrow_t_CXXABI_1_3_11(
        void* p, size_t, const void*)
    { if (p) xxfree(p); }
SMASH_VISIBLE void  _ZdaPvSt11align_val_tRKSt9nothrow_t_CXXABI_1_3_11(
        void* p, size_t, const void*)
    { if (p) xxfree(p); }
}

// .symver directives create versioned symbol aliases.
// Use single @ for non-default versions (so we don't conflict with alloc8's
// GLIBC_2.2.5 versions). The dynamic linker will still match these when
// a caller requests the specific version (e.g., _Znwm@GLIBCXX_3.4).
__asm__(".symver _Znwm_GLIBCXX_3_4,_Znwm@GLIBCXX_3.4");
__asm__(".symver _Znam_GLIBCXX_3_4,_Znam@GLIBCXX_3.4");
__asm__(".symver _ZdlPv_GLIBCXX_3_4,_ZdlPv@GLIBCXX_3.4");
__asm__(".symver _ZdaPv_GLIBCXX_3_4,_ZdaPv@GLIBCXX_3.4");
__asm__(".symver _ZnwmRKSt9nothrow_t_GLIBCXX_3_4,_ZnwmRKSt9nothrow_t@GLIBCXX_3.4");
__asm__(".symver _ZnamRKSt9nothrow_t_GLIBCXX_3_4,_ZnamRKSt9nothrow_t@GLIBCXX_3.4");
__asm__(".symver _ZdlPvRKSt9nothrow_t_GLIBCXX_3_4,_ZdlPvRKSt9nothrow_t@GLIBCXX_3.4");
__asm__(".symver _ZdaPvRKSt9nothrow_t_GLIBCXX_3_4,_ZdaPvRKSt9nothrow_t@GLIBCXX_3.4");

__asm__(".symver _ZdlPvm_CXXABI_1_3_9,_ZdlPvm@CXXABI_1.3.9");
__asm__(".symver _ZdaPvm_CXXABI_1_3_9,_ZdaPvm@CXXABI_1.3.9");

__asm__(".symver _ZnwmSt11align_val_t_CXXABI_1_3_11,_ZnwmSt11align_val_t@CXXABI_1.3.11");
__asm__(".symver _ZnamSt11align_val_t_CXXABI_1_3_11,_ZnamSt11align_val_t@CXXABI_1.3.11");
__asm__(".symver _ZdlPvSt11align_val_t_CXXABI_1_3_11,_ZdlPvSt11align_val_t@CXXABI_1.3.11");
__asm__(".symver _ZdaPvSt11align_val_t_CXXABI_1_3_11,_ZdaPvSt11align_val_t@CXXABI_1.3.11");
__asm__(".symver _ZdlPvmSt11align_val_t_CXXABI_1_3_11,_ZdlPvmSt11align_val_t@CXXABI_1.3.11");
__asm__(".symver _ZdaPvmSt11align_val_t_CXXABI_1_3_11,_ZdaPvmSt11align_val_t@CXXABI_1.3.11");
__asm__(".symver _ZnwmSt11align_val_tRKSt9nothrow_t_CXXABI_1_3_11,_ZnwmSt11align_val_tRKSt9nothrow_t@CXXABI_1.3.11");
__asm__(".symver _ZnamSt11align_val_tRKSt9nothrow_t_CXXABI_1_3_11,_ZnamSt11align_val_tRKSt9nothrow_t@CXXABI_1.3.11");
__asm__(".symver _ZdlPvSt11align_val_tRKSt9nothrow_t_CXXABI_1_3_11,_ZdlPvSt11align_val_tRKSt9nothrow_t@CXXABI_1.3.11");
__asm__(".symver _ZdaPvSt11align_val_tRKSt9nothrow_t_CXXABI_1_3_11,_ZdaPvSt11align_val_tRKSt9nothrow_t@CXXABI_1.3.11");

#endif // __linux__
