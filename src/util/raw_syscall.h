// smash/src/util/raw_syscall.h - the system call instruction itself.
//
// syscall() is libsmash's own function (linux_syscall_wrappers.cpp), and
// inside libsmash a call by that name binds to it. For most numbers that is
// harmless: it makes the call. For the five that change the memory map (mmap,
// munmap, mremap, madvise, mprotect) it runs the wrapper of the libc function,
// which settles the *application's* memory first: smash's own call would
// restore the pages it is about to drop, or wait for a page lock its thread
// holds, and the wrapper's own call would come back to the wrapper. So smash
// makes those five with mapSyscall(), never with syscall().
//
// (Upstream tells its own calls by their return address. A call in tail
// position has its caller's: `return syscall(SYS_madvise, ...)` in the madvise
// wrapper returns to the application.)
#pragma once

#if defined(__linux__)
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <sys/syscall.h>
#include <type_traits>
#include <unistd.h>

namespace smash {

#if defined(__x86_64__) || defined(__aarch64__)
// The kernel's own result: -errno in [-4095, -1].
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
// ...and as libc's syscall() returns it: -1 and errno.
inline long syscallResult(long r) {
    if (static_cast<unsigned long>(r) > static_cast<unsigned long>(-4096L)) {
        errno = static_cast<int>(-r);
        return -1;
    }
    return r;
}
#endif

namespace detail {
template <class T>
inline long syscallArg(T v) {
    if constexpr (std::is_same_v<T, std::nullptr_t>) return 0;
    else if constexpr (std::is_pointer_v<T>) return reinterpret_cast<long>(v);
    else return static_cast<long>(v);
}
#if defined(__x86_64__) || defined(__aarch64__)
// Out of line: the block path (LargeAlloc::deallocate) usually makes no system
// call. No speed is claimed for it: 64 and 320 KiB churn moves by up to 6 ns with
// where the linker puts that path (agents/performance.md, "smash's own map calls").
__attribute__((noinline)) inline long mapSyscall6(long nr, long a, long b, long c, long d, long e, long f) {
    return syscallResult(rawSyscall6(nr, a, b, c, d, e, f));
}
#endif
}  // namespace detail

// syscall(nr, ...) for smash's own mmap, munmap, mremap, madvise and mprotect.
template <class... A>
inline long mapSyscall(long nr, A... args) {
    static_assert(sizeof...(A) <= 6);
    const long v[6] = {detail::syscallArg(args)...};
#if defined(__x86_64__) || defined(__aarch64__)
    return detail::mapSyscall6(nr, v[0], v[1], v[2], v[3], v[4], v[5]);
#else
    return ::syscall(nr, v[0], v[1], v[2], v[3], v[4], v[5]);   // libc's: not wrapped here
#endif
}

}  // namespace smash
#endif  // __linux__
