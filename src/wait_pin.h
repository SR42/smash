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

class Guard {
public:
    Guard(const void* a, size_t la, const void* b = nullptr, size_t lb = 0) {
        VmRegion* const vm = g_smash_vm_region;
        if (!vm) return;
        // Most objects are in no memory of smash's: statics, stacks, and
        // with SMASH_LARGE_ONLY=1 every small object.
        const bool in_a = a && on(vm, a, la);
        const bool in_b = b && on(vm, b, lb);
        if (!in_a && !in_b) return;
        const WaitPinFn pin = g_smash_wait_pin.load(std::memory_order_acquire);
        if (!pin) return;                 // SMASH_WAIT_PIN=0, or no heap yet
        if (in_a) add(pin, a, la);
        if (in_b) add(pin, b, lb);
    }
    ~Guard() {
        if (!n_) return;
        const WaitUnpinFn unpin = g_smash_wait_unpin.load(std::memory_order_acquire);
        if (!unpin) return;
        for (int k = 0; k < n_; ++k) unpin(idx_[k]);
    }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;

private:
    static bool on(VmRegion* vm, const void* p, size_t len) {
        const auto lo = reinterpret_cast<uintptr_t>(p);
        return vm->contains(lo) || vm->contains(lo + len - 1);
    }
    // The one or two pages under [p, p+len).
    void add(WaitPinFn pin, const void* p, size_t len) {
        const auto lo = reinterpret_cast<uintptr_t>(p);
        const uintptr_t ends[2] = {lo, lo + len - 1};
        for (const uintptr_t e : ends) {
            const uintptr_t page = e & ~(uintptr_t{kPageSize} - 1);
            bool dup = false;
            for (int k = 0; k < n_; ++k) dup |= pages_[k] == page;
            if (dup || n_ >= kMax) continue;
            size_t idx = 0;
            if (!pin(e, &idx)) continue;
            pages_[n_] = page;
            idx_[n_++] = idx;
        }
    }
    static constexpr int kMax = 4;
    size_t idx_[kMax] = {};
    uintptr_t pages_[kMax] = {};
    int n_ = 0;
};

}  // namespace waitpin
}  // namespace smash
