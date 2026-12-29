// smash/src/linux_syscall_wrappers.cpp - Linux LD_PRELOAD syscall interposition
//
// On Linux, kernel syscalls access userspace buffers directly without
// triggering SIGSEGV. When Smash marks pages PROT_NONE (compressed) or
// PROT_READ (monitoring), kernel syscalls on those buffers return EFAULT.
//
// We interpose on syscalls that read/write userspace buffers and warm+pin
// each Smash-managed page before calling the real syscall.
//
// Real function pointers are resolved lazily via dlsym(RTLD_NEXT) on
// first call. This avoids the early-init crash where glibc calls
// read/write/poll before constructors run. A recursion guard falls
// back to raw syscall() if dlsym itself triggers our wrappers — safe
// because Smash hasn't started yet during early init.

#ifdef __linux__

// _GNU_SOURCE is needed for `struct statx` in <sys/stat.h>.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include "smash_heap.h"
#include "vm/syscall_compat.h"
#include "external_track.h"
#include "wait_pin.h"
#include "util/fd_guard.h"

#include <atomic>
#include <dlfcn.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/syscall.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/random.h>
#include <sys/ioctl.h>
#include <linux/types.h>
#include <linux/userfaultfd.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/xattr.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <sys/sendfile.h>
#include <sys/prctl.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/mman.h>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <unistd.h>
#include <limits.h>
#include <malloc.h>

// Recursion guard: if dlsym triggers one of our wrappers, skip the
// dlsym attempt and let the wrapper fall through to raw syscall().
// This is safe because during early init no pages are compressed.
// Per thread: a process-wide flag made one thread's dlsym() hide another
// thread's first call to a different wrapper, which then ran unresolved (a
// raw syscall with no EFAULT retry, or MAP_FAILED from mmap) -- the norm, not
// the exception, when 128 threads start together.
static __attribute__((tls_model("initial-exec"))) constinit thread_local bool t_resolving_syscalls = false;

// Global disable: SMASH_NO_SYSCALL_WRAP=1 makes all wrappers pass-through
static const bool g_syscall_wrap_disabled = [] {
    const char* v = std::getenv("SMASH_NO_SYSCALL_WRAP");
    return v && v[0] == '1';
}();

// Lazy-resolve a real function pointer via dlsym(RTLD_NEXT). Only a dlsym
// recursion on this same thread leaves the pointer nullptr, so the caller
// falls through to its raw syscall() path. The resolved pointer is kept in an
// atomic (every thread may race to write it); `real_name` is this call's copy.
#define SMASH_LAZY_RESOLVE(fn_type, name) \
    static std::atomic<fn_type> real_##name##_slot{nullptr}; \
    fn_type real_##name = real_##name##_slot.load(std::memory_order_relaxed); \
    if (__builtin_expect(!real_##name, 0)) { \
        if (!t_resolving_syscalls) { \
            t_resolving_syscalls = true; \
            real_##name = reinterpret_cast<fn_type>(dlsym(RTLD_NEXT, #name)); \
            t_resolving_syscalls = false; \
            if (real_##name) real_##name##_slot.store(real_##name, std::memory_order_relaxed); \
        } \
    }

// Passthrough macro: if syscall wrapping disabled or real not resolved, call through
#define SMASH_PASSTHROUGH_IF_DISABLED(name, ...) \
    if (g_syscall_wrap_disabled && real_##name) return real_##name(__VA_ARGS__)

// SIGSEGV and SIGBUS are never blocked. smash restores a compressed page from
// its fault handler, and a synchronous fault on a thread that has the signal
// blocked is not delivered: the kernel puts the action back to SIG_DFL and
// kills the process. Three ordinary ways to get there, each measured on a
// 2 MiB malloc'd block that had been compressed:
//   - a thread started while its creator had every signal blocked (how
//     jemalloc starts its background thread, and what any library does that
//     wants signals handled elsewhere);
//   - a handler installed with sigfillset(&sa.sa_mask);
//   - a handler that runs during sigsuspend/ppoll/pselect/epoll_pwait with
//     everything but its own signal blocked.
// So every mask an application hands to libc loses the two (from upstream
// #127 for pthread_sigmask and sigprocmask; the rest is this branch's).
// Blocking a synchronous fault cannot postpone it, so what changes for the
// application is that a SIGSEGV or SIGBUS sent with kill() is not held
// pending, and that the mask it reads back lacks them. A mask set by a raw
// system call is not seen here.
struct FaultSignalsKept {
    sigset_t copy;
    const sigset_t* set;
    explicit FaultSignalsKept(const sigset_t* s) : set(s) {
        if (s && (sigismember(s, SIGSEGV) == 1 || sigismember(s, SIGBUS) == 1)) {
            copy = *s;
            sigdelset(&copy, SIGSEGV);
            sigdelset(&copy, SIGBUS);
            set = &copy;
        }
    }
};

// Check if ANY part of a buffer range is in Smash-managed memory.
// Only return true if the buffer actually needs warming.
static inline bool bufferInHeap(const void* buf, size_t len, smash::VmRegion* vm) {
    if (!vm || !buf || !len) return false;
    auto base = reinterpret_cast<uintptr_t>(buf);
    // Check first and last page of buffer
    return vm->contains(base) || vm->contains(base + len - 1);
}

// Helper: check if any iovec buffer is in Smash-managed memory
static inline bool iovecInHeap(const struct iovec* iov, int iovcnt, smash::VmRegion* vm) {
    if (!vm || !iov || iovcnt <= 0) return false;
    for (int i = 0; i < iovcnt; ++i) {
        if (bufferInHeap(iov[i].iov_base, iov[i].iov_len, vm))
            return true;
    }
    return false;
}

// Use explicit visibility attribute - pragma doesn't work with -fvisibility=hidden
#define SMASH_VISIBLE __attribute__((visibility("default")))

// ── Buffered-I/O helpers ────────────────────────────────────────────────────
// Defined outside the extern "C" block below: a template cannot have C
// linkage, and both of these are file-scope statics used only from the
// wrappers.
static inline void warmGlibcFileBuffer(FILE* stream, smash::VmRegion* vm) {
    if (!stream || !vm) return;
    char* base = stream->_IO_buf_base;
    char* end  = stream->_IO_buf_end;
    if (base && end > base) {
        size_t sz = static_cast<size_t>(end - base);
        if (bufferInHeap(base, sz, vm)) {
            smash::vm::warmPages(base, sz, vm);
        }
    }
}

// A freshly opened FILE has no buffer yet: glibc allocates it lazily, inside
// the first read, with malloc -- so under smash it could land on a page the
// compressor already owns. Since 2026-10-15 that allocation goes to the
// system allocator (StdioBufferCaller, smash_heap.h), so this retry is left
// for a buffer the program supplies with setvbuf and for reads straight into
// the caller's buffer. Warming before delegating cannot help, because
// _IO_buf_base is still null at that point, and glibc's internal read is
// intra-libc, so the read() wrapper never sees the kernel's EFAULT either. The
// error reaches the application as a failed stream.
//
// Measured before this existed: fgets over /proc/self/maps returned 0 lines
// with ferror set and errno EFAULT once the compressor had run, while a raw
// read(2) into a heap buffer of the same size succeeded -- that asymmetry is
// the whole bug, since raw read goes through the EFAULT retry and stdio does
// not (test_stdio_after_compression).
//
// After the failed call the buffer DOES exist, so warm it and retry. The same
// retry covers a buffer that already existed but went cold while the call was
// blocked -- a program waiting in fgets(stdin) longer than the cold timeout --
// since warming before the call cannot keep a page warm through a long read.
//
// A retry is only correct when the failed call moved nothing, and each caller
// has to establish that precisely (test_stdio_partial_retry):
//   - fread/fwrite count whole items, so an 8 KiB item half-written before the
//     EFAULT returned 0 and was written again in full, duplicating 4096 bytes.
//     They pass size 1 and scale the result, so progress is counted in bytes.
//   - A failed flush makes glibc reset its write pointers, discarding bytes an
//     EARLIER call had accepted. fwrite therefore never retries when output
//     was pending, or a zero-progress call turns glibc's error into a success
//     with a hole in the output.
//   - fgets returns NULL whether or not it consumed part of a line; see its
//     wrapper for how it keeps the retry to a call that consumed nothing.

extern "C" {   // (defined inside the block of wrappers, further down)
static inline void holdArenaRange(smash::VmRegion* vm, const void* addr, size_t len, int bits, bool set);
static inline void guardRange(smash::VmRegion* vm, void* addr, size_t len, int bits);
}

// ── What a call holds for its length ─────────────────────────────────
// Every page of the ranges added stays out of the compressor's reach until
// the object goes: a wait pin on each (CompressorThread::pinWaitPage), as a
// blocked thread's futex word has. For memory the kernel, or a child that
// cannot take a fault, reads or writes while this thread is inside one call:
// posix_spawn's arguments (SpawnPins, further down), and the caller's buffer
// of a stream read or write that glibc hands to the kernel as it is.
namespace {
class CallPins {
public:
    CallPins() = default;
    CallPins(const CallPins&) = delete;
    CallPins& operator=(const CallPins&) = delete;
    // (Inline down to the test: an fread that holds nothing paid 2.6 ns
    // for the call.)
    [[gnu::always_inline]] ~CallPins() {
        if (nruns_) [[unlikely]] unpinAll();
    }
    // Every page of [p, p+len) that is smash's: held, and accessible now.
    // `guessed`: the length is a guess at an object whose size the caller
    // does not know (an ioctl's nested structure). A page past the first
    // whose hold is refused is then left alone, and the walk ends: it may be
    // a freed page, and a write to a freed page that has been dropped gives
    // it a frame the allocator knows nothing of (the defect of upstream
    // #189).
    void add(const void* p, size_t len, bool written = false, bool guessed = false) {
        if (!p || !len || !smash::waitpin::onSmashMemory(p, guessed ? 1 : len)) return;
        const smash::WaitPinFn pin = smash::g_smash_wait_pin.load(std::memory_order_acquire);
        const smash::WaitUnpinFn unpin = smash::g_smash_wait_unpin.load(std::memory_order_acquire);
        const auto lo = reinterpret_cast<uintptr_t>(p);
        const uintptr_t hi = lo + len - 1;
        for (uintptr_t a = lo;;) {
            size_t idx = 0;
            const bool got = pin && unpin && pin(a, &idx);
            if (got && !note(idx)) unpin(idx);
            if (guessed && !got && a != lo) break;
            // In user mode, once: a page that is ACTIVE can still have a
            // protection on it from before the hold (pinWaitPage), and where
            // the holds are switched off (SMASH_WAIT_PIN=0) or the table
            // below is full, this is all there is.
            if (written) smash::vm::touchByteWritable(a);
            else (void)*reinterpret_cast<const volatile char*>(a);
            const uintptr_t next = (a | (smash::kPageSize - 1)) + 1;
            if (next > hi || next < a) break;
            a = next;
        }
    }
    void str(const char* s) {
        if (s && smash::waitpin::onSmashMemory(s, 1)) add(s, strlen(s) + 1);
    }
    void strv(char* const* v) {
        if (!v) return;
        size_t n = 0;
        while (v[n]) ++n;
        add(v, (n + 1) * sizeof(char*));
        for (size_t i = 0; i < n; ++i) str(v[i]);
    }

private:
    [[gnu::noinline]] void unpinAll() {
        const smash::WaitUnpinFn unpin = smash::g_smash_wait_unpin.load(std::memory_order_acquire);
        if (!unpin) return;
        for (int r = 0; r < nruns_; ++r)
            for (size_t k = 0; k < run_[r].n; ++k) unpin(run_[r].first + k);
    }
    // Runs of consecutive page indices: a list of any length is one run.
    bool note(size_t idx) {
        if (nruns_ && run_[nruns_ - 1].first + run_[nruns_ - 1].n == idx) {
            ++run_[nruns_ - 1].n;
            return true;
        }
        if (nruns_ > 0 && idx >= run_[nruns_ - 1].first && idx < run_[nruns_ - 1].first + run_[nruns_ - 1].n) {
            // The page the run ends on, again (two strings on one page):
            // one hold is enough, and it is the run's.
            return false;
        }
        if (nruns_ == kRuns) return false;
        run_[nruns_++] = {idx, 1};
        return true;
    }
    static constexpr int kRuns = 64;
    struct Run { size_t first, n; };
    Run run_[kRuns];
    int nruns_ = 0;
};
}  // namespace

// ── A stream's buffer that is the program's ──────────────────────────
// glibc moves a stream's data with read() and write() calls of its own,
// which no wrapper sees, from every stdio function there is. The buffer it
// allocates itself is the system allocator's (StdioBufferCaller). One the
// program gives it with setvbuf, setbuffer or setbuf is the program's
// memory, and so is the one byte inside the FILE that an unbuffered stream
// reads into (in full mode a FILE is a small object of smash's). A call
// that blocks in the kernel, a getline on a pipe with nothing in it, sits
// there past the cold floor; the page is made inaccessible under it, and
// when the data comes the kernel's copy fails: EFAULT, the stream's error
// flag, a line lost. Measured on a 1 MiB setvbuf buffer: getline failed in
// both modes; fgets and fgetc got by on their wrappers' retry, which a
// terminal's read, having consumed its line, would not survive.
//
// So the buffer is held from the call that makes it the stream's until the
// call that ends that (fclose, pclose, fcloseall, freopen, the next
// setvbuf), as a range under a rule of the kernel's is held
// (CompressorThread::holdRange, hold::kStdio; from upstream #185, which pins
// with its syscall guard). A hold and not a count of waiters, so a fork
// child, which has the stream too, has the hold too.
//
// The hold is a bit per page and two streams' buffers can share a page (two
// small ones in a slab span, two halves of one block), so the streams are
// kept in a table and a release leaves alone the pages another stream's
// buffer is on. Its lock is in the fork lock set. The table is taken out of
// only by this file's wrappers: a stream closed some other way (exit, a
// FILE* that popen made and nobody pcloses) keeps its entry until the
// address is a stream's again, and its hold until the buffer is freed.
// More than kMax streams at once with buffers of the program's: the rest
// are held until their buffer is freed.
namespace {
constexpr int kIoUnbuffered = 0x0002;   // libio's _IO_UNBUFFERED

class StreamHolds {
public:
    static constexpr int kMax = 128;
    static bool any() { return n_.load(std::memory_order_relaxed) != 0; }

    // f's buffer as it is now, if it is on memory of smash's: held, and
    // every page of it accessible. Called after the call that set it.
    static void attach(FILE* f) {
        smash::VmRegion* const vm = smash::g_smash_vm_region;
        if (!vm || !f) return;
        char* base = f->_IO_buf_base;
        char* end = f->_IO_buf_end;
        // (None yet: glibc allocates one at the first use. An unbuffered
        // stream's is there from its setvbuf on, the byte inside the FILE.)
        if (!base || end <= base) return;
        const size_t n = static_cast<size_t>(end - base);
        if (!bufferInHeap(base, n, vm)) return;
        const uintptr_t lo = reinterpret_cast<uintptr_t>(base);
        smash::g_stream_hold_lock.lock();
        for (Entry& e : tab_) {
            if (e.used) continue;
            e = {f, lo, lo + n, true};
            n_.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        smash::g_stream_hold_lock.unlock();
        // The entry first, the bits after: a release that runs between the
        // two either sees the entry and leaves a shared page alone, or has
        // cleared the page's bit before it is set here.
        guardRange(vm, base, n, smash::hold::kStdio);
        smash::vm::touchRangeWritable(base, n);   // (a state is not proof of a protection)
    }
    // Before the call that ends f's use of its buffer: the entry is no
    // longer f's (the address can be another stream's by the time the call
    // has returned) and still counts for the pages it covers. -1: none.
    static int detach(FILE* f) {
        if (!any()) return -1;
        int slot = -1;
        smash::g_stream_hold_lock.lock();
        for (int i = 0; i < kMax; ++i)
            if (tab_[i].used && tab_[i].owner == f) { tab_[i].owner = nullptr; slot = i; break; }
        smash::g_stream_hold_lock.unlock();
        return slot;
    }
    static int detachAll(int* out) {
        if (!any()) return 0;
        int n = 0;
        smash::g_stream_hold_lock.lock();
        for (int i = 0; i < kMax; ++i)
            if (tab_[i].used && tab_[i].owner) { tab_[i].owner = nullptr; out[n++] = i; }
        smash::g_stream_hold_lock.unlock();
        return n;
    }
    // The call failed and the stream still has its buffer.
    static void reattach(int slot, FILE* f) {
        if (slot < 0) return;
        smash::g_stream_hold_lock.lock();
        tab_[slot].owner = f;
        smash::g_stream_hold_lock.unlock();
    }
    // After that call: the hold ends on every page no other entry covers.
    static void release(int slot) {
        if (slot < 0) return;
        smash::VmRegion* const vm = smash::g_smash_vm_region;
        const uintptr_t pm = smash::kPageSize - 1;
        smash::g_stream_hold_lock.lock();
        uintptr_t lo = tab_[slot].lo & ~pm, hi = (tab_[slot].hi + pm) & ~pm;
        tab_[slot] = {};
        n_.fetch_sub(1, std::memory_order_relaxed);
        // Twice: a cut on one side can uncover an overlap on the other.
        for (int pass = 0; pass < 2; ++pass)
            for (const Entry& e : tab_) {
                if (!e.used || lo >= hi) continue;
                const uintptr_t a = e.lo & ~pm, b = (e.hi + pm) & ~pm;
                if (b <= lo || a >= hi) continue;
                if (a <= lo) lo = b;      // covers the front
                else hi = a;              // covers the back, or lies inside: keep what follows it held
            }
        // Under the lock: only bits are cleared (unholdRange), nothing is
        // restored, and an attach cannot put its entry in between.
        if (vm && lo < hi) holdArenaRange(vm, reinterpret_cast<void*>(lo), hi - lo, smash::hold::kStdio, false);
        smash::g_stream_hold_lock.unlock();
    }

private:
    struct Entry { FILE* owner; uintptr_t lo, hi; bool used; };
    static inline Entry tab_[kMax] = {};
    static inline std::atomic<int> n_{0};
};

// Does glibc hand an n-byte transfer on f to the kernel straight from or
// into the caller's memory? Its xsgetn and xsputn pass the buffer by for
// whole blocks once n is the buffer's size or more, and always for an
// unbuffered stream. A stream with no buffer yet: taken to be direct.
inline bool directIo(FILE* f, size_t n) {
    if (!f) return false;
    if (f->_flags & kIoUnbuffered) return true;
    const size_t bs = f->_IO_buf_base ? static_cast<size_t>(f->_IO_buf_end - f->_IO_buf_base) : 0;
    return bs < 128 || n >= bs;
}
}  // namespace

template <typename Op, typename NoProgress>
static inline auto retryStdioOnEfault(FILE* stream, Op op, NoProgress no_progress)
    -> decltype(op()) {
    auto ret = op();
    auto* vm = smash::g_smash_vm_region;
    if (!vm || !stream) return ret;
    for (int attempt = 0;
         attempt < 8 && no_progress(ret) && ferror(stream) && errno == EFAULT;
         ++attempt) {
        warmGlibcFileBuffer(stream, vm);
        clearerr(stream);
        errno = 0;
        ret = op();
    }
    return ret;
}

extern "C" {

SMASH_VISIBLE ssize_t read(int fd, void* buf, size_t count) {
    using fn_t = ssize_t(*)(int, void*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, read);
    if (!real_read) return syscall(SYS_read, fd, buf, count);
    SMASH_PASSTHROUGH_IF_DISABLED(read, fd, buf, count);
    // read() on a message socket is a receive (see peekedRecv).
    if (smash::vm::wantsPeekedRecv(fd, 0, smash::vm::inSmashRegion(buf, count)))
        return smash::vm::peekedRecv(
            [&] { return static_cast<ssize_t>(syscall(SYS_recvfrom, fd, buf, count, MSG_PEEK, nullptr, nullptr)); },
            [&] { smash::vm::walkPagesForFault(buf, count, smash::g_smash_vm_region); }, [] {},
            [&] { return real_read(fd, buf, count); });
    return smash::vm::fileIoWith1Buf(fd, buf, count, [&](size_t d) {
        return real_read(fd, static_cast<char*>(buf) + d, count - d);
    });
}

// ── _FORTIFY_SOURCE variants ────────────────────────────────────────────────
// glibc's fortify headers rewrite a call whose destination object size is known
// at compile time into the `__*_chk` alias: `read(fd, buf, n)` becomes
// `__read_chk(fd, buf, n, sizeof buf)`. The plain symbol is then never
// referenced, so interposing `read` alone misses the call and the EFAULT
// decompress-and-retry never runs — the kernel's EFAULT goes straight back to
// the application, which sees a spurious "Bad address".
//
// Not a corner case: _FORTIFY_SOURCE is on by default on Ubuntu, Fedora and
// RHEL, and any read into a fixed-size buffer qualifies. Measured with plain
// `gcc -O2` and no sanitizer, a read/pread/recv into a `char buf[4096]` emits
// __read_chk/__pread_chk/__recv_chk; only -U_FORTIFY_SOURCE brings the plain
// names back. Same lesson as the versioned aliases further down: a wrapper only
// wins if it is exported under the exact name the caller binds.
//
// TWO DELIBERATE LIMITS, both learned the hard way:
//
//  1. The EFAULT-retry family is wrapped; retryWith1Buf costs nothing unless
//     the syscall actually returns EFAULT. Of the proactive-warm functions,
//     __fgets_chk and __fread_chk are wrapped too (they route to the fgets /
//     fread wrappers, further down); libsmash itself references neither, so
//     smash's own fgets loop over /proc/self/maps (readVmaCount) does not pay
//     for them. __getcwd_chk is not wrapped.
//
//  2. Resolved EAGERLY below, never with dlsym at the call site. smash reads
//     /proc/self/pagemap with read(), which fortify turns into __read_chk, and
//     -Bsymbolic binds that to this wrapper — so a first-call dlsym lands on
//     the compressor's tick path. An earlier version that resolved lazily
//     stopped the instrumented build compressing at all (compressed=0), and
//     SMASH_NO_SYSCALL_WRAP=1 did not help because the dlsym ran before the
//     passthrough check.
static ssize_t (*g_real_read_chk)(int, void*, size_t, size_t) = nullptr;
static ssize_t (*g_real_pread_chk)(int, void*, size_t, off_t, size_t) = nullptr;
static ssize_t (*g_real_pread64_chk)(int, void*, size_t, off64_t, size_t) = nullptr;
static ssize_t (*g_real_recv_chk)(int, void*, size_t, size_t, int) = nullptr;
static ssize_t (*g_real_recvfrom_chk)(int, void*, size_t, size_t, int,
                                      struct sockaddr*, socklen_t*) = nullptr;
static int (*g_real_poll_chk)(struct pollfd*, nfds_t, int, size_t) = nullptr;
static int (*g_real_ppoll_chk)(struct pollfd*, nfds_t, const struct timespec*,
                               const sigset_t*, size_t) = nullptr;
static ssize_t (*g_real_readlink_chk)(const char*, char*, size_t, size_t) = nullptr;
static ssize_t (*g_real_readlinkat_chk)(int, const char*, char*, size_t, size_t) = nullptr;
static int (*g_real_getgroups_chk)(int, gid_t*, size_t) = nullptr;
static char* (*g_real_fgets_chk)(char*, size_t, int, FILE*) = nullptr;
static size_t (*g_real_fread_chk)(void*, size_t, size_t, size_t, FILE*) = nullptr;
static size_t (*g_real_fread_unlocked_chk)(void*, size_t, size_t, size_t, FILE*) = nullptr;
// libc's close, close_range, dup2 and dup3, for the wrappers that keep the
// program off smash's descriptors (further down). Resolved once, with the
// fortified aliases: a program's first close() is often in a fork child,
// where a dlsym can wait for a lock that a thread of the parent's held.
static int (*g_real_close)(int) = nullptr;
static int (*g_real_close_range)(unsigned int, unsigned int, int) = nullptr;
static int (*g_real_dup2)(int, int) = nullptr;
static int (*g_real_dup3)(int, int, int) = nullptr;

// Resolve one fortified alias, refusing any pointer that lands back inside
// libsmash. RTLD_NEXT is NOT trustworthy here: resolved from a constructor it
// returned our OWN versioned alias (__recv_chk@GLIBC_2.4, i.e. __recv_chk_24),
// so the wrapper tail-called itself. At -O3 that is a jump, not a call, so it
// span forever with no stack growth — two gdb backtraces caught the main thread
// in state R inside __recv_chk_24 and __readlink_chk_24. Take the pointers from
// an explicit libc handle instead, and keep the self-reference check as a
// belt: a null pointer just means the wrapper falls back to the plain syscall,
// which is correct, only without the fortified EFAULT retry.
static void* resolveFortified(void* libc, const char* name, const void* self_base) {
    void* p = libc ? dlsym(libc, name) : nullptr;
    if (!p) p = dlsym(RTLD_NEXT, name);
    if (!p) return nullptr;
    Dl_info info;
    if (dladdr(p, &info) && info.dli_fbase == self_base) return nullptr;
    return p;
}

// Priority 102: after alloc8 installs its wrappers (101), well before the
// compressor starts (201). The recursion guard mirrors SMASH_LAZY_RESOLVE's —
// dlsym allocates, and that allocation lands in smash's own malloc.
__attribute__((constructor(102)))
static void smash_resolve_fortified_syscalls() {
    smash::early::Window early_window;   // dlsym may calloc (glibc < 2.34)
    // Reads the executable: now, not at a mapping made after the program has
    // put itself under a system call filter.
    if (smash::ext::enabled()) (void)smash::ext::goText();
    t_resolving_syscalls = true;
    Dl_info self{};
    const void* self_base =
        dladdr(reinterpret_cast<void*>(&smash_resolve_fortified_syscalls), &self)
            ? self.dli_fbase : nullptr;
    void* libc = dlopen("libc.so.6", RTLD_LAZY | RTLD_NOLOAD);  // already mapped
    g_real_read_chk = reinterpret_cast<decltype(g_real_read_chk)>(resolveFortified(libc, "__read_chk", self_base));
    g_real_pread_chk = reinterpret_cast<decltype(g_real_pread_chk)>(resolveFortified(libc, "__pread_chk", self_base));
    g_real_pread64_chk = reinterpret_cast<decltype(g_real_pread64_chk)>(resolveFortified(libc, "__pread64_chk", self_base));
    g_real_recv_chk = reinterpret_cast<decltype(g_real_recv_chk)>(resolveFortified(libc, "__recv_chk", self_base));
    g_real_recvfrom_chk = reinterpret_cast<decltype(g_real_recvfrom_chk)>(resolveFortified(libc, "__recvfrom_chk", self_base));
    g_real_poll_chk = reinterpret_cast<decltype(g_real_poll_chk)>(resolveFortified(libc, "__poll_chk", self_base));
    g_real_ppoll_chk = reinterpret_cast<decltype(g_real_ppoll_chk)>(resolveFortified(libc, "__ppoll_chk", self_base));
    g_real_readlink_chk = reinterpret_cast<decltype(g_real_readlink_chk)>(resolveFortified(libc, "__readlink_chk", self_base));
    g_real_readlinkat_chk = reinterpret_cast<decltype(g_real_readlinkat_chk)>(resolveFortified(libc, "__readlinkat_chk", self_base));
    g_real_getgroups_chk = reinterpret_cast<decltype(g_real_getgroups_chk)>(resolveFortified(libc, "__getgroups_chk", self_base));
    g_real_fgets_chk = reinterpret_cast<decltype(g_real_fgets_chk)>(resolveFortified(libc, "__fgets_chk", self_base));
    g_real_fread_chk = reinterpret_cast<decltype(g_real_fread_chk)>(resolveFortified(libc, "__fread_chk", self_base));
    g_real_fread_unlocked_chk = reinterpret_cast<decltype(g_real_fread_unlocked_chk)>(
        resolveFortified(libc, "__fread_unlocked_chk", self_base));
    g_real_close = reinterpret_cast<decltype(g_real_close)>(resolveFortified(libc, "close", self_base));
    g_real_close_range = reinterpret_cast<decltype(g_real_close_range)>(resolveFortified(libc, "close_range", self_base));
    g_real_dup2 = reinterpret_cast<decltype(g_real_dup2)>(resolveFortified(libc, "dup2", self_base));
    g_real_dup3 = reinterpret_cast<decltype(g_real_dup3)>(resolveFortified(libc, "dup3", self_base));
    // Intentionally no dlclose: the handle is RTLD_NOLOAD on a library that is
    // never unloaded, and dropping the refcount buys nothing.
    t_resolving_syscalls = false;
}

SMASH_VISIBLE ssize_t __read_chk(int fd, void* buf, size_t count, size_t buflen) {
    if (!g_real_read_chk) return read(fd, buf, count);
    if (g_syscall_wrap_disabled) return g_real_read_chk(fd, buf, count, buflen);
    if (smash::vm::wantsPeekedRecv(fd, 0, smash::vm::inSmashRegion(buf, count)))
        return smash::vm::peekedRecv(
            [&] { return static_cast<ssize_t>(syscall(SYS_recvfrom, fd, buf, count, MSG_PEEK, nullptr, nullptr)); },
            [&] { smash::vm::walkPagesForFault(buf, count, smash::g_smash_vm_region); }, [] {},
            [&] { return g_real_read_chk(fd, buf, count, buflen); });
    return smash::vm::fileIoWith1Buf(fd, buf, count, [&](size_t d) {
        return g_real_read_chk(fd, static_cast<char*>(buf) + d, count - d, buflen - d);
    });
}
SMASH_VISIBLE ssize_t __read_chk_24(int fd, void* buf, size_t count, size_t buflen) {
    return __read_chk(fd, buf, count, buflen);
}
__asm__(".symver __read_chk_24,__read_chk@GLIBC_2.4");

SMASH_VISIBLE ssize_t __pread_chk(int fd, void* buf, size_t count, off_t offset,
                                  size_t buflen) {
    if (!g_real_pread_chk) return pread(fd, buf, count, offset);
    if (g_syscall_wrap_disabled) return g_real_pread_chk(fd, buf, count, offset, buflen);
    return smash::vm::fileIoWith1Buf(fd, buf, count, [&](size_t d) {
        return g_real_pread_chk(fd, static_cast<char*>(buf) + d, count - d,
                                offset + static_cast<off_t>(d), buflen - d);
    });
}
SMASH_VISIBLE ssize_t __pread_chk_24(int fd, void* buf, size_t count, off_t offset,
                                     size_t buflen) {
    return __pread_chk(fd, buf, count, offset, buflen);
}
__asm__(".symver __pread_chk_24,__pread_chk@GLIBC_2.4");

SMASH_VISIBLE ssize_t __pread64_chk(int fd, void* buf, size_t count, off64_t offset,
                                    size_t buflen) {
    if (!g_real_pread64_chk) return pread(fd, buf, count, static_cast<off_t>(offset));
    if (g_syscall_wrap_disabled) return g_real_pread64_chk(fd, buf, count, offset, buflen);
    return smash::vm::fileIoWith1Buf(fd, buf, count, [&](size_t d) {
        return g_real_pread64_chk(fd, static_cast<char*>(buf) + d, count - d,
                                  offset + static_cast<off64_t>(d), buflen - d);
    });
}
SMASH_VISIBLE ssize_t __pread64_chk_24(int fd, void* buf, size_t count,
                                       off64_t offset, size_t buflen) {
    return __pread64_chk(fd, buf, count, offset, buflen);
}
__asm__(".symver __pread64_chk_24,__pread64_chk@GLIBC_2.4");

// buflen comes BEFORE flags here — not the base recv() argument order.
SMASH_VISIBLE ssize_t __recv_chk(int s, void* buf, size_t len, size_t buflen, int flags) {
    if (!g_real_recv_chk) return recv(s, buf, len, flags);
    if (g_syscall_wrap_disabled) return g_real_recv_chk(s, buf, len, buflen, flags);
    if (smash::vm::wantsPeekedRecv(s, flags, smash::vm::inSmashRegion(buf, len)))
        return smash::vm::peekedRecv(
            [&] { return g_real_recv_chk(s, buf, len, buflen, flags | MSG_PEEK); },
            [&] { smash::vm::walkPagesForFault(buf, len, smash::g_smash_vm_region); }, [] {},
            [&] { return g_real_recv_chk(s, buf, len, buflen, flags); });
    return smash::vm::retryWith1Buf(
        [&] { return g_real_recv_chk(s, buf, len, buflen, flags); },
        buf, len);
}
SMASH_VISIBLE ssize_t __recv_chk_24(int s, void* buf, size_t len, size_t buflen,
                                    int flags) {
    return __recv_chk(s, buf, len, buflen, flags);
}
__asm__(".symver __recv_chk_24,__recv_chk@GLIBC_2.4");

SMASH_VISIBLE ssize_t __recvfrom_chk(int s, void* buf, size_t len, size_t buflen,
                                     int flags, struct sockaddr* addr,
                                     socklen_t* addr_len) {
    if (!g_real_recvfrom_chk) return recvfrom(s, buf, len, flags, addr, addr_len);
    if (g_syscall_wrap_disabled)
        return g_real_recvfrom_chk(s, buf, len, buflen, flags, addr, addr_len);
    // The source address is written after the data is consumed (withAddrOut).
    return smash::vm::withAddrOut(addr, addr_len, [&](struct sockaddr* a, socklen_t* al) -> ssize_t {
        if (smash::vm::wantsPeekedRecv(s, flags, smash::vm::inSmashRegion(buf, len)))
            return smash::vm::peekedRecv(
                [&] { return g_real_recvfrom_chk(s, buf, len, buflen, flags | MSG_PEEK, nullptr, nullptr); },
                [&] { smash::vm::walkPagesForFault(buf, len, smash::g_smash_vm_region); }, [] {},
                [&] { return g_real_recvfrom_chk(s, buf, len, buflen, flags, a, al); });
        return smash::vm::retryWith1Buf(
            [&] { return g_real_recvfrom_chk(s, buf, len, buflen, flags, a, al); },
            buf, len);
    });
}
SMASH_VISIBLE ssize_t __recvfrom_chk_24(int s, void* buf, size_t len, size_t buflen,
                                        int flags, struct sockaddr* addr,
                                        socklen_t* addr_len) {
    return __recvfrom_chk(s, buf, len, buflen, flags, addr, addr_len);
}
__asm__(".symver __recvfrom_chk_24,__recvfrom_chk@GLIBC_2.4");

SMASH_VISIBLE int __poll_chk(struct pollfd* fds, nfds_t nfds, int timeout, size_t fdslen) {
    if (!g_real_poll_chk) return poll(fds, nfds, timeout);
    if (g_syscall_wrap_disabled) return g_real_poll_chk(fds, nfds, timeout, fdslen);
    return smash::vm::retryWith1Buf(
        [&] { return g_real_poll_chk(fds, nfds, timeout, fdslen); },
        fds, nfds * sizeof(struct pollfd));
}
SMASH_VISIBLE int __poll_chk_216(struct pollfd* fds, nfds_t nfds, int timeout,
                                 size_t fdslen) {
    return __poll_chk(fds, nfds, timeout, fdslen);
}
__asm__(".symver __poll_chk_216,__poll_chk@GLIBC_2.16");

SMASH_VISIBLE int __ppoll_chk(struct pollfd* fds, nfds_t nfds,
                              const struct timespec* timeout,
                              const sigset_t* ss, size_t fdslen) {
    if (!g_real_ppoll_chk) return ppoll(fds, nfds, timeout, ss);
    const FaultSignalsKept kept(ss);
    ss = kept.set;
    if (g_syscall_wrap_disabled) return g_real_ppoll_chk(fds, nfds, timeout, ss, fdslen);
    return smash::vm::retryWith1Buf(
        [&] { return g_real_ppoll_chk(fds, nfds, timeout, ss, fdslen); },
        fds, nfds * sizeof(struct pollfd));
}
SMASH_VISIBLE int __ppoll_chk_216(struct pollfd* fds, nfds_t nfds,
                                  const struct timespec* timeout,
                                  const sigset_t* ss, size_t fdslen) {
    return __ppoll_chk(fds, nfds, timeout, ss, fdslen);
}
__asm__(".symver __ppoll_chk_216,__ppoll_chk@GLIBC_2.16");

SMASH_VISIBLE ssize_t __readlink_chk(const char* path, char* buf, size_t len,
                                     size_t buflen) {
    if (!g_real_readlink_chk) return readlink(path, buf, len);
    if (g_syscall_wrap_disabled) return g_real_readlink_chk(path, buf, len, buflen);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return g_real_readlink_chk(path, buf, len, buflen); },
            buf, len);
    }, path);
}
SMASH_VISIBLE ssize_t __readlink_chk_24(const char* path, char* buf, size_t len,
                                        size_t buflen) {
    return __readlink_chk(path, buf, len, buflen);
}
__asm__(".symver __readlink_chk_24,__readlink_chk@GLIBC_2.4");

// readlinkat's fortified alias is versioned GLIBC_2.5, not 2.4.
SMASH_VISIBLE ssize_t __readlinkat_chk(int fd, const char* path, char* buf,
                                       size_t len, size_t buflen) {
    if (!g_real_readlinkat_chk) return readlinkat(fd, path, buf, len);
    if (g_syscall_wrap_disabled) return g_real_readlinkat_chk(fd, path, buf, len, buflen);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return g_real_readlinkat_chk(fd, path, buf, len, buflen); },
            buf, len);
    }, path);
}
SMASH_VISIBLE ssize_t __readlinkat_chk_25(int fd, const char* path, char* buf,
                                          size_t len, size_t buflen) {
    return __readlinkat_chk(fd, path, buf, len, buflen);
}
__asm__(".symver __readlinkat_chk_25,__readlinkat_chk@GLIBC_2.5");

