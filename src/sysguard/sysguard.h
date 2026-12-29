// smash/src/sysguard/sysguard.h — one guard for every syscall's user memory.
//
// A kernel access to a smash page that is COMPRESSED (PROT_NONE) or
// ACTIVE_MONITORING (PROT_READ) never reaches smash's fault handler: the
// kernel returns EFAULT (or MACH_RCV_INVALID_DATA), and for operations that
// consume something before writing user memory (a receive, a dequeued
// event, passed descriptors) whatever was consumed is lost. See
// agents/syscall-compat.md.
//
// sysguard::Guard makes every page the kernel will touch plain resident,
// writable memory for the duration of the call, using the compressor's page
// pin (CompressorThread::pinWaitPage): pinned pages are never compressed or
// protected. What to pin comes from a generated, per-syscall description of
// the arguments (src/sysguard/gen/*.inc, from syzkaller's descriptions on
// Linux): which arguments are pointers, what they point to, nested pointers
// at fixed offsets (msghdr -> iovec[] -> buffers, argv -> strings), and where
// each length comes from. The walk follows nested pointers through any
// memory (stack, globals, foreign heaps); only smash pages are pinned. A
// smash pointee with no length is pinned to the end of its heap object
// (smash knows every object's bounds), a string up to its NUL.
//
// Commands the description does not know (an unknown ioctl, setsockopt
// option, fcntl cmd) fall back to: the ioctl command's encoded argument size,
// and otherwise every argument that points into smash memory pinned to the
// end of its object.
//
// Reads of user structures go through fault-safe loads (Guard::load): a bad
// pointer the kernel would answer with EFAULT is skipped, never a crash.
#pragma once

#include <cstddef>
#include <cstdint>

namespace smash {
namespace sysguard {

// SMASH_SYSGUARD=0 turns the guard off (A/B runs, negative controls).
bool enabled();

// macOS: the id smash's ioctl interposer passes (the fallback decodes the
// argument size the command encodes). Matches gen::kIoctlNr.
inline constexpr long kDarwinIoctlNr = -2;

// Hooks into smash, installed by the heap when it publishes its VmRegion
// (the guard does nothing before):
//   contains  VmRegion::contains: is addr a smash page?
//   pin       CompressorThread::pinWaitPage: pin the page under addr
//             (plain resident and writable until unpinned); its index out
//   unpin     CompressorThread::unpinWaitPage
//   bounds    SmashHeap::objectBounds: [lo, hi) of the heap object holding addr
using IsSmashFn = bool (*)(uintptr_t addr);
using PinFn = bool (*)(uintptr_t addr, size_t* idx);
using UnpinFn = void (*)(size_t idx);
using ObjectBoundsFn = bool (*)(uintptr_t addr, uintptr_t* lo, uintptr_t* hi);
//   settled   is the smash page under addr plain resident (PageState::ACTIVE)?
//             A pinned page that is not (its settle failed) gets a touch.
//   own_faults make sure smash's SIGSEGV handler is installed (re-claim it if
//             the app replaced it) and say whether it is: probe loads of
//             foreign memory need it.
//   stack_top  the calling thread's stack top (smash::threadStackBase)
using SettledFn = bool (*)(uintptr_t addr);
using OwnFaultsFn = bool (*)();
using StackTopFn = uintptr_t (*)();
//   smash_thread  is the calling thread one of smash's own (the compressor)? Its
//             calls reach the wrappers through libraries (fopen -> sysconf ->
//             getrlimit), past fromSmash's return-address check, and must not pin.
using SmashThreadFn = bool (*)();
//   resettle  a pinned page the guard's read-touch left unsettled (PROT_READ,
//             its settle failed): under the page lock, leave it if it is free
//             (EMPTY), else settle it again (CompressorThread::
//             resettlePinnedPage). kResettleDone: settled; kResettleFree: free,
//             the kernel has no business there; kResettleRetry: still failing.
inline constexpr int kResettleDone = 0, kResettleFree = 1, kResettleRetry = 2;
using ResettleFn = int (*)(uintptr_t addr);
//   pin_run   pin n consecutive pages from the page address page, all of them
//             smash's own arena, in one step (CompressorThread::pinWaitRun).
//             True: every one is pinned, indices *first.. (*settled: and
//             settled); false: none is pinned (the guard goes page by page).
//   unpin_run undo it (and any pins with consecutive indices)
using PinRunFn = bool (*)(uintptr_t page, size_t n, size_t* first, bool* settled);
using UnpinRunFn = void (*)(size_t first, size_t n);
struct Hooks {
    IsSmashFn contains;
    PinFn pin;
    UnpinFn unpin;
    ObjectBoundsFn bounds;
    SettledFn settled;
    OwnFaultsFn own_faults;
    StackTopFn stack_top;
    SmashThreadFn smash_thread;
    ResettleFn resettle = nullptr;
    PinRunFn pin_run = nullptr;
    UnpinRunFn unpin_run = nullptr;
};
void install(const Hooks& h);

// True if the return address ra is inside libsmash itself. smash's own
// syscalls (the compressor's mprotect / uffd ioctls, the fault handler's
// restores) go through the same interposed functions and must not be
// guarded: pinning takes the page lock they may already hold. Computed once
// when the heap publishes its hooks; false until then.
bool fromSmash(const void* ra);

// Could any 8-byte word at p + a multiple of 4, inside [p, p + n), be a user
// pointer? The memory must be readable. Exposed for tests/sysguard_scan_test.cpp.
bool holdsPlausibleWord(uintptr_t p, size_t n);

struct Stats {
    uint64_t calls;          // guarded calls that had a table entry
    uint64_t fallback;       // calls handled by the fallback (no matching variant)
    uint64_t pinned_pages;   // page pins taken
    uint64_t overflow;       // pins that did not fit (pages write-touched instead)
    uint64_t bad_ptr;        // pointers whose probe load faulted
    uint64_t unbounded;      // smash pointees with neither a length nor object bounds
    uint64_t fd_checks;      // fds classified (fstat) for a variant that applies to one kind of fd
    uint64_t fd_skipped;     // variant walks stopped: the fd cannot be the variant's kind
};
Stats stats();

class Guard {
public:
    Guard() = default;
    ~Guard() { release(); }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;

