// smash/src/util/fd_guard.h - the descriptors smash keeps open stay smash's.
//
// smash keeps descriptors open for the life of the process: /proc/self/mem
// (every restore is written through it), /proc/self/pagemap and clear_refs,
// the idle bitmap, a log. They are numbers in the program's own descriptor
// table, and a program closes numbers it did not open: a daemon closes
// everything above 2 at the start of main (closefrom, close_range, a loop),
// and a fork child puts the descriptors its next program expects on fixed
// numbers with dup2. The number then goes to a file of the program's, and
// smash went on using it. Measured: a program that closed every descriptor
// and then opened a file on a tmpfs had 8 MiB of its heap written into that
// file, at offsets of 128 TiB, and read the 8 MiB back as zeros (the write
// had "restored" them).
//
// So the wrappers of close, close_range, closefrom, dup2, dup3 and of
// syscall() ask here:
//   - closing one of smash's descriptors fails with EBADF, and a range is
//     closed around them: to the program they are not its descriptors;
//   - a dup2/dup3 onto one of them is the program's right, so smash's moves
//     to another number first (moveAway).
//
// A descriptor is known by the variable that holds it (track(): the
// wrappers read the variable, so nothing is done at open or close, and a
// move can store the new number), or, where it has no variable that outlives
// its user (one per thread), by its number (adoptNumber(): closing is
// refused, a dup2 onto it is let through and the number forgotten).
//
// Only the process's one heap registers. A second compressor in a unit test
// does not: its variables do not outlive it.
//
// A vfork child (and posix_spawn's) has a descriptor table of its own and
// the parent's memory. A move there would store, in the variable the parent
// reads, a number that is open in the child's table only: so in a process
// that is not the one that registered (ownerIs()), a dup2 is let through and
// nothing is moved. What keeps a restore in such a child off the program's
// file is that /proc/self/mem is kept on numbers such a child does not name
// (CompressorThread::openSelfMem: 512 and above).
//
// What this does not see: a close made by an instruction of the program's
// own (a system call not made through libc), one made inside libc (a
// posix_spawn file action, which runs in the child), and io_uring's. And a
// move is not atomic: a thread of smash's that read the number just before a
// dup2 onto it uses it once more.
#pragma once

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace smash::fdguard {

inline constexpr int kMaxSlots = 64;
inline constexpr int kMaxNumbers = 128;
inline std::atomic<int*> g_slot[kMaxSlots];
inline std::atomic<int> g_slots{0};
inline std::atomic<int> g_number[kMaxNumbers];   // descriptor + 1; 0 empty
inline std::atomic<int> g_numbers{0};
inline std::atomic<uint32_t> g_dropped{0};       // registrations that found a table full
// One bit per descriptor number modulo 64, set for every descriptor that
// was smash's at the last refresh(): close() looks here first, and for a
// number whose bit is clear at nothing else (one load on the path of every
// close the program makes; the variables are a dozen cache lines). A
// descriptor opened since the last refresh is not refused until the next,
// a tick at most; a bit that is set proves nothing and the variables decide.
inline std::atomic<uint64_t> g_filter{0};
// The process whose table the variables describe: the one that registered,
// and a fork child from its atfork handler on. 0: nobody has said.
inline std::atomic<int> g_owner{0};
inline void ownerIs(int pid) { g_owner.store(pid, std::memory_order_release); }

inline long rawClose(int fd) {
#if defined(__linux__)
    return ::syscall(SYS_close, fd);
#else
    return ::close(fd);
#endif
}

// Registers a variable that holds one of smash's descriptors, or -1. The
// variable must outlive the process's last close().
inline void track(int* slot) {
    const int n = g_slots.load(std::memory_order_acquire);
    for (int i = 0; i < n && i < kMaxSlots; ++i)
        if (g_slot[i].load(std::memory_order_relaxed) == slot) return;
    const int i = g_slots.fetch_add(1, std::memory_order_acq_rel);
    if (i >= kMaxSlots) {
        g_slots.store(kMaxSlots, std::memory_order_release);
        g_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_slot[i].store(slot, std::memory_order_release);
}

// A descriptor with no variable to track. Never closed by smash.
inline void adoptNumber(int fd) {
    if (fd < 0) return;
    const int n = g_numbers.load(std::memory_order_acquire);
    for (int i = 0; i < n && i < kMaxNumbers; ++i) {
        int empty = 0;
        if (g_number[i].load(std::memory_order_relaxed) == 0 &&
            g_number[i].compare_exchange_strong(empty, fd + 1, std::memory_order_acq_rel)) {
            if (fd > 2) g_filter.fetch_or(uint64_t{1} << (fd & 63), std::memory_order_acq_rel);
            return;
        }
    }
    const int i = g_numbers.fetch_add(1, std::memory_order_acq_rel);
    if (i >= kMaxNumbers) {
        g_numbers.store(kMaxNumbers, std::memory_order_release);
        g_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_number[i].store(fd + 1, std::memory_order_release);
    if (fd > 2) g_filter.fetch_or(uint64_t{1} << (fd & 63), std::memory_order_acq_rel);
}

inline bool any() { return g_filter.load(std::memory_order_relaxed) != 0; }

// Whether `fd` is one of smash's now.
inline void refresh() {
    uint64_t f = 0;
    const int n = g_slots.load(std::memory_order_acquire);
    for (int i = 0; i < n && i < kMaxSlots; ++i) {
        const int* s = g_slot[i].load(std::memory_order_relaxed);
        const int fd = s ? __atomic_load_n(s, __ATOMIC_RELAXED) : -1;
        if (fd > 2) f |= uint64_t{1} << (fd & 63);
    }
    const int m = g_numbers.load(std::memory_order_acquire);
    for (int i = 0; i < m && i < kMaxNumbers; ++i) {
        const int fd = g_number[i].load(std::memory_order_relaxed) - 1;
        if (fd > 2) f |= uint64_t{1} << (fd & 63);
    }
    g_filter.store(f, std::memory_order_release);
}

// (0, 1 and 2 never: a log that goes to stderr keeps 2 in its variable.)
inline bool owned(int fd) {
    if (fd <= 2) return false;
    if (!((g_filter.load(std::memory_order_relaxed) >> (fd & 63)) & 1)) return false;
    const int n = g_slots.load(std::memory_order_acquire);
    for (int i = 0; i < n && i < kMaxSlots; ++i) {
        const int* s = g_slot[i].load(std::memory_order_relaxed);
        if (s && __atomic_load_n(s, __ATOMIC_RELAXED) == fd) return true;
    }
    const int m = g_numbers.load(std::memory_order_acquire);
    for (int i = 0; i < m && i < kMaxNumbers; ++i)
        if (g_number[i].load(std::memory_order_relaxed) == fd + 1) return true;
    return false;
}

// smash's descriptors in [first, last], ascending, at most `cap` of them.
inline int ownedIn(unsigned first, unsigned last, int* out, int cap) {
    int k = 0;
    auto add = [&](int fd) {
        if (fd <= 2 || static_cast<unsigned>(fd) < first || static_cast<unsigned>(fd) > last) return;
        int at = k;
        for (int j = 0; j < k; ++j) {
            if (out[j] == fd) return;
            if (out[j] > fd) { at = j; break; }
        }
        if (k >= cap) return;
        for (int j = k; j > at; --j) out[j] = out[j - 1];
        out[at] = fd;
        ++k;
    };
    const int n = g_slots.load(std::memory_order_acquire);
    for (int i = 0; i < n && i < kMaxSlots; ++i)
        if (const int* s = g_slot[i].load(std::memory_order_relaxed)) add(__atomic_load_n(s, __ATOMIC_RELAXED));
    const int m = g_numbers.load(std::memory_order_acquire);
    for (int i = 0; i < m && i < kMaxNumbers; ++i) add(g_number[i].load(std::memory_order_relaxed) - 1);
    return k;
}

// smash's own close of a tracked descriptor: the variable first, so that
// the number is nobody's while it is closed.
inline void closeOwn(int& slot) {
    const int fd = __atomic_exchange_n(&slot, -1, __ATOMIC_RELAXED);
    if (fd >= 0) (void)rawClose(fd);
}
inline void closeOwn(std::atomic<int>& slot) {
    const int fd = slot.exchange(-1, std::memory_order_acq_rel);
    if (fd >= 0) (void)rawClose(fd);
}

// The program is about to put a descriptor of its own on number `fd`
// (dup2, dup3). smash's descriptor of that number goes to another one, 512
// or above where the limit allows, and its variable follows; where that
// fails the variable is cleared and smash does without. True when `fd`
// still names smash's open file afterwards (a duplicate the caller closes
// if its own call then fails).
inline bool moveAway(int fd) {
#if defined(__linux__)
    if (fd <= 2) return false;
    // A child that shares this memory and not this table (vfork): see the top.
    const int owner = g_owner.load(std::memory_order_acquire);
    if (owner != 0 && owner != static_cast<int>(::syscall(SYS_getpid))) return false;
    bool was_ours = false;
    long moved = -1;
    const int n = g_slots.load(std::memory_order_acquire);
    for (int i = 0; i < n && i < kMaxSlots; ++i) {
        int* s = g_slot[i].load(std::memory_order_relaxed);
        if (!s || __atomic_load_n(s, __ATOMIC_RELAXED) != fd) continue;
        was_ours = true;
        if (moved < 0) {
            static constexpr int kBases[] = {512, 64, 3};
            for (const int base : kBases) {
                // The lowest free number from `base` up, which is never
                // the number it has (that one is open). The base itself,
                // not "above fd": with the table full above fd (a limit of
                // 1024 and a program that has taken the numbers up to it)
                // the lower bases are where there is room, and asked for
                // "fd + 1 or above" all three failed and the descriptor was
                // given up.
                moved = ::syscall(SYS_fcntl, fd, F_DUPFD_CLOEXEC, base);
                if (moved >= 0) break;
            }
        }
        __atomic_store_n(s, moved >= 0 ? static_cast<int>(moved) : -1, __ATOMIC_RELAXED);
    }
    if (moved > 2) g_filter.fetch_or(uint64_t{1} << (moved & 63), std::memory_order_acq_rel);
    const int m = g_numbers.load(std::memory_order_acquire);
    for (int i = 0; i < m && i < kMaxNumbers; ++i) {
        int cur = fd + 1;
        if (g_number[i].compare_exchange_strong(cur, 0, std::memory_order_acq_rel)) was_ours = true;
    }
    return was_ours;
#else
    (void)fd;
    return false;
#endif
}

}  // namespace smash::fdguard