SMASH_VISIBLE ssize_t write(int fd, const void* buf, size_t count) {
    using fn_t = ssize_t(*)(int, const void*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, write);
    if (!real_write) return syscall(SYS_write, fd, buf, count);
    SMASH_PASSTHROUGH_IF_DISABLED(write, fd, buf, count);
    return smash::vm::fileIoWith1Buf(fd, buf, count, [&](size_t d) {
        return real_write(fd, static_cast<const char*>(buf) + d, count - d);
    });
}

SMASH_VISIBLE ssize_t pread(int fd, void* buf, size_t count, off_t offset) {
    using fn_t = ssize_t(*)(int, void*, size_t, off_t);
    SMASH_LAZY_RESOLVE(fn_t, pread);
    if (!real_pread) return syscall(SYS_pread64, fd, buf, count, offset);
    return smash::vm::fileIoWith1Buf(fd, buf, count, [&](size_t d) {
        return real_pread(fd, static_cast<char*>(buf) + d, count - d,
                          offset + static_cast<off_t>(d));
    });
}

SMASH_VISIBLE ssize_t pwrite(int fd, const void* buf, size_t count, off_t offset) {
    using fn_t = ssize_t(*)(int, const void*, size_t, off_t);
    SMASH_LAZY_RESOLVE(fn_t, pwrite);
    if (!real_pwrite) return syscall(SYS_pwrite64, fd, buf, count, offset);
    return smash::vm::fileIoWith1Buf(fd, buf, count, [&](size_t d) {
        return real_pwrite(fd, static_cast<const char*>(buf) + d, count - d,
                           offset + static_cast<off_t>(d));
    });
}

SMASH_VISIBLE ssize_t readv(int fd, const struct iovec* iov, int iovcnt) {
    using fn_t = ssize_t(*)(int, const struct iovec*, int);
    SMASH_LAZY_RESOLVE(fn_t, readv);
    if (!real_readv) return syscall(SYS_readv, fd, iov, iovcnt);
    if (iovcnt > 0 && smash::vm::wantsPeekedRecv(
                          fd, 0, smash::vm::iovecInSmashRegion(iov, static_cast<size_t>(iovcnt))))
        return smash::vm::peekedRecv(
            [&] {
                struct msghdr peek{};
                peek.msg_iov = const_cast<struct iovec*>(iov);
                peek.msg_iovlen = static_cast<size_t>(iovcnt);
                return static_cast<ssize_t>(syscall(SYS_recvmsg, fd, &peek, MSG_PEEK));
            },
            [&] { smash::vm::walkIovecForFault(iov, iovcnt, smash::g_smash_vm_region); }, [] {},
            [&] { return real_readv(fd, iov, iovcnt); });
    return smash::vm::fileIoWithIovec(fd, iov, iovcnt,
        [&](const struct iovec* v, int n, size_t) { return real_readv(fd, v, n); });
}

SMASH_VISIBLE ssize_t writev(int fd, const struct iovec* iov, int iovcnt) {
    using fn_t = ssize_t(*)(int, const struct iovec*, int);
    SMASH_LAZY_RESOLVE(fn_t, writev);
    if (!real_writev) return syscall(SYS_writev, fd, iov, iovcnt);
    return smash::vm::fileIoWithIovec(fd, iov, iovcnt,
        [&](const struct iovec* v, int n, size_t) { return real_writev(fd, v, n); });
}

SMASH_VISIBLE ssize_t recv(int s, void* buf, size_t len, int flags) {
    using fn_t = ssize_t(*)(int, void*, size_t, int);
    SMASH_LAZY_RESOLVE(fn_t, recv);
    if (!real_recv) return syscall(SYS_recvfrom, s, buf, len, flags, nullptr, nullptr);
    auto* vm = smash::g_smash_vm_region;
    if (smash::vm::wantsPeekedRecv(s, flags, smash::vm::inSmashRegion(buf, len)))
        return smash::vm::peekedRecv(
            [&] { return real_recv(s, buf, len, flags | MSG_PEEK); },
            [&] { smash::vm::walkPagesForFault(buf, len, vm); }, [] {},
            [&] { return real_recv(s, buf, len, flags); });
    return smash::vm::retryWith1Buf(
        [&] { return real_recv(s, buf, len, flags); },
        buf, len);
}

SMASH_VISIBLE ssize_t send(int s, const void* buf, size_t len, int flags) {
    using fn_t = ssize_t(*)(int, const void*, size_t, int);
    SMASH_LAZY_RESOLVE(fn_t, send);
    if (!real_send) return syscall(SYS_sendto, s, buf, len, flags, nullptr, 0);
    return smash::vm::retryWith1Buf(
        [&] { return real_send(s, buf, len, flags); },
        buf, len);
}

SMASH_VISIBLE ssize_t recvfrom(int s, void* buf, size_t len, int flags,
                 struct sockaddr* from, socklen_t* fromlen) {
    using fn_t = ssize_t(*)(int, void*, size_t, int, struct sockaddr*, socklen_t*);
    SMASH_LAZY_RESOLVE(fn_t, recvfrom);
    if (!real_recvfrom) return syscall(SYS_recvfrom, s, buf, len, flags, from, fromlen);
    auto* vm = smash::g_smash_vm_region;
    // The source address is written after the data is consumed (withAddrOut).
    return smash::vm::withAddrOut(from, fromlen, [&](struct sockaddr* f, socklen_t* fl) -> ssize_t {
        if (smash::vm::wantsPeekedRecv(s, flags, smash::vm::inSmashRegion(buf, len)))
            return smash::vm::peekedRecv(
                [&] { return real_recvfrom(s, buf, len, flags | MSG_PEEK, nullptr, nullptr); },
                [&] { smash::vm::walkPagesForFault(buf, len, vm); }, [] {},
                [&] { return real_recvfrom(s, buf, len, flags, f, fl); });
        return smash::vm::retryWith1Buf(
            [&] { return real_recvfrom(s, buf, len, flags, f, fl); },
            buf, len);
    });
}

SMASH_VISIBLE ssize_t sendto(int s, const void* buf, size_t len, int flags,
               const struct sockaddr* to, socklen_t tolen) {
    using fn_t = ssize_t(*)(int, const void*, size_t, int, const struct sockaddr*, socklen_t);
    SMASH_LAZY_RESOLVE(fn_t, sendto);
    if (!real_sendto) return syscall(SYS_sendto, s, buf, len, flags, to, tolen);
    return smash::vm::retryWith1Buf(
        [&] { return real_sendto(s, buf, len, flags, to, tolen); },
        buf, len);
}

SMASH_VISIBLE ssize_t recvmsg(int s, struct msghdr* msg, int flags) {
    using fn_t = ssize_t(*)(int, struct msghdr*, int);
    SMASH_LAZY_RESOLVE(fn_t, recvmsg);
    if (!real_recvmsg) return syscall(SYS_recvmsg, s, msg, flags);
    auto* vm = smash::g_smash_vm_region;
    // The address, msg_flags, msg_controllen and the control data are written
    // after the data is consumed (recvmsgOut).
    return smash::vm::recvmsgOut(msg, [&](struct msghdr* m) -> ssize_t {
        bool in_heap = m && iovecInHeap(m->msg_iov, static_cast<int>(m->msg_iovlen), vm);
        if (m && smash::vm::wantsPeekedRecv(
                     s, flags, smash::vm::iovecInSmashRegion(m->msg_iov, m->msg_iovlen)))
            return smash::vm::peekedRecv(
                [&] {
                    struct msghdr peek{};
                    peek.msg_iov = m->msg_iov;
                    peek.msg_iovlen = m->msg_iovlen;
                    return real_recvmsg(s, &peek, flags | MSG_PEEK);
                },
                [&] { smash::vm::walkIovecForFault(m->msg_iov, static_cast<int>(m->msg_iovlen), vm); },
                [&] {
                    smash::vm::touchRangeWritable(m, sizeof(*m));
                    smash::vm::touchRangeWritable(m->msg_name, m->msg_namelen);
                    smash::vm::touchRangeWritable(m->msg_control, m->msg_controllen);
                },
                [&] { return real_recvmsg(s, m, flags); });
        return smash::vm::retryWithDecompress(
            [&] { return real_recvmsg(s, m, flags); },
            [&] { if (in_heap) smash::vm::walkIovecForFault(m->msg_iov, static_cast<int>(m->msg_iovlen), vm); });
    });
}

SMASH_VISIBLE ssize_t sendmsg(int s, const struct msghdr* msg, int flags) {
    using fn_t = ssize_t(*)(int, const struct msghdr*, int);
    SMASH_LAZY_RESOLVE(fn_t, sendmsg);
    if (!real_sendmsg) return syscall(SYS_sendmsg, s, msg, flags);
    auto* vm = smash::g_smash_vm_region;
    bool in_heap = msg && iovecInHeap(msg->msg_iov, static_cast<int>(msg->msg_iovlen), vm);
    ssize_t ret = smash::vm::retryWithDecompress(
        [&] { return real_sendmsg(s, msg, flags); },
        [&] { if (in_heap) smash::vm::walkIovecForFault(msg->msg_iov, static_cast<int>(msg->msg_iovlen), vm); });
    return ret;
}

// poll/ppoll - GLib (used by GTK/Firefox) heap-allocates pollfd arrays in its
// main loop. The kernel writes revents back into the array, so if those pages
// are PROT_NONE or PROT_READ, the kernel returns EFAULT.
SMASH_VISIBLE int poll(struct pollfd* fds, nfds_t nfds, int timeout) {
    using fn_t = int(*)(struct pollfd*, nfds_t, int);
    SMASH_LAZY_RESOLVE(fn_t, poll);
    if (!real_poll) {
#ifdef SYS_poll
        return syscall(SYS_poll, fds, nfds, timeout);
#else
        // arm64 / riscv have no SYS_poll; route via ppoll.
        struct timespec ts, *tsp = nullptr;
        if (timeout >= 0) {
            ts.tv_sec  = timeout / 1000;
            ts.tv_nsec = static_cast<long>(timeout % 1000) * 1000000;
            tsp = &ts;
        }
        return syscall(SYS_ppoll, fds, nfds, tsp, nullptr, 0);
#endif
    }
    auto* vm = smash::g_smash_vm_region;
    size_t size = static_cast<size_t>(nfds) * sizeof(struct pollfd);
    bool in_heap = bufferInHeap(fds, size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_poll(fds, nfds, timeout); },
        [&] { if (in_heap) smash::vm::walkPagesForFault(fds, size, vm); });
    return ret;
}

SMASH_VISIBLE int ppoll(struct pollfd* fds, nfds_t nfds,
                        const struct timespec* tmo_p, const sigset_t* sigmask) {
    using fn_t = int(*)(struct pollfd*, nfds_t, const struct timespec*, const sigset_t*);
    SMASH_LAZY_RESOLVE(fn_t, ppoll);
    const FaultSignalsKept kept(sigmask);
    sigmask = kept.set;
    if (!real_ppoll) return syscall(SYS_ppoll, fds, nfds, tmo_p, sigmask, _NSIG / 8);
    auto* vm = smash::g_smash_vm_region;
    size_t size = static_cast<size_t>(nfds) * sizeof(struct pollfd);
    bool in_heap = bufferInHeap(fds, size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_ppoll(fds, nfds, tmo_p, sigmask); },
        [&] { if (in_heap) smash::vm::walkPagesForFault(fds, size, vm); });
    return ret;
}

// ── select/pselect6 ─────────────────────────────────────────────────────────
// Firefox/GLib and many event loops use select(). The kernel reads/writes
// fd_set buffers; if those pages are protected we get EFAULT.
// fd_set is typically stack-allocated but may be heap-allocated for large sets.
SMASH_VISIBLE int select(int nfds, fd_set* readfds, fd_set* writefds,
                         fd_set* exceptfds, struct timeval* timeout) {
    using fn_t = int(*)(int, fd_set*, fd_set*, fd_set*, struct timeval*);
    SMASH_LAZY_RESOLVE(fn_t, select);
    if (!real_select) {
#ifdef SYS_select
        return syscall(SYS_select, nfds, readfds, writefds, exceptfds, timeout);
#else
        // arm64 / riscv have no SYS_select; route via pselect6.
        struct timespec ts, *tsp = nullptr;
        if (timeout) {
            ts.tv_sec  = timeout->tv_sec;
            ts.tv_nsec = timeout->tv_usec * 1000;
            tsp = &ts;
        }
        return syscall(SYS_pselect6, nfds, readfds, writefds, exceptfds, tsp, nullptr);
#endif
    }
    auto* vm = smash::g_smash_vm_region;
    // fd_set size depends on nfds but is bounded by sizeof(fd_set)
    size_t set_size = sizeof(fd_set);
    bool pin_r = readfds && bufferInHeap(readfds, set_size, vm);
    bool pin_w = writefds && bufferInHeap(writefds, set_size, vm);
    bool pin_e = exceptfds && bufferInHeap(exceptfds, set_size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_select(nfds, readfds, writefds, exceptfds, timeout); },
        [&] {
            if (pin_r) smash::vm::walkPagesForFault(readfds, set_size, vm);
            if (pin_w) smash::vm::walkPagesForFault(writefds, set_size, vm);
            if (pin_e) smash::vm::walkPagesForFault(exceptfds, set_size, vm);
        });
    return ret;
}

SMASH_VISIBLE int pselect(int nfds, fd_set* readfds, fd_set* writefds,
                          fd_set* exceptfds, const struct timespec* timeout,
                          const sigset_t* sigmask) {
    using fn_t = int(*)(int, fd_set*, fd_set*, fd_set*, const struct timespec*, const sigset_t*);
    SMASH_LAZY_RESOLVE(fn_t, pselect);
    const FaultSignalsKept kept(sigmask);
    sigmask = kept.set;
    if (!real_pselect) {
        // pselect6 takes the mask as a pointer and a size.
        struct { const sigset_t* ss; size_t len; } arg = {sigmask, _NSIG / 8};
        return syscall(SYS_pselect6, nfds, readfds, writefds, exceptfds, timeout, sigmask ? &arg : nullptr);
    }
    auto* vm = smash::g_smash_vm_region;
    size_t set_size = sizeof(fd_set);
    bool pin_r = readfds && bufferInHeap(readfds, set_size, vm);
    bool pin_w = writefds && bufferInHeap(writefds, set_size, vm);
    bool pin_e = exceptfds && bufferInHeap(exceptfds, set_size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_pselect(nfds, readfds, writefds, exceptfds, timeout, sigmask); },
        [&] {
            if (pin_r) smash::vm::walkPagesForFault(readfds, set_size, vm);
            if (pin_w) smash::vm::walkPagesForFault(writefds, set_size, vm);
            if (pin_e) smash::vm::walkPagesForFault(exceptfds, set_size, vm);
        });
    return ret;
}

// ── accept/accept4 ──────────────────────────────────────────────────────────
// The kernel writes the peer address (often into a heap listener or
// connection object) only after it has dequeued the connection; when that
// write faults it closes the new socket and returns EFAULT, and a retry took
// the next connection or blocked. The address is the only memory involved,
// so it is bounced (withAddrOut) and never retried.
SMASH_VISIBLE int accept(int sockfd, struct sockaddr* addr, socklen_t* addrlen) {
    using fn_t = int(*)(int, struct sockaddr*, socklen_t*);
    SMASH_LAZY_RESOLVE(fn_t, accept);
    if (!real_accept) return syscall(SYS_accept, sockfd, addr, addrlen);
    return smash::vm::withAddrOut(addr, addrlen, [&](struct sockaddr* a, socklen_t* al) {
        return real_accept(sockfd, a, al);
    });
}

SMASH_VISIBLE int accept4(int sockfd, struct sockaddr* addr, socklen_t* addrlen, int flags) {
    using fn_t = int(*)(int, struct sockaddr*, socklen_t*, int);
    SMASH_LAZY_RESOLVE(fn_t, accept4);
    if (!real_accept4) return syscall(SYS_accept4, sockfd, addr, addrlen, flags);
    return smash::vm::withAddrOut(addr, addrlen, [&](struct sockaddr* a, socklen_t* al) {
        return real_accept4(sockfd, a, al, flags);
    });
}

// ── recvmmsg/sendmmsg ───────────────────────────────────────────────────────
// Batch message I/O. Each mmsghdr contains a msghdr with iovecs.
SMASH_VISIBLE int recvmmsg(int sockfd, struct mmsghdr* msgvec, unsigned int vlen,
                           int flags, struct timespec* timeout) {
    using fn_t = int(*)(int, struct mmsghdr*, unsigned int, int, struct timespec*);
    SMASH_LAZY_RESOLVE(fn_t, recvmmsg);
    if (!real_recvmmsg) return syscall(SYS_recvmmsg, sockfd, msgvec, vlen, flags, timeout);
    auto* vm = smash::g_smash_vm_region;
    // A datagram whose copy faults is dropped by the kernel (see peekedRecv),
    // and a peek covers only one: make every buffer writable first. A wait
    // that outlasts a compressor tick can still lose one.
    if (msgvec && !(flags & (MSG_PEEK | MSG_ERRQUEUE))) {
        bool any = false;
        for (unsigned i = 0; i < vlen && !any; ++i)
            any = smash::vm::iovecInSmashRegion(msgvec[i].msg_hdr.msg_iov, msgvec[i].msg_hdr.msg_iovlen);
        if (any && smash::vm::fdIsMessageSocket(sockfd)) {
            for (unsigned i = 0; i < vlen; ++i) {
                struct msghdr* m = &msgvec[i].msg_hdr;
                for (size_t k = 0; m->msg_iov && k < m->msg_iovlen; ++k)
                    smash::vm::touchRangeWritable(m->msg_iov[k].iov_base, m->msg_iov[k].iov_len);
                smash::vm::touchRangeWritable(m->msg_name, m->msg_namelen);
                smash::vm::touchRangeWritable(m->msg_control, m->msg_controllen);
                smash::vm::touchRangeWritable(&msgvec[i], sizeof(msgvec[i]));
            }
        }
    }
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_recvmmsg(sockfd, msgvec, vlen, flags, timeout); },
        [&] {
            for (unsigned i = 0; i < vlen; ++i) {
                struct msghdr* msg = &msgvec[i].msg_hdr;
                if (msg->msg_iov && msg->msg_iovlen > 0)
                    smash::vm::walkIovecForFault(msg->msg_iov, static_cast<int>(msg->msg_iovlen), vm);
            }
        });
    return ret;
}

SMASH_VISIBLE int sendmmsg(int sockfd, struct mmsghdr* msgvec, unsigned int vlen,
                           int flags) {
    using fn_t = int(*)(int, struct mmsghdr*, unsigned int, int);
    SMASH_LAZY_RESOLVE(fn_t, sendmmsg);
    if (!real_sendmmsg) return syscall(SYS_sendmmsg, sockfd, msgvec, vlen, flags);
    auto* vm = smash::g_smash_vm_region;
    // The data is read before anything is sent, so an EFAULT on it is safe
    // to retry.
    auto send = [&](struct mmsghdr* v, unsigned n) {
        return smash::vm::retryWithDecompress(
            [&] { return real_sendmmsg(sockfd, v, n, flags); },
            [&] {
                for (unsigned i = 0; i < n; ++i) {
                    struct msghdr* msg = &v[i].msg_hdr;
                    if (msg->msg_iov && msg->msg_iovlen > 0)
                        smash::vm::walkIovecForFault(msg->msg_iov, static_cast<int>(msg->msg_iovlen), vm);
                }
            });
    };
    // Each entry's msg_len is written after its datagram has been sent: an
    // entry the kernel cannot write makes the call fail with EFAULT, the
    // datagram already gone, and the retry sent it again. A vector on a smash
    // page is sent from stack copies, kChunk entries at a time, and the
    // lengths copied back. The kernel caps vlen at UIO_MAXIOV (1024) and stops
    // at the first datagram that fails, returning the count so far.
    if (!msgvec || !vlen || !smash::vm::inSmashRegion(msgvec, vlen * sizeof(*msgvec)))
        return send(msgvec, vlen);
    constexpr unsigned kUioMaxIov = 1024, kChunk = 32;
    if (vlen > kUioMaxIov) vlen = kUioMaxIov;
    const int saved_errno = errno;
    unsigned done = 0;
    while (done < vlen) {
        const unsigned n = vlen - done < kChunk ? vlen - done : kChunk;
        struct mmsghdr k[kChunk];
        std::memcpy(k, msgvec + done, n * sizeof(*k));
        const int r = send(k, n);
        if (r < 0) {
            if (done == 0) return r;
            break;
        }
        for (int i = 0; i < r; ++i) msgvec[done + i].msg_len = k[i].msg_len;
        done += static_cast<unsigned>(r);
        if (static_cast<unsigned>(r) < n) break;
    }
    errno = saved_errno;
    return static_cast<int>(done);
}

// Callers bind recvmmsg@GLIBC_2.12 and sendmmsg@GLIBC_2.14 on x86-64 (see
// SMASH_GLIBC_212_214_NODES in CMakeLists.txt).
SMASH_VISIBLE int recvmmsg_212(int sockfd, struct mmsghdr* msgvec, unsigned int vlen,
                               int flags, struct timespec* timeout) {
    return recvmmsg(sockfd, msgvec, vlen, flags, timeout);
}
SMASH_VISIBLE int sendmmsg_214(int sockfd, struct mmsghdr* msgvec, unsigned int vlen,
                               int flags) {
    return sendmmsg(sockfd, msgvec, vlen, flags);
}
#if !defined(__aarch64__)   // there GLIBC_2.17 is the base version already
__asm__(".symver recvmmsg_212,recvmmsg@GLIBC_2.12");
__asm__(".symver sendmmsg_214,sendmmsg@GLIBC_2.14");
#endif

// ── Socket address query syscalls ───────────────────────────────────────────
// getsockopt writes into a heap-allocated buffer; getsockname/getpeername
// write into a sockaddr buffer. All can EFAULT on protected pages.
SMASH_VISIBLE int getsockopt(int sockfd, int level, int optname,
                             void* optval, socklen_t* optlen) {
    using fn_t = int(*)(int, int, int, void*, socklen_t*);
    SMASH_LAZY_RESOLVE(fn_t, getsockopt);
    if (!real_getsockopt) return syscall(SYS_getsockopt, sockfd, level, optname, optval, optlen);
    auto* vm = smash::g_smash_vm_region;
    size_t val_size = (optval && optlen) ? static_cast<size_t>(*optlen) : 0;
    bool in_heap = val_size && bufferInHeap(optval, val_size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_getsockopt(sockfd, level, optname, optval, optlen); },
        [&] { if (in_heap) smash::vm::walkPagesForFault(optval, val_size, vm); });
    return ret;
}

SMASH_VISIBLE int getsockname(int sockfd, struct sockaddr* addr, socklen_t* addrlen) {
    using fn_t = int(*)(int, struct sockaddr*, socklen_t*);
    SMASH_LAZY_RESOLVE(fn_t, getsockname);
    if (!real_getsockname) return syscall(SYS_getsockname, sockfd, addr, addrlen);
    auto* vm = smash::g_smash_vm_region;
    size_t addr_size = (addr && addrlen) ? static_cast<size_t>(*addrlen) : 0;
    bool in_heap = addr_size && bufferInHeap(addr, addr_size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_getsockname(sockfd, addr, addrlen); },
        [&] { if (in_heap) smash::vm::walkPagesForFault(addr, addr_size, vm); });
    return ret;
}

SMASH_VISIBLE int getpeername(int sockfd, struct sockaddr* addr, socklen_t* addrlen) {
    using fn_t = int(*)(int, struct sockaddr*, socklen_t*);
    SMASH_LAZY_RESOLVE(fn_t, getpeername);
    if (!real_getpeername) return syscall(SYS_getpeername, sockfd, addr, addrlen);
    auto* vm = smash::g_smash_vm_region;
    size_t addr_size = (addr && addrlen) ? static_cast<size_t>(*addrlen) : 0;
    bool in_heap = addr_size && bufferInHeap(addr, addr_size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_getpeername(sockfd, addr, addrlen); },
        [&] { if (in_heap) smash::vm::walkPagesForFault(addr, addr_size, vm); });
    return ret;
}

// ── fstat family / fstatfs ──────────────────────────────────────────────────
// glibc's fstat ABI is a moving target:
//   - glibc < 2.33: <sys/stat.h> declares `fstat` as a static inline that
//     calls `__fxstat(_STAT_VER, fd, buf)`. Linker only sees __fxstat.
//   - glibc ≥ 2.33: `fstat` is a real exported symbol, no inline stub.
//   - With _FILE_OFFSET_BITS=64 (Ubuntu's default for C++ programs):
//       <sys/stat.h> does `#define fstat fstat64`, so callers actually
//       link against `fstat64` (or `__fxstat64` on old glibc).
// To intercept reliably across all combinations, wrap every variant. Each
// is a one-line shell over retryWith1Buf with the appropriate struct size.

SMASH_VISIBLE int fstat(int fd, struct stat* st) {
    using fn_t = int(*)(int, struct stat*);
    SMASH_LAZY_RESOLVE(fn_t, fstat);
    if (!real_fstat) return syscall(SYS_fstat, fd, st);
    return smash::vm::retryWith1Buf(
        [&] { return real_fstat(fd, st); },
        st, sizeof(struct stat));
}

// fstat64 path: with _FILE_OFFSET_BITS=64 + LFS, glibc's preprocessor
// rewrites fstat→fstat64 at the call site. The signature must match
// glibc's declaration in <sys/stat.h>; struct stat64 has the same layout
// as struct stat on x86_64 modern glibc.
SMASH_VISIBLE int fstat64(int fd, struct stat64* st) {
    using fn_t = int(*)(int, struct stat64*);
    SMASH_LAZY_RESOLVE(fn_t, fstat64);
    if (!real_fstat64) return syscall(SYS_fstat, fd, st);
    return smash::vm::retryWith1Buf(
        [&] { return real_fstat64(fd, st); },
        st, sizeof(struct stat64));
}

// __fxstat(version, fd, buf) — glibc < 2.33 internal symbol that the old
// inline `fstat` calls into. Modern glibc still exports a deprecated stub
// for ABI compatibility.
SMASH_VISIBLE int __fxstat(int ver, int fd, struct stat* st) {
    using fn_t = int(*)(int, int, struct stat*);
    SMASH_LAZY_RESOLVE(fn_t, __fxstat);
    if (!real___fxstat) return syscall(SYS_fstat, fd, st);
    return smash::vm::retryWith1Buf(
        [&] { return real___fxstat(ver, fd, st); },
        st, sizeof(struct stat));
}

SMASH_VISIBLE int __fxstat64(int ver, int fd, struct stat64* st) {
    using fn_t = int(*)(int, int, struct stat64*);
    SMASH_LAZY_RESOLVE(fn_t, __fxstat64);
    if (!real___fxstat64) return syscall(SYS_fstat, fd, st);
    return smash::vm::retryWith1Buf(
        [&] { return real___fxstat64(ver, fd, st); },
        st, sizeof(struct stat64));
}

SMASH_VISIBLE int fstatfs(int fd, struct statfs* st) {
    using fn_t = int(*)(int, struct statfs*);
    SMASH_LAZY_RESOLVE(fn_t, fstatfs);
    if (!real_fstatfs) return syscall(SYS_fstatfs, fd, st);
    return smash::vm::retryWith1Buf(
        [&] { return real_fstatfs(fd, st); },
        st, sizeof(struct statfs));
}

// ── stat / lstat / fstatat / statx ──────────────────────────────────────────
// Same hazard as fstat: kernel writes a struct (stat / statx) into a
// userspace buffer that may be heap-allocated and compressed. Cover the
// same ABI surface — modern symbol, _64 LFS variant, and the legacy
// __xstat / __lxstat / __fxstatat pre-2.33 entry points.

// Fall back via SYS_newfstatat (works on every modern arch including
// arm64/riscv where SYS_stat doesn't exist).
SMASH_VISIBLE int stat(const char* path, struct stat* st) {
    using fn_t = int(*)(const char*, struct stat*);
    SMASH_LAZY_RESOLVE(fn_t, stat);
    if (!real_stat) return syscall(SYS_newfstatat, AT_FDCWD, path, st, 0);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real_stat(path, st); },
            st, sizeof(struct stat));
    }, path);
}

SMASH_VISIBLE int lstat(const char* path, struct stat* st) {
    using fn_t = int(*)(const char*, struct stat*);
    SMASH_LAZY_RESOLVE(fn_t, lstat);
    if (!real_lstat) return syscall(SYS_newfstatat, AT_FDCWD, path, st, AT_SYMLINK_NOFOLLOW);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real_lstat(path, st); },
            st, sizeof(struct stat));
    }, path);
}

SMASH_VISIBLE int fstatat(int dirfd, const char* path, struct stat* st, int flags) {
    using fn_t = int(*)(int, const char*, struct stat*, int);
    SMASH_LAZY_RESOLVE(fn_t, fstatat);
    if (!real_fstatat) return syscall(SYS_newfstatat, dirfd, path, st, flags);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real_fstatat(dirfd, path, st, flags); },
            st, sizeof(struct stat));
    }, path);
}

