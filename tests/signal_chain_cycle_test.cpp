// signal_chain_cycle_test.cpp - a fault that neither smash nor the
// application owns must reach the application's own fatal path, not cycle
// between smash's handler and the application's.
//
// The application here behaves like HotSpot (signals_posix.cpp): it installs
// a SIGSEGV (or SIGBUS) handler after smash, saves the old handler sigaction
// reports, and for a fault it does not own calls that saved handler; if the
// saved handler is SIG_DFL it goes straight to its fatal path (HotSpot:
// VMError::report_and_die, hs_err, abort). Two flavours:
//   fallthrough  after the chained call returns, its fatal path (as asked
//                for in the bug report);
//   hotspot      a return from the chained call means "handled": return and
//                let the instruction re-execute (HotSpot's call_chained_handler
//                returns true).
//
// On master the old handler is smash's, and smash later takes the signal back
// (ensureInstalled) and records the application's handler as the one it
// chains to: an unowned fault goes smash -> app -> smash -> app ... (the JVM:
// 1.4 M "[smash sig] ... chain_kind=SA_SIGINFO" lines in 60 s, no hs_err).
// Before the take-back (JVM crash at once) the app chains to smash, whose old
// disposition is SIG_DFL, and the process dies of SIGSEGV without reaching the
// app's fatal path. With the fix, sigaction reports SIG_DFL (the disposition
// without smash) as the old one and smash chains to the app handler.
//
// Modes (argv[1]); the parent spawns "child <mode>" and bounds it:
//   late             fallthrough; compressed data, wait for the take-back, read
//                    the data back (smash faults while the app handler is
//                    installed), take an owned fault, then the unowned one.
//   late_hotspot     the same, hotspot flavour.
//   early_hotspot    hotspot; install and fault at once (the JVM's delay-0 run).
//   late_bus         late, with SIGBUS (a shared file mapping past EOF).
//   raw_late         (Linux) fallthrough; the handler is installed with the raw
//                    rt_sigaction syscall (as Go does without cgo), bypassing
//                    smash's interposer; the chain-cycle breaker must stop the
//                    cycle after smash takes the signal back.
//   raw_late_hotspot (Linux) the same, hotspot flavour: the app's fatal path is
//                    never reached (its chained call returns), so the expected
//                    end is a death by SIGSEGV, in bounded time.
// Expected: exit 42 from the app's fatal path (raw_late_hotspot: SIGSEGV),
// within 20 s of the unowned fault. A hang, any other exit, an app fatal path
// taken for another fault, or a recursion of the app handler fails.
// SMASH_SIGCHAIN_FIX=0 (the _nofix_fails controls) restores master's
// behaviour. Skips (77) if libsmash is not loaded or nothing gets compressed.
#include <smash/smash.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <string_view>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

extern char** environ;

