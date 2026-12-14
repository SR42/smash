// smash/src/sysguard/darwin_wrappers.cpp — generated syscall-guard interposers
// for macOS: every libsystem_kernel function tools/sysguard/gen_darwin.py
// describes and smash had no wrapper for (src/sysguard/gen/darwin_fns.inc).
//
// One template instance per function, typed from the function's own SDK
// prototype (no prototype is spelled out here): it pins what the function's
// description says the kernel touches (sysguard::Guard, id = the function's
// table index), then calls the original. DYLD's __interpose rewrites other
// images' calls to the wrapper; this image's own call reaches the original.
#if defined(__APPLE__)
#include <cerrno>
#include <cstdint>
#include <type_traits>

#include "sysguard/darwin_headers.h"
#include "sysguard/sysguard.h"

#pragma clang diagnostic ignored "-Wdeprecated-declarations"

namespace {

struct Interpose {
    const void* replacement;
    const void* original;
};

template <class T>
inline uint64_t sgU(T v) {
    if constexpr (std::is_pointer_v<T>)
        return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(v));
    else if constexpr (std::is_integral_v<T> || std::is_enum_v<T>)
        return static_cast<uint64_t>(v);
    else
        return 0;  // a struct passed by value: not memory the guard pins
}

template <auto Fn, long Id>
struct Wrap;
template <class R, class... A, R (*Fn)(A...), long Id>
struct Wrap<Fn, Id> {
    static_assert(sizeof...(A) <= 8, "the guard takes at most eight arguments");
    static R call(A... a) {
        smash::sysguard::Guard g;
        if (!smash::sysguard::fromSmash(__builtin_return_address(0))) {
            const uint64_t v[8] = {sgU(a)...};
            const int saved = errno;
            g.enter(Id, v);
            errno = saved;
        }
        return Fn(a...);
    }
};

}  // namespace

// Weak imports: the SDK can declare functions an older macOS does not have
// (aio_readv); a strong reference to one makes dyld refuse to load libsmash.
// Missing, the original is NULL and the wrapper is never installed.
#define SG_STR(x) #x
#define SG_DARWIN_FN(name, id)                                                         \
    _Pragma(SG_STR(weak name))                                                         \
    __attribute__((used, section("__DATA,__interpose"))) static const Interpose      \
        sg_interpose_##name = {reinterpret_cast<const void*>(&Wrap<&::name, id>::call), \
                               reinterpret_cast<const void*>(&::name)};
#define SG_DARWIN_NR(name, id)  // hand-written in src/smash_heap.cpp
// name$NOCANCEL, with name's prototype and description. libSystem's own
// dylibs call these across images, through their stubs, so DYLD's
// __interpose rewrites them like any other call: libsystem_c's stdio fills
// and drains stream buffers with read$NOCANCEL / write$NOCANCEL (__sread /
// __swrite), and a call blocked there past the cold timeout had its buffer
// reclaimed under it (EFAULT, issue #186). The guard pins the buffer for the
// whole call, whatever stdio function made it.
#define SG_DARWIN_NC(name, id)                                                             \
    extern "C" decltype(::name) sg_nc_##name __asm__("_" #name "$NOCANCEL");               \
    _Pragma(SG_STR(weak sg_nc_##name))                                                     \
    __attribute__((used, section("__DATA,__interpose"))) static const Interpose          \
        sg_interpose_nc_##name = {reinterpret_cast<const void*>(&Wrap<&sg_nc_##name, id>::call), \
                                  reinterpret_cast<const void*>(&sg_nc_##name)};
#include "sysguard/gen/darwin_fns.inc"

#endif