SMASH_VISIBLE int stat64(const char* path, struct stat64* st) {
    using fn_t = int(*)(const char*, struct stat64*);
    SMASH_LAZY_RESOLVE(fn_t, stat64);
    if (!real_stat64) return syscall(SYS_newfstatat, AT_FDCWD, path, st, 0);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real_stat64(path, st); },
            st, sizeof(struct stat64));
    }, path);
}

SMASH_VISIBLE int lstat64(const char* path, struct stat64* st) {
    using fn_t = int(*)(const char*, struct stat64*);
    SMASH_LAZY_RESOLVE(fn_t, lstat64);
    if (!real_lstat64) return syscall(SYS_newfstatat, AT_FDCWD, path, st, AT_SYMLINK_NOFOLLOW);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real_lstat64(path, st); },
            st, sizeof(struct stat64));
    }, path);
}

SMASH_VISIBLE int fstatat64(int dirfd, const char* path, struct stat64* st, int flags) {
    using fn_t = int(*)(int, const char*, struct stat64*, int);
    SMASH_LAZY_RESOLVE(fn_t, fstatat64);
    if (!real_fstatat64) return syscall(SYS_newfstatat, dirfd, path, st, flags);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real_fstatat64(dirfd, path, st, flags); },
            st, sizeof(struct stat64));
    }, path);
}

// __xstat / __lxstat / __fxstatat (and _64 variants): glibc < 2.33 internal
// symbols that the old stat / lstat / fstatat inlines forwarded to.
SMASH_VISIBLE int __xstat(int ver, const char* path, struct stat* st) {
    using fn_t = int(*)(int, const char*, struct stat*);
    SMASH_LAZY_RESOLVE(fn_t, __xstat);
    if (!real___xstat) return syscall(SYS_newfstatat, AT_FDCWD, path, st, 0);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real___xstat(ver, path, st); },
            st, sizeof(struct stat));
    }, path);
}

SMASH_VISIBLE int __lxstat(int ver, const char* path, struct stat* st) {
    using fn_t = int(*)(int, const char*, struct stat*);
    SMASH_LAZY_RESOLVE(fn_t, __lxstat);
    if (!real___lxstat) return syscall(SYS_newfstatat, AT_FDCWD, path, st, AT_SYMLINK_NOFOLLOW);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real___lxstat(ver, path, st); },
            st, sizeof(struct stat));
    }, path);
}

SMASH_VISIBLE int __fxstatat(int ver, int dirfd, const char* path, struct stat* st, int flags) {
    using fn_t = int(*)(int, int, const char*, struct stat*, int);
    SMASH_LAZY_RESOLVE(fn_t, __fxstatat);
    if (!real___fxstatat) return syscall(SYS_newfstatat, dirfd, path, st, flags);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real___fxstatat(ver, dirfd, path, st, flags); },
            st, sizeof(struct stat));
    }, path);
}

SMASH_VISIBLE int __xstat64(int ver, const char* path, struct stat64* st) {
    using fn_t = int(*)(int, const char*, struct stat64*);
    SMASH_LAZY_RESOLVE(fn_t, __xstat64);
    if (!real___xstat64) return syscall(SYS_newfstatat, AT_FDCWD, path, st, 0);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real___xstat64(ver, path, st); },
            st, sizeof(struct stat64));
    }, path);
}

SMASH_VISIBLE int __lxstat64(int ver, const char* path, struct stat64* st) {
    using fn_t = int(*)(int, const char*, struct stat64*);
    SMASH_LAZY_RESOLVE(fn_t, __lxstat64);
    if (!real___lxstat64) return syscall(SYS_newfstatat, AT_FDCWD, path, st, AT_SYMLINK_NOFOLLOW);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real___lxstat64(ver, path, st); },
            st, sizeof(struct stat64));
    }, path);
}

SMASH_VISIBLE int __fxstatat64(int ver, int dirfd, const char* path, struct stat64* st, int flags) {
    using fn_t = int(*)(int, int, const char*, struct stat64*, int);
    SMASH_LAZY_RESOLVE(fn_t, __fxstatat64);
    if (!real___fxstatat64) return syscall(SYS_newfstatat, dirfd, path, st, flags);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real___fxstatat64(ver, dirfd, path, st, flags); },
            st, sizeof(struct stat64));
    }, path);
}

// statx — modern stat replacement (glibc 2.28+). Single-version symbol,
// no GLIBC_2.33 aliasing dance needed.
SMASH_VISIBLE int statx(int dirfd, const char* path, int flags,
                         unsigned int mask, struct statx* buf) {
    using fn_t = int(*)(int, const char*, int, unsigned int, struct statx*);
    SMASH_LAZY_RESOLVE(fn_t, statx);
    if (!real_statx) return syscall(SYS_statx, dirfd, path, flags, mask, buf);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real_statx(dirfd, path, flags, mask, buf); },
            buf, sizeof(struct statx));
    }, path);
}

// ── getdents64 / readlink / readlinkat ──────────────────────────────────────
// getdents64: kernel writes a sequence of struct linux_dirent64 entries into
//   a userspace buffer (typically 32 KiB). readdir() callers in glibc go
//   through __getdents64 internally (not interposable), but direct callers
//   exist. Wrap the public symbol.
// readlink / readlinkat: kernel writes the symlink target string into the
//   user buffer.

SMASH_VISIBLE ssize_t getdents64(int fd, void* dirp, size_t count) {
    using fn_t = ssize_t(*)(int, void*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, getdents64);
    if (!real_getdents64) return syscall(SYS_getdents64, fd, dirp, count);
    return smash::vm::retryWith1Buf(
        [&] { return real_getdents64(fd, dirp, count); },
        dirp, count);
}

SMASH_VISIBLE ssize_t readlink(const char* path, char* buf, size_t bufsize) {
    using fn_t = ssize_t(*)(const char*, char*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, readlink);
    if (!real_readlink) return syscall(SYS_readlinkat, AT_FDCWD, path, buf, bufsize);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real_readlink(path, buf, bufsize); },
            buf, bufsize);
    }, path);
}

SMASH_VISIBLE ssize_t readlinkat(int dirfd, const char* path,
                                  char* buf, size_t bufsize) {
    using fn_t = ssize_t(*)(int, const char*, char*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, readlinkat);
    if (!real_readlinkat) return syscall(SYS_readlinkat, dirfd, path, buf, bufsize);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real_readlinkat(dirfd, path, buf, bufsize); },
            buf, bufsize);
    }, path);
}

// ── preadv / pwritev / preadv2 / pwritev2 ───────────────────────────────────
// Positioned vectored I/O. preadv / pwritev added in glibc 2.10 (2009);
// preadv2 / pwritev2 added in glibc 2.26 (2017). The kernel reads from /
// writes to each iovec entry; on a compressed page the syscall returns
// EFAULT exactly like read/writev.

SMASH_VISIBLE ssize_t preadv(int fd, const struct iovec* iov, int iovcnt, off_t offset) {
    using fn_t = ssize_t(*)(int, const struct iovec*, int, off_t);
    SMASH_LAZY_RESOLVE(fn_t, preadv);
    if (!real_preadv) return syscall(SYS_preadv, fd, iov, iovcnt, offset);
    return smash::vm::fileIoWithIovec(fd, iov, iovcnt,
        [&](const struct iovec* v, int n, size_t d) {
            return real_preadv(fd, v, n, offset + static_cast<off_t>(d));
        });
}

SMASH_VISIBLE ssize_t pwritev(int fd, const struct iovec* iov, int iovcnt, off_t offset) {
    using fn_t = ssize_t(*)(int, const struct iovec*, int, off_t);
    SMASH_LAZY_RESOLVE(fn_t, pwritev);
    if (!real_pwritev) return syscall(SYS_pwritev, fd, iov, iovcnt, offset);
    return smash::vm::fileIoWithIovec(fd, iov, iovcnt,
        [&](const struct iovec* v, int n, size_t d) {
            return real_pwritev(fd, v, n, offset + static_cast<off_t>(d));
        });
}

SMASH_VISIBLE ssize_t preadv2(int fd, const struct iovec* iov, int iovcnt,
                               off_t offset, int flags) {
    using fn_t = ssize_t(*)(int, const struct iovec*, int, off_t, int);
    SMASH_LAZY_RESOLVE(fn_t, preadv2);
    if (!real_preadv2) return syscall(SYS_preadv2, fd, iov, iovcnt, offset, flags);
    if (flags & RWF_NOWAIT)   // a short count is the point of RWF_NOWAIT
        return smash::vm::retryWithIovec(
            [&] { return real_preadv2(fd, iov, iovcnt, offset, flags); },
            iov, iovcnt);
    // offset -1 means the file position, which the kernel advances.
    return smash::vm::fileIoWithIovec(fd, iov, iovcnt,
        [&](const struct iovec* v, int n, size_t d) {
            return real_preadv2(fd, v, n, offset == -1 ? -1 : offset + static_cast<off_t>(d),
                                flags);
        });
}

SMASH_VISIBLE ssize_t pwritev2(int fd, const struct iovec* iov, int iovcnt,
                                off_t offset, int flags) {
    using fn_t = ssize_t(*)(int, const struct iovec*, int, off_t, int);
    SMASH_LAZY_RESOLVE(fn_t, pwritev2);
    if (!real_pwritev2) return syscall(SYS_pwritev2, fd, iov, iovcnt, offset, flags);
    if (flags & RWF_NOWAIT)
        return smash::vm::retryWithIovec(
            [&] { return real_pwritev2(fd, iov, iovcnt, offset, flags); },
            iov, iovcnt);
    return smash::vm::fileIoWithIovec(fd, iov, iovcnt,
        [&](const struct iovec* v, int n, size_t d) {
            return real_pwritev2(fd, v, n, offset == -1 ? -1 : offset + static_cast<off_t>(d),
                                 flags);
        });
}

// ── waitid / wait4 / waitpid / wait / wait3 (process management) ────────────
// The kernel reaps the child first and writes its status (waitid's siginfo_t,
// wait4's int and struct rusage) last: when that write faults it returns
// EFAULT with the child already gone, and the retry reaped another child or
// got ECHILD, losing the first one's exit. The status is the only memory
// involved, so it is bounced (withOut) and never retried. waitid writes its
// six siginfo_t fields on every return, wait4 its status and rusage only for
// a reaped child; the bounce copies back under the same conditions.
// glibc's waitpid, wait and wait3 reach the kernel through an internal wait4
// call that never comes back here, so they are wrapped too.

SMASH_VISIBLE int waitid(idtype_t idtype, id_t id, siginfo_t* info, int options) {
    using fn_t = int(*)(idtype_t, id_t, siginfo_t*, int);
    SMASH_LAZY_RESOLVE(fn_t, waitid);
    if (!real_waitid) return syscall(SYS_waitid, idtype, id, info, options, nullptr);
    return smash::vm::withOut(info, [&](siginfo_t* i) { return real_waitid(idtype, id, i, options); },
                              [](int) { return true; });
}

static inline bool reaped(pid_t r) { return r > 0; }

SMASH_VISIBLE pid_t wait4(pid_t pid, int* wstatus, int options, struct rusage* rusage) {
    using fn_t = pid_t(*)(pid_t, int*, int, struct rusage*);
    SMASH_LAZY_RESOLVE(fn_t, wait4);
    if (!real_wait4) return syscall(SYS_wait4, pid, wstatus, options, rusage);
    return smash::vm::withOut(wstatus, [&](int* st) {
        return smash::vm::withOut(rusage, [&](struct rusage* ru) {
            return real_wait4(pid, st, options, ru);
        }, reaped);
    }, reaped);
}

SMASH_VISIBLE pid_t waitpid(pid_t pid, int* wstatus, int options) {
    using fn_t = pid_t(*)(pid_t, int*, int);
    SMASH_LAZY_RESOLVE(fn_t, waitpid);
    if (!real_waitpid) return syscall(SYS_wait4, pid, wstatus, options, nullptr);
    return smash::vm::withOut(wstatus, [&](int* st) { return real_waitpid(pid, st, options); },
                              reaped);
}

SMASH_VISIBLE pid_t wait(int* wstatus) {
    using fn_t = pid_t(*)(int*);
    SMASH_LAZY_RESOLVE(fn_t, wait);
    if (!real_wait) return syscall(SYS_wait4, -1, wstatus, 0, nullptr);
    return smash::vm::withOut(wstatus, [&](int* st) { return real_wait(st); }, reaped);
}

SMASH_VISIBLE pid_t wait3(int* wstatus, int options, struct rusage* rusage) {
    using fn_t = pid_t(*)(int*, int, struct rusage*);
    SMASH_LAZY_RESOLVE(fn_t, wait3);
    if (!real_wait3) return syscall(SYS_wait4, -1, wstatus, options, rusage);
    return smash::vm::withOut(wstatus, [&](int* st) {
        return smash::vm::withOut(rusage, [&](struct rusage* ru) {
            return real_wait3(st, options, ru);
        }, reaped);
    }, reaped);
}

// ── statvfs / fstatvfs ──────────────────────────────────────────────────────
// POSIX path-form statfs. struct statvfs is similar in size to statfs (~112B);
// heap-allocated when callers track multiple filesystems.
SMASH_VISIBLE int statvfs(const char* path, struct statvfs* st) {
    using fn_t = int(*)(const char*, struct statvfs*);
    SMASH_LAZY_RESOLVE(fn_t, statvfs);
    if (!real_statvfs) {
        errno = ENOSYS;
        return -1;
    }
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real_statvfs(path, st); },
            st, sizeof(struct statvfs));
    }, path);
}

SMASH_VISIBLE int fstatvfs(int fd, struct statvfs* st) {
    using fn_t = int(*)(int, struct statvfs*);
    SMASH_LAZY_RESOLVE(fn_t, fstatvfs);
    if (!real_fstatvfs) {
        errno = ENOSYS;
        return -1;
    }
    return smash::vm::retryWith1Buf(
        [&] { return real_fstatvfs(fd, st); },
        st, sizeof(struct statvfs));
}

// ── xattr family ────────────────────────────────────────────────────────────
// getxattr / lgetxattr / fgetxattr write attribute value into user buffer.
// listxattr / llistxattr / flistxattr write a NUL-separated name list.
// Used by SELinux/AppArmor labels, cap_net_raw, mac sandbox metadata, etc.
SMASH_VISIBLE ssize_t getxattr(const char* path, const char* name,
                                void* value, size_t size) {
    using fn_t = ssize_t(*)(const char*, const char*, void*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, getxattr);
    if (!real_getxattr) return syscall(SYS_getxattr, path, name, value, size);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real_getxattr(path, name, value, size); },
            value, size);
    }, path, name);
}

SMASH_VISIBLE ssize_t lgetxattr(const char* path, const char* name,
                                 void* value, size_t size) {
    using fn_t = ssize_t(*)(const char*, const char*, void*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, lgetxattr);
    if (!real_lgetxattr) return syscall(SYS_lgetxattr, path, name, value, size);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real_lgetxattr(path, name, value, size); },
            value, size);
    }, path, name);
}

SMASH_VISIBLE ssize_t fgetxattr(int fd, const char* name,
                                 void* value, size_t size) {
    using fn_t = ssize_t(*)(int, const char*, void*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, fgetxattr);
    if (!real_fgetxattr) return syscall(SYS_fgetxattr, fd, name, value, size);
    return smash::vm::retryWith1Buf(
        [&] { return real_fgetxattr(fd, name, value, size); },
        value, size);
}

SMASH_VISIBLE ssize_t listxattr(const char* path, char* list, size_t size) {
    using fn_t = ssize_t(*)(const char*, char*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, listxattr);
    if (!real_listxattr) return syscall(SYS_listxattr, path, list, size);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real_listxattr(path, list, size); },
            list, size);
    }, path);
}

SMASH_VISIBLE ssize_t llistxattr(const char* path, char* list, size_t size) {
    using fn_t = ssize_t(*)(const char*, char*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, llistxattr);
    if (!real_llistxattr) return syscall(SYS_llistxattr, path, list, size);
    return smash::vm::retryPath([&] {
        return smash::vm::retryWith1Buf(
            [&] { return real_llistxattr(path, list, size); },
            list, size);
    }, path);
}

SMASH_VISIBLE ssize_t flistxattr(int fd, char* list, size_t size) {
    using fn_t = ssize_t(*)(int, char*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, flistxattr);
    if (!real_flistxattr) return syscall(SYS_flistxattr, fd, list, size);
    return smash::vm::retryWith1Buf(
        [&] { return real_flistxattr(fd, list, size); },
        list, size);
}

// ── getrusage / prlimit64 ───────────────────────────────────────────────────
// getrusage writes struct rusage; prlimit64 writes (and optionally reads)
// struct rlimit. Both can be heap-allocated when callers persist them.
SMASH_VISIBLE int getrusage(int who, struct rusage* usage) {
    using fn_t = int(*)(int, struct rusage*);
    SMASH_LAZY_RESOLVE(fn_t, getrusage);
    if (!real_getrusage) return syscall(SYS_getrusage, who, usage);
    return smash::vm::retryWith1Buf(
        [&] { return real_getrusage(who, usage); },
        usage, sizeof(struct rusage));
}

// glibc declares prlimit64's resource arg as `enum __rlimit_resource`,
// not plain `int`, so the C-linkage signature must match exactly.
SMASH_VISIBLE int prlimit64(pid_t pid, enum __rlimit_resource resource,
                             const struct rlimit64* new_limit,
                             struct rlimit64* old_limit) {
    using fn_t = int(*)(pid_t, enum __rlimit_resource,
                         const struct rlimit64*, struct rlimit64*);
    SMASH_LAZY_RESOLVE(fn_t, prlimit64);
    if (!real_prlimit64) return syscall(SYS_prlimit64, pid, resource, new_limit, old_limit);
    // The new limit is read before anything changes (safe to retry); the old
    // one is written after the new one is applied, so a retry reported the
    // new limit as the old: bounced (withOut), written on success only.
    return smash::vm::withOut(old_limit, [&](struct rlimit64* o) {
        return smash::vm::retryWith1Buf(
            [&] { return real_prlimit64(pid, resource, new_limit, o); },
            new_limit, new_limit ? sizeof(struct rlimit64) : 0);
    }, [](int r) { return r == 0; });
}

// ── getrandom ───────────────────────────────────────────────────────────────
// The kernel fills a userspace buffer with random bytes. NSS/OpenSSL/Firefox
// use this for cryptographic initialization.
SMASH_VISIBLE ssize_t getrandom(void* buf, size_t buflen, unsigned int flags) {
    using fn_t = ssize_t(*)(void*, size_t, unsigned int);
    SMASH_LAZY_RESOLVE(fn_t, getrandom);
    if (!real_getrandom) return syscall(SYS_getrandom, buf, buflen, flags);
    return smash::vm::retryWith1Buf(
        [&] { return real_getrandom(buf, buflen, flags); },
        buf, buflen);
}

// ── CPU affinity ────────────────────────────────────────────────────────────
// The kernel reads (set) or writes (get) a cpu_set_t, and thread pools keep one
// per worker on the heap. Measured: with the mask on a compressed page,
// sched_setaffinity returns EFAULT and the pin silently does not happen.
//
// pthread_{set,get}affinity_np need their own wrappers. glibc reaches the
// kernel through an internal __sched_setaffinity, so interposing
// sched_setaffinity does not cover them. They also report failure by return
// value rather than through errno, so they warm the mask up front rather than
// relying only on the EFAULT retry.
SMASH_VISIBLE int sched_setaffinity(pid_t pid, size_t cpusetsize,
                                    const cpu_set_t* mask) {
    using fn_t = int(*)(pid_t, size_t, const cpu_set_t*);
    SMASH_LAZY_RESOLVE(fn_t, sched_setaffinity);
    if (!real_sched_setaffinity)
        return static_cast<int>(syscall(SYS_sched_setaffinity, pid, cpusetsize, mask));
    return smash::vm::retryWith1Buf(
        [&] { return real_sched_setaffinity(pid, cpusetsize, mask); },
        mask, cpusetsize);
}

SMASH_VISIBLE int sched_getaffinity(pid_t pid, size_t cpusetsize, cpu_set_t* mask) {
    using fn_t = int(*)(pid_t, size_t, cpu_set_t*);
    SMASH_LAZY_RESOLVE(fn_t, sched_getaffinity);
    if (!real_sched_getaffinity)
        return static_cast<int>(syscall(SYS_sched_getaffinity, pid, cpusetsize, mask));
    return smash::vm::retryWith1Buf(
        [&] { return real_sched_getaffinity(pid, cpusetsize, mask); },
        mask, cpusetsize);
}

SMASH_VISIBLE int pthread_setaffinity_np(pthread_t thread, size_t cpusetsize,
                                         const cpu_set_t* mask) {
    using fn_t = int(*)(pthread_t, size_t, const cpu_set_t*);
    SMASH_LAZY_RESOLVE(fn_t, pthread_setaffinity_np);
    auto* vm = smash::g_smash_vm_region;
    // Through a void* so the nonnull-declared parameter still gets checked:
    // an interposer sees whatever the application actually passes.
    const void* mask_mem = mask;
    if (vm && mask_mem && cpusetsize) smash::vm::warmPages(mask_mem, cpusetsize, vm);
    if (!real_pthread_setaffinity_np) {
        // dlsym recursion during early init. The raw syscall covers the common
        // self-pinning case; anything else has to wait for a later call.
        if (pthread_equal(thread, pthread_self()))
            return syscall(SYS_sched_setaffinity, 0, cpusetsize, mask) == 0 ? 0 : errno;
        return ENOSYS;
    }
    int rc = real_pthread_setaffinity_np(thread, cpusetsize, mask);
    for (int attempt = 0; rc == EFAULT && attempt < 8; ++attempt) {
        if (vm && mask_mem && cpusetsize) smash::vm::warmPages(mask_mem, cpusetsize, vm);
        rc = real_pthread_setaffinity_np(thread, cpusetsize, mask);
    }
    return rc;
}

SMASH_VISIBLE int pthread_getaffinity_np(pthread_t thread, size_t cpusetsize,
                                         cpu_set_t* mask) {
    using fn_t = int(*)(pthread_t, size_t, cpu_set_t*);
    SMASH_LAZY_RESOLVE(fn_t, pthread_getaffinity_np);
    auto* vm = smash::g_smash_vm_region;
    const void* mask_mem = mask;
    if (vm && mask_mem && cpusetsize) smash::vm::warmPages(mask_mem, cpusetsize, vm);
    if (!real_pthread_getaffinity_np) {
        if (pthread_equal(thread, pthread_self()))
            return syscall(SYS_sched_getaffinity, 0, cpusetsize, mask) >= 0 ? 0 : errno;
        return ENOSYS;
    }
    int rc = real_pthread_getaffinity_np(thread, cpusetsize, mask);
    for (int attempt = 0; rc == EFAULT && attempt < 8; ++attempt) {
        if (vm && mask_mem && cpusetsize) smash::vm::warmPages(mask_mem, cpusetsize, vm);
        rc = real_pthread_getaffinity_np(thread, cpusetsize, mask);
    }
    return rc;
}

// Callers bind the versioned symbols glibc actually exports —
// sched_*@GLIBC_2.3.4, pthread_setaffinity_np@GLIBC_2.34,
// pthread_getaffinity_np@GLIBC_2.32 — and a versioned reference does not match
// the base-version definitions above, so libc keeps winning. (Same trap as
// fstat@GLIBC_2.33; see smash_version_script.map.in.) Export aliases at those
// versions too, following the epoll_wait@GLIBC_2.3.2 pattern.
SMASH_VISIBLE int sched_setaffinity_234(pid_t pid, size_t cpusetsize,
                                        const cpu_set_t* mask) {
    return sched_setaffinity(pid, cpusetsize, mask);
}
__asm__(".symver sched_setaffinity_234,sched_setaffinity@GLIBC_2.3.4");

SMASH_VISIBLE int sched_getaffinity_234(pid_t pid, size_t cpusetsize, cpu_set_t* mask) {
    return sched_getaffinity(pid, cpusetsize, mask);
}
__asm__(".symver sched_getaffinity_234,sched_getaffinity@GLIBC_2.3.4");

SMASH_VISIBLE int pthread_setaffinity_np_234(pthread_t thread, size_t cpusetsize,
                                             const cpu_set_t* mask) {
    return pthread_setaffinity_np(thread, cpusetsize, mask);
}
__asm__(".symver pthread_setaffinity_np_234,pthread_setaffinity_np@GLIBC_2.34");

SMASH_VISIBLE int pthread_getaffinity_np_232(pthread_t thread, size_t cpusetsize,
                                             cpu_set_t* mask) {
    return pthread_getaffinity_np(thread, cpusetsize, mask);
}
__asm__(".symver pthread_getaffinity_np_232,pthread_getaffinity_np@GLIBC_2.32");

// ── Round 6: the syscalls the 2026-09-16 audit found still exposed ──────────
// The audit (agents/syscall-compat.md) called 31 syscalls twice under a live
// compressor — once warm, once with mincore confirming the buffer's page had
// left RSS — and 21 of them still handed the application the kernel's EFAULT.
// Everything below is one of those 21, in the audit's own risk order: the
// buffers that are idiomatically heap objects first.
//
// Two of the 21 are not here:
//  - futex has no libc wrapper to interpose (glibc reaches it through inlined
//    internal code), so there is no symbol to define. It is also the least
//    exposed of the list in practice: every pthread primitive touches its
//    futex word from userspace before it ever makes the syscall, and that
//    touch faults through our handler and decompresses the page. Only a
//    program issuing raw syscall(SYS_futex, ...) on a heap word it has not
//    touched is at risk.
//  - ioctl's argument has no length in its signature. The wrapper below warms
//    what _IOC_SIZE gives it, and one page otherwise.

// A path argument can itself be a heap string on a compressed page. Reading
// it byte by byte IS the decompression (the read faults, the handler restores
// the page); stopping at the terminator matters, because walking a fixed
// PATH_MAX past the end could touch an arena page above the commit watermark,
// which is a PROT_NONE reservation and a fault smash cannot resolve.
static inline void walkPathForFault(const char* path, smash::VmRegion* vm) {
    if (!vm || !path) return;
    smash::vm::warmString(path, vm);
}

// ── epoll_ctl ───────────────────────────────────────────────────────────────
// epoll_wait's event array was already wrapped; epoll_ctl's single event
// struct was not, and event-loop libraries keep per-fd epoll_event structs in
// heap arrays alongside their connection objects.
SMASH_VISIBLE int epoll_ctl(int epfd, int op, int fd, struct epoll_event* event) {
    using fn_t = int(*)(int, int, int, struct epoll_event*);
    SMASH_LAZY_RESOLVE(fn_t, epoll_ctl);
    if (!real_epoll_ctl) return syscall(SYS_epoll_ctl, epfd, op, fd, event);
    SMASH_PASSTHROUGH_IF_DISABLED(epoll_ctl, epfd, op, fd, event);
    return smash::vm::retryWith1Buf(
        [&] { return real_epoll_ctl(epfd, op, fd, event); },
        event, event ? sizeof(struct epoll_event) : 0);
}
SMASH_VISIBLE int epoll_ctl_232(int epfd, int op, int fd, struct epoll_event* event) {
    return epoll_ctl(epfd, op, fd, event);
}
__asm__(".symver epoll_ctl_232,epoll_ctl@GLIBC_2.3.2");

// A range the application puts under a rule of the kernel's that a
// compressed page breaks (smash::ext::holdAdvice, an application's own
// userfaultfd, io_uring fixed buffers). An external mapping is untracked,
// as upstream #141 does it; a page of the arena cannot be, so it is held
// (CompressorThread::holdRange): brought back if compressed, and not
// compressed again until the rule is taken back or the page is freed.
// Measured before, 4 MiB with every page compressed, the same for malloc'd
// memory and for a tracked mapping:
//   MADV_WIPEONFORK         the fork child read the parent's data
//   MADV_POPULATE_WRITE     failed with EINVAL
//   UFFDIO_REGISTER (the application's own userfaultfd, missing mode): the
//                           first touch of the range was a SIGBUS
//   io_uring fixed buffer   under every tracker but soft-dirty (the kernel
//                           does not clear the soft-dirty bit of a pinned
//                           page, which then never looks cold): after the
//                           buffer was compressed and written again,
//                           WRITE_FIXED put the old contents in the file
static inline void holdArenaRange(smash::VmRegion* vm, const void* addr, size_t len, int bits, bool set) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    const uintptr_t b = reinterpret_cast<uintptr_t>(vm->base());
    const uintptr_t e = b + vm->contigPages() * smash::kPageSize;
    if (a + len < a || a >= e || a + len <= b) return;
    if (auto fn = smash::g_smash_arena_hold.load(std::memory_order_acquire)) fn(a, a + len, bits, set ? 1 : 0);
}
static inline void guardRange(smash::VmRegion* vm, void* addr, size_t len, int bits) {
    smash::ext::detachRange(vm, addr, len, smash::ext::kRestore);
    holdArenaRange(vm, addr, len, bits, true);
}

// The application's UFFDIO_REGISTER / UFFDIO_UNREGISTER (see guardRange).
// The range is read before the call: UFFDIO_REGISTER's argument is a
// uffdio_register, which begins with the uffdio_range that is all of
// UFFDIO_UNREGISTER's.
static int appUffdRange(smash::VmRegion* vm, int (*real)(int, unsigned long, void*), int fd,
                        unsigned long request, void* arg) {
    const uffdio_range r = *static_cast<const uffdio_range*>(arg);
    void* const start = reinterpret_cast<void*>(static_cast<uintptr_t>(r.start));
    const size_t len = static_cast<size_t>(r.len);
    const bool reg = request == UFFDIO_REGISTER;
    if (reg && len) guardRange(vm, start, len, smash::hold::kUffd);
    smash::vm::touchRangeWritable(arg, _IOC_SIZE(request));
    const int rc = real(fd, request, arg);
    // Refused (smash's own userfaultfd has the arena under
    // SMASH_WRITE_TRACK=uffd, and a mapping answers to one): nothing to
    // hold for. Unregistered: the pages are ordinary again.
    if (len && (reg ? rc != 0 : rc == 0)) {
        const int e = errno;
        holdArenaRange(vm, start, len, smash::hold::kUffd, false);
        errno = e;
    }
    return rc;
}

// ── ioctl ───────────────────────────────────────────────────────────────────
// The argument is whatever the driver says it is. _IOC-encoded request numbers
// carry the struct's size in their top bits; the legacy numbers (FIONREAD,
// TIOCGWINSZ, ...) encode nothing, so fall back to the single page the
// argument points into — enough for every fixed-size legacy struct, and the
// walk stops at the commit watermark either way.
// A socket's ioctls (SIOC*, 0x89xx) that carry a pointer inside their
// argument: the kernel copies to or from what it points at, and the warming
// and the retry below see the argument alone. With that memory compressed,
// SIOCGIFCONF (the list goes into ifc_buf) and SIOCETHTOOL (the command
// structure is at ifr_data) failed with EFAULT: the sock_ioctl case of
// upstream #190's test, whose guard knows every such pointer from
// syzkaller's descriptions. Here the two shapes a socket has are held for
// the call: ifconf's buffer, whose length the argument gives, and an
// ifreq's ifr_data, whose length only the driver knows: 256 bytes (every
// fixed ethtool structure), and after an EFAULT 64 KiB, a guess both times
// (CallPins::add). Not covered: the wireless extensions (0x8Bxx, an
// iw_point in a union that also holds plain values), SIOCWANDEV, and every
// other driver's ioctls with pointers inside (SG_IO, USBDEVFS, I2C_RDWR,
// DRM, V4L2, ...).
static inline bool ifrDataIsPointer(unsigned long request) {
    return request == SIOCETHTOOL || request == SIOCSHWTSTAMP || request == SIOCGHWTSTAMP ||
           request == SIOCBONDSLAVEINFOQUERY || request == SIOCBONDINFOQUERY ||
           (request >= SIOCDEVPRIVATE && request <= SIOCDEVPRIVATE + 15);
}
[[gnu::noinline]] static int socketIoctl(int (*real)(int, unsigned long, void*), int fd, unsigned long request,
                                         void* arg, smash::VmRegion* vm) {
    const bool conf = request == SIOCGIFCONF;
    if (!conf && !ifrDataIsPointer(request)) {
        smash::vm::walkUnsizedForFault(arg, 1, vm);
        return smash::vm::retryWithDecompress(
            [&] { return real(fd, request, arg); },
            [&] { smash::vm::walkUnsizedForFault(arg, 1, vm); });
    }
    CallPins nested;
    auto hold = [&](size_t guess) {
        smash::vm::walkUnsizedForFault(arg, 1, vm);   // the ifconf or ifreq itself
        if (conf) {
            struct ifconf c;
            memcpy(&c, arg, sizeof c);
            if (c.ifc_buf && c.ifc_len > 0) nested.add(c.ifc_buf, static_cast<size_t>(c.ifc_len), /*written=*/true);
        } else {
            struct ifreq r;
            memcpy(&r, arg, sizeof r);
            if (r.ifr_data) nested.add(r.ifr_data, guess, /*written=*/true, /*guessed=*/true);
        }
    };
    hold(256);
    return smash::vm::retryWithDecompress(
        [&] { return real(fd, request, arg); },
        [&] { hold(64u << 10); });
}

