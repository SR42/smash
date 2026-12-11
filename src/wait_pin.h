// smash/src/wait_pin.h — the pages under a pthread or semaphore object stay
// out of the compressor's reach while a thread is blocked on it.
//
// A futex wait that is interrupted (a handled signal, a group stop, a
// ptrace attach) is started again by the kernel, which reads the futex word
// again in kernel mode. On a page smash has made inaccessible that read
// fails with no signal for smash's handler, the futex call returns EFAULT
// and glibc aborts. The wait wrappers (linux_syscall_wrappers.cpp) hold a
// Guard for the length of the wait: CompressorThread::pinWaitPage, which
// has the whole of it. Interface from upstream #146.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include "smash_heap.h"

namespace smash {
namespace waitpin {

// Is [p, p+len) on memory of smash's (the arena, a tracked mapping)? Most
// objects are not: statics, stacks, and with SMASH_LARGE_ONLY=1 every
// small object.
inline bool onSmashMemory(const void* p, size_t len) {
    VmRegion* const vm = g_smash_vm_region;
    if (!vm) return false;
    const auto lo = reinterpret_cast<uintptr_t>(p);
    if (!vm->mayContain(lo, len)) return false;   // (no probe of the external table)
    return vm->contains(lo) || vm->contains(lo + len - 1);
}

// Pins for up to Max pages (two per object). GuardN from upstream #148,
// for futex_waitv's list of words.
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
        const WaitUnpinFn unpin = g_smash_wait_unpin.load(std::memory_order_acquire);
        if (!unpin) return;
        for (int k = 0; k < n_; ++k) unpin(idx_[k]);
    }
    GuardN(const GuardN&) = delete;
    GuardN& operator=(const GuardN&) = delete;

    // The one or two pages under [p, p+len), if they are smash's.
    void add(const void* p, size_t len) {
        if (!p || !len || !onSmashMemory(p, len)) return;
        const WaitPinFn pin = g_smash_wait_pin.load(std::memory_order_acquire);
        if (!pin) return;                 // SMASH_WAIT_PIN=0, or no heap yet
        const auto lo = reinterpret_cast<uintptr_t>(p);
        const uintptr_t ends[2] = {lo, lo + len - 1};
        for (const uintptr_t e : ends) {
            const uintptr_t page = e & ~(uintptr_t{kPageSize} - 1);
            bool dup = false;
            for (int k = 0; k < n_; ++k) dup |= pages_[k] == page;
            if (dup || n_ >= Max) continue;
            size_t idx = 0;
            if (!pin(e, &idx)) continue;
            pages_[n_] = page;
            idx_[n_++] = idx;
        }
    }

private:
    size_t idx_[Max] = {};
    uintptr_t pages_[Max] = {};
    int n_ = 0;
};
using Guard = GuardN<4>;

}  // namespace waitpin
}  // namespace smash