    // Pin everything syscall nr (the kernel's number on this arch) will touch,
    // given its raw arguments in the kernel's order (up to eight; unused ones 0).
    void enter(long nr, const uint64_t a[8]);

    // Pin smash pages under [p, p + len).
    void pinRange(uintptr_t p, size_t len);
    // Pin a NUL-terminated string (up to and including its NUL).
    void pinString(uintptr_t p);
    // Pin from p to the end of its smash object (or len bytes, if smaller).
    void pinObject(uintptr_t p, size_t len_or_max);
    // Would pinObject(p, len_or_max) pin a smash page this guard has not
    // pinned yet?
    bool wouldPinNew(uintptr_t p, size_t len_or_max);
    // Conservative: pin [p, p + len) and every smash object a pointer-aligned
    // word in it points to, following pointers found in those objects up to
    // depth levels. For structures the descriptions cannot see into (libc's
    // opaque posix_spawn_file_actions_t, holding malloc'd paths).
    void scan(uintptr_t p, size_t len, int depth);

    void release();
    size_t pinnedPages() const { return pinned_; }

    // Read w (1, 2, 4, 8) bytes of user memory at addr; false (never a
    // crash) if it cannot be read. See sysguard.cpp.
    bool load(uintptr_t addr, unsigned w, uint64_t* out);

private:
    int faults_ = 0;  // 0: not asked yet this call, 1: probes are safe, 2: not
    void pinPage(uintptr_t page_addr, uintptr_t a_byte);
    bool pinnedHere(uintptr_t page) const;
    bool pinRun(uintptr_t p, size_t n);
    void settlePage(uintptr_t a_byte);
    // [lo, lo + n) of what pinObject(p, len) pins (before the smash-page filter).
    void extent(uintptr_t p, size_t len, uintptr_t* lo, size_t* n);
    struct Run {
        size_t first;  // page index
        size_t n;
        uintptr_t page;  // the first page's address
    };
    static constexpr int kInlineRuns = 32;
    Run inline_[kInlineRuns];
    Run* runs_ = inline_;
    size_t cap_ = kInlineRuns;
    size_t nruns_ = 0;
    size_t pinned_ = 0;
    friend struct Walker;
};

// Called first thing by smash's SIGSEGV/SIGBUS handler: if the fault is a
// probe load, redirect it to the probe's failure return. Async-signal-safe.
bool probeFixup(void* ucontext);

}  // namespace sysguard
}  // namespace smash