SMASH_VISIBLE int ioctl(int fd, unsigned long request, ...) __THROW {
    using fn_t = int(*)(int, unsigned long, void*);
    SMASH_LAZY_RESOLVE(fn_t, ioctl);
    va_list ap;
    va_start(ap, request);
    void* arg = va_arg(ap, void*);
    va_end(ap);
    if (!real_ioctl) return syscall(SYS_ioctl, fd, request, arg);
    SMASH_PASSTHROUGH_IF_DISABLED(ioctl, fd, request, arg);
    const size_t encoded = (_IOC_DIR(request) != _IOC_NONE) ? _IOC_SIZE(request) : 0;
    auto* vm = smash::g_smash_vm_region;
    // An application that uses userfaultfd itself (from upstream #141 for
    // tracked mappings): a page smash dropped is a missing page to its
    // handler. smash's own ioctls are raw system calls and never come here.
    if ((request == UFFDIO_REGISTER || request == UFFDIO_UNREGISTER) && arg && vm)
        return appUffdRange(vm, real_ioctl, fd, request, arg);
    if ((request & ~0xfful) == 0x8900 && arg && vm) [[unlikely]]   // SIOC*
        return socketIoctl(real_ioctl, fd, request, arg, vm);
    // Made writable before the call, not only after an EFAULT: a driver that
    // acts and then copies its result out (DRM's create ioctls,
    // USBDEVFS_REAPURB, ...) has done the work when the copy faults, and the
    // retry did it again. An ioctl's argument cannot be bounced like the other
    // out-parameters (its real size and layout are the driver's), so this
    // narrows the window to a call that blocks past the cold timeout without
    // closing it; the retry stays for drivers that read first.
    if (vm && arg) {
        if (encoded) smash::vm::touchRangeWritable(arg, encoded);
        else smash::vm::walkUnsizedForFault(arg, 1, vm);
    }
    return smash::vm::retryWithDecompress(
        [&] { return real_ioctl(fd, request, arg); },
        [&] {
            if (!vm || !arg) return;
            if (encoded) smash::vm::walkPagesForFault(arg, encoded, vm);
            else smash::vm::walkUnsizedForFault(arg, 1, vm);
        });
}

// ── bind / setsockopt ───────────────────────────────────────────────────────
// The kernel reads both. A server that keeps its sockaddr or its option value
// in a per-listener heap object hands over a page the compressor may own.
SMASH_VISIBLE int bind(int fd, const struct sockaddr* addr, socklen_t len) __THROW {
    using fn_t = int(*)(int, const struct sockaddr*, socklen_t);
    SMASH_LAZY_RESOLVE(fn_t, bind);
    if (!real_bind) return syscall(SYS_bind, fd, addr, len);
    SMASH_PASSTHROUGH_IF_DISABLED(bind, fd, addr, len);
    return smash::vm::retryWith1Buf(
        [&] { return real_bind(fd, addr, len); }, addr, len);
}

// connect: the kernel copies the address before it does anything
// (move_addr_to_kernel), as for bind. A client that keeps its peer's address
// in a per-connection heap object got EFAULT once the object had gone cold;
// there was no wrapper (neither here nor upstream).
SMASH_VISIBLE int connect(int fd, const struct sockaddr* addr, socklen_t len) {
    using fn_t = int(*)(int, const struct sockaddr*, socklen_t);
    SMASH_LAZY_RESOLVE(fn_t, connect);
    if (!real_connect) return syscall(SYS_connect, fd, addr, len);
    SMASH_PASSTHROUGH_IF_DISABLED(connect, fd, addr, len);
    return smash::vm::retryWith1Buf(
        [&] { return real_connect(fd, addr, len); }, addr, len);
}

SMASH_VISIBLE int setsockopt(int fd, int level, int optname,
                             const void* optval, socklen_t optlen) __THROW {
    using fn_t = int(*)(int, int, int, const void*, socklen_t);
    SMASH_LAZY_RESOLVE(fn_t, setsockopt);
    if (!real_setsockopt) return syscall(SYS_setsockopt, fd, level, optname, optval, optlen);
    SMASH_PASSTHROUGH_IF_DISABLED(setsockopt, fd, level, optname, optval, optlen);
    return smash::vm::retryWith1Buf(
        [&] { return real_setsockopt(fd, level, optname, optval, optlen); },
        optval, optlen);
}

// ── sendfile / sendfile64 ───────────────────────────────────────────────────
// The offset is in/out (a file server keeps its cursor in the connection
// object): the kernel reads it, transfers the data, and writes it back last.
// When that write faulted it returned EFAULT with the data already sent, and
// the retry sent it again from the old offset. The offset is the only memory
// involved, so it is bounced (withOut) and never retried; the kernel writes
// it back whatever the result, and so does the bounce.
SMASH_VISIBLE ssize_t sendfile(int out_fd, int in_fd, off_t* offset, size_t count) {
    using fn_t = ssize_t(*)(int, int, off_t*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, sendfile);
    if (!real_sendfile) return syscall(SYS_sendfile, out_fd, in_fd, offset, count);
    SMASH_PASSTHROUGH_IF_DISABLED(sendfile, out_fd, in_fd, offset, count);
    return smash::vm::withOut(offset, [&](off_t* o) { return real_sendfile(out_fd, in_fd, o, count); },
                              [](ssize_t) { return true; });
}

SMASH_VISIBLE ssize_t sendfile64(int out_fd, int in_fd, off64_t* offset, size_t count) {
    using fn_t = ssize_t(*)(int, int, off64_t*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, sendfile64);
    if (!real_sendfile64) return syscall(SYS_sendfile, out_fd, in_fd, offset, count);
    SMASH_PASSTHROUGH_IF_DISABLED(sendfile64, out_fd, in_fd, offset, count);
    return smash::vm::withOut(offset, [&](off64_t* o) { return real_sendfile64(out_fd, in_fd, o, count); },
                              [](ssize_t) { return true; });
}
SMASH_VISIBLE ssize_t sendfile64_23(int out_fd, int in_fd, off64_t* offset, size_t count) {
    return sendfile64(out_fd, in_fd, offset, count);
}
__asm__(".symver sendfile64_23,sendfile64@GLIBC_2.3");

// ── process_vm_readv / process_vm_writev ────────────────────────────────────
// The kernel reads both iovec arrays out of our address space and then copies
// through the local buffers, so all three can be compressed pages.
static inline void walkProcessVmArgs(const struct iovec* lvec, unsigned long liovcnt,
                                     const struct iovec* rvec, unsigned long riovcnt,
                                     smash::VmRegion* vm) {
    if (!vm) return;
    if (lvec && liovcnt) {
        smash::vm::walkPagesForFault(lvec, liovcnt * sizeof(struct iovec), vm);
        smash::vm::walkIovecForFault(lvec, static_cast<int>(liovcnt), vm);
    }
    if (rvec && riovcnt)
        smash::vm::walkPagesForFault(rvec, riovcnt * sizeof(struct iovec), vm);
}

SMASH_VISIBLE ssize_t process_vm_readv(pid_t pid,
                                       const struct iovec* lvec, unsigned long liovcnt,
                                       const struct iovec* rvec, unsigned long riovcnt,
                                       unsigned long flags) __THROW {
    using fn_t = ssize_t(*)(pid_t, const struct iovec*, unsigned long,
                            const struct iovec*, unsigned long, unsigned long);
    SMASH_LAZY_RESOLVE(fn_t, process_vm_readv);
    if (!real_process_vm_readv)
        return syscall(SYS_process_vm_readv, pid, lvec, liovcnt, rvec, riovcnt, flags);
    SMASH_PASSTHROUGH_IF_DISABLED(process_vm_readv, pid, lvec, liovcnt, rvec, riovcnt, flags);
    auto* vm = smash::g_smash_vm_region;
    return smash::vm::retryWithDecompress(
        [&] { return real_process_vm_readv(pid, lvec, liovcnt, rvec, riovcnt, flags); },
        [&] { walkProcessVmArgs(lvec, liovcnt, rvec, riovcnt, vm); });
}
SMASH_VISIBLE ssize_t process_vm_readv_215(pid_t pid,
                                           const struct iovec* lvec, unsigned long liovcnt,
                                           const struct iovec* rvec, unsigned long riovcnt,
                                           unsigned long flags) {
    return process_vm_readv(pid, lvec, liovcnt, rvec, riovcnt, flags);
}
__asm__(".symver process_vm_readv_215,process_vm_readv@GLIBC_2.15");

SMASH_VISIBLE ssize_t process_vm_writev(pid_t pid,
                                        const struct iovec* lvec, unsigned long liovcnt,
                                        const struct iovec* rvec, unsigned long riovcnt,
                                        unsigned long flags) __THROW {
    using fn_t = ssize_t(*)(pid_t, const struct iovec*, unsigned long,
                            const struct iovec*, unsigned long, unsigned long);
    SMASH_LAZY_RESOLVE(fn_t, process_vm_writev);
    if (!real_process_vm_writev)
        return syscall(SYS_process_vm_writev, pid, lvec, liovcnt, rvec, riovcnt, flags);
    SMASH_PASSTHROUGH_IF_DISABLED(process_vm_writev, pid, lvec, liovcnt, rvec, riovcnt, flags);
    auto* vm = smash::g_smash_vm_region;
    return smash::vm::retryWithDecompress(
        [&] { return real_process_vm_writev(pid, lvec, liovcnt, rvec, riovcnt, flags); },
        [&] { walkProcessVmArgs(lvec, liovcnt, rvec, riovcnt, vm); });
}
SMASH_VISIBLE ssize_t process_vm_writev_215(pid_t pid,
                                            const struct iovec* lvec, unsigned long liovcnt,
                                            const struct iovec* rvec, unsigned long riovcnt,
                                            unsigned long flags) {
    return process_vm_writev(pid, lvec, liovcnt, rvec, riovcnt, flags);
}
__asm__(".symver process_vm_writev_215,process_vm_writev@GLIBC_2.15");

// ── mincore ─────────────────────────────────────────────────────────────────
// One byte of output per page of the queried range, and a program querying a
// large mapping sizes that vector with malloc. (smash's own residency checks
// use it too, but through its internal call, not this wrapper.)
SMASH_VISIBLE int mincore(void* start, size_t len, unsigned char* vec) __THROW {
    using fn_t = int(*)(void*, size_t, unsigned char*);
    SMASH_LAZY_RESOLVE(fn_t, mincore);
    if (!real_mincore) return syscall(SYS_mincore, start, len, vec);
    SMASH_PASSTHROUGH_IF_DISABLED(mincore, start, len, vec);
    const size_t ps = static_cast<size_t>(smash::kPageSize);
    return smash::vm::retryWith1Buf(
        [&] { return real_mincore(start, len, vec); },
        vec, vec ? (len + ps - 1) / ps : 0);
}

// ── The "usually stack, occasionally heap" tier ─────────────────────────────
// Each of these writes a fixed-size struct the caller owns. They are rarer on
// the heap than the group above, but the failure is the same: EFAULT handed
// straight to an application that has no idea its buffer is compressed.

SMASH_VISIBLE int uname(struct utsname* name) __THROW {
    using fn_t = int(*)(struct utsname*);
    SMASH_LAZY_RESOLVE(fn_t, uname);
    if (!real_uname) return syscall(SYS_uname, name);
    SMASH_PASSTHROUGH_IF_DISABLED(uname, name);
    return smash::vm::retryWith1Buf([&] { return real_uname(name); },
                                    name, sizeof(struct utsname));
}

SMASH_VISIBLE int sysinfo(struct sysinfo* info) __THROW {
    using fn_t = int(*)(struct sysinfo*);
    SMASH_LAZY_RESOLVE(fn_t, sysinfo);
    if (!real_sysinfo) return syscall(SYS_sysinfo, info);
    SMASH_PASSTHROUGH_IF_DISABLED(sysinfo, info);
    return smash::vm::retryWith1Buf([&] { return real_sysinfo(info); },
                                    info, sizeof(struct sysinfo));
}

SMASH_VISIBLE int statfs(const char* path, struct statfs* buf) __THROW {
    using fn_t = int(*)(const char*, struct statfs*);
    SMASH_LAZY_RESOLVE(fn_t, statfs);
    if (!real_statfs) return syscall(SYS_statfs, path, buf);
    SMASH_PASSTHROUGH_IF_DISABLED(statfs, path, buf);
    auto* vm = smash::g_smash_vm_region;
    return smash::vm::retryWithDecompress(
        [&] { return real_statfs(path, buf); },
        [&] {
            walkPathForFault(path, vm);
            if (vm && buf) smash::vm::walkPagesForFault(buf, sizeof(struct statfs), vm);
        });
}

SMASH_VISIBLE int statfs64(const char* path, struct statfs64* buf) __THROW {
    using fn_t = int(*)(const char*, struct statfs64*);
    SMASH_LAZY_RESOLVE(fn_t, statfs64);
    if (!real_statfs64) return syscall(SYS_statfs, path, buf);
    SMASH_PASSTHROUGH_IF_DISABLED(statfs64, path, buf);
    auto* vm = smash::g_smash_vm_region;
    return smash::vm::retryWithDecompress(
        [&] { return real_statfs64(path, buf); },
        [&] {
            walkPathForFault(path, vm);
            if (vm && buf) smash::vm::walkPagesForFault(buf, sizeof(struct statfs64), vm);
        });
}

SMASH_VISIBLE int getrlimit(__rlimit_resource_t resource, struct rlimit* rlim) __THROW {
    using fn_t = int(*)(__rlimit_resource_t, struct rlimit*);
    SMASH_LAZY_RESOLVE(fn_t, getrlimit);
    if (!real_getrlimit) return syscall(SYS_prlimit64, 0, resource, nullptr, rlim);
    SMASH_PASSTHROUGH_IF_DISABLED(getrlimit, resource, rlim);
    return smash::vm::retryWith1Buf([&] { return real_getrlimit(resource, rlim); },
                                    rlim, sizeof(struct rlimit));
}

SMASH_VISIBLE int setrlimit(__rlimit_resource_t resource, const struct rlimit* rlim) __THROW {
    using fn_t = int(*)(__rlimit_resource_t, const struct rlimit*);
    SMASH_LAZY_RESOLVE(fn_t, setrlimit);
    if (!real_setrlimit) return syscall(SYS_prlimit64, 0, resource, rlim, nullptr);
    SMASH_PASSTHROUGH_IF_DISABLED(setrlimit, resource, rlim);
    return smash::vm::retryWith1Buf([&] { return real_setrlimit(resource, rlim); },
                                    rlim, sizeof(struct rlimit));
}

SMASH_VISIBLE int getgroups(int size, gid_t* list) __THROW {
    using fn_t = int(*)(int, gid_t*);
    SMASH_LAZY_RESOLVE(fn_t, getgroups);
    if (!real_getgroups) return syscall(SYS_getgroups, size, list);
    SMASH_PASSTHROUGH_IF_DISABLED(getgroups, size, list);
    return smash::vm::retryWith1Buf(
        [&] { return real_getgroups(size, list); },
        list, size > 0 ? static_cast<size_t>(size) * sizeof(gid_t) : 0);
}

// getgroups is the one Round 6 syscall glibc fortifies, and the rewrite is not
// hypothetical: plain gcc -O2 turned getgroups(64, list) into
// __getgroups_chk(64, list, 256) for a malloc'd list, because
// __builtin_object_size knows how much of the block is left. The audit probe
// caught it — the plain wrapper below was never called and the call still
// returned EFAULT. Resolved eagerly in the constructor, like the rest.
SMASH_VISIBLE int __getgroups_chk(int size, gid_t* list, size_t listlen) {
    if (!g_real_getgroups_chk) return getgroups(size, list);
    if (g_syscall_wrap_disabled) return g_real_getgroups_chk(size, list, listlen);
    return smash::vm::retryWith1Buf(
        [&] { return g_real_getgroups_chk(size, list, listlen); },
        list, size > 0 ? static_cast<size_t>(size) * sizeof(gid_t) : 0);
}
SMASH_VISIBLE int __getgroups_chk_24(int size, gid_t* list, size_t listlen) {
    return __getgroups_chk(size, list, listlen);
}
__asm__(".symver __getgroups_chk_24,__getgroups_chk@GLIBC_2.4");

SMASH_VISIBLE int getcpu(unsigned int* cpu, unsigned int* node) __THROW {
    using fn_t = int(*)(unsigned int*, unsigned int*);
    SMASH_LAZY_RESOLVE(fn_t, getcpu);
    if (!real_getcpu) return syscall(SYS_getcpu, cpu, node, nullptr);
    SMASH_PASSTHROUGH_IF_DISABLED(getcpu, cpu, node);
    return smash::vm::retryWith2Bufs(
        [&] { return real_getcpu(cpu, node); },
        cpu, cpu ? sizeof(unsigned int) : 0,
        node, node ? sizeof(unsigned int) : 0);
}
SMASH_VISIBLE int getcpu_229(unsigned int* cpu, unsigned int* node) {
    return getcpu(cpu, node);
}
__asm__(".symver getcpu_229,getcpu@GLIBC_2.29");

// prctl is variadic and most options pass no pointer at all. Only the options
// that hand the kernel a buffer are warmed; the rest just retry, which costs
// nothing because they never EFAULT.
SMASH_VISIBLE int prctl(int option, ...) __THROW {
    using fn_t = int(*)(int, unsigned long, unsigned long, unsigned long, unsigned long);
    SMASH_LAZY_RESOLVE(fn_t, prctl);
    va_list ap;
    va_start(ap, option);
    unsigned long a2 = va_arg(ap, unsigned long);
    unsigned long a3 = va_arg(ap, unsigned long);
    unsigned long a4 = va_arg(ap, unsigned long);
    unsigned long a5 = va_arg(ap, unsigned long);
    va_end(ap);
    if (!real_prctl) return syscall(SYS_prctl, option, a2, a3, a4, a5);
    SMASH_PASSTHROUGH_IF_DISABLED(prctl, option, a2, a3, a4, a5);
    size_t len = 0;
    switch (option) {
        case PR_GET_NAME: case PR_SET_NAME: len = 16; break;           // TASK_COMM_LEN
#ifdef PR_GET_PDEATHSIG
        case PR_GET_PDEATHSIG: len = sizeof(int); break;
#endif
#ifdef PR_GET_CHILD_SUBREAPER
        case PR_GET_CHILD_SUBREAPER: len = sizeof(int); break;
#endif
#ifdef PR_GET_TID_ADDRESS
        case PR_GET_TID_ADDRESS: len = sizeof(void*); break;
#endif
        default: break;
    }
    auto* vm = smash::g_smash_vm_region;
    void* arg = reinterpret_cast<void*>(a2);
    return smash::vm::retryWithDecompress(
        [&] { return real_prctl(option, a2, a3, a4, a5); },
        [&] { if (vm && len && arg) smash::vm::walkPagesForFault(arg, len, vm); });
}

SMASH_VISIBLE int sigprocmask(int how, const sigset_t* set, sigset_t* oldset) __THROW {
    using fn_t = int(*)(int, const sigset_t*, sigset_t*);
    SMASH_LAZY_RESOLVE(fn_t, sigprocmask);
    const FaultSignalsKept kept(how == SIG_UNBLOCK ? nullptr : set);
    if (kept.set) set = kept.set;
    if (!real_sigprocmask) return syscall(SYS_rt_sigprocmask, how, set, oldset, _NSIG / 8);
    SMASH_PASSTHROUGH_IF_DISABLED(sigprocmask, how, set, oldset);
    // The new set is read before the mask changes (safe to retry); the old
    // one is written after it has changed, so a retry reported the new mask
    // as the old: bounced (withOut), written on success only. The bounce is
    // seeded from the caller's sigset_t, of which the kernel writes 8 bytes.
    return smash::vm::withOut(oldset, [&](sigset_t* o) {
        return smash::vm::retryWith1Buf(
            [&] { return real_sigprocmask(how, set, o); },
            set, set ? sizeof(sigset_t) : 0);
    }, [](int r) { return r == 0; });
}

// pthread_sigmask reports through its return value, not errno, so the retry
// predicate cannot see its failure: warm up front instead, like the
// pthread_*affinity_np pair.
SMASH_VISIBLE int pthread_sigmask(int how, const sigset_t* set, sigset_t* oldset) __THROW {
    using fn_t = int(*)(int, const sigset_t*, sigset_t*);
    SMASH_LAZY_RESOLVE(fn_t, pthread_sigmask);
    // (The copy is on the stack, so it needs no warming; a set that is left
    // as it is has just been read.)
    const FaultSignalsKept kept(how == SIG_UNBLOCK ? nullptr : set);
    if (kept.set) set = kept.set;
    if (!real_pthread_sigmask) return syscall(SYS_rt_sigprocmask, how, set, oldset, _NSIG / 8);
    SMASH_PASSTHROUGH_IF_DISABLED(pthread_sigmask, how, set, oldset);
    auto* vm = smash::g_smash_vm_region;
    if (vm && set) smash::vm::warmPages(set, sizeof(sigset_t), vm);
    // The old mask is written after the new one is applied (sigprocmask).
    return smash::vm::withOut(oldset, [&](sigset_t* o) { return real_pthread_sigmask(how, set, o); },
                              [](int r) { return r == 0; });
}
SMASH_VISIBLE int pthread_sigmask_232(int how, const sigset_t* set, sigset_t* oldset) {
    return pthread_sigmask(how, set, oldset);
}
__asm__(".symver pthread_sigmask_232,pthread_sigmask@GLIBC_2.32");

// sigsuspend: a handler that runs during the wait runs under the wait's
// mask (see FaultSignalsKept).
SMASH_VISIBLE int sigsuspend(const sigset_t* set) {
    using fn_t = int(*)(const sigset_t*);
    SMASH_LAZY_RESOLVE(fn_t, sigsuspend);
    const FaultSignalsKept kept(set);
    if (!real_sigsuspend) return syscall(SYS_rt_sigsuspend, kept.set, _NSIG / 8);
    return real_sigsuspend(kept.set);
}

// nanosleep's own retry loop reaches this wrapper (retryWithDecompress sleeps
// through it), but with a stack timespec that never EFAULTs, so the nesting is
// one level deep and terminates.
SMASH_VISIBLE int nanosleep(const struct timespec* req, struct timespec* rem) {
    using fn_t = int(*)(const struct timespec*, struct timespec*);
    SMASH_LAZY_RESOLVE(fn_t, nanosleep);
    if (!real_nanosleep) return syscall(SYS_nanosleep, req, rem);
    SMASH_PASSTHROUGH_IF_DISABLED(nanosleep, req, rem);
    // req is read before sleeping (safe to retry). rem is written after a
    // signal has interrupted the sleep: when that write faulted the call
    // returned EFAULT instead of EINTR and the retry slept the whole request
    // again. Bounced (withOut), seeded from the caller's and copied back on
    // every return, as nanosleep(&ts, &ts) loops expect.
    return smash::vm::withOut(rem, [&](struct timespec* r) {
        return smash::vm::retryWith1Buf(
            [&] { return real_nanosleep(req, r); },
            req, req ? sizeof(struct timespec) : 0);
    }, [](int) { return true; });
}

SMASH_VISIBLE int clock_nanosleep(clockid_t clock_id, int flags,
                                  const struct timespec* req, struct timespec* rem) {
    using fn_t = int(*)(clockid_t, int, const struct timespec*, struct timespec*);
    SMASH_LAZY_RESOLVE(fn_t, clock_nanosleep);
    if (!real_clock_nanosleep) return syscall(SYS_clock_nanosleep, clock_id, flags, req, rem);
    SMASH_PASSTHROUGH_IF_DISABLED(clock_nanosleep, clock_id, flags, req, rem);
    // clock_nanosleep returns the error code directly and leaves errno alone,
    // so the EFAULT retry has to key on the return value. It covers req only:
    // rem is written after the interrupted sleep (nanosleep), so it is bounced.
    auto* vm = smash::g_smash_vm_region;
    return smash::vm::withOut(rem, [&](struct timespec* r) {
        int ret = real_clock_nanosleep(clock_id, flags, req, r);
        for (int attempt = 0; ret == EFAULT && attempt < 8; ++attempt) {
            if (vm && req) smash::vm::walkPagesForFault(req, sizeof(struct timespec), vm);
            ret = real_clock_nanosleep(clock_id, flags, req, r);
        }
        return ret;
    }, [](int) { return true; });
}
SMASH_VISIBLE int clock_nanosleep_217(clockid_t clock_id, int flags,
                                      const struct timespec* req, struct timespec* rem) {
    return clock_nanosleep(clock_id, flags, req, rem);
}
#if !defined(__aarch64__)   // there GLIBC_2.17 is the base version already
__asm__(".symver clock_nanosleep_217,clock_nanosleep@GLIBC_2.17");
#endif

SMASH_VISIBLE int utimensat(int dirfd, const char* path,
                            const struct timespec times[2], int flags) __THROW {
    using fn_t = int(*)(int, const char*, const struct timespec*, int);
    SMASH_LAZY_RESOLVE(fn_t, utimensat);
    if (!real_utimensat) return syscall(SYS_utimensat, dirfd, path, times, flags);
    SMASH_PASSTHROUGH_IF_DISABLED(utimensat, dirfd, path, times, flags);
    auto* vm = smash::g_smash_vm_region;
    return smash::vm::retryWithDecompress(
        [&] { return real_utimensat(dirfd, path, times, flags); },
        [&] {
            walkPathForFault(path, vm);
            if (vm && times) smash::vm::walkPagesForFault(times, 2 * sizeof(struct timespec), vm);
        });
}
SMASH_VISIBLE int utimensat_26(int dirfd, const char* path,
                               const struct timespec times[2], int flags) {
    return utimensat(dirfd, path, times, flags);
}
__asm__(".symver utimensat_26,utimensat@GLIBC_2.6");

SMASH_VISIBLE int pipe(int pipefd[2]) __THROW {
    using fn_t = int(*)(int*);
    SMASH_LAZY_RESOLVE(fn_t, pipe);
    if (!real_pipe) return syscall(SYS_pipe2, pipefd, 0);
    SMASH_PASSTHROUGH_IF_DISABLED(pipe, pipefd);
    return smash::vm::retryWith1Buf([&] { return real_pipe(pipefd); },
                                    pipefd, 2 * sizeof(int));
}

SMASH_VISIBLE int pipe2(int pipefd[2], int flags) __THROW {
    using fn_t = int(*)(int*, int);
    SMASH_LAZY_RESOLVE(fn_t, pipe2);
    if (!real_pipe2) return syscall(SYS_pipe2, pipefd, flags);
    SMASH_PASSTHROUGH_IF_DISABLED(pipe2, pipefd, flags);
    return smash::vm::retryWith1Buf([&] { return real_pipe2(pipefd, flags); },
                                    pipefd, 2 * sizeof(int));
}
SMASH_VISIBLE int pipe2_29(int pipefd[2], int flags) { return pipe2(pipefd, flags); }
__asm__(".symver pipe2_29,pipe2@GLIBC_2.9");

SMASH_VISIBLE int socketpair(int domain, int type, int protocol, int sv[2]) __THROW {
    using fn_t = int(*)(int, int, int, int*);
    SMASH_LAZY_RESOLVE(fn_t, socketpair);
    if (!real_socketpair) return syscall(SYS_socketpair, domain, type, protocol, sv);
    SMASH_PASSTHROUGH_IF_DISABLED(socketpair, domain, type, protocol, sv);
    return smash::vm::retryWith1Buf(
        [&] { return real_socketpair(domain, type, protocol, sv); },
        sv, 2 * sizeof(int));
}

// ── pthread_create / pthread_exit at the version modern glibc uses ──────────
// alloc8 exports pthread_create/pthread_exit (linux_threads.cpp) to wrap every
// thread in a trampoline that calls xxthread_init / xxthread_cleanup. glibc
// 2.34 merged libpthread into libc and moved the default version to
// GLIBC_2.34, so a caller built against it binds libc directly and alloc8's
// interposer never runs for application threads. Measured on this tree before
// these aliases existed: of 200 application threads, 16 were wrapped — and all
// 16 were smash's own compressor threads, whose internal calls bind inside
// libsmash. Every unwrapped thread leaked its ~92 KiB ThreadCache.
//
// Forcing a caller to request pthread_create@GLIBC_2.2.5 flipped it: 216
// wrapped, 199 cache reuses, RSS growth 91.2 -> 0.3 KiB per thread. These
// aliases make that the default. The calls below resolve inside libsmash
// (-Bsymbolic), i.e. to alloc8's interposer.
SMASH_VISIBLE int pthread_create_234(pthread_t* thread, const pthread_attr_t* attr,
                                     void* (*start_routine)(void*), void* arg) {
    return pthread_create(thread, attr, start_routine, arg);
}
__asm__(".symver pthread_create_234,pthread_create@GLIBC_2.34");

SMASH_VISIBLE void pthread_exit_234(void* value_ptr) {
    pthread_exit(value_ptr);
    __builtin_unreachable();
}
__asm__(".symver pthread_exit_234,pthread_exit@GLIBC_2.34");

// ── Blocking waits on pthread and semaphore objects ────────────────────────
// From upstream #146. A thread blocked in a futex wait whose wait is
// interrupted has it started again by the kernel, which reads the futex
// word in kernel mode: on a page smash made inaccessible meanwhile that is
// EFAULT, and glibc aborts on it. Measured on this branch before these
// wrappers, one waiter per kind on a block that went cold (futex_wait_test):
//   pthread_cond_wait, pthread_mutex_lock, pthread_rwlock_rdlock/wrlock,
//   pthread_barrier_wait, sem_wait: abort at the first handled signal
//   their timed and clock forms: abort at the first SIGSTOP/SIGCONT (a
//     handled signal returns those to glibc, which reads the word itself)
// Each wrapper pins the object's pages for the wait (src/wait_pin.h). A
// lock is tried first, so one that is free pins nothing and costs the try:
// a mutex lock + unlock pair that nobody else wants 4.4 -> 5.7 ns, a mutex
// four threads fight over 68.6 -> 62 M pairs a second, the same with the
// pins switched off (SMASH_WAIT_PIN=0): it is the try's exchange on the
// lock word, not the pin.
// Sending a lock that is not on a page of smash's straight to glibc, with
// no try, was measured and is not done: with the full membership test (a
// probe of the external table for each end) a pair on a static mutex took
// 8.0 ns and four threads made 41 M pairs a second on it; with the arena's
// range and the count of tracked pages alone, 5.3 ns on a static mutex but
// 6.2 on one in the arena, and 54 to 61 M contended pairs against 62 to 65.
//
// The three that every lock of a program goes through bind glibc's own
// second names for them at load time, so they never resolve anything at
// run time. (Those names have one version each in libc, a hidden one since
// 2.34, which an unversioned reference still finds.) The others are looked
// up at their first use (all thirteen at load cost every process 0.3 ms of
// its start, 5.62 -> 5.93 ms for a program that does nothing), by version,
// in libc first: RTLD_NEXT has returned libsmash's own alias
// before (resolveFortified), and an unversioned pthread_cond_wait can be
// the pre-NPTL one of GLIBC_2.2.5, which takes its argument for a pointer
// to the condition variable.
extern "C" int __pthread_mutex_lock(pthread_mutex_t*);
extern "C" int __pthread_mutex_trylock(pthread_mutex_t*);
extern "C" int __pthread_rwlock_rdlock(pthread_rwlock_t*);
extern "C" int __pthread_rwlock_wrlock(pthread_rwlock_t*);
extern "C" int __pthread_rwlock_tryrdlock(pthread_rwlock_t*);
extern "C" int __pthread_rwlock_trywrlock(pthread_rwlock_t*);

