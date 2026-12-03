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

}  // namespace waitpin
}  // namespace smash
