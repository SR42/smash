// smash/src/wait_pin.h — keep a sync object's pages resident while a thread
// waits on it.
//
// An interrupted futex wait (handled signal, group stop, ptrace attach or
// detach) is restarted by the kernel, which re-reads the futex word with
// get_user() before sleeping again. That is a kernel-mode access: on a page
// smash has reclaimed (uffd MISSING) or protected (PROT_NONE) it fails with
// EFAULT instead of raising the signal smash decompresses on, and glibc
// aborts ("The futex facility returned an unexpected error code"). The wait
// interposers hold a Guard for the duration of the wait; the compressor
// never compresses or PROT_NONE-arms a pinned page (CompressorThread::
// pinWaitPage). See agents/syscall-compat.md.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <sys/socket.h>
#include <sys/uio.h>
#include "smash_heap.h"

namespace smash {
namespace waitpin {

// SMASH_WAIT_PIN=0 turns pinning off (for A/B runs).
inline bool enabled() {
    static const bool on = [] {
        const char* v = std::getenv("SMASH_WAIT_PIN");
        return !(v && v[0] == '0');
    }();
    return on;
}

// Pins the pages under up to Max/2 objects for the guard's lifetime.
template <int Max>
class GuardN {
public:
    GuardN() = default;
    GuardN(const void* a, size_t la, const void* b = nullptr, size_t lb = 0) {
        add(a, la);
        add(b, lb);
    }
    ~GuardN() {
        if (!n_) return;
        WaitUnpinFn unpin = g_smash_wait_unpin.load(std::memory_order_acquire);
        if (!unpin) return;
        for (int k = 0; k < n_; ++k) unpin(idx_[k]);
    }
    GuardN(const GuardN&) = delete;
    GuardN& operator=(const GuardN&) = delete;

    // Pin the (at most two) pages under [p, p+len) if they are smash memory,
    // then touch them: a page the pin could not settle (e.g. VMA cap) faults
    // in through the handler now, in user mode, rather than in the kernel's
    // futex restart.
    void add(const void* p, size_t len) {
        if (!p || !len) return;
        VmRegion* vm = g_smash_vm_region;
        if (!vm) return;
        const auto lo = reinterpret_cast<uintptr_t>(p);
        if (!vm->contains(lo) && !vm->contains(lo + len - 1)) return;  // the common case
        if (!enabled()) return;
        WaitPinFn pin = g_smash_wait_pin.load(std::memory_order_acquire);
        if (!pin) return;
        const uintptr_t ends[2] = {lo, lo + len - 1};
        for (uintptr_t e : ends) {
            const uintptr_t page = e & ~(uintptr_t{kPageSize} - 1);
            bool dup = false;
            for (int k = 0; k < n_; ++k) dup |= pages_[k] == page;
            if (dup || n_ >= Max) continue;
            size_t idx = 0;
            if (!pin(e, &idx)) continue;
            pages_[n_] = page;
            idx_[n_++] = idx;
            (void)*reinterpret_cast<const volatile unsigned char*>(e);
        }
    }

private:
    size_t idx_[Max];
    uintptr_t pages_[Max];
    int n_ = 0;
};
using Guard = GuardN<4>;

// ── Kernel-write pins ────────────────────────────────────────────────────
//
// Some kernel operations write user memory only AFTER an irreversible step,
// and report a fault on that write as an error instead of raising the signal
// smash decompresses on. A retry cannot undo the step:
//   - mach_msg receive (macOS): the message is dequeued, then copied out;
//     a copyout fault returns MACH_RCV_INVALID_DATA and the kernel destroys
//     the message. This includes the 128-byte aux buffer libsyscall mallocs
//     per thread for every MACH_RCV_VOUCHER receive (CoreFoundation's run
//     loop), which lives in smash's heap under interposition.
//   - kevent / kevent64 (macOS): an event is consumed (an EV_CLEAR / mach
//     port event, a MACH_RCV_MSG receive), then the event list is copied
//     out; a fault returns EFAULT with the event gone.
//   - recvmsg / recvfrom: the data and any SCM_RIGHTS descriptors are
//     consumed, then msg_control / msg_name / the msghdr itself are written;
//     a fault returns EFAULT and the message and its descriptors are gone.
// A smash page that is COMPRESSED (PROT_NONE) or ACTIVE_MONITORING
// (PROT_READ) fails all of these. Measured on macOS 26 with plain
// mprotect: tests/kernel_write_pin_test.cpp.
//
// KernelGuard pins every page under the given ranges for the guard's
// lifetime (the same pin the futex waits use: settled plain resident and
// writable, never compressed or protected while pinned), so the kernel's
// write cannot fault; each page is then write-touched (a no-op on a settled
// page). At most Max pages are pinned; pages beyond that are only touched
// for write (best effort). The protocol is model-checked in
// model/SmashKernelPin.tla (+ .lean).
// SMASH_KPIN=0 turns it off (for A/B runs and the regression test's
// negative control).
inline bool kpinEnabled() {
    static const bool on = [] {
        const char* v = std::getenv("SMASH_KPIN");
        return !(v && v[0] == '0');
    }();
    return on;
}

// Write-touch one byte of a page (an atomic RMW, so a concurrent store by
// another thread to the same byte is never lost). A PROT_READ / PROT_NONE
// smash page faults here, in user mode, and the handler makes it writable.
inline void touchForWrite(uintptr_t a) {
    __atomic_fetch_or(reinterpret_cast<unsigned char*>(a), static_cast<unsigned char>(0), __ATOMIC_RELAXED);
}

template <int Max>
class KernelGuardN {
public:
    KernelGuardN() = default;
    ~KernelGuardN() {
        if (!n_) return;
        WaitUnpinFn unpin = g_smash_wait_unpin.load(std::memory_order_acquire);
        if (!unpin) return;
        for (int k = 0; k < n_; ++k) unpin(idx_[k]);
    }
    KernelGuardN(const KernelGuardN&) = delete;
    KernelGuardN& operator=(const KernelGuardN&) = delete;

