// smash/src/vm/syscall_compat.h - Page warming for kernel syscall compatibility
//
// Kernel syscalls (kevent, read, recv, etc.) access userspace buffers directly
// without raising SIGSEGV: when copy_to_user / copy_from_user (Linux) or
// copyin / copyout (macOS) hits a protected page during a syscall, the kernel
// uses the page-fault fixup path to convert the fault into -EFAULT and discard
// the address. So our SEGV/SIGBUS handler never fires for syscall-side faults
// — we have to detect EFAULT in userspace and trigger a touch ourselves
// (which DOES go through the fault handler) so the page can be decompressed.
//
// retryWithDecompress is the canonical pattern: call the syscall, on EFAULT
// walk the buffer pages (one byte per page; SEGV → handler → decompress → RW)
// then retry. Bounded to 8 attempts with µs-scale backoff so unmapped-pointer
// bugs surface as EFAULT instead of livelocking. Retrying is only correct
// where the failed call had no effect; calls whose kernel side writes user
// memory after consuming something (a mach_msg receive, a kevent event list,
// recvmsg's msg_control) pin those buffers instead (src/wait_pin.h).
//
// warmPages is a proactive read-then-write-back over each page in a buffer.
// Used by buffered-I/O wrappers (fread/fgets/fwrite, …) where libc's internal
// __read happens intra-dylib and never enters our wrapper, so EFAULT can't be
// observed/retried; proactive warming is the only defense.
#pragma once

#include "smash/config.h"
#include "vm_region.h"
#include "../sysguard/sysguard.h"
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <sys/uio.h>

#ifdef __APPLE__
#include <mach/message.h>
#endif

namespace smash::vm {

// Fill buf with "YYYY-MM-DD HH:MM:SS" from local time. Returns the
// number of chars written (excluding the null), or 0 on failure.
// Used by every "[smash …] …" line so log scrapers can correlate
// across processes. localtime_r/strftime are not strictly POSIX
// async-signal-safe but glibc/Apple implementations work in practice
// inside our signal handlers.
inline int formatTimestamp(char* buf, size_t cap) {
    if (cap < 20) return 0;
    time_t now = time(nullptr);
    struct tm tm_buf;
    if (!localtime_r(&now, &tm_buf)) return 0;
    return static_cast<int>(strftime(buf, cap, "%Y-%m-%d %H:%M:%S", &tm_buf));
}

// Proactive read-then-write of one byte per page in [buf, buf+len).
// Used by wrappers that have no retry surface (intra-libSystem buffered I/O,
// getcwd hooks). PROT_NONE pages fault on read → handler decompresses; the
// write-back transitions PROT_READ monitoring pages back to PROT_RW.
inline void warmPages(const void* buf, size_t len, VmRegion* vm) {
    if (!buf || !len || !vm) return;
    auto base = reinterpret_cast<uintptr_t>(buf);
    auto end = base + len;
    for (auto p = base & ~(static_cast<uintptr_t>(kPageSize) - 1); p < end; p += kPageSize) {
        if (!vm->contains(p)) continue;
        volatile char* vp = reinterpret_cast<volatile char*>(p);
        char c = *vp;
        *vp = c;
    }
}

// Same touch pattern as warmPages but used from the EFAULT-retry callback —
// kept as a separate name so call sites are self-documenting.
inline void walkPagesForFault(const void* buf, size_t len, VmRegion* vm) {
    warmPages(buf, len, vm);
}

// Path / string arguments (open, rename, unlink, ...): the kernel copies a
// NUL-terminated string with strncpy_from_user, which fails with EFAULT when
// it sits on a compressed page — e.g. a Valkey BGSAVE child's rename() of its
// RDB file, whose target path is a heap sds. Read the string once from user
// context (faults decompress it) when its first byte is smash-managed.
// The hot path for any other string is one VmRegion::contains().
inline void warmString(const char* s, VmRegion* vm) {
    if (!s || !vm || !vm->contains(reinterpret_cast<uintptr_t>(s))) return;
    const volatile char* p = s;
    while (*p) ++p;
}

// The iovec array comes from the app and the call just failed with EFAULT:
// it may be the bad pointer. Read it with the syscall guard's fault-safe
// loads (a plain load here crashed recvmsg(msg_iov = 0x10) instead of
// returning EFAULT; tests/sysguard_mac_test bad_pointers).
inline void walkIovecForFault(const struct iovec* iov, int iovcnt, VmRegion* vm) {
    sysguard::Guard g;
    const auto base = reinterpret_cast<uintptr_t>(iov);
    for (int i = 0; i < iovcnt; ++i) {
        uint64_t b = 0, l = 0;
        const uintptr_t e = base + static_cast<uintptr_t>(i) * sizeof(struct iovec);
        if (!g.load(e + offsetof(struct iovec, iov_base), sizeof(void*), &b) ||
            !g.load(e + offsetof(struct iovec, iov_len), sizeof(size_t), &l))
            return;
        if (b && l) walkPagesForFault(reinterpret_cast<void*>(static_cast<uintptr_t>(b)), static_cast<size_t>(l), vm);
    }
}

// Up to 8 retries with µs-scale exponential backoff (1, 2, 4, ..., 128µs).
// The compressor tick runs at ~10ms; 8 attempts at 128µs is well inside
// one tick — outlasts any compressor race that could re-compress between
// walk and retry. Bounded so a genuine bug (caller passed an unmapped
// pointer) still surfaces as EFAULT instead of livelocking.
template <typename Syscall, typename Walk>
inline auto retryWithDecompress(Syscall syscall, Walk walk)
    -> decltype(syscall()) {
    auto ret = syscall();
    long backoff_ns = 1000;  // 1µs
    for (int attempt = 0;
         ret == -1 && errno == EFAULT && attempt < 8;
         ++attempt) {
        walk();
        if (attempt > 0) {
            struct timespec ts = {0, backoff_ns};
            nanosleep(&ts, nullptr);
            backoff_ns *= 2;
        }
        ret = syscall();
    }
    return ret;
}


} // namespace smash::vm

