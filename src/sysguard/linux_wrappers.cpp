// smash/src/sysguard/linux_wrappers.cpp — generated syscall-guard wrappers
// for glibc's syscall functions smash had no wrapper for
// (tools/sysguard/linux_bindings.txt). Each one pins the user memory its
// syscall's description says the kernel touches (sysguard::Guard), then
// calls libc.
//
// No libc header that declares these functions may be included here: every
// wrapper is declared long f(long a0, ..., long a5) and passes the six
// argument registers through unchanged (ABI-correct on x86-64 and aarch64
// Linux for integer / pointer arguments, variadic ones included).
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <dlfcn.h>
#include <sys/syscall.h>

#include "sysguard/sysguard.h"

#define SG_EXPORT extern "C" __attribute__((visibility("default")))

namespace {

using RealFn = long (*)(long, long, long, long, long, long);

// Resolve libc's function: the given symbol version, or the default one.
RealFn resolve(std::atomic<RealFn>& real, const char* name, const char* ver) {
    RealFn f = real.load(std::memory_order_acquire);
    if (f) return f;
    void* p = ver ? dlvsym(RTLD_NEXT, name, ver) : nullptr;
    if (!p) p = dlsym(RTLD_NEXT, name);
    f = reinterpret_cast<RealFn>(p);
    if (f) real.store(f, std::memory_order_release);
    return f;
}

long sgCall(std::atomic<RealFn>& real, const char* name, const char* ver, long nr, const uint64_t* g, long a0,
            long a1, long a2, long a3, long a4, long a5, const void* ra) {
    RealFn f = resolve(real, name, ver);
    if (!f) {
        errno = ENOSYS;
        return -1;
    }
    smash::sysguard::Guard sg;
    if (!smash::sysguard::fromSmash(ra)) {
        const int saved = errno;
        sg.enter(nr, g);
        errno = saved;
    }
    return f(a0, a1, a2, a3, a4, a5);
}

}  // namespace

#include "sysguard/gen/linux_wrappers.inc"

#endif