    void add(const void* p, size_t len) {
        if (!p || !len) return;
        VmRegion* vm = g_smash_vm_region;
        if (!vm || !kpinEnabled()) return;
        const auto lo = reinterpret_cast<uintptr_t>(p);
        if (lo + len < lo) return;  // wraps: not a real buffer
        const uintptr_t hi = lo + len - 1;
        constexpr uintptr_t kMask = ~(uintptr_t{kPageSize} - 1);
        const uintptr_t first = lo & kMask, last = hi & kMask;
        // The common case (stack / foreign buffer) costs one or two lookups.
        // A range longer than kScanPages is checked at its ends only.
        const size_t npages = (last - first) / kPageSize + 1;
        if (npages > kScanPages && !vm->contains(first) && !vm->contains(last)) return;
        if (npages <= kScanPages && !vm->contains(first) && !vm->contains(last)) {
            bool any = false;
            for (uintptr_t pg = first + kPageSize; pg < last && !any; pg += kPageSize) any = vm->contains(pg);
            if (!any) return;
        }
        WaitPinFn pin = g_smash_wait_pin.load(std::memory_order_acquire);
        for (uintptr_t pg = first;; pg += kPageSize) {
            if (vm->contains(pg)) {
                bool dup = false;
                for (int k = 0; k < n_ && !dup; ++k) dup = pages_[k] == pg;
                if (!dup) {
                    const uintptr_t at = pg < lo ? lo : pg;  // a byte of the buffer on this page
                    size_t idx = 0;
                    if (pin && n_ < Max && pin(at, &idx)) {
                        pages_[n_] = pg;
                        idx_[n_++] = idx;
                    }
                    // Always write-touch it. Pinned: settlePinnedLocked can
                    // fail (VMA cap) and leave the page protected, and the
                    // pin then only keeps it from being protected AGAIN; the
                    // touch faults it writable in user mode now
                    // (model/SmashKernelPin.tla, settlefail_notouch_buggy).
                    // Over the cap: best effort, a later tick can still
                    // protect it.
                    touchForWrite(at);
                }
            }
            if (pg == last) break;
        }
    }
    int pinned() const { return n_; }

private:
    static constexpr size_t kScanPages = 64;
    size_t idx_[Max];
    uintptr_t pages_[Max];
    int n_ = 0;
};
using KernelGuard = KernelGuardN<32>;

// Stream reads and writes on macOS: a buffer whose later page is unreadable
// (send) or unwritable (receive) makes XNU move a prefix and then return
// -1/EFAULT. A send has already queued the prefix (with any SCM_RIGHTS fds),
// so the wrapper's retry sends it twice; a receive has consumed the queued
// data (measured: all of it), so the retry loses it. Linux returns the partial
// count instead. A buffer on one page fails before anything moves, so only
// buffers spanning two or more pages, or several iovecs, are pinned.
using KernelGuardIo = KernelGuardN<64>;
inline bool spansPages(const void* p, size_t len) {
    if (!p || len < 2) return false;
    const auto a = reinterpret_cast<uintptr_t>(p);
    return (a / kPageSize) != ((a + len - 1) / kPageSize);
}
inline void pinMultiPage(KernelGuardIo& kpin, const void* p, size_t len) {
    if (spansPages(p, len)) kpin.add(p, len);
}
inline void pinMultiPageIov(KernelGuardIo& kpin, const struct iovec* iov, int n) {
    if (!iov || n <= 0) return;
    if (n == 1) { pinMultiPage(kpin, iov[0].iov_base, iov[0].iov_len); return; }
    for (int i = 0; i < n; ++i) kpin.add(iov[i].iov_base, iov[i].iov_len);
}

// recvmsg: after the data (and any SCM_RIGHTS descriptors) are consumed the
// kernel writes msg_control, msg_name and the msghdr's own msg_flags /
// msg_controllen / msg_namelen. Without a control buffer, a data iov on one
// page needs no pin (a fault copying the data out leaves it queued: EFAULT,
// retried by the wrapper); multi-page data goes to pinMultiPageIov.
//
// With a control buffer the data iov is pinned too, whatever its size: XNU's
// soreceive externalizes the SCM_RIGHTS descriptors (into msg_control) BEFORE
// it copies the data, so a fault on the data -- even a single-page iov --
// returns EFAULT with the data still queued but the descriptors gone
// (measured; Firefox's IPC::ChannelPosix: "Message needs unreceived
// descriptors"). io is the larger guard the multi-page pins use.
inline void pinRecvMsg(KernelGuard& kpin, KernelGuardIo& io, struct msghdr* m) {
    if (!m || !g_smash_vm_region) return;
    kpin.add(m, sizeof(*m));
    if (m->msg_name && m->msg_namelen) kpin.add(m->msg_name, m->msg_namelen);
    if (m->msg_control && m->msg_controllen) {
        kpin.add(m->msg_control, m->msg_controllen);
        if (m->msg_iov && m->msg_iovlen > 0) {
            kpin.add(m->msg_iov, static_cast<size_t>(m->msg_iovlen) * sizeof(struct iovec));
            for (size_t i = 0; i < static_cast<size_t>(m->msg_iovlen); ++i)
                io.add(m->msg_iov[i].iov_base, m->msg_iov[i].iov_len);
        }
    } else {
        pinMultiPageIov(io, m->msg_iov, static_cast<int>(m->msg_iovlen));
    }
}

// recvfrom: the source address is written after the datagram is consumed.
inline void pinRecvFrom(KernelGuard& kpin, struct sockaddr* from, socklen_t* fromlen) {
    if (!from || !fromlen || !g_smash_vm_region) return;
    kpin.add(fromlen, sizeof(*fromlen));
    if (*fromlen) kpin.add(from, *fromlen);
}

}  // namespace waitpin
}  // namespace smash