namespace {
using smash::waitpin::Guard;
#if defined(__aarch64__)
#define SMASH_WAIT_BASE_VER "GLIBC_2.17"
#define SMASH_WAIT_COND_VER "GLIBC_2.17"
#else
#define SMASH_WAIT_BASE_VER "GLIBC_2.2.5"
#define SMASH_WAIT_COND_VER "GLIBC_2.3.2"
#endif
struct WaitReal {
    const char* name;
    const char* ver[2];            // tried in this order
    std::atomic<void*> fn{nullptr};
};
WaitReal g_wr_cond_wait{"pthread_cond_wait", {SMASH_WAIT_COND_VER, nullptr}};
WaitReal g_wr_cond_timedwait{"pthread_cond_timedwait", {SMASH_WAIT_COND_VER, nullptr}};
WaitReal g_wr_cond_clockwait{"pthread_cond_clockwait", {"GLIBC_2.34", "GLIBC_2.30"}};
WaitReal g_wr_mutex_timedlock{"pthread_mutex_timedlock", {"GLIBC_2.34", SMASH_WAIT_BASE_VER}};
WaitReal g_wr_mutex_clocklock{"pthread_mutex_clocklock", {"GLIBC_2.34", "GLIBC_2.30"}};
WaitReal g_wr_rw_timedrdlock{"pthread_rwlock_timedrdlock", {"GLIBC_2.34", SMASH_WAIT_BASE_VER}};
WaitReal g_wr_rw_timedwrlock{"pthread_rwlock_timedwrlock", {"GLIBC_2.34", SMASH_WAIT_BASE_VER}};
WaitReal g_wr_rw_clockrdlock{"pthread_rwlock_clockrdlock", {"GLIBC_2.34", "GLIBC_2.30"}};
WaitReal g_wr_rw_clockwrlock{"pthread_rwlock_clockwrlock", {"GLIBC_2.34", "GLIBC_2.30"}};
WaitReal g_wr_barrier_wait{"pthread_barrier_wait", {"GLIBC_2.34", SMASH_WAIT_BASE_VER}};
WaitReal g_wr_sem_wait{"sem_wait", {"GLIBC_2.34", SMASH_WAIT_BASE_VER}};
WaitReal g_wr_sem_timedwait{"sem_timedwait", {"GLIBC_2.34", SMASH_WAIT_BASE_VER}};
WaitReal g_wr_sem_clockwait{"sem_clockwait", {"GLIBC_2.34", "GLIBC_2.30"}};

// libc, then libpthread (glibc < 2.34 has them there), then whatever comes
// after libsmash; never a function of libsmash's own.
void* waitResolve(WaitReal& r) {
    Dl_info self{}, hit{};
    const void* const self_base =
        dladdr(reinterpret_cast<void*>(&waitResolve), &self) ? self.dli_fbase : nullptr;
    void* const libs[3] = {dlopen("libc.so.6", RTLD_LAZY | RTLD_NOLOAD),
                           dlopen("libpthread.so.0", RTLD_LAZY | RTLD_NOLOAD), RTLD_NEXT};
    for (void* lib : libs) {
        if (!lib) continue;
        for (const char* v : r.ver) {
            if (!v) continue;
            void* p = dlvsym(lib, r.name, v);
            if (p && !(dladdr(p, &hit) && hit.dli_fbase == self_base)) return p;
        }
    }
    return nullptr;
}
// A wait that cannot reach the C library's function has nothing right to
// return: a lock reported taken, or a wait reported over, is worse.
[[noreturn]] __attribute__((cold, noinline)) void waitUnresolved(const char* name) {
    char buf[160];
    const int n = smash::safe_snprintf(buf, sizeof(buf),
                                       "smash: FATAL: cannot find the C library's %s\n", name);
    if (n > 0) (void)!syscall(SYS_write, 2, buf, static_cast<size_t>(n));
    abort();
}
__attribute__((noinline)) void* waitRealSlow(WaitReal& r) {
    void* p = nullptr;
    if (!t_resolving_syscalls) {
        smash::early::Window early_window;   // dlvsym may calloc (glibc < 2.34)
        t_resolving_syscalls = true;
        p = waitResolve(r);
        t_resolving_syscalls = false;
    }
    if (!p) waitUnresolved(r.name);
    r.fn.store(p, std::memory_order_release);
    return p;
}
inline void* waitReal(WaitReal& r) {
    void* p = r.fn.load(std::memory_order_acquire);
    if (__builtin_expect(!p, 0)) p = waitRealSlow(r);
    return p;
}

// The contended half of the three locks, out of line: the wrapper itself
// is the try and a return.
__attribute__((noinline)) int waitMutexLock(pthread_mutex_t* m) {
    Guard g(m, sizeof(*m));
    return __pthread_mutex_lock(m);
}
__attribute__((noinline)) int waitRdLock(pthread_rwlock_t* l) {
    Guard g(l, sizeof(*l));
    return __pthread_rwlock_rdlock(l);
}
__attribute__((noinline)) int waitWrLock(pthread_rwlock_t* l) {
    Guard g(l, sizeof(*l));
    return __pthread_rwlock_wrlock(l);
}
}  // namespace

SMASH_VISIBLE int pthread_mutex_lock(pthread_mutex_t* m) {
    const int rc = __pthread_mutex_trylock(m);
    if (__builtin_expect(rc != EBUSY, 1)) return rc;
    return waitMutexLock(m);
}
SMASH_VISIBLE int pthread_mutex_timedlock(pthread_mutex_t* m, const struct timespec* t) {
    using fn_t = int (*)(pthread_mutex_t*, const struct timespec*);
    const int rc = __pthread_mutex_trylock(m);
    if (rc != EBUSY) return rc;
    Guard g(m, sizeof(*m));
    return reinterpret_cast<fn_t>(waitReal(g_wr_mutex_timedlock))(m, t);
}
SMASH_VISIBLE int pthread_mutex_clocklock(pthread_mutex_t* m, clockid_t clk, const struct timespec* t) {
    using fn_t = int (*)(pthread_mutex_t*, clockid_t, const struct timespec*);
    const int rc = __pthread_mutex_trylock(m);
    if (rc != EBUSY) return rc;
    Guard g(m, sizeof(*m));
    return reinterpret_cast<fn_t>(waitReal(g_wr_mutex_clocklock))(m, clk, t);
}
SMASH_VISIBLE int pthread_rwlock_rdlock(pthread_rwlock_t* l) {
    const int rc = __pthread_rwlock_tryrdlock(l);
    if (__builtin_expect(rc != EBUSY, 1)) return rc;
    return waitRdLock(l);
}
SMASH_VISIBLE int pthread_rwlock_wrlock(pthread_rwlock_t* l) {
    const int rc = __pthread_rwlock_trywrlock(l);
    if (__builtin_expect(rc != EBUSY, 1)) return rc;
    return waitWrLock(l);
}
SMASH_VISIBLE int pthread_rwlock_timedrdlock(pthread_rwlock_t* l, const struct timespec* t) {
    using fn_t = int (*)(pthread_rwlock_t*, const struct timespec*);
    const int rc = __pthread_rwlock_tryrdlock(l);
    if (rc != EBUSY) return rc;
    Guard g(l, sizeof(*l));
    return reinterpret_cast<fn_t>(waitReal(g_wr_rw_timedrdlock))(l, t);
}
SMASH_VISIBLE int pthread_rwlock_timedwrlock(pthread_rwlock_t* l, const struct timespec* t) {
    using fn_t = int (*)(pthread_rwlock_t*, const struct timespec*);
    const int rc = __pthread_rwlock_trywrlock(l);
    if (rc != EBUSY) return rc;
    Guard g(l, sizeof(*l));
    return reinterpret_cast<fn_t>(waitReal(g_wr_rw_timedwrlock))(l, t);
}
SMASH_VISIBLE int pthread_rwlock_clockrdlock(pthread_rwlock_t* l, clockid_t clk, const struct timespec* t) {
    using fn_t = int (*)(pthread_rwlock_t*, clockid_t, const struct timespec*);
    const int rc = __pthread_rwlock_tryrdlock(l);
    if (rc != EBUSY) return rc;
    Guard g(l, sizeof(*l));
    return reinterpret_cast<fn_t>(waitReal(g_wr_rw_clockrdlock))(l, clk, t);
}
SMASH_VISIBLE int pthread_rwlock_clockwrlock(pthread_rwlock_t* l, clockid_t clk, const struct timespec* t) {
    using fn_t = int (*)(pthread_rwlock_t*, clockid_t, const struct timespec*);
    const int rc = __pthread_rwlock_trywrlock(l);
    if (rc != EBUSY) return rc;
    Guard g(l, sizeof(*l));
    return reinterpret_cast<fn_t>(waitReal(g_wr_rw_clockwrlock))(l, clk, t);
}
// A condition wait sleeps on the condition variable and then, to take the
// mutex again, on the mutex.
SMASH_VISIBLE int pthread_cond_wait(pthread_cond_t* c, pthread_mutex_t* m) {
    using fn_t = int (*)(pthread_cond_t*, pthread_mutex_t*);
    Guard g(c, sizeof(*c), m, sizeof(*m));
    return reinterpret_cast<fn_t>(waitReal(g_wr_cond_wait))(c, m);
}
SMASH_VISIBLE int pthread_cond_timedwait(pthread_cond_t* c, pthread_mutex_t* m, const struct timespec* t) {
    using fn_t = int (*)(pthread_cond_t*, pthread_mutex_t*, const struct timespec*);
    Guard g(c, sizeof(*c), m, sizeof(*m));
    return reinterpret_cast<fn_t>(waitReal(g_wr_cond_timedwait))(c, m, t);
}
SMASH_VISIBLE int pthread_cond_clockwait(pthread_cond_t* c, pthread_mutex_t* m, clockid_t clk,
                                         const struct timespec* t) {
    using fn_t = int (*)(pthread_cond_t*, pthread_mutex_t*, clockid_t, const struct timespec*);
    Guard g(c, sizeof(*c), m, sizeof(*m));
    return reinterpret_cast<fn_t>(waitReal(g_wr_cond_clockwait))(c, m, clk, t);
}
SMASH_VISIBLE int pthread_barrier_wait(pthread_barrier_t* b) {
    using fn_t = int (*)(pthread_barrier_t*);
    Guard g(b, sizeof(*b));
    return reinterpret_cast<fn_t>(waitReal(g_wr_barrier_wait))(b);
}
SMASH_VISIBLE int sem_wait(sem_t* sm) {
    using fn_t = int (*)(sem_t*);
    Guard g(sm, sizeof(*sm));
    return reinterpret_cast<fn_t>(waitReal(g_wr_sem_wait))(sm);
}
SMASH_VISIBLE int sem_timedwait(sem_t* sm, const struct timespec* t) {
    using fn_t = int (*)(sem_t*, const struct timespec*);
    Guard g(sm, sizeof(*sm));
    return reinterpret_cast<fn_t>(waitReal(g_wr_sem_timedwait))(sm, t);
}
SMASH_VISIBLE int sem_clockwait(sem_t* sm, clockid_t clk, const struct timespec* t) {
    using fn_t = int (*)(sem_t*, clockid_t, const struct timespec*);
    Guard g(sm, sizeof(*sm));
    return reinterpret_cast<fn_t>(waitReal(g_wr_sem_clockwait))(sm, clk, t);
}

// The versions libc gives them now (2.34 took libpthread into libc; see
// smash_version_script.map.in). pthread_mutex_lock and the two untimed
// condition waits have had one version all along; the latter's is not the
// base one on x86-64, so the version script puts them in their node.
SMASH_VISIBLE int pthread_mutex_timedlock_234(pthread_mutex_t* m, const struct timespec* t) {
    return pthread_mutex_timedlock(m, t);
}
SMASH_VISIBLE int pthread_mutex_clocklock_234(pthread_mutex_t* m, clockid_t k, const struct timespec* t) {
    return pthread_mutex_clocklock(m, k, t);
}
SMASH_VISIBLE int pthread_rwlock_rdlock_234(pthread_rwlock_t* l) { return pthread_rwlock_rdlock(l); }
SMASH_VISIBLE int pthread_rwlock_wrlock_234(pthread_rwlock_t* l) { return pthread_rwlock_wrlock(l); }
SMASH_VISIBLE int pthread_rwlock_timedrdlock_234(pthread_rwlock_t* l, const struct timespec* t) {
    return pthread_rwlock_timedrdlock(l, t);
}
SMASH_VISIBLE int pthread_rwlock_timedwrlock_234(pthread_rwlock_t* l, const struct timespec* t) {
    return pthread_rwlock_timedwrlock(l, t);
}
SMASH_VISIBLE int pthread_rwlock_clockrdlock_234(pthread_rwlock_t* l, clockid_t k, const struct timespec* t) {
    return pthread_rwlock_clockrdlock(l, k, t);
}
SMASH_VISIBLE int pthread_rwlock_clockwrlock_234(pthread_rwlock_t* l, clockid_t k, const struct timespec* t) {
    return pthread_rwlock_clockwrlock(l, k, t);
}
SMASH_VISIBLE int pthread_cond_clockwait_234(pthread_cond_t* c, pthread_mutex_t* m, clockid_t k,
                                             const struct timespec* t) {
    return pthread_cond_clockwait(c, m, k, t);
}
SMASH_VISIBLE int pthread_barrier_wait_234(pthread_barrier_t* b) { return pthread_barrier_wait(b); }
SMASH_VISIBLE int sem_wait_234(sem_t* sm) { return sem_wait(sm); }
SMASH_VISIBLE int sem_timedwait_234(sem_t* sm, const struct timespec* t) { return sem_timedwait(sm, t); }
SMASH_VISIBLE int sem_clockwait_234(sem_t* sm, clockid_t k, const struct timespec* t) {
    return sem_clockwait(sm, k, t);
}
__asm__(".symver pthread_mutex_timedlock_234,pthread_mutex_timedlock@GLIBC_2.34");
__asm__(".symver pthread_mutex_clocklock_234,pthread_mutex_clocklock@GLIBC_2.34");
__asm__(".symver pthread_rwlock_rdlock_234,pthread_rwlock_rdlock@GLIBC_2.34");
__asm__(".symver pthread_rwlock_wrlock_234,pthread_rwlock_wrlock@GLIBC_2.34");
__asm__(".symver pthread_rwlock_timedrdlock_234,pthread_rwlock_timedrdlock@GLIBC_2.34");
__asm__(".symver pthread_rwlock_timedwrlock_234,pthread_rwlock_timedwrlock@GLIBC_2.34");
__asm__(".symver pthread_rwlock_clockrdlock_234,pthread_rwlock_clockrdlock@GLIBC_2.34");
__asm__(".symver pthread_rwlock_clockwrlock_234,pthread_rwlock_clockwrlock@GLIBC_2.34");
__asm__(".symver pthread_cond_clockwait_234,pthread_cond_clockwait@GLIBC_2.34");
__asm__(".symver pthread_barrier_wait_234,pthread_barrier_wait@GLIBC_2.34");
__asm__(".symver sem_wait_234,sem_wait@GLIBC_2.34");
__asm__(".symver sem_timedwait_234,sem_timedwait@GLIBC_2.34");
__asm__(".symver sem_clockwait_234,sem_clockwait@GLIBC_2.34");

// ── syscall(): futex waits past the pthread functions ──────────────────────
// From upstream #148. Rust's std (Mutex, Condvar, Once, thread parking),
// std::atomic::wait in libstdc++ and libc++, abseil and folly wait through
// libc's syscall(SYS_futex, ...) or syscall(SYS_futex_waitv, ...), and no
// pthread wrapper sees those waits. Measured here before this wrapper, a
// waiter per kind on a block that went cold: the raw calls return EFAULT,
// std::atomic::wait throws std::system_error. The wrapper pins the word's
// page for a futex call that sleeps, as the pthread wrappers do.
//
// It makes the system call itself, with libc's contract (six arguments,
// -1 and errno for a result in [-4095, -1]): there is nothing to look up,
// and smash's own syscall() calls, which bind here, stay safe wherever
// they are made from, the fault handler included.
#if defined(__x86_64__) || defined(__aarch64__)
using smash::rawSyscall6;
using smash::syscallResult;
namespace {
#ifndef SYS_futex_waitv
#define SYS_futex_waitv 449
#endif
// The futex calls that sleep, which are the ones the kernel may start
// again: FUTEX_WAIT (0), LOCK_PI (6), WAIT_BITSET (9), WAIT_REQUEUE_PI (11,
// which also sleeps towards the PI lock in its fifth argument), LOCK_PI2 (13).
inline bool futexSleeps(int cmd) {
    return cmd == 0 || cmd == 6 || cmd == 9 || cmd == 11 || cmd == 13;
}
struct FutexWaitv {   // struct futex_waitv (Linux 5.16)
    uint64_t val;
    uint64_t uaddr;
    uint32_t flags;
    uint32_t reserved;
};
// Out of line: the frame for 128 words' pins is not every call's. The
// list is pinned with its words (this branch's): a restarted call reads
// it again as well.
__attribute__((noinline)) long futexWaitvPinned(long nr, long a, long b, long c, long d, long e, long f) {
    const auto* v = reinterpret_cast<const FutexWaitv*>(a);
    const auto nv = static_cast<unsigned long>(b);
    smash::waitpin::GuardN<258> g;
    g.add(v, nv * sizeof(FutexWaitv));
    for (unsigned long k = 0; k < nv; ++k)
        g.add(reinterpret_cast<const void*>(static_cast<uintptr_t>(v[k].uaddr)), sizeof(uint32_t));
    return syscallResult(rawSyscall6(nr, a, b, c, d, e, f));
}
}  // namespace

// ── The descriptors smash keeps open are not the program's to close ────────
// util/fd_guard.h has the why. close() of one of them fails with EBADF, as
// for a number that is not open; close_range() and closefrom() close around
// them; dup2() and dup3() onto one of them get the number, and smash's
// descriptor another. syscall() below sends the same four system calls here.
// SMASH_NO_SYSCALL_WRAP=1 switches this off with the other wrappers.
#ifndef SYS_close_range
#define SYS_close_range 436
#endif
#ifndef CLOSE_RANGE_CLOEXEC
#define CLOSE_RANGE_CLOEXEC (1U << 2)
#endif
namespace {
inline int rawFdCall(long nr, long a, long b, long c) {
    return static_cast<int>(syscallResult(rawSyscall6(nr, a, b, c, 0, 0, 0)));
}
int closeRangeReal(unsigned first, unsigned last, int flags) {
    if (g_real_close_range) return g_real_close_range(first, last, flags);
    return rawFdCall(SYS_close_range, first, last, flags);
}
int closeRangeGuarded(unsigned first, unsigned last, int flags) {
    // (Marking them close-on-exec changes nothing: they all are.)
    if (g_syscall_wrap_disabled || !smash::fdguard::any() || first > last ||
        (static_cast<unsigned>(flags) & CLOSE_RANGE_CLOEXEC))
        return closeRangeReal(first, last, flags);
    int own[smash::fdguard::kMaxSlots + smash::fdguard::kMaxNumbers];
    const int n = smash::fdguard::ownedIn(first, last, own, static_cast<int>(sizeof(own) / sizeof(own[0])));
    unsigned lo = first;
    for (int i = 0; i < n; ++i) {
        const unsigned mine = static_cast<unsigned>(own[i]);
        if (mine > lo)
            if (const int r = closeRangeReal(lo, mine - 1, flags)) return r;
        lo = mine + 1;
    }
    return lo <= last ? closeRangeReal(lo, last, flags) : 0;
}
int dupOntoReal(int oldfd, int newfd, int flags, bool three) {
    if (three) return g_real_dup3 ? g_real_dup3(oldfd, newfd, flags) : rawFdCall(SYS_dup3, oldfd, newfd, flags);
    if (g_real_dup2) return g_real_dup2(oldfd, newfd);
#ifdef SYS_dup2
    return rawFdCall(SYS_dup2, oldfd, newfd, 0);
#else
    if (oldfd == newfd) return rawFdCall(SYS_fcntl, oldfd, F_GETFD, 0) < 0 ? -1 : newfd;
    return rawFdCall(SYS_dup3, oldfd, newfd, 0);
#endif
}
int dupOnto(int oldfd, int newfd, int flags, bool three) {
    // smash's descriptor makes room only for a call that can succeed, and
    // what it leaves on the number (a second name for smash's open file,
    // which the call replaces) is closed if the call fails after all.
    bool left = false;
    if (oldfd != newfd && !g_syscall_wrap_disabled && smash::fdguard::owned(newfd) &&
        rawSyscall6(SYS_fcntl, oldfd, F_GETFD, 0, 0, 0, 0) >= 0)
        left = smash::fdguard::moveAway(newfd);
    const int r = dupOntoReal(oldfd, newfd, flags, three);
    if (r < 0 && left) {
        const int e = errno;
        (void)rawSyscall6(SYS_close, newfd, 0, 0, 0, 0, 0);
        errno = e;
    }
    return r;
}
// What syscall() makes of the same calls.
__attribute__((noinline)) long guardedFdCall(long nr, long a, long b, long c) {
    if (nr == SYS_close_range)
        return closeRangeGuarded(static_cast<unsigned>(a), static_cast<unsigned>(b), static_cast<int>(c));
    if (nr == SYS_close) {
        if (!g_syscall_wrap_disabled && smash::fdguard::owned(static_cast<int>(a))) {
            errno = EBADF;
            return -1;
        }
        return syscallResult(rawSyscall6(nr, a, 0, 0, 0, 0, 0));
    }
    return dupOnto(static_cast<int>(a), static_cast<int>(b), nr == SYS_dup3 ? static_cast<int>(c) : 0,
                   nr == SYS_dup3);
}
inline bool isFdCall(long nr) {
#ifdef SYS_dup2
    if (nr == SYS_dup2) return true;
#endif
    return nr == SYS_close || nr == SYS_close_range || nr == SYS_dup3;
}
}  // namespace

SMASH_VISIBLE int close(int fd) {
    if (__builtin_expect(smash::fdguard::owned(fd), 0) && !g_syscall_wrap_disabled) {
        errno = EBADF;
        return -1;
    }
    if (g_real_close) return g_real_close(fd);
    return rawFdCall(SYS_close, fd, 0, 0);
}
SMASH_VISIBLE int close_range(unsigned int first, unsigned int last, int flags) noexcept {
    return closeRangeGuarded(first, last, flags);
}
SMASH_VISIBLE void closefrom(int lowfd) noexcept {
    const unsigned lo = lowfd < 0 ? 0u : static_cast<unsigned>(lowfd);
    if (closeRangeGuarded(lo, ~0u, 0) == 0) return;
    // A kernel without close_range (before 5.9): every number up to the
    // limit, as glibc does it then, less smash's.
    long max = sysconf(_SC_OPEN_MAX);
    if (max < 0 || max > (1L << 20)) max = 1L << 20;
    for (long fd = lo; fd < max; ++fd)
        if (g_syscall_wrap_disabled || !smash::fdguard::owned(static_cast<int>(fd)))
            (void)rawSyscall6(SYS_close, fd, 0, 0, 0, 0, 0);
}
SMASH_VISIBLE int dup2(int oldfd, int newfd) noexcept { return dupOnto(oldfd, newfd, 0, false); }
SMASH_VISIBLE int dup3(int oldfd, int newfd, int flags) noexcept { return dupOnto(oldfd, newfd, flags, true); }
// The versions callers bind (symbol_version_test): dup3 is GLIBC_2.9 on
// x86-64, close_range and closefrom are GLIBC_2.34 everywhere.
SMASH_VISIBLE int dup3_29(int oldfd, int newfd, int flags) noexcept { return dup3(oldfd, newfd, flags); }
SMASH_VISIBLE int close_range_234(unsigned int first, unsigned int last, int flags) noexcept {
    return close_range(first, last, flags);
}
SMASH_VISIBLE void closefrom_234(int lowfd) noexcept { closefrom(lowfd); }
__asm__(".symver dup3_29,dup3@GLIBC_2.9");
__asm__(".symver close_range_234,close_range@GLIBC_2.34");
__asm__(".symver closefrom_234,closefrom@GLIBC_2.34");

// The calls that change the memory map, made through syscall(), are the
// wrappers' below (from upstream #202; there for tracked external mappings).
// Measured before, every page compressed: on a malloc'd block, in either mode
// and with nothing switched on, mprotect made 2048 of 2048 pages read zero
// and MADV_DONTNEED left all 2048 with their old contents; on a tracked
// mapping (SMASH_TRACK_EXTERNAL=1) MADV_DONTNEED did the same and a moving
// mremap ended in SIGSEGV. A system call made by an instruction of the
// program's own is seen by nobody. smash's own five are mapSyscall()
// (util/raw_syscall.h) and never come here.
static void* mmapFor(const void* caller, void* addr, size_t len, int prot, int flags, int fd, off_t offset);
namespace {
inline bool isMapCall(long nr) {
    return nr == SYS_mmap || nr == SYS_munmap || nr == SYS_mremap || nr == SYS_madvise || nr == SYS_mprotect;
}
__attribute__((noinline)) long wrappedMapCall(long nr, long a, long b, long c, long d, long e, long f,
                                              const void* caller) {
    void* const p = reinterpret_cast<void*>(a);
    const auto len = static_cast<size_t>(b);
    switch (nr) {
    case SYS_mmap:
        return reinterpret_cast<long>(mmapFor(caller, p, len, static_cast<int>(c), static_cast<int>(d),
                                              static_cast<int>(e), static_cast<off_t>(f)));
    case SYS_munmap:
        return munmap(p, len);
    case SYS_mremap:
        return reinterpret_cast<long>(mremap(p, len, static_cast<size_t>(c), static_cast<int>(d),
                                             reinterpret_cast<void*>(e)));
    case SYS_madvise:
        return madvise(p, len, static_cast<int>(c));
    default:
        return mprotect(p, len, static_cast<int>(c));
    }
}
}  // namespace

SMASH_VISIBLE long syscall(long nr, ...) noexcept {
    va_list ap;
    va_start(ap, nr);
    const long a = va_arg(ap, long), b = va_arg(ap, long), c = va_arg(ap, long);
    const long d = va_arg(ap, long), e = va_arg(ap, long), f = va_arg(ap, long);
    va_end(ap);
    if (__builtin_expect(nr == SYS_futex, 0)) {
        const int cmd = static_cast<int>(b) & 127;   // FUTEX_CMD_MASK
        if (futexSleeps(cmd)) {
            smash::waitpin::Guard g(reinterpret_cast<const void*>(a), sizeof(uint32_t),
                                    cmd == 11 ? reinterpret_cast<const void*>(e) : nullptr, sizeof(uint32_t));
            return syscallResult(rawSyscall6(nr, a, b, c, d, e, f));
        }
    } else if (__builtin_expect(nr == SYS_futex_waitv, 0)) {
        if (a && b > 0 && b <= 128 && smash::g_smash_vm_region) return futexWaitvPinned(nr, a, b, c, d, e, f);
    } else if (__builtin_expect(isFdCall(nr), 0)) {
        return guardedFdCall(nr, a, b, c);
    } else if (__builtin_expect(isMapCall(nr), 0)) {
        // Not on a thread of smash's: a program's SIGSYS handler can run there
        // and make the trapped call with syscall(), while the thread holds
        // the lock of the page the wrapper would wait for.
        if (smash::g_smash_vm_region && !smash::g_smash_thread) return wrappedMapCall(nr, a, b, c, d, e, f, __builtin_return_address(0));
    }
    return syscallResult(rawSyscall6(nr, a, b, c, d, e, f));
}
#endif  // x86_64 || aarch64

// ── getcwd wrapper ──────────────────────────────────────────────────────────
// getcwd writes the current working directory path into a user-provided buffer.
// Uses the standard EFAULT-retry pattern like other syscall wrappers.

extern "C" void* smash_malloc_for_caller(size_t size);   // linux_foreign_malloc.cpp
SMASH_VISIBLE char* getcwd(char* buf, size_t size) {
    using fn_t = char*(*)(char*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, getcwd);

    // For the buf==NULL case, glibc allocates a buffer internally that may
    // land in a smash-managed page. The kernel can't take a SIGSEGV when
    // copy_to_user hits a protected page during the syscall — it returns
    // EFAULT instead. Without a buf to walk, we can't proactively warm.
    //
    // Workaround: use a stack buffer ourselves, then strdup the result so
    // the C++ filesystem layer's getcwd(NULL,0) idiom keeps working. The
    // stack page is already PROT_RW and unmanaged by smash. Apply the
    // standard EFAULT-retry pattern in case the stack itself is somehow
    // protected (shouldn't happen, but harmless).
    auto* vm = smash::g_smash_vm_region;
    if (!buf) {
        char tmp[PATH_MAX];
        auto do_getcwd_tmp = [&]() -> char* {
            if (!real_getcwd) {
                return (syscall(SYS_getcwd, tmp, sizeof(tmp)) < 0) ? nullptr : tmp;
            }
            return real_getcwd(tmp, sizeof(tmp));
        };
        char* ret = do_getcwd_tmp();
        long backoff_ns = 1000;
        for (int attempt = 0; ret == nullptr && errno == EFAULT && attempt < 8; ++attempt) {
            if (vm) smash::vm::walkPagesForFault(tmp, sizeof(tmp), vm);
            if (attempt > 0) {
                struct timespec ts = {0, backoff_ns};
                nanosleep(&ts, nullptr);
                backoff_ns *= 2;
            }
            ret = do_getcwd_tmp();
        }
        if (!ret) {
            // Longer than PATH_MAX: glibc's own getcwd(NULL, size) still
            // builds it (it walks the tree when the syscall cannot), and
            // allocates for it, so this one case is glibc's.
            if (errno == ERANGE && real_getcwd) return real_getcwd(nullptr, size);
            return nullptr;
        }
        // glibc's contract for buf == NULL: size 0 is a buffer as large as
        // needed; any other size is a buffer of `size` bytes, and a path that
        // does not fit is ERANGE. strdup for every size gave
        // getcwd(NULL, PATH_MAX) a buffer of strlen + 1 bytes, which the
        // caller may write PATH_MAX of.
        if (size == 0) return strdup(ret);
        const size_t len = strlen(ret) + 1;
        if (len > size) {
            errno = ERANGE;
            return nullptr;
        }
        // The caller frees it: the process's malloc, which is not smash's when
        // another allocator is loaded in front of it (as strdup above).
        auto* out = static_cast<char*>(smash_malloc_for_caller(size));
        if (out) memcpy(out, ret, len);
        return out;
    }

    // Standard retry pattern when caller supplied a buffer.
    auto do_getcwd = [&]() -> char* {
        if (!real_getcwd) {
            return (syscall(SYS_getcwd, buf, size) < 0) ? nullptr : buf;
        }
        return real_getcwd(buf, size);
    };

    char* ret = do_getcwd();
    long backoff_ns = 1000;
    for (int attempt = 0; ret == nullptr && errno == EFAULT && attempt < 8; ++attempt) {
        if (vm && size) smash::vm::walkPagesForFault(buf, size, vm);
        if (attempt > 0) {
            struct timespec ts = {0, backoff_ns};
            nanosleep(&ts, nullptr);
            backoff_ns *= 2;
        }
        ret = do_getcwd();
    }
    return ret;
}

// Legacy getcwd hooks removed - the direct wrapper above handles everything.

// ── Buffered I/O wrappers ───────────────────────────────────────────────────
// glibc's fread/fgets/fgetc call __read() internally without going through
// the PLT, so our read() wrapper never sees those calls.  We interpose the
// higher-level functions to warm+pin the FILE's internal buffer (where the
// kernel writes via copyin/copyout) before passing through to the real impl.
//
// glibc FILE struct: _IO_buf_base .. _IO_buf_end is the reserve area.


[[gnu::noinline]] static size_t freadHeld(size_t (*real)(void*, size_t, size_t, FILE*), void* ptr, size_t total,
                                          FILE* stream) {
    CallPins direct;
    direct.add(ptr, total, /*written=*/true);
    return retryStdioOnEfault(stream,
        [&] { return real(ptr, 1, total, stream); },
        [](size_t r) { return r == 0; });
}
[[gnu::noinline]] static size_t fwriteHeld(size_t (*real)(const void*, size_t, size_t, FILE*), const void* ptr,
                                           size_t total, FILE* stream) {
    CallPins direct;
    direct.add(ptr, total);
    if (stream->_IO_write_ptr > stream->_IO_write_base) return real(ptr, 1, total, stream);
    return retryStdioOnEfault(stream,
        [&] { return real(ptr, 1, total, stream); },
        [](size_t r) { return r == 0; });
}

SMASH_VISIBLE size_t fread(void* ptr, size_t size, size_t nmemb, FILE* stream) {
    using fn_t = size_t(*)(void*, size_t, size_t, FILE*);
    SMASH_LAZY_RESOLVE(fn_t, fread);
    if (!real_fread) return 0;
    auto* vm = smash::g_smash_vm_region;
    size_t total = size * nmemb;
    bool pin_buf = total && bufferInHeap(ptr, total, vm);
    // A read of the stream buffer's size or more goes straight into the
    // caller's memory, and can block there (see directIo, CallPins): held
    // for the call, out of line, so that a read that holds nothing does not
    // carry the pins' frame (it cost 2 ns of a 24 ns fread).
    const bool held = pin_buf && directIo(stream, total) && !g_syscall_wrap_disabled;
    if (pin_buf && !held) smash::vm::warmPages(ptr, total, vm);
    warmGlibcFileBuffer(stream, vm);
    if (total == 0) return real_fread(ptr, size, nmemb, stream);
    // In bytes, so a partly read item counts as progress (see
    // retryStdioOnEfault); glibc's own result is bytes_read / size.
    size_t bytes;
    if (held) [[unlikely]] {
        bytes = freadHeld(real_fread, ptr, total, stream);
    } else {
        bytes = retryStdioOnEfault(stream,
            [&] { return real_fread(ptr, 1, total, stream); },
            [](size_t r) { return r == 0; });
    }
    if (__builtin_expect(bytes == total, 1)) return nmemb;   // no divide; see fwrite
    return bytes / size;
}

SMASH_VISIBLE char* fgets(char* s, int size, FILE* stream) {
    using fn_t = char*(*)(char*, int, FILE*);
    SMASH_LAZY_RESOLVE(fn_t, fgets);
    if (!real_fgets) return nullptr;
    auto* vm = smash::g_smash_vm_region;
    bool pin_s = (s && size > 0) && bufferInHeap(s, static_cast<size_t>(size), vm);
    if (pin_s) smash::vm::warmPages(s, size, vm);
    warmGlibcFileBuffer(stream, vm);
    // fgets returns NULL on an error whether or not it had already consumed
    // part of the line, so NULL alone cannot tell a safe retry from one that
    // silently drops those characters. A call that starts with buffered data
    // consumes it before any refill, so any failure is partial: no retry. A
    // call that starts with an empty buffer is split so that exactly one
    // refill -- the first, which consumes nothing if it fails -- is retried:
    // read one character on its own, then the rest of the line without retry.
    if (!stream || !vm || !s || size < 2) return real_fgets(s, size, stream);
    // The common case -- data already buffered -- is decided without the
    // lock, which would cost ~5 ns a line; the buffer only empties once per
    // refill. An empty buffer is re-checked under the stream's (recursive)
    // lock, held across both halves so no other thread can take characters
    // from the middle of this line. A stream whose error flag is already set
    // is left to glibc: the second half's ferror() below has to mean an error
    // in this call.
    if (stream->_IO_read_ptr < stream->_IO_read_end) return real_fgets(s, size, stream);
    flockfile(stream);
    char* ret;
    if (stream->_IO_read_ptr < stream->_IO_read_end || ferror(stream)) {
        ret = real_fgets(s, size, stream);
    } else if (!retryStdioOnEfault(stream,
                   [&] { return real_fgets(s, 2, stream); },
                   [](char* r) { return r == nullptr; })) {
        ret = nullptr;
    } else if (size == 2 || s[0] == '\n') {
        ret = s;
    } else {
        // A NULL here with nothing more read is end of file, and the line is
        // the one character -- glibc's own short last line. An error returns
        // NULL, as glibc does after consuming part of a line, except EAGAIN,
        // for which glibc returns what it has.
        const int saved_errno = errno;
        errno = 0;
        ret = (!real_fgets(s + 1, size - 1, stream) && ferror(stream) && errno != EAGAIN)
            ? nullptr : s;
        if (errno == 0) errno = saved_errno;
    }
    funlockfile(stream);
    return ret;
}

