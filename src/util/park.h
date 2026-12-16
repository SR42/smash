#pragma once
// park.h - sleep until a 32-bit word changes (futex on Linux).
//
// The default compressor helpers used to wait for work with usleep(100) in a
// loop: ~6 000 wakeups a second per helper, all 7 helpers, all the time, even
// when one worker was active. Measured on an 8-CPU VM: 38 s of kernel time in
// a 180 s run, the largest single kernel cost of the process. A parked thread
// costs nothing until it is woken.
//
// park() may return spuriously; callers loop on their own condition.
//
// macOS has the same primitive as __ulock_wait/__ulock_wake (libSystem; what
// libc++'s std::atomic::wait uses there). It used to fall back to a 100 us
// sleep, which kept the polling this replaced on macOS -- the problem
// upstream's Waker (#93, a condition variable) fixed there. A condition
// variable is not an option here: the page locks park from the fault handler
// (page_state.h), and a ulock is a syscall, safe in a signal handler and with
// nothing to re-initialise after fork(). Elsewhere park() still sleeps 100 us.
#include <atomic>
#include <climits>
#include <cstdint>
#include <ctime>
#include <unistd.h>
#if defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#elif defined(__APPLE__)
extern "C" int __ulock_wait(uint32_t operation, void* addr, uint64_t value, uint32_t timeout_us);
extern "C" int __ulock_wake(uint32_t operation, void* addr, uint64_t wake_value);
#endif

namespace smash {

#if defined(__linux__)
// smash's own futex calls, made with the system call instruction where
// there is one for the ISA. libc's syscall() is libsmash's own function
// since the port of upstream #148: it pins the page under the word of a
// futex call that sleeps, which first asks whether the word is on a page
// of smash's. These words never are, and the question cost every park of
// a Spinlock a probe of the external table: larson 140 -> 134 M ops/s.
inline long futexRaw(void* word, int op, uint32_t val, const struct timespec* ts) {
#if defined(__x86_64__)
    long ret;
    register long r10 __asm__("r10") = reinterpret_cast<long>(ts);
    register long r8 __asm__("r8") = 0;
    register long r9 __asm__("r9") = 0;
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(static_cast<long>(SYS_futex)), "D"(word), "S"(static_cast<long>(op)),
                       "d"(static_cast<long>(val)), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return ret;
#elif defined(__aarch64__)
    register long x8 __asm__("x8") = SYS_futex;
    register long x0 __asm__("x0") = reinterpret_cast<long>(word);
    register long x1 __asm__("x1") = op;
    register long x2 __asm__("x2") = val;
    register long x3 __asm__("x3") = reinterpret_cast<long>(ts);
    register long x4 __asm__("x4") = 0;
    register long x5 __asm__("x5") = 0;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
#else
    return syscall(SYS_futex, word, op, val, ts, nullptr, 0);
#endif
}
#endif

// Sleeps while `word` holds `expected`.
#if defined(__APPLE__)
// <sys/ulock.h> is not in the SDK; these are its values.
inline constexpr uint32_t kUlCompareAndWait = 1;
inline constexpr uint32_t kUlfWakeAll = 0x00000100;
inline constexpr uint32_t kUlfNoErrno = 0x01000000;
#endif

inline void park(std::atomic<uint32_t>& word, uint32_t expected) {
#if defined(__linux__)
    futexRaw(&word, FUTEX_WAIT_PRIVATE, expected, nullptr);
#elif defined(__APPLE__)
    (void)__ulock_wait(kUlCompareAndWait | kUlfNoErrno, &word, expected, 0);
#else
    if (word.load(std::memory_order_acquire) == expected) usleep(100);
#endif
}

// Sleeps while `word` holds `expected`, for at most `timeout_ms` (0: no
// limit). Without a futex it sleeps 100 us, as park() does.
inline void parkFor(std::atomic<uint32_t>& word, uint32_t expected, uint64_t timeout_ms) {
#if defined(__linux__)
    if (timeout_ms == 0) {
        park(word, expected);
        return;
    }
    struct timespec ts;
    ts.tv_sec = static_cast<time_t>(timeout_ms / 1000);
    ts.tv_nsec = static_cast<long>(timeout_ms % 1000) * 1000000L;
    futexRaw(&word, FUTEX_WAIT_PRIVATE, expected, &ts);
#elif defined(__APPLE__)
    // Microseconds, 0 = no limit; anything past ~71 minutes waits that long.
    const uint64_t us = timeout_ms * 1000;
    const uint32_t t = us == 0 ? 0 : (us > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(us));
    (void)__ulock_wait(kUlCompareAndWait | kUlfNoErrno, &word, expected, t);
#else
    (void)timeout_ms;
    park(word, expected);
#endif
}

// The same with the limit in nanoseconds (never 0: at least one), for a
// sleep that has to end at a time: the coordinator's between ticks.
inline void parkForNs(std::atomic<uint32_t>& word, uint32_t expected, uint64_t timeout_ns) {
    if (timeout_ns == 0) timeout_ns = 1;
#if defined(__linux__)
    struct timespec ts;
    ts.tv_sec = static_cast<time_t>(timeout_ns / 1000000000ull);
    ts.tv_nsec = static_cast<long>(timeout_ns % 1000000000ull);
    futexRaw(&word, FUTEX_WAIT_PRIVATE, expected, &ts);
#elif defined(__APPLE__)
    const uint64_t us = timeout_ns / 1000 + 1;
    (void)__ulock_wait(kUlCompareAndWait | kUlfNoErrno, &word, expected,
                       us > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(us));
#else
    (void)timeout_ns;
    park(word, expected);
#endif
}

// Wakes up to `count` threads parked on `word`.
inline void unpark(std::atomic<uint32_t>& word, int count) {
#if defined(__linux__)
    futexRaw(&word, FUTEX_WAKE_PRIVATE, static_cast<uint32_t>(count), nullptr);
#elif defined(__APPLE__)
    // A ulock wakes one waiter or all of them.
    (void)__ulock_wake(kUlCompareAndWait | kUlfNoErrno | (count > 1 ? kUlfWakeAll : 0), &word, 0);
#else
    (void)word;
    (void)count;
#endif
}

}  // namespace smash
