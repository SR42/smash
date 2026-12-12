// smash/src/util/fork_gate.h — keep fork() out of page-state transitions
// that application threads run. From upstream #165; what differs here is
// said where it differs (CompressorThread::fork_gate_).
//
// A restore makes a page accessible (decompressed bytes in place), then
// releases its compressed blob, then publishes ACTIVE, all under the page
// lock. fork() snapshots memory at one instant, so a fork that lands between
// those steps hands the child an accessible page still marked COMPRESSED (blob
// intact, or freed and cleared). The child's writes never fault; a later
// restore in the child (prefetch, futex-wait pin, kill-switch drain) decodes
// the stale blob over them, or an empty entry as a zero page. The window was
// wide in practice: releaseBlob takes a CompressStore shard lock, which the
// fork prepare holds, so a thread faulting during the prepare parked inside
// it until fork() was done (tests/fork_restore_race_test.cpp).
//
// The gate makes every such section atomic with respect to fork(): sections
// enter() before taking the page lock and leave() after dropping it; the fork
// prepare close()s the gate (new entries wait outside, holding nothing) and
// waits for the sections already inside to finish. It is a Dekker handshake:
// enter publishes its slot then reads closed_, close publishes closed_ then
// reads the slots, both seq_cst, so at least one side sees the other.
//
// Entries that must never wait (they would deadlock the prepare) pass a
// closed gate: the forking thread itself (its own atfork work), a thread
// already inside the gate (a fault nested in a gated section: detach ->
// handleFault, a fault inside a pin settle), and callers' exempt threads (the
// compressor: pauseForFork waits, without a cap, for the compressor's tick to
// finish, so a compressor section is never split by fork(); compressor-run
// sections that can be retried use tryEnter() and never wait here, which is
// what keeps that uncapped wait deadlock-free). Nesting is found
// by thread identity in the slot table, not a thread_local: TLS must not be
// touched from the macOS fault handler (see vm/fault_handler.h).
//
// Async-signal-safe: atomics, pthread_self(), sched_yield().
#pragma once

#include <atomic>
#include <cstdint>
#include <pthread.h>
#include <sched.h>

namespace smash {

class ForkGate {
public:
    static constexpr int kSlots = 128;  // concurrent sections; more just wait for a free slot

    // Returns the slot to pass to leave(). exempt() is consulted only while
    // the gate is closed.
    template <class Exempt>
    int enter(Exempt exempt) {
        const uintptr_t me = self();
        for (;;) {
            const int s = claim(me);
            if (!closed_.load(std::memory_order_seq_cst)) return s;
            if (closer_.load(std::memory_order_relaxed) == me || heldElsewhere(me, s) || exempt()) return s;
            slots_[s].owner.store(0, std::memory_order_seq_cst);
            while (closed_.load(std::memory_order_acquire)) sched_yield();
        }
    }
    int enter() { return enter([] { return false; }); }
    // Never waits: -1 if the gate is closed (and the caller is neither the
    // forking thread nor already inside). For compressor threads, which must
    // not wait at it (the fork prepare waits for their tick to finish).
    int tryEnter() {
        const uintptr_t me = self();
        const int s = claim(me);
        if (!closed_.load(std::memory_order_seq_cst)) return s;
        if (closer_.load(std::memory_order_relaxed) == me || heldElsewhere(me, s)) return s;
        slots_[s].owner.store(0, std::memory_order_seq_cst);
        return -1;
    }
    void leave(int s) { slots_[s].owner.store(0, std::memory_order_seq_cst); }

    // Forking thread, fork prepare: no section starts after this returns,
    // and none is still running. `draining` (tests): set while it waits.
    void close(std::atomic<int>* draining = nullptr) {
        const uintptr_t me = self();
        closer_.store(me, std::memory_order_relaxed);
        closed_.store(true, std::memory_order_seq_cst);
        if (draining) draining->store(1, std::memory_order_seq_cst);
        for (int s = 0; s < kSlots; ++s) {
            for (;;) {
                const uintptr_t o = slots_[s].owner.load(std::memory_order_seq_cst);
                if (o == 0 || o == me) break;
                sched_yield();
            }
        }
        if (draining) draining->store(0, std::memory_order_seq_cst);
    }
    // A fork is on its way: a long section that can stop, stops.
    bool closed() const { return closed_.load(std::memory_order_relaxed); }
    // After fork(), parent and child.
    void open() {
        closer_.store(0, std::memory_order_relaxed);
        closed_.store(false, std::memory_order_release);
    }
    // fork() child, single-threaded: a parent thread that claimed a slot
    // and was about to see closed_ when fork() ran never releases it.
    void resetInChild() {
        for (int s = 0; s < kSlots; ++s) slots_[s].owner.store(0, std::memory_order_relaxed);
        open();
    }

private:
    struct alignas(64) Slot {
        std::atomic<uintptr_t> owner{0};
    };
    Slot slots_[kSlots];
    std::atomic<bool> closed_{false};
    std::atomic<uintptr_t> closer_{0};

    static uintptr_t self() { return reinterpret_cast<uintptr_t>(pthread_self()); }
    int claim(uintptr_t me) {
        uintptr_t h = me;
        h ^= h >> 17;
        h *= 0x9E3779B97F4A7C15ull;
        int s = static_cast<int>((h >> 32) & (kSlots - 1));
        for (int n = 0;; ++n, s = (s + 1) & (kSlots - 1)) {
            uintptr_t z = 0;
            if (slots_[s].owner.load(std::memory_order_relaxed) == 0 &&
                slots_[s].owner.compare_exchange_strong(z, me, std::memory_order_seq_cst))
                return s;
            if (n >= kSlots) { sched_yield(); n = 0; }
        }
    }
    bool heldElsewhere(uintptr_t me, int mine) const {
        for (int s = 0; s < kSlots; ++s)
            if (s != mine && slots_[s].owner.load(std::memory_order_relaxed) == me) return true;
        return false;
    }
};
static_assert((ForkGate::kSlots & (ForkGate::kSlots - 1)) == 0, "kSlots must be a power of 2");

}  // namespace smash