SMASH_VISIBLE int fgetc(FILE* stream) {
    using fn_t = int(*)(FILE*);
    SMASH_LAZY_RESOLVE(fn_t, fgetc);
    if (!real_fgetc) return EOF;
    auto* vm = smash::g_smash_vm_region;
    warmGlibcFileBuffer(stream, vm);
    int ret = retryStdioOnEfault(stream,
        [&] { return real_fgetc(stream); },
        [](int r) { return r == EOF; });
    return ret;
}

SMASH_VISIBLE int getc(FILE* stream) {
    // getc is semantically identical to fgetc
    return fgetc(stream);
}

// _FORTIFY_SOURCE turns fgets/fread into these whenever the compiler knows
// the destination's size, and then the plain wrappers above never run: in
// full mode a fortified fgets on a stream whose buffer the compressor owned
// returned NULL with errno 14 on every call (stdio_chk_test; it surfaced as a
// UBSan-built test losing its children's output, since instrumentation is
// what made the size known there). A call that cannot overflow its buffer is
// exactly the plain call, so it takes the plain wrapper and its retry; one
// that could goes to glibc's own, whose check aborts as it always did.
//
// glibc's __fgets_chk reads at most min(n - 1, buflen) characters and aborts
// if that reaches buflen, so n <= buflen can never trip it. __fread_chk
// aborts if size * n overflows or exceeds buflen, before reading anything.
SMASH_VISIBLE char* __fgets_chk(char* s, size_t buflen, int n, FILE* stream) {
    if (!g_real_fgets_chk) return fgets(s, n, stream);
    if (g_syscall_wrap_disabled || (n > 0 && static_cast<size_t>(n) > buflen))
        return g_real_fgets_chk(s, buflen, n, stream);
    return fgets(s, n, stream);
}
SMASH_VISIBLE char* __fgets_chk_24(char* s, size_t buflen, int n, FILE* stream) {
    return __fgets_chk(s, buflen, n, stream);
}
__asm__(".symver __fgets_chk_24,__fgets_chk@GLIBC_2.4");

SMASH_VISIBLE size_t __fread_chk(void* ptr, size_t buflen, size_t size, size_t n, FILE* stream) {
    if (!g_real_fread_chk) return fread(ptr, size, n, stream);
    size_t bytes = 0;
    if (g_syscall_wrap_disabled || __builtin_mul_overflow(size, n, &bytes) || bytes > buflen)
        return g_real_fread_chk(ptr, buflen, size, n, stream);
    return fread(ptr, size, n, stream);
}
SMASH_VISIBLE size_t __fread_chk_27(void* ptr, size_t buflen, size_t size, size_t n, FILE* stream) {
    return __fread_chk(ptr, buflen, size, n, stream);
}
__asm__(".symver __fread_chk_27,__fread_chk@GLIBC_2.7");

SMASH_VISIBLE size_t fwrite(const void* ptr, size_t size, size_t nmemb, FILE* stream) {
    using fn_t = size_t(*)(const void*, size_t, size_t, FILE*);
    SMASH_LAZY_RESOLVE(fn_t, fwrite);
    if (!real_fwrite) return 0;
    auto* vm = smash::g_smash_vm_region;
    size_t total = size * nmemb;
    // Output of the stream buffer's size or more, and any output of an
    // unbuffered stream, is written straight from the caller's memory:
    // held for the call (fwriteHeld; out of line, as in fread).
    bool held = false;
    if (total && bufferInHeap(ptr, total, vm)) {
        held = directIo(stream, total) && !g_syscall_wrap_disabled;
        if (!held) smash::vm::warmPages(const_cast<void*>(ptr), total, vm);
    }
    warmGlibcFileBuffer(stream, vm);
    if (total == 0 || !stream) return real_fwrite(ptr, size, nmemb, stream);
    // In bytes: a partly written item is progress and must not be written
    // again. And not at all with output pending: a failed flush discards it
    // (see retryStdioOnEfault).
    //
    // The pending check reads the stream unlocked. Holding flockfile() across
    // the check and the call cost ~6 ns on every fwrite, a fifth of the call.
    // What the lock would buy is narrow: another thread buffering output
    // between the check and this call, then a failed flush -- and that
    // thread's own fwrite had already returned success, so glibc would not
    // have told it either; the lock only decides whether THIS caller hears of
    // the loss.
    size_t bytes;
    if (held) [[unlikely]] {
        bytes = fwriteHeld(real_fwrite, ptr, total, stream);
    } else if (stream->_IO_write_ptr > stream->_IO_write_base) {
        bytes = real_fwrite(ptr, 1, total, stream);
    } else {
        bytes = retryStdioOnEfault(stream,
            [&] { return real_fwrite(ptr, 1, total, stream); },
            [](size_t r) { return r == 0; });
    }
    // A branch, not `bytes == total ? nmemb : bytes / size`: the compiler
    // turned that into an unconditional 64-bit divide plus a cmov, ~9 ns on
    // every call.
    if (__builtin_expect(bytes == total, 1)) return nmemb;
    return bytes / size;
}

SMASH_VISIBLE int fflush(FILE* stream) {
    using fn_t = int(*)(FILE*);
    SMASH_LAZY_RESOLVE(fn_t, fflush);
    if (!real_fflush) return EOF;
    auto* vm = smash::g_smash_vm_region;
    warmGlibcFileBuffer(stream, vm);
    int ret = real_fflush(stream);
    return ret;
}

// ── The stream functions with no retry of their own ──────────────────
// What glibc hands the kernel from the caller's memory (directIo) is held
// for the call; nothing else is done here. The names are from upstream #185.
SMASH_VISIBLE size_t fread_unlocked(void* ptr, size_t size, size_t nmemb, FILE* stream) {
    using fn_t = size_t(*)(void*, size_t, size_t, FILE*);
    SMASH_LAZY_RESOLVE(fn_t, fread_unlocked);
    if (!real_fread_unlocked) return 0;
    CallPins direct;
    size_t total = 0;
    if (!g_syscall_wrap_disabled && !__builtin_mul_overflow(size, nmemb, &total) && total &&
        bufferInHeap(ptr, total, smash::g_smash_vm_region) && directIo(stream, total))
        direct.add(ptr, total, /*written=*/true);
    return real_fread_unlocked(ptr, size, nmemb, stream);
}
// (As __fread_chk: a call that cannot overflow is the plain call.)
SMASH_VISIBLE size_t __fread_unlocked_chk(void* ptr, size_t buflen, size_t size, size_t n, FILE* stream) {
    if (!g_real_fread_unlocked_chk) return fread_unlocked(ptr, size, n, stream);
    size_t bytes = 0;
    if (g_syscall_wrap_disabled || __builtin_mul_overflow(size, n, &bytes) || bytes > buflen)
        return g_real_fread_unlocked_chk(ptr, buflen, size, n, stream);
    return fread_unlocked(ptr, size, n, stream);
}
SMASH_VISIBLE size_t __fread_unlocked_chk_27(void* ptr, size_t buflen, size_t size, size_t n, FILE* stream) {
    return __fread_unlocked_chk(ptr, buflen, size, n, stream);
}
__asm__(".symver __fread_unlocked_chk_27,__fread_unlocked_chk@GLIBC_2.7");

SMASH_VISIBLE size_t fwrite_unlocked(const void* ptr, size_t size, size_t nmemb, FILE* stream) {
    using fn_t = size_t(*)(const void*, size_t, size_t, FILE*);
    SMASH_LAZY_RESOLVE(fn_t, fwrite_unlocked);
    if (!real_fwrite_unlocked) return 0;
    CallPins direct;
    size_t total = 0;
    if (!g_syscall_wrap_disabled && !__builtin_mul_overflow(size, nmemb, &total) && total &&
        bufferInHeap(ptr, total, smash::g_smash_vm_region) && directIo(stream, total))
        direct.add(ptr, total);
    return real_fwrite_unlocked(ptr, size, nmemb, stream);
}

// A string: its length is looked for only when it is on memory of smash's.
// That second strlen and the hop through here are the price: fputs of a
// 63-byte string, 15.2 ns before; 16.6 where the string is not smash's and
// 20.0 where it is (full mode). Making the call as the fwrite it is inside
// glibc, to measure the string once, came to the same 20.0.
static inline bool onSmashString(const char* s) {
    return !g_syscall_wrap_disabled && s && smash::waitpin::onSmashMemory(s, 1);
}
SMASH_VISIBLE int fputs(const char* s, FILE* stream) {
    using fn_t = int(*)(const char*, FILE*);
    SMASH_LAZY_RESOLVE(fn_t, fputs);
    if (!real_fputs) return EOF;
    if (!onSmashString(s) || !stream) [[likely]] return real_fputs(s, stream);
    const size_t n = strlen(s);
    CallPins direct;
    if (n && directIo(stream, n)) direct.add(s, n);
    return real_fputs(s, stream);
}
SMASH_VISIBLE int _IO_fputs(const char* s, FILE* stream) { return fputs(s, stream); }
SMASH_VISIBLE int fputs_unlocked(const char* s, FILE* stream) {
    using fn_t = int(*)(const char*, FILE*);
    SMASH_LAZY_RESOLVE(fn_t, fputs_unlocked);
    if (!real_fputs_unlocked) return EOF;
    if (!onSmashString(s) || !stream) [[likely]] return real_fputs_unlocked(s, stream);
    const size_t n = strlen(s);
    CallPins direct;
    if (n && directIo(stream, n)) direct.add(s, n);
    return real_fputs_unlocked(s, stream);
}
SMASH_VISIBLE int puts(const char* s) {
    using fn_t = int(*)(const char*);
    SMASH_LAZY_RESOLVE(fn_t, puts);
    if (!real_puts) return EOF;
    if (!onSmashString(s)) [[likely]] return real_puts(s);
    // (puts adds its newline under the stream's lock: it stays puts.)
    const size_t n = strlen(s);
    CallPins direct;
    if (n && directIo(stdout, n)) direct.add(s, n);
    return real_puts(s);
}
SMASH_VISIBLE int _IO_puts(const char* s) { return puts(s); }

// ── A buffer the program gives a stream, and the stream's end ────────
// See StreamHolds. The old buffer's hold ends after the call (setvbuf and
// the closes flush from it), the new one's begins after it too: a stream
// is not used before its setvbuf has returned.
SMASH_VISIBLE int setvbuf(FILE* stream, char* buf, int mode, size_t size) {
    using fn_t = int(*)(FILE*, char*, int, size_t);
    SMASH_LAZY_RESOLVE(fn_t, setvbuf);
    if (!real_setvbuf) { errno = ENOSYS; return -1; }
    if (g_syscall_wrap_disabled || !stream) return real_setvbuf(stream, buf, mode, size);
    const int old = StreamHolds::detach(stream);
    const int ret = real_setvbuf(stream, buf, mode, size);
    const int saved = errno;
    if (ret != 0) {
        StreamHolds::reattach(old, stream);
    } else {
        StreamHolds::attach(stream);   // first: it can be the buffer it was
        StreamHolds::release(old);
    }
    errno = saved;
    return ret;
}
SMASH_VISIBLE int _IO_setvbuf(FILE* stream, char* buf, int mode, size_t size) {
    return setvbuf(stream, buf, mode, size);
}
SMASH_VISIBLE void setbuffer(FILE* stream, char* buf, size_t size) {
    using fn_t = void(*)(FILE*, char*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, setbuffer);
    if (!real_setbuffer) return;
    if (g_syscall_wrap_disabled || !stream) return real_setbuffer(stream, buf, size);
    const int old = StreamHolds::detach(stream);
    real_setbuffer(stream, buf, size);
    const int saved = errno;
    StreamHolds::attach(stream);
    StreamHolds::release(old);
    errno = saved;
}
SMASH_VISIBLE void _IO_setbuffer(FILE* stream, char* buf, size_t size) { setbuffer(stream, buf, size); }
// (glibc's setbuf calls its setbuffer from inside: a wrapper of its own.)
SMASH_VISIBLE void setbuf(FILE* stream, char* buf) { setbuffer(stream, buf, BUFSIZ); }

SMASH_VISIBLE int fclose(FILE* stream) {
    using fn_t = int(*)(FILE*);
    SMASH_LAZY_RESOLVE(fn_t, fclose);
    if (!real_fclose) { errno = ENOSYS; return EOF; }
    if (__builtin_expect(!StreamHolds::any(), 1)) return real_fclose(stream);
    const int slot = StreamHolds::detach(stream);
    const int ret = real_fclose(stream);
    const int saved = errno;
    StreamHolds::release(slot);
    errno = saved;
    return ret;
}
SMASH_VISIBLE int _IO_fclose(FILE* stream) { return fclose(stream); }
SMASH_VISIBLE int pclose(FILE* stream) {
    using fn_t = int(*)(FILE*);
    SMASH_LAZY_RESOLVE(fn_t, pclose);
    if (!real_pclose) { errno = ENOSYS; return -1; }
    if (__builtin_expect(!StreamHolds::any(), 1)) return real_pclose(stream);
    const int slot = StreamHolds::detach(stream);
    const int ret = real_pclose(stream);
    const int saved = errno;
    StreamHolds::release(slot);
    errno = saved;
    return ret;
}
SMASH_VISIBLE int fcloseall(void) {
    using fn_t = int(*)(void);
    SMASH_LAZY_RESOLVE(fn_t, fcloseall);
    if (!real_fcloseall) return EOF;
    int slots[StreamHolds::kMax];
    const int n = StreamHolds::detachAll(slots);
    const int ret = real_fcloseall();
    const int saved = errno;
    for (int i = 0; i < n; ++i) StreamHolds::release(slots[i]);
    errno = saved;
    return ret;
}

// NOTE: ioctl is NOT interposed. The variadic signature makes it impossible
// to know whether the third argument is a pointer or integer, and guessing
// wrong corrupts warmPages/pinPages calls. Most ioctls use stack buffers
// or non-heap memory anyway.

// epoll_wait/epoll_pwait - libevent allocates event buffers via malloc,
// so they ARE Smash-managed and need warming before kernel access.
// NOTE: Some apps (libevent) may mmap their own buffers, so we warm
// unconditionally if events is non-null to avoid EFAULT from kernel.
SMASH_VISIBLE int epoll_wait(int epfd, struct epoll_event* events, int maxevents, int timeout) {
    using fn_t = int(*)(int, struct epoll_event*, int, int);
    SMASH_LAZY_RESOLVE(fn_t, epoll_wait);
    if (!real_epoll_wait) {
#ifdef SYS_epoll_wait
        return syscall(SYS_epoll_wait, epfd, events, maxevents, timeout);
#else
        // arm64 / riscv have no SYS_epoll_wait; route via epoll_pwait
        // with NULL sigmask. _NSIG/8 = 8 (kernel sigset_t size).
        return syscall(SYS_epoll_pwait, epfd, events, maxevents, timeout, nullptr, 8);
#endif
    }
    auto* vm = smash::g_smash_vm_region;
    size_t size = static_cast<size_t>(maxevents) * sizeof(struct epoll_event);
    bool in_heap = bufferInHeap(events, size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_epoll_wait(epfd, events, maxevents, timeout); },
        [&] { if (in_heap) smash::vm::walkPagesForFault(events, size, vm); });
    return ret;
}

SMASH_VISIBLE int epoll_pwait(int epfd, struct epoll_event* events, int maxevents, int timeout, const sigset_t* sigmask) {
    using fn_t = int(*)(int, struct epoll_event*, int, int, const sigset_t*);
    SMASH_LAZY_RESOLVE(fn_t, epoll_pwait);
    const FaultSignalsKept kept(sigmask);
    sigmask = kept.set;
    if (!real_epoll_pwait) return syscall(SYS_epoll_pwait, epfd, events, maxevents, timeout, sigmask, _NSIG / 8);
    auto* vm = smash::g_smash_vm_region;
    size_t size = static_cast<size_t>(maxevents) * sizeof(struct epoll_event);
    bool in_heap = bufferInHeap(events, size, vm);
    int ret = smash::vm::retryWithDecompress(
        [&] { return real_epoll_pwait(epfd, events, maxevents, timeout, sigmask); },
        [&] { if (in_heap) smash::vm::walkPagesForFault(events, size, vm); });
    return ret;
}

// Versioned symbol aliases for epoll_wait/epoll_pwait
// libevent requests epoll_wait@GLIBC_2.3.2, glibc uses 2.2.5 internally
// We export both versions pointing to the same implementation
SMASH_VISIBLE int epoll_wait_232(int epfd, struct epoll_event* events, int maxevents, int timeout) {
    // Forward to the main implementation
    return epoll_wait(epfd, events, maxevents, timeout);
}


// ── fstat versioned aliases (GLIBC_2.33) ────────────────────────────────────
// glibc 2.34 re-versioned fstat/fstat64 from GLIBC_2.2.5 to GLIBC_2.33 to
// carry y2038-safe struct stat. C++ binaries on Ubuntu 22.04+ reference
// fstat@GLIBC_2.33 specifically; without these aliases the dynamic linker
// won't match our LD_PRELOAD'd fstat (which lives at GLIBC_2.2.5) and
// goes to glibc directly.
SMASH_VISIBLE int fstat_233(int fd, struct stat* st) {
    return fstat(fd, st);
}
SMASH_VISIBLE int fstat64_233(int fd, struct stat64* st) {
    return fstat64(fd, st);
}
SMASH_VISIBLE int stat_233(const char* path, struct stat* st) {
    return stat(path, st);
}
SMASH_VISIBLE int stat64_233(const char* path, struct stat64* st) {
    return stat64(path, st);
}
SMASH_VISIBLE int lstat_233(const char* path, struct stat* st) {
    return lstat(path, st);
}
SMASH_VISIBLE int lstat64_233(const char* path, struct stat64* st) {
    return lstat64(path, st);
}
SMASH_VISIBLE int fstatat_233(int dirfd, const char* path, struct stat* st, int flags) {
    return fstatat(dirfd, path, st, flags);
}
SMASH_VISIBLE int fstatat64_233(int dirfd, const char* path, struct stat64* st, int flags) {
    return fstatat64(dirfd, path, st, flags);
}
// statx was introduced in glibc 2.28 — binaries reference statx@GLIBC_2.28.
SMASH_VISIBLE int statx_228(int dirfd, const char* path, int flags,
                             unsigned int mask, struct statx* buf) {
    return statx(dirfd, path, flags, mask, buf);
}
// getdents64 userspace function added in glibc 2.30 — binaries built
// against glibc 2.30+ reference getdents64@GLIBC_2.30.
SMASH_VISIBLE ssize_t getdents64_230(int fd, void* dirp, size_t count) {
    return getdents64(fd, dirp, count);
}
// preadv / pwritev introduced in glibc 2.10.
SMASH_VISIBLE ssize_t preadv_210(int fd, const struct iovec* iov, int iovcnt, off_t offset) {
    return preadv(fd, iov, iovcnt, offset);
}
SMASH_VISIBLE ssize_t pwritev_210(int fd, const struct iovec* iov, int iovcnt, off_t offset) {
    return pwritev(fd, iov, iovcnt, offset);
}
// preadv2 / pwritev2 introduced in glibc 2.26.
SMASH_VISIBLE ssize_t preadv2_226(int fd, const struct iovec* iov, int iovcnt, off_t offset, int flags) {
    return preadv2(fd, iov, iovcnt, offset, flags);
}
SMASH_VISIBLE ssize_t pwritev2_226(int fd, const struct iovec* iov, int iovcnt, off_t offset, int flags) {
    return pwritev2(fd, iov, iovcnt, offset, flags);
}

// The large-file names. Where a 32-bit system has two functions, glibc on a
// 64-bit one has one function under two names: pread and pread64, preadv and
// preadv64, getrlimit and getrlimit64. A program built with
// -D_FILE_OFFSET_BITS=64 binds the second (the headers redirect the first to
// it), and so does one that calls it by name: Python, git, the
// distributions' SQLite, libuv. A wrapper under the first name only does not
// exist for them: a pread64 into a compressed buffer was EFAULT. The types
// are the same on LP64, so each is the wrapper again. (And prlimit, the other
// way round: the wrapper was prlimit64's alone.)
SMASH_VISIBLE ssize_t pread64(int fd, void* buf, size_t count, off64_t offset) {
    return pread(fd, buf, count, offset);
}
SMASH_VISIBLE ssize_t pwrite64(int fd, const void* buf, size_t count, off64_t offset) {
    return pwrite(fd, buf, count, offset);
}
SMASH_VISIBLE ssize_t preadv64(int fd, const struct iovec* iov, int iovcnt, off64_t offset) {
    return preadv(fd, iov, iovcnt, offset);
}
SMASH_VISIBLE ssize_t pwritev64(int fd, const struct iovec* iov, int iovcnt, off64_t offset) {
    return pwritev(fd, iov, iovcnt, offset);
}
SMASH_VISIBLE ssize_t preadv64v2(int fd, const struct iovec* iov, int iovcnt, off64_t offset, int flags) {
    return preadv2(fd, iov, iovcnt, offset, flags);
}
SMASH_VISIBLE ssize_t pwritev64v2(int fd, const struct iovec* iov, int iovcnt, off64_t offset, int flags) {
    return pwritev2(fd, iov, iovcnt, offset, flags);
}
SMASH_VISIBLE ssize_t preadv64_210(int fd, const struct iovec* iov, int iovcnt, off64_t offset) {
    return preadv(fd, iov, iovcnt, offset);
}
SMASH_VISIBLE ssize_t pwritev64_210(int fd, const struct iovec* iov, int iovcnt, off64_t offset) {
    return pwritev(fd, iov, iovcnt, offset);
}
SMASH_VISIBLE ssize_t preadv64v2_226(int fd, const struct iovec* iov, int iovcnt, off64_t offset, int flags) {
    return preadv2(fd, iov, iovcnt, offset, flags);
}
SMASH_VISIBLE ssize_t pwritev64v2_226(int fd, const struct iovec* iov, int iovcnt, off64_t offset, int flags) {
    return pwritev2(fd, iov, iovcnt, offset, flags);
}
static_assert(sizeof(struct rlimit64) == sizeof(struct rlimit) && sizeof(struct statfs64) == sizeof(struct statfs) &&
              sizeof(struct statvfs64) == sizeof(struct statvfs) && sizeof(off64_t) == sizeof(off_t),
              "the large-file names are the plain wrappers only where the types are the same");
SMASH_VISIBLE int getrlimit64(__rlimit_resource_t resource, struct rlimit64* rlim) __THROW {
    return getrlimit(resource, reinterpret_cast<struct rlimit*>(rlim));
}
SMASH_VISIBLE int setrlimit64(__rlimit_resource_t resource, const struct rlimit64* rlim) __THROW {
    return setrlimit(resource, reinterpret_cast<const struct rlimit*>(rlim));
}
SMASH_VISIBLE int prlimit(__pid_t pid, enum __rlimit_resource resource, const struct rlimit* new_limit,
                          struct rlimit* old_limit) __THROW {
    return prlimit64(pid, resource, reinterpret_cast<const struct rlimit64*>(new_limit),
                     reinterpret_cast<struct rlimit64*>(old_limit));
}
SMASH_VISIBLE int prlimit_213(__pid_t pid, enum __rlimit_resource resource, const struct rlimit* new_limit,
                              struct rlimit* old_limit) {
    return prlimit64(pid, resource, reinterpret_cast<const struct rlimit64*>(new_limit),
                     reinterpret_cast<struct rlimit64*>(old_limit));
}
SMASH_VISIBLE int statvfs64(const char* path, struct statvfs64* st) __THROW {
    return statvfs(path, reinterpret_cast<struct statvfs*>(st));
}
SMASH_VISIBLE int fstatvfs64(int fd, struct statvfs64* st) __THROW {
    return fstatvfs(fd, reinterpret_cast<struct statvfs*>(st));
}
SMASH_VISIBLE int fstatfs64(int fd, struct statfs64* st) __THROW {
    return fstatfs(fd, reinterpret_cast<struct statfs*>(st));
}

// ── External-mapping interposers (mmap / munmap / madvise / mprotect / mremap)
//
// Application-direct mmap calls (bundled jemalloc / mimalloc arenas, CPython
// obmalloc arenas, FFmpeg frame pools) bypass smash's malloc and so escape
// compression. With SMASH_TRACK_EXTERNAL=1, private anonymous RW mappings are
// registered with VmRegion's external-page hash so the compressor's tick sees
// them (policy: ext::eligibleMapping in external_track.h), and every later
// call that changes such memory first settles smash's state for it
// (ext::detachRange → CompressorThread::detachExternalRange).
//
// smash's own mmap/madvise/mprotect go through raw syscalls (platform_mem.h),
// so none of these wrappers ever sees smash-internal memory.

// Unresolved (a dlsym recursion on this thread): the raw syscall. Returning
// MAP_FAILED here failed an application's own mmap once, with a stale errno.
static void* rawMmap(void* addr, size_t len, int prot, int flags, int fd, off64_t offset) {
    return reinterpret_cast<void*>(smash::mapSyscall(SYS_mmap, addr, len, prot, flags, fd, offset));
}

// A new mapping made by the code at `caller`.
static inline void registerMapping(smash::VmRegion* vm, const void* caller, void* p, size_t len, int prot, int flags) {
    if (vm && smash::ext::enabled() && smash::ext::eligibleMapping(prot, flags) && smash::ext::trackCaller(caller))
        smash::ext::registerRange(vm, p, len);
}

// mmap() for the code at `caller`: libc's name, and syscall(SYS_mmap).
static void* mmapFor(const void* caller, void* addr, size_t len, int prot, int flags, int fd, off_t offset) {
    using fn_t = void*(*)(void*, size_t, int, int, int, off_t);
    SMASH_LAZY_RESOLVE(fn_t, mmap);
    auto* vm = smash::g_smash_vm_region;
    // MAP_FIXED replaces whatever was mapped there: settle tracked pages
    // first. Restore (not discard): if the mmap fails, the old mapping may
    // survive and must still hold its data.
    if (vm && (flags & MAP_FIXED) && addr && len)
        smash::ext::detachRange(vm, addr, len, smash::ext::kRestore);
    void* ret = real_mmap ? real_mmap(addr, len, prot, flags, fd, offset)
                          : rawMmap(addr, len, prot, flags, fd, offset);
    if (ret == MAP_FAILED || len == 0) return ret;
    registerMapping(vm, caller, ret, len, prot, flags);
    return ret;
}
SMASH_VISIBLE void* mmap(void* addr, size_t len, int prot, int flags, int fd, off_t offset) {
    return mmapFor(__builtin_return_address(0), addr, len, prot, flags, fd, offset);
}

// mmap64 is the LFS (Large File Support) version used internally by glibc
SMASH_VISIBLE void* mmap64(void* addr, size_t len, int prot, int flags, int fd, off64_t offset) {
    using fn_t = void*(*)(void*, size_t, int, int, int, off64_t);
    SMASH_LAZY_RESOLVE(fn_t, mmap64);
    auto* vm = smash::g_smash_vm_region;
    if (vm && (flags & MAP_FIXED) && addr && len)
        smash::ext::detachRange(vm, addr, len, smash::ext::kRestore);
    void* ret = real_mmap64 ? real_mmap64(addr, len, prot, flags, fd, offset)
                            : rawMmap(addr, len, prot, flags, fd, offset);
    if (ret == MAP_FAILED || len == 0) return ret;
    registerMapping(vm, __builtin_return_address(0), ret, len, prot, flags);
    return ret;
}

SMASH_VISIBLE int munmap(void* addr, size_t len) {
    using fn_t = int(*)(void*, size_t);
    SMASH_LAZY_RESOLVE(fn_t, munmap);
    auto* vm = smash::g_smash_vm_region;
    // Untrack and free the blobs under the page locks BEFORE the real munmap,
    // so that no compressor thread is reading a page as it goes away; no
    // system call runs under a page lock.
    if (vm && addr && len) smash::ext::detachRange(vm, addr, len, smash::ext::kUnmap);
    if (!real_munmap) return static_cast<int>(smash::mapSyscall(SYS_munmap, addr, len));
    return real_munmap(addr, len);
}

// sbrk / __sbrk: bundled allocators that grow the program break themselves
// (gperftools tcmalloc's SbrkSysAllocator calls __sbrk) get private anonymous
// RW heap. glibc malloc's own break growth is an internal call and never
// reaches these wrappers.
namespace {
using sbrk_fn = void* (*)(intptr_t);
void* trackedSbrk(sbrk_fn real, intptr_t inc) {
    auto* vm = smash::g_smash_vm_region;
    if (vm && inc < 0) {
        // Shrink: [brk+inc, brk) goes away. Drop smash's state first (same
        // ordering as munmap, so no worker is mid-snapshot on it).
        char* cur = static_cast<char*>(real(0));
        if (cur != reinterpret_cast<char*>(-1))
            smash::ext::detachRange(vm, cur + inc, static_cast<size_t>(-inc), smash::ext::kUnmap);
    }
    void* old = real(inc);
    if (vm && inc > 0 && old != reinterpret_cast<void*>(-1))
        smash::ext::registerRange(vm, old, static_cast<size_t>(inc));
    return old;
}
}  // namespace

SMASH_VISIBLE void* sbrk(intptr_t inc) {
    using fn_t = void*(*)(intptr_t);
    SMASH_LAZY_RESOLVE(fn_t, sbrk);
    if (!real_sbrk) { errno = ENOMEM; return reinterpret_cast<void*>(-1); }
    return trackedSbrk(real_sbrk, inc);
}

SMASH_VISIBLE void* __sbrk(intptr_t inc) {
    using fn_t = void*(*)(intptr_t);
    SMASH_LAZY_RESOLVE(fn_t, __sbrk);
    if (!real___sbrk) { errno = ENOMEM; return reinterpret_cast<void*>(-1); }
    return trackedSbrk(real___sbrk, inc);
}

// The application's own mprotect, discarding madvise or mlock on memory it
// got from malloc (a page of the arena). The kernel knows nothing of a
// compressed page: it is an inaccessible mapping with no frame. Measured on
// an 8 MiB block with every page compressed, in both malloc modes:
// mprotect(PROT_READ) made 2048 of 2048 pages read zero (readable now, so no
// fault and no restore), madvise(MADV_DONTNEED) left all 2048 with their old
// contents (nothing to drop, and the next access restored the blob), mlock
// failed with ENOMEM. So what is compressed in the range comes back first,
// the way smash_hint_hot brings it back: on this thread, not counted as a
// fault, and marked so that no worker claims the page before its next scan.
// Two compares for a range outside the arena (test_arena_app_calls).
//
// Not covered: the pages stay smash's. One the application made read-only or
// inaccessible is compressed again when it has gone cold and comes back
// read-write, and locked pages are compressed like any other
// (agents/syscall-compat.md, "The application's calls on arena memory").
static inline void settleArenaRange(smash::VmRegion* vm, const void* addr, size_t len) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    const uintptr_t b = reinterpret_cast<uintptr_t>(vm->base());
    const uintptr_t e = b + vm->contigPages() * smash::kPageSize;
    if (a + len < a || a >= e || a + len <= b) return;
    if (auto fn = smash::g_smash_arena_settle.load(std::memory_order_acquire)) fn(a, a + len);
}

// madvise: allocators purge freed extents with DONTNEED / FREE. Drop smash's
// blob for those pages first, or a later access would decompress stale data
// over memory the allocator believes is zero (jemalloc's calloc fast path).
SMASH_VISIBLE int madvise(void* addr, size_t len, int advice) {
    // Direct syscall (glibc's madvise is a bare syscall wrapper): no dlsym
    // resolution window in which the call could fail.
    auto* vm = smash::g_smash_vm_region;
    if (!vm || !addr || !len) return static_cast<int>(smash::mapSyscall(SYS_madvise, addr, len, advice));
    if (smash::ext::discardAdvice(advice)) {
        smash::ext::detachRange(vm, addr, len, smash::ext::kPurge);
        settleArenaRange(vm, addr, len);
    } else if (const int bits = smash::ext::holdAdvice(advice)) {
        guardRange(vm, addr, len, bits);
        const int rc = static_cast<int>(smash::mapSyscall(SYS_madvise, addr, len, advice));
        if (rc != 0) {   // a kernel without the advice: nothing to hold for
            const int e = errno;
            holdArenaRange(vm, addr, len, bits, false);
            errno = e;
        }
        return rc;
    } else if (const int back = smash::ext::unholdAdvice(advice)) {
        const int rc = static_cast<int>(smash::mapSyscall(SYS_madvise, addr, len, advice));
        if (rc == 0) holdArenaRange(vm, addr, len, back, false);
        return rc;
    } else if (smash::ext::populateAdvice(advice)) {
        // The pages are to be in memory: what is compressed comes back
        // first, and stays smash's (an external range is tracked again).
        const size_t tracked = smash::ext::detachRange(vm, addr, len, smash::ext::kRestore);
        settleArenaRange(vm, addr, len);
        const int rc = static_cast<int>(smash::mapSyscall(SYS_madvise, addr, len, advice));
        if (tracked &&
            tracked == (smash::ext::pageUp(addr, len) - smash::ext::pageDown(addr)) / smash::kPageSize) {
            const int e = errno;
            smash::ext::registerRange(vm, addr, len);
            errno = e;
        }
        return rc;
    }
    return static_cast<int>(smash::mapSyscall(SYS_madvise, addr, len, advice));
}