// Forward declaration of the global VmRegion pointer (defined in
// smash_heap.cpp). Declared in the smash:: namespace to match the
// definition. The wrapper templates below use it without pulling in
// smash_heap.h (which would create circular include dependencies).
namespace smash { extern VmRegion* g_smash_vm_region; }

namespace smash::vm {

// ── High-level wrapper templates ──────────────────────────────────────────
// Most syscall wrappers touch one or two userspace buffers and want the
// "if EFAULT, walk + retry" loop. These templates collapse the boilerplate
// to a single line per wrapper.

// Single-buffer wrapper (read/write/recv/send/poll/epoll_wait/fstat/...).
template <typename Syscall>
inline auto retryWith1Buf(Syscall syscall, const void* buf, size_t len)
    -> decltype(syscall()) {
    auto* vm = ::smash::g_smash_vm_region;
    return retryWithDecompress(
        syscall,
        [&] { if (vm && buf && len) walkPagesForFault(buf, len, vm); });
}

// Two-buffer wrapper (kevent/kevent64 changelist + eventlist).
template <typename Syscall>
inline auto retryWith2Bufs(Syscall syscall,
                           const void* a, size_t a_len,
                           const void* b, size_t b_len)
    -> decltype(syscall()) {
    auto* vm = ::smash::g_smash_vm_region;
    return retryWithDecompress(
        syscall,
        [&] {
            if (vm) {
                if (a && a_len) walkPagesForFault(a, a_len, vm);
                if (b && b_len) walkPagesForFault(b, b_len, vm);
            }
        });
}

// Iovec wrapper (readv/writev). Walks every iovec entry on retry.
template <typename Syscall>
inline auto retryWithIovec(Syscall syscall,
                           const struct iovec* iov, int iovcnt)
    -> decltype(syscall()) {
    auto* vm = ::smash::g_smash_vm_region;
    return retryWithDecompress(
        syscall,
        [&] { if (vm && iov && iovcnt > 0) walkIovecForFault(iov, iovcnt, vm); });
}

} // namespace smash::vm