namespace {

constexpr int kAppFatalExit = 42;
constexpr int kMarkerFd = 3;  // child -> parent: 'F' just before the unowned fault

void say(const char* s) { (void)!write(2, s, strlen(s)); }

// ── smash state ───────────────────────────────────────────────────────────
using StatsFn = int (*)(SmashStats*);
StatsFn g_stats = nullptr;
unsigned long long smashStat(unsigned long long SmashStats::*f) {
    SmashStats st{};
    return g_stats && g_stats(&st) == 0 ? st.*f : 0;
}

constexpr int kChunks = 24;
constexpr size_t kChunk = size_t{1} << 20;
const size_t kPage = static_cast<size_t>(sysconf(_SC_PAGESIZE));
unsigned char* g_chunks[kChunks];
unsigned char expected(int c, size_t i) { return static_cast<unsigned char>((i / 64 + c) & 0x7f); }

bool setupCompressed() {
    for (int c = 0; c < kChunks; ++c) {
        g_chunks[c] = static_cast<unsigned char*>(std::malloc(kChunk));
        if (!g_chunks[c]) { say("FAIL: malloc\n"); std::exit(1); }
        for (size_t i = 0; i < kChunk; ++i) g_chunks[c][i] = expected(c, i);
    }
    const unsigned long long want = kChunks * (kChunk / kPage) / 4;
    for (int t = 0; t < 300; ++t) {
        if (smashStat(&SmashStats::compressed_pages) >= want) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::printf("SKIP: compressed_pages=%llu < %llu\n", smashStat(&SmashStats::compressed_pages), want);
    return false;
}

// The handler the kernel runs for `sig`, bypassing any sigaction interposer.
void* kernelHandler(int sig) {
#ifdef __linux__
    struct { void* handler; unsigned long flags; void* restorer; uint64_t mask; } k{};
    if (syscall(SYS_rt_sigaction, sig, nullptr, &k, 8) != 0) return nullptr;
    return k.handler;
#else
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    struct sigaction k{};
    if (syscall(SYS_sigaction, sig, nullptr, &k) != 0) return nullptr;
#pragma clang diagnostic pop
    return reinterpret_cast<void*>(k.sa_sigaction);
#endif
}

// ── the application's handler (HotSpot-like) ──────────────────────────────
bool g_hotspot = false;
int g_sig = SIGSEGV;
struct sigaction g_prev{};          // the old handler, as sigaction reported it
volatile char* g_owned = nullptr;   // a page the app owns: faults until the app fixes it
int g_owned_fd = -1;                // SIGBUS on Linux: a shared file mapping past EOF
std::atomic<int> g_phase{0};        // 1 = taking the unowned fault
std::atomic<int> g_depth{0};
std::atomic<long> g_owned_faults{0};

// A page that faults with `sig` until fixOwned(): SIGSEGV an unmapped page
// (mapped by the fix); SIGBUS on macOS a PROT_NONE page, on Linux a shared
// file mapping past EOF (the file is extended by the fix).
volatile char* faultingPage(int sig, int* fd_out) {
    if (sig == SIGSEGV) {
        void* p = mmap(nullptr, kPage, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        munmap(p, kPage);
        return static_cast<volatile char*>(p);
    }
#ifdef __APPLE__
    (void)fd_out;
    return static_cast<volatile char*>(mmap(nullptr, kPage, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0));
#else
    char name[] = "/tmp/smash_sigchain_XXXXXX";
    int fd = mkstemp(name);
    unlink(name);
    (void)!ftruncate(fd, static_cast<off_t>(kPage));
    void* m = mmap(nullptr, kPage, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    (void)!ftruncate(fd, 0);
    *fd_out = fd;
    return static_cast<volatile char*>(m);
#endif
}
void fixOwned() {
    char* p = const_cast<char*>(g_owned);
    if (g_sig == SIGSEGV)
        mmap(p, kPage, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    else if (g_owned_fd >= 0)
        (void)!ftruncate(g_owned_fd, static_cast<off_t>(kPage));
    else
        mprotect(p, kPage, PROT_READ | PROT_WRITE);
}

[[noreturn]] void appFatal(int sig, siginfo_t* si, const char* why) {
    char b[200];
    snprintf(b, sizeof b, "app fatal path (%s): sig=%d code=%d addr=%p\n", why, sig, si->si_code,
             si->si_addr);
    say(b);
    if (g_phase.load() != 1) {
        say("FAIL: app fatal path for a fault that is not the test's unowned fault\n");
        _exit(3);
    }
    _exit(kAppFatalExit);
}

// HotSpot's call_chained_handler: SIG_DFL -> "unexpected" (false); SIG_IGN ->
// handled; otherwise call it under its sa_mask and report handled.
bool callChained(int sig, siginfo_t* si, void* uc) {
    const struct sigaction& a = g_prev;
    if (a.sa_handler == SIG_DFL) return false;
    if (a.sa_handler == SIG_IGN) return true;
    sigset_t m = a.sa_mask, oset;
    if (!(a.sa_flags & SA_NODEFER)) sigaddset(&m, sig);
    pthread_sigmask(SIG_SETMASK, &m, &oset);
    if (a.sa_flags & SA_SIGINFO) a.sa_sigaction(sig, si, uc);
    else a.sa_handler(sig);
    pthread_sigmask(SIG_SETMASK, &oset, nullptr);
    return true;
}

void appHandler(int sig, siginfo_t* si, void* uc) {
    struct DepthGuard {
        DepthGuard() { g_depth.fetch_add(1); }
        ~DepthGuard() { g_depth.fetch_sub(1); }
    } dg;
    if (g_depth.load() > 32) {
        say("FAIL: app handler re-entered 32 deep for one fault (smash <-> app chain cycle)\n");
        _exit(5);
    }
    // Owned: the app's page (HotSpot: a polling page, a null check).
    auto a = reinterpret_cast<uintptr_t>(si->si_addr);
    auto o = reinterpret_cast<uintptr_t>(g_owned);
    if (g_owned && a >= o && a < o + kPage) {
        fixOwned();
        g_owned_faults.fetch_add(1);
        return;
    }
    if (callChained(sig, si, uc)) {
        if (g_hotspot) return;  // "handled": re-execute
        appFatal(sig, si, "after the chained handler returned");
    }
    appFatal(sig, si, "no chained handler");
}

void installSigaction(int sig) {
    struct sigaction sa{};
    sa.sa_sigaction = appHandler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (sigaction(sig, &sa, &g_prev) != 0) { perror("sigaction"); _exit(2); }
}

#ifdef __linux__
// Behind the interposer's back: the raw syscall, glibc's restorer reused.
void installRaw(int sig) {
    struct K { void* handler; unsigned long flags; void* restorer; uint64_t mask; };
    K cur{}, mine{}, prev{};
    syscall(SYS_rt_sigaction, sig, nullptr, &cur, 8);
    constexpr unsigned long kRestorer = 0x04000000;
    mine.handler = reinterpret_cast<void*>(appHandler);
    mine.flags = SA_SIGINFO | (cur.flags & kRestorer);
    mine.restorer = cur.restorer;
    if (syscall(SYS_rt_sigaction, sig, &mine, &prev, 8) != 0) { perror("rt_sigaction"); _exit(2); }
    g_prev = {};
    g_prev.sa_sigaction = reinterpret_cast<void (*)(int, siginfo_t*, void*)>(prev.handler);
    g_prev.sa_flags = static_cast<int>(prev.flags);
}
#endif

// The unowned fault.
[[noreturn]] void unownedFault(int sig) {
    int fd = -1;
    volatile char* p = faultingPage(sig, &fd);
    char m = 'F';
    (void)!write(kMarkerFd, &m, 1);
    g_phase.store(1);
    (void)p[0];
    say("FAIL: the unowned fault did not stop the program\n");
    _exit(4);
}

int runChild(const char* mode) {
    struct rlimit no_core{0, 0};
    setrlimit(RLIMIT_CORE, &no_core);
#ifdef __linux__
    prctl(PR_SET_DUMPABLE, 0);  // no piped core_pattern handler for the expected deaths
#endif
    g_stats = reinterpret_cast<StatsFn>(dlsym(RTLD_DEFAULT, "smash_get_stats"));
    if (!g_stats) { std::puts("SKIP: libsmash not loaded"); return 77; }
    const std::string_view m(mode);
    const bool raw = m.starts_with("raw_");
    const bool early = m.starts_with("early");
    g_hotspot = m.ends_with("hotspot");
    g_sig = m.ends_with("bus") ? SIGBUS : SIGSEGV;
    g_owned = faultingPage(g_sig, &g_owned_fd);

    if (!early && !setupCompressed()) return 77;
    void* const smash_h = kernelHandler(g_sig);  // smash's handler (installed at startup)
#ifdef __linux__
    if (raw) installRaw(g_sig);
    else
#endif
        installSigaction(g_sig);
    std::printf("mode=%s old handler reported to the app: %s\n", mode,
                g_prev.sa_handler == SIG_DFL ? "SIG_DFL"
                : reinterpret_cast<void*>(g_prev.sa_sigaction) == smash_h ? "smash's" : "other");

    if (!early) {
        // Wait (up to 10 s) for the kernel to run smash's handler first
        // again: master's take-back on a compressor tick; with the fix it
        // never stopped (except raw, taken back on a tick).
        bool back = false;
        for (int t = 0; t < 1000 && !back; ++t) {
            back = kernelHandler(g_sig) == smash_h;
            if (!back) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::printf("kernel runs smash's handler first: %s\n", back ? "yes" : "no (not taken back)");
        // smash's own faults, with the app handler installed.
        const unsigned long long dec0 = smashStat(&SmashStats::decompress_faults);
        unsigned long long bad = 0;
        for (int c = 0; c < kChunks; ++c) {
            volatile unsigned char* p = g_chunks[c];
            for (size_t i = 0; i < kChunk; i += 512)
                if (p[i] != expected(c, i)) ++bad;
        }
        const unsigned long long dec = smashStat(&SmashStats::decompress_faults) - dec0;
        std::printf("decompress_faults=%llu bad=%llu\n", dec, bad);
        if (bad) { std::puts("FAIL: data mismatch"); return 1; }
        if (dec == 0) { std::puts("FAIL: no smash fault while reading compressed data"); return 1; }
    }
    // An owned fault: reaches the app handler (through smash's chain) and
    // is handled there.
    (void)g_owned[0];
    if (g_owned_faults.load() != 1) { std::puts("FAIL: owned fault not seen by the app"); return 1; }
    std::fflush(stdout);
    unownedFault(g_sig);
}

// ── parent ────────────────────────────────────────────────────────────────
int runParent(const char* self, const char* mode) {
    int pfd[2];
    if (pipe(pfd) != 0) { perror("pipe"); return 2; }
    if (pfd[0] == kMarkerFd) {  // keep the read end off the child's marker fd
        int r = fcntl(pfd[0], F_DUPFD, kMarkerFd + 1);
        close(pfd[0]);
        pfd[0] = r;
    }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    // Close the read end first: it may be fd 3 itself.
    if (pfd[0] != kMarkerFd) posix_spawn_file_actions_addclose(&fa, pfd[0]);
    posix_spawn_file_actions_adddup2(&fa, pfd[1], kMarkerFd);
    char* argv[] = {const_cast<char*>(self), const_cast<char*>("child"), const_cast<char*>(mode), nullptr};
    pid_t pid;
    if (posix_spawn(&pid, self, &fa, nullptr, argv, environ) != 0) { perror("posix_spawn"); return 2; }
    close(pfd[1]);
    // Setup (compression, take-back wait) may take up to ~45 s.
    pollfd p{pfd[0], POLLIN, 0};
    bool marked = false;
    if (poll(&p, 1, 90 * 1000) == 1) {
        char c = 0;
        marked = read(pfd[0], &c, 1) == 1 && c == 'F';
    }
    int st = 0;
    const auto t0 = std::chrono::steady_clock::now();
    const auto deadline = t0 + std::chrono::seconds(20);
    bool reaped = false;
    while (std::chrono::steady_clock::now() < deadline) {
        if (waitpid(pid, &st, WNOHANG) == pid) { reaped = true; break; }
        usleep(10000);
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (!reaped) {
        kill(pid, SIGKILL);
        waitpid(pid, &st, 0);
        std::printf("FAIL: child %s still running %.1f s after %s (chain cycle / hang)\n", mode, secs,
                    marked ? "the unowned fault" : "setup");
        return 1;
    }
    if (WIFEXITED(st) && WEXITSTATUS(st) == 77) return 77;
    const bool raw_hotspot = !strcmp(mode, "raw_late_hotspot");
    std::printf("child %s: %s %d after %.2f s\n", mode, WIFEXITED(st) ? "exit" : "signal",
                WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st), secs);
    if (!marked) { std::puts("FAIL: child ended before the unowned fault"); return 1; }
    if (WIFEXITED(st) && WEXITSTATUS(st) == kAppFatalExit) {
        std::puts("PASS: the app's fatal path ran");
        return 0;
    }
    if (raw_hotspot && WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV) {
        std::puts("PASS: died of the fault, no cycle");
        return 0;
    }
    std::puts("FAIL: the app's fatal path did not run");
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc >= 3 && !strcmp(argv[1], "child")) return runChild(argv[2]);
    if (argc < 2) { std::fprintf(stderr, "usage: %s <mode>\n", argv[0]); return 2; }
    return runParent(argv[0], argv[1]);
}