// mprotect: the app takes over the protection of these pages (guard pages,
// read-only freezing, W^X). Put compressed contents back and untrack them,
// then re-register if the range ends up plain RW again.
SMASH_VISIBLE int mprotect(void* addr, size_t len, int prot) {
    auto* vm = smash::g_smash_vm_region;
    size_t tracked = 0;
    if (vm && addr && len) {
        tracked = smash::ext::detachRange(vm, addr, len, smash::ext::kRestore);
        settleArenaRange(vm, addr, len);
    }
    int rc = static_cast<int>(smash::mapSyscall(SYS_mprotect, addr, len, prot));
    // Only re-track a range that was wholly tracked before (so it is known
    // private anonymous memory).
    if (rc == 0 && tracked && prot == (PROT_READ | PROT_WRITE) &&
        tracked == (smash::ext::pageUp(addr, len) - smash::ext::pageDown(addr)) / smash::kPageSize)
        smash::ext::registerRange(vm, addr, len);
    return rc;
}

// mlock / mlock2 / mlockall: locked memory is to stay resident (and may hold
// secrets kept out of swap), so a tracked external page is restored and
// untracked before it is locked; locking a compressed one failed with ENOMEM
// (it is PROT_NONE). mlockall untracks every external page, and with
// MCL_FUTURE no later mapping is tracked. From upstream #127. Raw system
// calls: glibc's are bare wrappers, and smash's own mlock of a pinned store
// must not wait for a dlsym.
SMASH_VISIBLE int mlock(const void* addr, size_t len) {
    auto* vm = smash::g_smash_vm_region;
    if (vm && addr && len) {
        smash::ext::detachRange(vm, const_cast<void*>(addr), len, smash::ext::kRestore);
        settleArenaRange(vm, addr, len);
    }
    return static_cast<int>(syscall(SYS_mlock, addr, len));
}
SMASH_VISIBLE int mlock2(const void* addr, size_t len, unsigned int flags) {
    auto* vm = smash::g_smash_vm_region;
    if (vm && addr && len) {
        smash::ext::detachRange(vm, const_cast<void*>(addr), len, smash::ext::kRestore);
        settleArenaRange(vm, addr, len);
    }
#ifdef SYS_mlock2
    return static_cast<int>(syscall(SYS_mlock2, addr, len, flags));
#else
    (void)flags;
    errno = ENOSYS;
    return -1;
#endif
}
SMASH_VISIBLE int mlock2_227(const void* addr, size_t len, unsigned int flags) {
    return mlock2(addr, len, flags);
}
__asm__(".symver mlock2_227,mlock2@GLIBC_2.27");
SMASH_VISIBLE int mlockall(int flags) {
    if (flags & MCL_FUTURE) smash::ext::g_no_new_tracking.store(true, std::memory_order_relaxed);
    smash::ext::detachAll(smash::g_smash_vm_region);
    return static_cast<int>(syscall(SYS_mlockall, flags));
}

// mremap can grow / shrink / move a mapping, carrying its (possibly PROT_NONE
// compressed) pages along. Restore + untrack the old range first, re-register
// the result.
SMASH_VISIBLE void* mremap(void* old_addr, size_t old_size, size_t new_size, int flags, ...) {
    using fn_t = void*(*)(void*, size_t, size_t, int, ...);
    SMASH_LAZY_RESOLVE(fn_t, mremap);

    void* new_addr = nullptr;
    if (flags & MREMAP_FIXED) {
        va_list ap;
        va_start(ap, flags);
        new_addr = va_arg(ap, void*);
        va_end(ap);
    }

    auto* vm = smash::g_smash_vm_region;
    size_t tracked = 0;
    if (vm && old_addr && old_size)
        tracked = smash::ext::detachRange(vm, old_addr, old_size, smash::ext::kRestore);
    if (vm && (flags & MREMAP_FIXED) && new_addr && new_size)
        smash::ext::detachRange(vm, new_addr, new_size, smash::ext::kRestore);

    void* ret;
    if (!real_mremap) {   // a dlsym recursion on this thread: the raw syscall
        ret = reinterpret_cast<void*>(smash::mapSyscall(SYS_mremap, old_addr, old_size, new_size, flags, new_addr));
    } else if (flags & MREMAP_FIXED) {
        ret = real_mremap(old_addr, old_size, new_size, flags, new_addr);
    } else {
        ret = real_mremap(old_addr, old_size, new_size, flags);
    }
    // mremap's flags say nothing about the mapping's type, so the result is
    // tracked only if its source was: that keeps the mmap filter's verdict.
    if (vm && tracked) {
        if (ret != MAP_FAILED) smash::ext::registerRange(vm, ret, new_size);
        else smash::ext::registerRange(vm, old_addr, old_size);  // unchanged
    }
    return ret;
}

// io_uring fixed buffers (from upstream #141 for tracked mappings; the hold
// for malloc'd memory is this branch's). IORING_REGISTER_BUFFERS pins the
// pages, and from then on the kernel reads and writes those frames without
// going through the process's page tables. A page that is compressed and
// dropped afterwards comes back as another frame: the application writes
// the new one, the kernel still has the old (see guardRange for what was
// measured). liburing makes the system call itself, so only its exported
// entry points can be seen, and only where liburing is a shared library: a
// statically linked liburing and a raw io_uring_register go unseen.
// Versioned as liburing's own (smash_version_script.map.in).
struct io_uring;
namespace {
void guardIovecs(const struct iovec* iov, unsigned nr) {
    auto* vm = smash::g_smash_vm_region;
    if (!vm || !iov) return;
    for (unsigned k = 0; k < nr; ++k)
        if (iov[k].iov_base && iov[k].iov_len)
            guardRange(vm, iov[k].iov_base, iov[k].iov_len, smash::hold::kPin);
}
}  // namespace

SMASH_VISIBLE int io_uring_register_buffers(struct io_uring* ring, const struct iovec* iov, unsigned nr) {
    using fn_t = int (*)(struct io_uring*, const struct iovec*, unsigned);
    static fn_t real = reinterpret_cast<fn_t>(dlvsym(RTLD_NEXT, "io_uring_register_buffers", "LIBURING_2.0"));
    if (!real) return -ENOSYS;
    guardIovecs(iov, nr);
    return real(ring, iov, nr);
}
SMASH_VISIBLE int io_uring_register_buffers_tags(struct io_uring* ring, const struct iovec* iov,
                                                 const __u64* tags, unsigned nr) {
    using fn_t = int (*)(struct io_uring*, const struct iovec*, const __u64*, unsigned);
    static fn_t real =
        reinterpret_cast<fn_t>(dlvsym(RTLD_NEXT, "io_uring_register_buffers_tags", "LIBURING_2.1"));
    if (!real) return -ENOSYS;
    guardIovecs(iov, nr);
    return real(ring, iov, tags, nr);
}
SMASH_VISIBLE int io_uring_register_buffers_update_tag(struct io_uring* ring, unsigned off,
                                                       const struct iovec* iov, const __u64* tags,
                                                       unsigned nr) {
    using fn_t = int (*)(struct io_uring*, unsigned, const struct iovec*, const __u64*, unsigned);
    static fn_t real =
        reinterpret_cast<fn_t>(dlvsym(RTLD_NEXT, "io_uring_register_buffers_update_tag", "LIBURING_2.1"));
    if (!real) return -ENOSYS;
    guardIovecs(iov, nr);
    return real(ring, off, iov, tags, nr);
}

} // extern "C"

// Create version aliases: epoll_wait_232 -> epoll_wait@GLIBC_2.3.2
__asm__(".symver epoll_wait_232,epoll_wait@GLIBC_2.3.2");
__asm__(".symver fstat_233,fstat@GLIBC_2.33");
__asm__(".symver fstat64_233,fstat64@GLIBC_2.33");
__asm__(".symver stat_233,stat@GLIBC_2.33");
__asm__(".symver stat64_233,stat64@GLIBC_2.33");
__asm__(".symver lstat_233,lstat@GLIBC_2.33");
__asm__(".symver lstat64_233,lstat64@GLIBC_2.33");
__asm__(".symver fstatat_233,fstatat@GLIBC_2.33");
__asm__(".symver fstatat64_233,fstatat64@GLIBC_2.33");
__asm__(".symver statx_228,statx@GLIBC_2.28");
__asm__(".symver getdents64_230,getdents64@GLIBC_2.30");
__asm__(".symver preadv_210,preadv@GLIBC_2.10");
__asm__(".symver pwritev_210,pwritev@GLIBC_2.10");
__asm__(".symver preadv2_226,preadv2@GLIBC_2.26");
__asm__(".symver preadv64_210,preadv64@GLIBC_2.10");
__asm__(".symver pwritev64_210,pwritev64@GLIBC_2.10");
__asm__(".symver preadv64v2_226,preadv64v2@GLIBC_2.26");
__asm__(".symver pwritev64v2_226,pwritev64v2@GLIBC_2.26");
__asm__(".symver prlimit_213,prlimit@GLIBC_2.13");
__asm__(".symver pwritev2_226,pwritev2@GLIBC_2.26");
__asm__(".symver ppoll_24,ppoll@GLIBC_2.4");
__asm__(".symver readlinkat_24,readlinkat@GLIBC_2.4");
__asm__(".symver __fxstatat_24,__fxstatat@GLIBC_2.4");
__asm__(".symver __fxstatat64_24,__fxstatat64@GLIBC_2.4");
__asm__(".symver epoll_pwait_26,epoll_pwait@GLIBC_2.6");
__asm__(".symver accept4_210,accept4@GLIBC_2.10");
__asm__(".symver execvpe_211,execvpe@GLIBC_2.11");
__asm__(".symver execveat_234,execveat@GLIBC_2.34");
__asm__(".symver pidfd_spawn_239,pidfd_spawn@GLIBC_2.39");
__asm__(".symver pidfd_spawnp_239,pidfd_spawnp@GLIBC_2.39");
__asm__(".symver prlimit64_213,prlimit64@GLIBC_2.13");
__asm__(".symver getxattr_23,getxattr@GLIBC_2.3");
__asm__(".symver lgetxattr_23,lgetxattr@GLIBC_2.3");
__asm__(".symver fgetxattr_23,fgetxattr@GLIBC_2.3");
__asm__(".symver listxattr_23,listxattr@GLIBC_2.3");
__asm__(".symver llistxattr_23,llistxattr@GLIBC_2.3");
__asm__(".symver flistxattr_23,flistxattr@GLIBC_2.3");
__asm__(".symver posix_spawn_215,posix_spawn@GLIBC_2.15");
__asm__(".symver posix_spawnp_215,posix_spawnp@GLIBC_2.15");
__asm__(".symver getrandom_225,getrandom@GLIBC_2.25");
__asm__(".symver reallocarray_226,reallocarray@GLIBC_2.26");
__asm__(".symver free_sized_243,free_sized@GLIBC_2.43");
__asm__(".symver free_aligned_sized_243,free_aligned_sized@GLIBC_2.43");

// ══════════════════════════════════════════════════════════════════════════════
// TBB scalable_allocator interposition
// ══════════════════════════════════════════════════════════════════════════════
//
// Intel TBB (Thread Building Blocks) uses its own memory allocator that bypasses
// malloc and allocates 64MB arenas directly via mmap. By interposing TBB's
// scalable_malloc family, we redirect those allocations through smash's malloc,
// making them eligible for compression.
//
// This is critical for walrus (neuronx-cc backend) which uses TBB and can have
// 15-20GB of TBB-managed memory that would otherwise escape compression.
//
// Note: These symbols are weak to allow linking even when TBB is not present.
// When TBB IS present and linked dynamically, LD_PRELOAD ensures our wrappers
// take precedence.

// TBB interposition call counters (for debugging)
static std::atomic<uint64_t> g_scalable_malloc_count{0};
static std::atomic<uint64_t> g_scalable_malloc_bytes{0};

extern "C" {

// Core allocation functions
SMASH_VISIBLE void* scalable_malloc(size_t size) {
    g_scalable_malloc_count.fetch_add(1, std::memory_order_relaxed);
    g_scalable_malloc_bytes.fetch_add(size, std::memory_order_relaxed);
    return malloc(size);
}

SMASH_VISIBLE void scalable_free(void* ptr) {
    free(ptr);
}

SMASH_VISIBLE void* scalable_realloc(void* ptr, size_t size) {
    return realloc(ptr, size);
}

SMASH_VISIBLE void* scalable_calloc(size_t nobj, size_t size) {
    return calloc(nobj, size);
}

// Aligned allocation functions
SMASH_VISIBLE int scalable_posix_memalign(void** memptr, size_t alignment, size_t size) {
    return posix_memalign(memptr, alignment, size);
}

SMASH_VISIBLE void* scalable_aligned_malloc(size_t size, size_t alignment) {
    void* ptr = nullptr;
    if (posix_memalign(&ptr, alignment, size) != 0) {
        return nullptr;
    }
    return ptr;
}

SMASH_VISIBLE void scalable_aligned_free(void* ptr) {
    free(ptr);
}

SMASH_VISIBLE void* scalable_aligned_realloc(void* ptr, size_t size, size_t alignment) {
    // TBB's aligned_realloc: allocate new, copy, free old
    if (!ptr) {
        return scalable_aligned_malloc(size, alignment);
    }
    if (size == 0) {
        free(ptr);
        return nullptr;
    }
    void* new_ptr = nullptr;
    if (posix_memalign(&new_ptr, alignment, size) != 0) {
        return nullptr;
    }
    // We don't know the old size, so we copy `size` bytes (safe if growing)
    // For shrinking, this may read past end but won't write past new allocation
    size_t old_size = malloc_usable_size(ptr);
    size_t copy_size = (old_size < size) ? old_size : size;
    memcpy(new_ptr, ptr, copy_size);
    free(ptr);
    return new_ptr;
}

// Size query
SMASH_VISIBLE size_t scalable_msize(void* ptr) {
    if (!ptr) return 0;
    return malloc_usable_size(ptr);
}

// TBB memory pool allocation (route to regular malloc)
// These are used by TBB's memory_pool<scalable_allocator>
SMASH_VISIBLE void* pool_malloc(void* /*pool*/, size_t size) {
    return malloc(size);
}

SMASH_VISIBLE void pool_free(void* /*pool*/, void* ptr) {
    free(ptr);
}

SMASH_VISIBLE void* pool_realloc(void* /*pool*/, void* ptr, size_t size) {
    return realloc(ptr, size);
}

SMASH_VISIBLE void* pool_aligned_malloc(void* /*pool*/, size_t size, size_t alignment) {
    return scalable_aligned_malloc(size, alignment);
}

SMASH_VISIBLE void pool_aligned_free(void* /*pool*/, void* ptr) {
    free(ptr);
}

}  // extern "C"

// Report TBB interposition stats at process exit
namespace {
void reportTbbStatsAtExit() {
    uint64_t sc_count = g_scalable_malloc_count.load(std::memory_order_relaxed);
    uint64_t sc_bytes = g_scalable_malloc_bytes.load(std::memory_order_relaxed);
    if (sc_count > 0 && std::getenv("SMASH_STATS")) {
        // Use safe_snprintf + write(2): glibc's fprintf can call malloc
        // for stream lock acquisition, and atexit can fire after the
        // allocator is in a quiescing state where that recurses.
        char buf[160];
        int n = smash::safe_snprintf(buf, sizeof(buf),
            "[smash tbb] scalable_malloc: %lu calls, %.1f MB\n",
            (unsigned long)sc_count, sc_bytes / (1024.0 * 1024.0));
        if (n > 0) (void)!::write(2, buf, (size_t)n);
    }
}

struct TbbStatsRegistrar {
    TbbStatsRegistrar() { std::atexit(reportTbbStatsAtExit); }
} g_tbb_stats_registrar;
}  // namespace

// TBB cache_aligned_{allocate,deallocate} interposition: REMOVED.
// libtbb dispatches its allocate/deallocate through internal function-pointer
// handlers (`cache_aligned_allocate_handler`, `cache_aligned_deallocate_handler`).
// LD_PRELOAD interposes the public symbols only, which catches cross-DSO calls
// (libwalrus -> libtbb) but NOT libtbb-internal calls (which jump directly
// through the handler pointers in libtbb's data segment). The resulting
// allocate/deallocate-via-different-allocator mismatch corrupts the heap with
// "double free or corruption (out)" / "munmap_chunk(): invalid pointer" inside
// neuron-cc's Tensorizer subprocesses. Letting TBB manage its own cache-aligned
// allocations is the only safe option — we lose visibility into a few hundred
// MB of TBB-internal memory but gain correctness.

extern "C" {

// ── execve / execvp ─────────────────────────────────────────────────────────
//
// execve() doesn't return on success, so we can't use the EFAULT-retry
// pattern. Instead we proactively warm every smash-managed page that
// could appear in argv/envp strings, then call the real syscall.
//
// Production trigger: subprocess.run(['/path/to/binary', ...]) from
// Python under full smash, where the path string ended up in a
// smash-managed page that got compressed before subprocess fork+exec.
// Without this wrapper, execve returns EFAULT and Python surfaces it
// as `[Errno 14] Bad address: '<path>'`.

static inline void warm_str(const char* s) {
    auto* vm = smash::g_smash_vm_region;
    if (!vm || !s) return;
    if (!vm->contains(reinterpret_cast<uintptr_t>(s))) return;
    // Walk the string until NUL, touching each page.
    smash::vm::warmPages(s, strlen(s) + 1, vm);
}

static inline void warm_argv(char* const* arr) {
    if (!arr) return;
    auto* vm = smash::g_smash_vm_region;
    if (!vm) return;
    // Touch the array itself (pointers).
    size_t n = 0;
    while (arr[n]) ++n;
    if (n > 0) {
        smash::vm::warmPages(arr, (n + 1) * sizeof(char*), vm);
    }
    for (size_t i = 0; i < n; ++i) warm_str(arr[i]);
}

SMASH_VISIBLE int execve(const char* pathname, char* const argv[], char* const envp[]) {
    using fn_t = int(*)(const char*, char* const[], char* const[]);
    SMASH_LAZY_RESOLVE(fn_t, execve);
    warm_str(pathname);
    warm_argv(argv);
    warm_argv(envp);
    if (std::getenv("SMASH_TRACE_EXEC")) {
        const char* msg = "[smash exec] execve called\n";
        (void)!write(2, msg, strlen(msg));
    }
    if (!real_execve) return syscall(SYS_execve, pathname, argv, envp);
    return real_execve(pathname, argv, envp);
}

SMASH_VISIBLE int execv(const char* pathname, char* const argv[]) {
    using fn_t = int(*)(const char*, char* const[]);
    SMASH_LAZY_RESOLVE(fn_t, execv);
    if (std::getenv("SMASH_TRACE_EXEC")) {
        const char* msg = "[smash exec] execv called\n";
        (void)!write(2, msg, strlen(msg));
    }
    warm_str(pathname);
    warm_argv(argv);
    if (!real_execv) {
        extern char **environ;
        return syscall(SYS_execve, pathname, argv, environ);
    }
    return real_execv(pathname, argv);
}

SMASH_VISIBLE int execvp(const char* file, char* const argv[]) {
    using fn_t = int(*)(const char*, char* const[]);
    SMASH_LAZY_RESOLVE(fn_t, execvp);
    warm_str(file);
    warm_argv(argv);
    if (!real_execvp) return -1;  // PATH search needs libc
    return real_execvp(file, argv);
}

SMASH_VISIBLE int execvpe(const char* file, char* const argv[], char* const envp[]) {
    using fn_t = int(*)(const char*, char* const[], char* const[]);
    SMASH_LAZY_RESOLVE(fn_t, execvpe);
    warm_str(file);
    warm_argv(argv);
    warm_argv(envp);
    if (!real_execvpe) return -1;
    return real_execvpe(file, argv, envp);
}

// The exec calls the wrappers above did not see. execl, execlp and execle
// collect their list on the stack and make the system call inside glibc;
// fexecve and execveat are entries of their own. With the path or an
// argument on a compressed page each returned EFAULT. The lists are
// collected here the same way and handed to the wrappers above.
#define SMASH_COLLECT_EXEC_ARGS(argv, arg, ap)                                         \
    size_t n_args_ = 0;                                                                \
    va_start(ap, arg);                                                                 \
    for (const char* a_ = arg; a_; a_ = va_arg(ap, const char*)) ++n_args_;            \
    va_end(ap);                                                                        \
    char** const argv = static_cast<char**>(__builtin_alloca((n_args_ + 1) * sizeof(char*))); \
    va_start(ap, arg);                                                                 \
    {                                                                                  \
        size_t i_ = 0;                                                                 \
        for (const char* a_ = arg; a_; a_ = va_arg(ap, const char*)) argv[i_++] = const_cast<char*>(a_); \
        argv[n_args_] = nullptr;                                                       \
    }

SMASH_VISIBLE int execl(const char* path, const char* arg, ...) {
    va_list ap;
    SMASH_COLLECT_EXEC_ARGS(argv, arg, ap)
    va_end(ap);
    return execve(path, argv, environ);
}

SMASH_VISIBLE int execlp(const char* file, const char* arg, ...) {
    va_list ap;
    SMASH_COLLECT_EXEC_ARGS(argv, arg, ap)
    va_end(ap);
    return execvp(file, argv);
}

SMASH_VISIBLE int execle(const char* path, const char* arg, ...) {
    va_list ap;
    SMASH_COLLECT_EXEC_ARGS(argv, arg, ap)
    char* const* const envp = va_arg(ap, char* const*);   // after the list's null
    va_end(ap);
    return execve(path, argv, envp);
}

SMASH_VISIBLE int fexecve(int fd, char* const argv[], char* const envp[]) {
    using fn_t = int(*)(int, char* const[], char* const[]);
    SMASH_LAZY_RESOLVE(fn_t, fexecve);
    warm_argv(argv);
    warm_argv(envp);
    if (!real_fexecve) return syscall(SYS_execveat, fd, "", argv, envp, AT_EMPTY_PATH);
    return real_fexecve(fd, argv, envp);
}

SMASH_VISIBLE int execveat(int dirfd, const char* pathname, char* const argv[], char* const envp[], int flags) {
    using fn_t = int(*)(int, const char*, char* const[], char* const[], int);
    SMASH_LAZY_RESOLVE(fn_t, execveat);
    warm_str(pathname);
    warm_argv(argv);
    warm_argv(envp);
    if (!real_execveat) return syscall(SYS_execveat, dirfd, pathname, argv, envp, flags);
    return real_execveat(dirfd, pathname, argv, envp, flags);
}

// posix_spawn / posix_spawnp — Python's subprocess uses these by default
// since 3.8 when close_fds is True.
//
// Warming is not enough here. glibc's child shares this memory, has every
// signal blocked and sets every handler to the default before it reads the
// attributes and walks the file actions, and the parent stores *pid with
// every signal blocked too: a fault there is not delivered to smash's
// handler, the kernel kills the process that took it. A list of file
// actions built once and used for every spawn, once its page had been
// compressed, gave a child dead of SIGSEGV before it ran, and posix_spawn
// returned 0. And a page that was touched before the call can be made
// inaccessible during it (the read check arms a page at its floor, and a
// read is not a write: the touch does not start the page's count again).
// So everything the child reads in user mode, and the pid, is held for the
// length of the call, as a blocked thread's futex word is (wait_pin.h): the
// child runs only while this thread is inside the call.
namespace {
using SpawnPins = CallPins;   // (above, with the stream wrappers that hold it too)

// What glibc's child reads of a posix_spawn_file_actions_t (spawn_int.h;
// the same since 2.29, and before it for the tags below 3): the object,
// its list of 32-byte entries, and the path of an open (tag 2, pointer at
// 16) or chdir (tag 3, pointer at 8) entry.
void pinSpawnActions(SpawnPins& pins, const void* file_actions) {
    if (!file_actions) return;
    pins.add(file_actions, 80);
#ifdef __GLIBC__
    const int used = *(static_cast<const int*>(file_actions) + 1);
    const char* const list = *reinterpret_cast<const char* const*>(static_cast<const char*>(file_actions) + 8);
    if (used <= 0 || used > (1 << 24) || !list) return;
    pins.add(list, static_cast<size_t>(used) * 32);
    for (int i = 0; i < used; ++i) {
        const char* const e = list + static_cast<size_t>(i) * 32;
        const int tag = *reinterpret_cast<const int*>(e);
        if (tag == 2) pins.str(*reinterpret_cast<const char* const*>(e + 16));
        else if (tag == 3) pins.str(*reinterpret_cast<const char* const*>(e + 8));
    }
#endif
}

void pinSpawnArgs(SpawnPins& pins, pid_t* pid, const char* path, const void* file_actions, const void* attrp,
                  char* const argv[], char* const envp[], bool search_path) {
    // What kills first: the parent's store, then what the child reads
    // before it execs. The strings last: the kernel reads those (EFAULT,
    // and posix_spawn fails), except that posix_spawnp's child reads the
    // name, and PATH out of this process's environment.
    pins.add(pid, sizeof(pid_t), true);
    pins.add(attrp, 336);   // sizeof(posix_spawnattr_t); <spawn.h> would declare the functions defined here
    pinSpawnActions(pins, file_actions);
    pins.str(path);
    pins.strv(argv);
    pins.strv(envp);
    if (search_path && environ != envp) pins.strv(environ);
}
}  // namespace

SMASH_VISIBLE int posix_spawn(pid_t* pid, const char* path,
                               const void* file_actions,
                               const void* attrp,
                               char* const argv[], char* const envp[]) {
    using fn_t = int(*)(pid_t*, const char*, const void*, const void*,
                        char* const[], char* const[]);
    SMASH_LAZY_RESOLVE(fn_t, posix_spawn);
    if (!real_posix_spawn) return ENOSYS;
    SpawnPins pins;
    pinSpawnArgs(pins, pid, path, file_actions, attrp, argv, envp, false);
    return real_posix_spawn(pid, path, file_actions, attrp, argv, envp);
}

SMASH_VISIBLE int posix_spawnp(pid_t* pid, const char* file,
                                const void* file_actions,
                                const void* attrp,
                                char* const argv[], char* const envp[]) {
    using fn_t = int(*)(pid_t*, const char*, const void*, const void*,
                        char* const[], char* const[]);
    SMASH_LAZY_RESOLVE(fn_t, posix_spawnp);
    if (!real_posix_spawnp) return ENOSYS;
    SpawnPins pins;
    pinSpawnArgs(pins, pid, file, file_actions, attrp, argv, envp, true);
    return real_posix_spawnp(pid, file, file_actions, attrp, argv, envp);
}

// pidfd_spawn / pidfd_spawnp (glibc 2.39): posix_spawn with a pidfd for the
// child. The same child, and the same store with every signal blocked.
SMASH_VISIBLE int pidfd_spawn(int* pidfd, const char* path, const void* file_actions, const void* attrp,
                              char* const argv[], char* const envp[]) {
    using fn_t = int(*)(int*, const char*, const void*, const void*, char* const[], char* const[]);
    SMASH_LAZY_RESOLVE(fn_t, pidfd_spawn);
    if (!real_pidfd_spawn) return ENOSYS;
    SpawnPins pins;
    pinSpawnArgs(pins, pidfd, path, file_actions, attrp, argv, envp, false);
    return real_pidfd_spawn(pidfd, path, file_actions, attrp, argv, envp);
}

SMASH_VISIBLE int pidfd_spawnp(int* pidfd, const char* file, const void* file_actions, const void* attrp,
                               char* const argv[], char* const envp[]) {
    using fn_t = int(*)(int*, const char*, const void*, const void*, char* const[], char* const[]);
    SMASH_LAZY_RESOLVE(fn_t, pidfd_spawnp);
    if (!real_pidfd_spawnp) return ENOSYS;
    SpawnPins pins;
    pinSpawnArgs(pins, pidfd, file, file_actions, attrp, argv, envp, true);
    return real_pidfd_spawnp(pidfd, file, file_actions, attrp, argv, envp);
}

// system() and popen() start "sh -c <command>" through glibc's own
// posix_spawn, which is not the wrapper above, and the kernel reads the
// command line when the child execs: on a compressed page that is EFAULT in
// the child, the shell is not started, and system() returns 127 as for a
// command that was not found. The command line is held until the call
// returns (the child has exec'd by then; system() also waits for it).
SMASH_VISIBLE int system(const char* command) {
    using fn_t = int(*)(const char*);
    SMASH_LAZY_RESOLVE(fn_t, system);
    if (!real_system) {
        errno = ENOSYS;
        return -1;
    }
    SpawnPins pins;
    pins.str(command);
    return real_system(command);
}

SMASH_VISIBLE FILE* popen(const char* command, const char* type) {
    using fn_t = FILE*(*)(const char*, const char*);
    SMASH_LAZY_RESOLVE(fn_t, popen);
    if (!real_popen) {
        errno = ENOSYS;
        return nullptr;
    }
    SpawnPins pins;
    pins.str(command);
    return real_popen(command, type);
}

// ── Versioned aliases for wrappers glibc versions above the base ────────────
// A caller binds the version glibc defined a function at when the caller was
// linked, and ld.so binds that reference only to a definition of the same
// version. These were exported at the base version alone, so
// getrandom@GLIBC_2.25, accept4@GLIBC_2.10, ppoll@GLIBC_2.4, ... went
// straight to glibc and their EFAULT handling never ran (and epoll_pwait was
// exported at GLIBC_2.3.2, a version glibc never gave it). The version script
// lists only these `_NN` names, never the bare name at the same version (the
// self-jump trap). A version below aarch64's GLIBC_2.17 baseline is harmless
// there: nothing binds it. symbol_version_test compares every function
// libsmash exports with the default version the system libraries give it.
SMASH_VISIBLE int ppoll_24(struct pollfd* fds, nfds_t nfds, const struct timespec* tmo_p,
                           const sigset_t* sigmask) {
    return ppoll(fds, nfds, tmo_p, sigmask);
}
SMASH_VISIBLE ssize_t readlinkat_24(int dirfd, const char* path, char* buf, size_t bufsize) {
    return readlinkat(dirfd, path, buf, bufsize);
}
SMASH_VISIBLE int __fxstatat_24(int ver, int dirfd, const char* path, struct stat* st, int flags) {
    return __fxstatat(ver, dirfd, path, st, flags);
}
SMASH_VISIBLE int __fxstatat64_24(int ver, int dirfd, const char* path, struct stat64* st, int flags) {
    return __fxstatat64(ver, dirfd, path, st, flags);
}
SMASH_VISIBLE int epoll_pwait_26(int epfd, struct epoll_event* events, int maxevents, int timeout,
                                 const sigset_t* sigmask) {
    return epoll_pwait(epfd, events, maxevents, timeout, sigmask);
}
SMASH_VISIBLE int accept4_210(int sockfd, struct sockaddr* addr, socklen_t* addrlen, int flags) {
    return accept4(sockfd, addr, addrlen, flags);
}
SMASH_VISIBLE int execvpe_211(const char* file, char* const argv[], char* const envp[]) {
    return execvpe(file, argv, envp);
}
SMASH_VISIBLE int execveat_234(int dirfd, const char* pathname, char* const argv[], char* const envp[], int flags) {
    return execveat(dirfd, pathname, argv, envp, flags);
}
SMASH_VISIBLE int pidfd_spawn_239(int* pidfd, const char* path, const void* file_actions, const void* attrp,
                                  char* const argv[], char* const envp[]) {
    return pidfd_spawn(pidfd, path, file_actions, attrp, argv, envp);
}
SMASH_VISIBLE int pidfd_spawnp_239(int* pidfd, const char* file, const void* file_actions, const void* attrp,
                                   char* const argv[], char* const envp[]) {
    return pidfd_spawnp(pidfd, file, file_actions, attrp, argv, envp);
}
SMASH_VISIBLE int prlimit64_213(pid_t pid, enum __rlimit_resource resource,
                                const struct rlimit64* new_limit, struct rlimit64* old_limit) {
    return prlimit64(pid, resource, new_limit, old_limit);
}
SMASH_VISIBLE ssize_t getxattr_23(const char* path, const char* name, void* value, size_t size) {
    return getxattr(path, name, value, size);
}
SMASH_VISIBLE ssize_t lgetxattr_23(const char* path, const char* name, void* value, size_t size) {
    return lgetxattr(path, name, value, size);
}
SMASH_VISIBLE ssize_t fgetxattr_23(int fd, const char* name, void* value, size_t size) {
    return fgetxattr(fd, name, value, size);
}
SMASH_VISIBLE ssize_t listxattr_23(const char* path, char* list, size_t size) {
    return listxattr(path, list, size);
}
SMASH_VISIBLE ssize_t llistxattr_23(const char* path, char* list, size_t size) {
    return llistxattr(path, list, size);
}
SMASH_VISIBLE ssize_t flistxattr_23(int fd, char* list, size_t size) {
    return flistxattr(fd, list, size);
}
SMASH_VISIBLE int posix_spawn_215(pid_t* pid, const char* path, const void* file_actions,
                                  const void* attrp, char* const argv[], char* const envp[]) {
    return posix_spawn(pid, path, file_actions, attrp, argv, envp);
}
SMASH_VISIBLE int posix_spawnp_215(pid_t* pid, const char* file, const void* file_actions,
                                   const void* attrp, char* const argv[], char* const envp[]) {
    return posix_spawnp(pid, file, file_actions, attrp, argv, envp);
}
SMASH_VISIBLE ssize_t getrandom_225(void* buf, size_t buflen, unsigned int flags) {
    return getrandom(buf, buflen, flags);
}
// alloc8's reallocarray, at the version glibc 2.26 introduced it at. Harmless
// before (glibc's own calls realloc through the PLT, which is smash's), but
// the sweep demands every replaced function match.
SMASH_VISIBLE void* reallocarray_226(void* ptr, size_t nmemb, size_t size) {
    return reallocarray(ptr, nmemb, size);
}

// The C23 sized frees, at the version glibc 2.43 introduced them at (from
// upstream #174, where alloc8 exports them; this branch keeps its alloc8 pin
// and makes the aliases itself, like reallocarray's). A program linked
// against glibc 2.43 binds free_sized@GLIBC_2.43, and exported at the base
// version alone smash's never ran for it: glibc's forwards to free(), which
// is smash's, so the block was freed all the same, without the size. Named
// through the symbol, not the header: no glibc before 2.43 declares them,
// and 2.43's declarations carry an exception specification.
void smashFreeSizedEntry(void*, size_t) __asm__("free_sized");
void smashFreeAlignedSizedEntry(void*, size_t, size_t) __asm__("free_aligned_sized");
SMASH_VISIBLE void free_sized_243(void* ptr, size_t size) {
    smashFreeSizedEntry(ptr, size);
}
SMASH_VISIBLE void free_aligned_sized_243(void* ptr, size_t alignment, size_t size) {
    smashFreeAlignedSizedEntry(ptr, alignment, size);
}

} // extern "C"

// ─── C++ OPERATOR NEW/DELETE VERSIONED ALIASES ─────────────────────────────────
// libBIR.so and other walrus libraries request operator new/delete with
// GLIBCXX_3.4 and CXXABI_1.3.x symbol versions, not GLIBC_2.2.5.
// Without these versioned aliases, LD_PRELOAD fails to capture C++ allocations,
// and walrus's statically-linked tcmalloc wins the symbol resolution.
// Result: allocations through smash, deallocations through tcmalloc → crash.
//
// We create aliases for the GLIBCXX/CXXABI-versioned symbols that call
// alloc8's xxmalloc/xxfree directly (NOT through the operator symbols, which
// would create infinite recursion via PLT).
//
// Each allocating entry records its caller (ALLOC8_SET_CALLER_RA), as alloc8's
// own entries do: smash routes by alloc8_caller_ra, and without the store it
// read whatever the previous malloc left there. Every C++ allocation through
// these versioned symbols (the ones libstdc++-linked code binds) took the
// arena of an unrelated earlier call site, and once the previous malloc was
// glibc's stdio buffer allocation, smash sent it to the system allocator
// (test_vm_exhaustion: 384 of 384 4 MiB `operator new` blocks outside the
// arena; stdio_buffer_test now checks it).

// External declarations for alloc8's core allocation functions
extern "C" {
extern void* xxmalloc(size_t);
extern void  xxfree(void*);
extern void  xxfree_sized(void*, size_t);
extern void  xxfree_aligned_sized(void*, size_t, size_t);
extern void* xxmemalign(size_t, size_t);
}

// operator new's out-of-memory path ([new.delete.single]): call the installed
// std::new_handler and try again, and throw std::bad_alloc only once there is
// none. These threw at once, so a program whose handler frees a cache got
// bad_alloc where libstdc++'s operator new gives it the block. The nothrow
// forms return nullptr for whatever the handler throws, as libstdc++'s do.
// The handler may allocate, so the caller's routing hint is put back before
// each retry. `al` 0: plain malloc.
[[gnu::noinline, gnu::cold]] static void* newRetry(size_t sz, size_t al) {
    void* const ra = alloc8_caller_ra;
    for (;;) {
        const std::new_handler handler = std::get_new_handler();
        if (!handler) throw std::bad_alloc();
        handler();
        alloc8_caller_ra = ra;
        if (void* ptr = al ? xxmemalign(al, sz) : xxmalloc(sz)) return ptr;
    }
}
[[gnu::noinline, gnu::cold]] static void* newRetryNothrow(size_t sz, size_t al) noexcept {
    try {
        return newRetry(sz, al);
    } catch (...) {
        return nullptr;
    }
}

// Aliased wrapper functions for GLIBCXX_3.4 versions
// These directly call xxmalloc/xxfree, matching alloc8's operator new/delete
extern "C" {
SMASH_VISIBLE void* _Znwm_GLIBCXX_3_4(size_t sz) {
    ALLOC8_SET_CALLER_RA();
    void* ptr = xxmalloc(sz);
    return ptr ? ptr : newRetry(sz, 0);
}
SMASH_VISIBLE void* _Znam_GLIBCXX_3_4(size_t sz) {
    ALLOC8_SET_CALLER_RA();
    void* ptr = xxmalloc(sz);
    return ptr ? ptr : newRetry(sz, 0);
}
SMASH_VISIBLE void  _ZdlPv_GLIBCXX_3_4(void* p)  { if (p) xxfree(p); }
SMASH_VISIBLE void  _ZdaPv_GLIBCXX_3_4(void* p)  { if (p) xxfree(p); }
SMASH_VISIBLE void* _ZnwmRKSt9nothrow_t_GLIBCXX_3_4(size_t sz, const void*) {
    ALLOC8_SET_CALLER_RA();
    void* ptr = xxmalloc(sz);
    return ptr ? ptr : newRetryNothrow(sz, 0);
}
SMASH_VISIBLE void* _ZnamRKSt9nothrow_t_GLIBCXX_3_4(size_t sz, const void*) {
    ALLOC8_SET_CALLER_RA();
    void* ptr = xxmalloc(sz);
    return ptr ? ptr : newRetryNothrow(sz, 0);
}
SMASH_VISIBLE void  _ZdlPvRKSt9nothrow_t_GLIBCXX_3_4(void* p, const void*)
    { if (p) xxfree(p); }
SMASH_VISIBLE void  _ZdaPvRKSt9nothrow_t_GLIBCXX_3_4(void* p, const void*)
    { if (p) xxfree(p); }
}

// CXXABI_1.3.9 versions (sized delete)
extern "C" {
SMASH_VISIBLE void _ZdlPvm_CXXABI_1_3_9(void* p, size_t sz)  { if (p) xxfree_sized(p, sz); }
SMASH_VISIBLE void _ZdaPvm_CXXABI_1_3_9(void* p, size_t sz)  { if (p) xxfree_sized(p, sz); }
}

// CXXABI_1.3.11 versions (aligned)
extern "C" {
SMASH_VISIBLE void* _ZnwmSt11align_val_t_CXXABI_1_3_11(size_t sz, size_t al) {
    ALLOC8_SET_CALLER_RA();
    void* ptr = xxmemalign(al, sz);
    return ptr ? ptr : newRetry(sz, al);
}
SMASH_VISIBLE void* _ZnamSt11align_val_t_CXXABI_1_3_11(size_t sz, size_t al) {
    ALLOC8_SET_CALLER_RA();
    void* ptr = xxmemalign(al, sz);
    return ptr ? ptr : newRetry(sz, al);
}
SMASH_VISIBLE void  _ZdlPvSt11align_val_t_CXXABI_1_3_11(void* p, size_t)
    { if (p) xxfree(p); }
SMASH_VISIBLE void  _ZdaPvSt11align_val_t_CXXABI_1_3_11(void* p, size_t)
    { if (p) xxfree(p); }
SMASH_VISIBLE void  _ZdlPvmSt11align_val_t_CXXABI_1_3_11(void* p, size_t sz, size_t al)
    { if (p) xxfree_aligned_sized(p, al, sz); }
SMASH_VISIBLE void  _ZdaPvmSt11align_val_t_CXXABI_1_3_11(void* p, size_t sz, size_t al)
    { if (p) xxfree_aligned_sized(p, al, sz); }
SMASH_VISIBLE void* _ZnwmSt11align_val_tRKSt9nothrow_t_CXXABI_1_3_11(
        size_t sz, size_t al, const void*) {
    ALLOC8_SET_CALLER_RA();
    void* ptr = xxmemalign(al, sz);
    return ptr ? ptr : newRetryNothrow(sz, al);
}
SMASH_VISIBLE void* _ZnamSt11align_val_tRKSt9nothrow_t_CXXABI_1_3_11(
        size_t sz, size_t al, const void*) {
    ALLOC8_SET_CALLER_RA();
    void* ptr = xxmemalign(al, sz);
    return ptr ? ptr : newRetryNothrow(sz, al);
}
// The aligned nothrow deletes, which the runtime calls when a constructor
// throws out of an aligned nothrow new.
SMASH_VISIBLE void  _ZdlPvSt11align_val_tRKSt9nothrow_t_CXXABI_1_3_11(void* p, size_t, const void*)
    { if (p) xxfree(p); }
SMASH_VISIBLE void  _ZdaPvSt11align_val_tRKSt9nothrow_t_CXXABI_1_3_11(void* p, size_t, const void*)
    { if (p) xxfree(p); }
}

// .symver directives create versioned symbol aliases.
// Use single @ for non-default versions (so we don't conflict with alloc8's
// GLIBC_2.2.5 versions). The dynamic linker will still match these when
// a caller requests the specific version (e.g., _Znwm@GLIBCXX_3.4).
__asm__(".symver _Znwm_GLIBCXX_3_4,_Znwm@GLIBCXX_3.4");
__asm__(".symver _Znam_GLIBCXX_3_4,_Znam@GLIBCXX_3.4");
__asm__(".symver _ZdlPv_GLIBCXX_3_4,_ZdlPv@GLIBCXX_3.4");
__asm__(".symver _ZdaPv_GLIBCXX_3_4,_ZdaPv@GLIBCXX_3.4");
__asm__(".symver _ZnwmRKSt9nothrow_t_GLIBCXX_3_4,_ZnwmRKSt9nothrow_t@GLIBCXX_3.4");
__asm__(".symver _ZnamRKSt9nothrow_t_GLIBCXX_3_4,_ZnamRKSt9nothrow_t@GLIBCXX_3.4");
__asm__(".symver _ZdlPvRKSt9nothrow_t_GLIBCXX_3_4,_ZdlPvRKSt9nothrow_t@GLIBCXX_3.4");
__asm__(".symver _ZdaPvRKSt9nothrow_t_GLIBCXX_3_4,_ZdaPvRKSt9nothrow_t@GLIBCXX_3.4");

__asm__(".symver _ZdlPvm_CXXABI_1_3_9,_ZdlPvm@CXXABI_1.3.9");
__asm__(".symver _ZdaPvm_CXXABI_1_3_9,_ZdaPvm@CXXABI_1.3.9");

__asm__(".symver _ZnwmSt11align_val_t_CXXABI_1_3_11,_ZnwmSt11align_val_t@CXXABI_1.3.11");
__asm__(".symver _ZnamSt11align_val_t_CXXABI_1_3_11,_ZnamSt11align_val_t@CXXABI_1.3.11");
__asm__(".symver _ZdlPvSt11align_val_t_CXXABI_1_3_11,_ZdlPvSt11align_val_t@CXXABI_1.3.11");
__asm__(".symver _ZdaPvSt11align_val_t_CXXABI_1_3_11,_ZdaPvSt11align_val_t@CXXABI_1.3.11");
__asm__(".symver _ZdlPvmSt11align_val_t_CXXABI_1_3_11,_ZdlPvmSt11align_val_t@CXXABI_1.3.11");
__asm__(".symver _ZdaPvmSt11align_val_t_CXXABI_1_3_11,_ZdaPvmSt11align_val_t@CXXABI_1.3.11");
__asm__(".symver _ZnwmSt11align_val_tRKSt9nothrow_t_CXXABI_1_3_11,_ZnwmSt11align_val_tRKSt9nothrow_t@CXXABI_1.3.11");
__asm__(".symver _ZnamSt11align_val_tRKSt9nothrow_t_CXXABI_1_3_11,_ZnamSt11align_val_tRKSt9nothrow_t@CXXABI_1.3.11");
__asm__(".symver _ZdlPvSt11align_val_tRKSt9nothrow_t_CXXABI_1_3_11,_ZdlPvSt11align_val_tRKSt9nothrow_t@CXXABI_1.3.11");
__asm__(".symver _ZdaPvSt11align_val_tRKSt9nothrow_t_CXXABI_1_3_11,_ZdaPvSt11align_val_tRKSt9nothrow_t@CXXABI_1.3.11");


// ── Calls that take a path ──────────────────────────────────────────────────
// The kernel copies a path string itself, and when the string is on a
// compressed or watched page the call fails with EFAULT: no signal, so the
// fault handler never runs. A name kept in a heap string for longer than the
// cold timeout is the ordinary case (a log or database file that is opened,
// renamed or removed now and then). Measured on a path inside a compressed
// 2 MiB block: open() returned -1 with errno 14. Each wrapper makes the call,
// and on EFAULT reads the path and makes it once more (vm::retryPath): the
// kernel copies every path before it acts on any.
//
// The list is upstream #127's (which warms each path before each call) with
// the fortified open aliases, the *at forms it left out, chown, remove and
// opendir (glibc's reads the name's first byte, so only a name that crosses
// into a second page failed there). stat, readlink and the xattr calls above
// retry in the same way; statfs and utimensat read the path in their retry
// already, exec* and posix_spawn read their strings up front.
// Not covered: a path passed by a raw system call, and library calls not
// listed here that hand a caller's string to the kernel unread (mount,
// chroot, mknod, inotify_add_watch, setxattr, ...).
#ifndef __OPEN_NEEDS_MODE
#define __OPEN_NEEDS_MODE(oflag) (((oflag) & O_CREAT) != 0 || ((oflag) & __O_TMPFILE) == __O_TMPFILE)
#endif

extern "C" {

#define SMASH_OPEN_MODE(flags, mode) \
    mode_t mode = 0; \
    if (__OPEN_NEEDS_MODE(flags)) { \
        va_list ap; \
        va_start(ap, flags); \
        mode = static_cast<mode_t>(va_arg(ap, int)); \
        va_end(ap); \
    }

SMASH_VISIBLE int open(const char* path, int flags, ...) {
    SMASH_OPEN_MODE(flags, mode)
    using fn_t = int(*)(const char*, int, ...);
    SMASH_LAZY_RESOLVE(fn_t, open);
    if (!real_open) return static_cast<int>(syscall(SYS_openat, AT_FDCWD, path, flags, mode));
    if (g_syscall_wrap_disabled) return real_open(path, flags, mode);
    return smash::vm::retryPath([&] { return real_open(path, flags, mode); }, path);
}
SMASH_VISIBLE int open64(const char* path, int flags, ...) {
    SMASH_OPEN_MODE(flags, mode)
    using fn_t = int(*)(const char*, int, ...);
    SMASH_LAZY_RESOLVE(fn_t, open64);
    if (!real_open64) return static_cast<int>(syscall(SYS_openat, AT_FDCWD, path, flags | O_LARGEFILE, mode));
    if (g_syscall_wrap_disabled) return real_open64(path, flags, mode);
    return smash::vm::retryPath([&] { return real_open64(path, flags, mode); }, path);
}
SMASH_VISIBLE int openat(int dirfd, const char* path, int flags, ...) {
    SMASH_OPEN_MODE(flags, mode)
    using fn_t = int(*)(int, const char*, int, ...);
    SMASH_LAZY_RESOLVE(fn_t, openat);
    if (!real_openat) return static_cast<int>(syscall(SYS_openat, dirfd, path, flags, mode));
    if (g_syscall_wrap_disabled) return real_openat(dirfd, path, flags, mode);
    return smash::vm::retryPath([&] { return real_openat(dirfd, path, flags, mode); }, path);
}
SMASH_VISIBLE int openat64(int dirfd, const char* path, int flags, ...) {
    SMASH_OPEN_MODE(flags, mode)
    using fn_t = int(*)(int, const char*, int, ...);
    SMASH_LAZY_RESOLVE(fn_t, openat64);
    if (!real_openat64) return static_cast<int>(syscall(SYS_openat, dirfd, path, flags | O_LARGEFILE, mode));
    if (g_syscall_wrap_disabled) return real_openat64(dirfd, path, flags, mode);
    return smash::vm::retryPath([&] { return real_openat64(dirfd, path, flags, mode); }, path);
}
SMASH_VISIBLE int openat_24(int dirfd, const char* path, int flags, ...) {
    SMASH_OPEN_MODE(flags, mode)
    return openat(dirfd, path, flags, mode);
}
SMASH_VISIBLE int openat64_24(int dirfd, const char* path, int flags, ...) {
    SMASH_OPEN_MODE(flags, mode)
    return openat64(dirfd, path, flags, mode);
}
__asm__(".symver openat_24,openat@GLIBC_2.4");
__asm__(".symver openat64_24,openat64@GLIBC_2.4");

// What _FORTIFY_SOURCE makes of a two-argument open() whose flags are not a
// compile-time constant. glibc's versions abort when the flags need a mode;
// these keep that by calling them.
#define SMASH_OPEN_2(name, plain, PARAMS, ARGS, PATH) \
    SMASH_VISIBLE int name PARAMS { \
        using fn_t = int(*) PARAMS; \
        SMASH_LAZY_RESOLVE(fn_t, name); \
        if (!real_##name) return plain ARGS; \
        if (g_syscall_wrap_disabled) return real_##name ARGS; \
        return smash::vm::retryPath([&] { return real_##name ARGS; }, PATH); \
    } \
    SMASH_VISIBLE int name##_27 PARAMS { return name ARGS; } \
    __asm__(".symver " #name "_27," #name "@GLIBC_2.7");
SMASH_OPEN_2(__open_2, open, (const char* path, int flags), (path, flags), path)
SMASH_OPEN_2(__open64_2, open64, (const char* path, int flags), (path, flags), path)
SMASH_OPEN_2(__openat_2, openat, (int dirfd, const char* path, int flags), (dirfd, path, flags), path)
SMASH_OPEN_2(__openat64_2, openat64, (int dirfd, const char* path, int flags), (dirfd, path, flags), path)
#undef SMASH_OPEN_2
#undef SMASH_OPEN_MODE

// RET name PARAMS: the libc function when it is resolved, RAW (a system call)
// before that; P1 and P2 are the paths.
#define SMASH_PATH_CALL(RET, name, PARAMS, ARGS, RAW, P1, P2) \
    SMASH_VISIBLE RET name PARAMS { \
        using fn_t = RET(*) PARAMS; \
        SMASH_LAZY_RESOLVE(fn_t, name); \
        if (!real_##name) return static_cast<RET>(RAW); \
        if (g_syscall_wrap_disabled) return real_##name ARGS; \
        return smash::vm::retryPath([&] { return real_##name ARGS; }, P1, P2); \
    }
// The same, and the alias at the version x86-64 glibc gives the function.
#define SMASH_PATH_CALL_V(RET, name, PARAMS, ARGS, RAW, P1, P2, SUFFIX, VER) \
    SMASH_PATH_CALL(RET, name, PARAMS, ARGS, RAW, P1, P2) \
    SMASH_VISIBLE RET name##SUFFIX PARAMS { return name ARGS; } \
    __asm__(".symver " #name #SUFFIX "," #name "@" VER);

SMASH_PATH_CALL(int, creat, (const char* path, mode_t mode), (path, mode),
                syscall(SYS_openat, AT_FDCWD, path, O_CREAT | O_WRONLY | O_TRUNC, mode), path, nullptr)
SMASH_PATH_CALL(int, creat64, (const char* path, mode_t mode), (path, mode),
                syscall(SYS_openat, AT_FDCWD, path, O_CREAT | O_WRONLY | O_TRUNC | O_LARGEFILE, mode), path, nullptr)
SMASH_PATH_CALL(int, rename, (const char* from, const char* to), (from, to),
                syscall(SYS_renameat2, AT_FDCWD, from, AT_FDCWD, to, 0), from, to)
SMASH_PATH_CALL_V(int, renameat, (int fd1, const char* from, int fd2, const char* to), (fd1, from, fd2, to),
                  syscall(SYS_renameat2, fd1, from, fd2, to, 0), from, to, _24, "GLIBC_2.4")
SMASH_PATH_CALL_V(int, renameat2, (int fd1, const char* from, int fd2, const char* to, unsigned int flags),
                  (fd1, from, fd2, to, flags), syscall(SYS_renameat2, fd1, from, fd2, to, flags), from, to,
                  _228, "GLIBC_2.28")
SMASH_PATH_CALL(int, unlink, (const char* path), (path), syscall(SYS_unlinkat, AT_FDCWD, path, 0), path, nullptr)
SMASH_PATH_CALL_V(int, unlinkat, (int dirfd, const char* path, int flags), (dirfd, path, flags),
                  syscall(SYS_unlinkat, dirfd, path, flags), path, nullptr, _24, "GLIBC_2.4")
SMASH_PATH_CALL(int, rmdir, (const char* path), (path), syscall(SYS_unlinkat, AT_FDCWD, path, AT_REMOVEDIR), path,
                nullptr)
SMASH_PATH_CALL(int, mkdir, (const char* path, mode_t mode), (path, mode),
                syscall(SYS_mkdirat, AT_FDCWD, path, mode), path, nullptr)
SMASH_PATH_CALL_V(int, mkdirat, (int dirfd, const char* path, mode_t mode), (dirfd, path, mode),
                  syscall(SYS_mkdirat, dirfd, path, mode), path, nullptr, _24, "GLIBC_2.4")
SMASH_PATH_CALL(int, access, (const char* path, int mode), (path, mode),
                syscall(SYS_faccessat, AT_FDCWD, path, mode), path, nullptr)
SMASH_PATH_CALL_V(int, faccessat, (int dirfd, const char* path, int mode, int flags), (dirfd, path, mode, flags),
                  syscall(SYS_faccessat, dirfd, path, mode), path, nullptr, _24, "GLIBC_2.4")
SMASH_PATH_CALL(int, chdir, (const char* path), (path), syscall(SYS_chdir, path), path, nullptr)
SMASH_PATH_CALL(int, truncate, (const char* path, off_t len), (path, len), syscall(SYS_truncate, path, len), path,
                nullptr)
SMASH_PATH_CALL(int, truncate64, (const char* path, off64_t len), (path, len), syscall(SYS_truncate, path, len),
                path, nullptr)
SMASH_PATH_CALL(int, link, (const char* from, const char* to), (from, to),
                syscall(SYS_linkat, AT_FDCWD, from, AT_FDCWD, to, 0), from, to)
SMASH_PATH_CALL_V(int, linkat, (int fd1, const char* from, int fd2, const char* to, int flags),
                  (fd1, from, fd2, to, flags), syscall(SYS_linkat, fd1, from, fd2, to, flags), from, to, _24,
                  "GLIBC_2.4")
SMASH_PATH_CALL(int, symlink, (const char* target, const char* path), (target, path),
                syscall(SYS_symlinkat, target, AT_FDCWD, path), target, path)
SMASH_PATH_CALL_V(int, symlinkat, (const char* target, int dirfd, const char* path), (target, dirfd, path),
                  syscall(SYS_symlinkat, target, dirfd, path), target, path, _24, "GLIBC_2.4")
SMASH_PATH_CALL(int, chmod, (const char* path, mode_t mode), (path, mode),
                syscall(SYS_fchmodat, AT_FDCWD, path, mode), path, nullptr)
SMASH_PATH_CALL_V(int, fchmodat, (int dirfd, const char* path, mode_t mode, int flags), (dirfd, path, mode, flags),
                  syscall(SYS_fchmodat, dirfd, path, mode), path, nullptr, _24, "GLIBC_2.4")
SMASH_PATH_CALL(int, chown, (const char* path, uid_t uid, gid_t gid), (path, uid, gid),
                syscall(SYS_fchownat, AT_FDCWD, path, uid, gid, 0), path, nullptr)
SMASH_PATH_CALL(int, lchown, (const char* path, uid_t uid, gid_t gid), (path, uid, gid),
                syscall(SYS_fchownat, AT_FDCWD, path, uid, gid, AT_SYMLINK_NOFOLLOW), path, nullptr)
SMASH_PATH_CALL_V(int, fchownat, (int dirfd, const char* path, uid_t uid, gid_t gid, int flags),
                  (dirfd, path, uid, gid, flags), syscall(SYS_fchownat, dirfd, path, uid, gid, flags), path, nullptr,
                  _24, "GLIBC_2.4")
#undef SMASH_PATH_CALL_V
#undef SMASH_PATH_CALL

// remove() unlinks or removes a directory inside libc.
SMASH_VISIBLE int remove(const char* path) {
    using fn_t = int(*)(const char*);
    SMASH_LAZY_RESOLVE(fn_t, remove);
    if (!real_remove) {
        const int r = static_cast<int>(syscall(SYS_unlinkat, AT_FDCWD, path, 0));
        return r == -1 && errno == EISDIR ? static_cast<int>(syscall(SYS_unlinkat, AT_FDCWD, path, AT_REMOVEDIR)) : r;
    }
    if (g_syscall_wrap_disabled) return real_remove(path);
    return smash::vm::retryPath([&] { return real_remove(path); }, path);
}

// Streams and directory streams: libc makes the open itself, so the stdio
// and dirent entry points are where the path can be read again. A failed
// fopen or opendir has created nothing.
#define SMASH_PATH_PTR(RET, name, PARAMS, ARGS, PATH) \
    SMASH_VISIBLE RET name PARAMS { \
        using fn_t = RET(*) PARAMS; \
        SMASH_LAZY_RESOLVE(fn_t, name); \
        if (!real_##name) { errno = ENOSYS; return nullptr; } \
        if (g_syscall_wrap_disabled) return real_##name ARGS; \
        return smash::vm::retryPathPtr([&] { return real_##name ARGS; }, PATH); \
    }
SMASH_PATH_PTR(FILE*, fopen, (const char* path, const char* mode), (path, mode), path)
SMASH_PATH_PTR(FILE*, fopen64, (const char* path, const char* mode), (path, mode), path)
SMASH_PATH_PTR(DIR*, opendir, (const char* path), (path), path)
#undef SMASH_PATH_PTR

// freopen closes the stream before it opens the file, so a failed call
// cannot be made again: the path is read first.
#define SMASH_FREOPEN(name) \
    SMASH_VISIBLE FILE* name(const char* path, const char* mode, FILE* f) { \
        using fn_t = FILE*(*)(const char*, const char*, FILE*); \
        SMASH_LAZY_RESOLVE(fn_t, name); \
        if (!real_##name) { errno = ENOSYS; return nullptr; } \
        if (!g_syscall_wrap_disabled) smash::vm::warmString(path, smash::g_smash_vm_region); \
        /* The stream lets go of a buffer the program gave it (StreamHolds). */ \
        const int slot = StreamHolds::detach(f); \
        FILE* const r = real_##name(path, mode, f); \
        if (slot >= 0) { \
            const int saved = errno; \
            if (r) StreamHolds::attach(r); \
            StreamHolds::release(slot); \
            errno = saved; \
        } \
        return r; \
    }
SMASH_FREOPEN(freopen)
SMASH_FREOPEN(freopen64)
#undef SMASH_FREOPEN

}  // extern "C"

// ── Signal handler installation ─────────────────────────────────────────────
// An application's sigaction(SIGSEGV) used to replace smash's fault handler
// until the compressor's next tick re-claimed it (0.3-3 s); every fault smash
// had to resolve in between reached the application's handler as a crash
// (seen under SMASH_SOFTDIRTY=0, where monitored pages fault often). These
// route SIGSEGV and SIGBUS through FaultHandler::interposedSigaction, which
// makes the application's handler the one smash passes foreign faults to and
// leaves smash's in the kernel; every other signal goes to libc unchanged.
// All are unversioned in glibc beyond the base version, so the base export
// is the one callers bind.

extern "C" int __sigaction(int, const struct sigaction*, struct sigaction*) noexcept;

namespace {
template <typename Fn>
Fn realSignalFn(const char* name) {
    return reinterpret_cast<Fn>(dlsym(RTLD_NEXT, name));
}
bool smashOwnsSignal(int sig) { return sig == SIGSEGV || sig == SIGBUS; }

// signal()-family semantics for SIGSEGV/SIGBUS, expressed as a sigaction:
// glibc's BSD signal() blocks the signal during its handler and restarts
// system calls; the System V variants reset the handler after one delivery
// and do not block it.
__sighandler_t installSignalHandler(int sig, __sighandler_t handler, int flags, bool block_self) {
    struct sigaction sa{};
    sa.sa_handler = handler;
    sigemptyset(&sa.sa_mask);
    if (block_self) sigaddset(&sa.sa_mask, sig);
    sa.sa_flags = flags;
    struct sigaction old{};
    if (smash::vm::FaultHandler::interposedSigaction(sig, &sa, &old) != 0) return SIG_ERR;
    // sa_handler and sa_sigaction share storage: reading sa_handler returns
    // the SA_SIGINFO handler's address too, which is what signal() reports.
    return old.sa_handler;
}
}  // namespace

namespace {
// A handler's sa_mask is the mask it runs under: see FaultSignalsKept. The
// application's own SIGSEGV/SIGBUS handler is kept as it was given (smash
// runs it, and blocks what it asks for through pthread_sigmask above).
int sigactionKeepingFaultSignals(int sig, const struct sigaction* act, struct sigaction* oldact) {
    struct sigaction in;
    if (act && !smashOwnsSignal(sig) &&
        (sigismember(&act->sa_mask, SIGSEGV) == 1 || sigismember(&act->sa_mask, SIGBUS) == 1)) {
        std::memcpy(&in, act, sizeof(in));
        sigdelset(&in.sa_mask, SIGSEGV);
        sigdelset(&in.sa_mask, SIGBUS);
        act = &in;
    }
    return smash::vm::FaultHandler::interposedSigaction(sig, act, oldact);
}
}  // namespace

extern "C" int sigaction(int sig, const struct sigaction* act, struct sigaction* oldact) noexcept {
    return sigactionKeepingFaultSignals(sig, act, oldact);
}

extern "C" int __sigaction(int sig, const struct sigaction* act, struct sigaction* oldact) noexcept {
    return sigactionKeepingFaultSignals(sig, act, oldact);
}

// The application's alternate signal stack is recorded, not installed: smash's
// handler (SA_ONSTACK) runs on the stack smash gives each thread, and chains
// the application's handler there (FaultHandler::interposedSigaltstack).
extern "C" int sigaltstack(const stack_t* ss, stack_t* old) noexcept {
    return smash::vm::FaultHandler::interposedSigaltstack(ss, old);
}

extern "C" __sighandler_t signal(int sig, __sighandler_t handler) noexcept {
    if (!smashOwnsSignal(sig)) {
        static const auto real = realSignalFn<__sighandler_t (*)(int, __sighandler_t)>("signal");
        return real ? real(sig, handler) : SIG_ERR;
    }
    return installSignalHandler(sig, handler, SA_RESTART, true);
}

extern "C" __sighandler_t bsd_signal(int sig, __sighandler_t handler) noexcept {
    if (!smashOwnsSignal(sig)) {
        static const auto real = realSignalFn<__sighandler_t (*)(int, __sighandler_t)>("bsd_signal");
        return real ? real(sig, handler) : SIG_ERR;
    }
    return installSignalHandler(sig, handler, SA_RESTART, true);
}

extern "C" __sighandler_t ssignal(int sig, __sighandler_t handler) noexcept {
    if (!smashOwnsSignal(sig)) {
        static const auto real = realSignalFn<__sighandler_t (*)(int, __sighandler_t)>("ssignal");
        return real ? real(sig, handler) : SIG_ERR;
    }
    return installSignalHandler(sig, handler, SA_RESTART, true);
}

extern "C" __sighandler_t sysv_signal(int sig, __sighandler_t handler) noexcept {
    if (!smashOwnsSignal(sig)) {
        static const auto real = realSignalFn<__sighandler_t (*)(int, __sighandler_t)>("sysv_signal");
        return real ? real(sig, handler) : SIG_ERR;
    }
    return installSignalHandler(sig, handler, SA_RESETHAND | SA_NODEFER, false);
}

extern "C" __sighandler_t __sysv_signal(int sig, __sighandler_t handler) noexcept {
    if (!smashOwnsSignal(sig)) {
        static const auto real = realSignalFn<__sighandler_t (*)(int, __sighandler_t)>("__sysv_signal");
        return real ? real(sig, handler) : SIG_ERR;
    }
    return installSignalHandler(sig, handler, SA_RESETHAND | SA_NODEFER, false);
}

// sigset(): SIG_HOLD (block the signal) is a mask operation and goes to libc
// even for SIGSEGV/SIGBUS; any other disposition is installed like signal()
// and the signal unblocked, as sigset() does.
extern "C" __sighandler_t sigset(int sig, __sighandler_t disp) noexcept {
    if (!smashOwnsSignal(sig) || disp == SIG_HOLD) {
        static const auto real = realSignalFn<__sighandler_t (*)(int, __sighandler_t)>("sigset");
        return real ? real(sig, disp) : SIG_ERR;
    }
    sigset_t cur;
    const bool was_held = pthread_sigmask(SIG_BLOCK, nullptr, &cur) == 0 && sigismember(&cur, sig);
    const __sighandler_t prev = installSignalHandler(sig, disp, 0, false);
    if (prev == SIG_ERR) return SIG_ERR;
    sigset_t one;
    sigemptyset(&one);
    sigaddset(&one, sig);
    pthread_sigmask(SIG_UNBLOCK, &one, nullptr);
    return was_held ? SIG_HOLD : prev;
}

#endif // __linux__
