// fault_decline_test.cpp - a fault smash declines must be handled on the
// faulting thread only; the process-wide SIGSEGV/SIGBUS disposition must not
// change while other threads keep taking smash faults.
//
// Run under DYLD_INSERT_LIBRARIES / LD_PRELOAD libsmash with a short cold
// timeout, in two modes:
//
//   chain  The app installs its own SIGSEGV handler after smash (smash
//          re-claims SIGSEGV and chains to it). Thread A takes the app's own
//          faults: null-page probes recovered with siglongjmp, and
//          pthread_kill(self, SIGSEGV) "pings" the handler returns from.
//          Meanwhile B threads read compressed smash pages. Asserts: the
//          app's handler sees exactly A's probes and pings (any other fault
//          reaching it exits 3), the data reads back, smash decompressed
//          pages, and SIGSEGV's disposition is unchanged (the old code
//          restored the app handler process-wide on a ping and never
//          re-claimed it: later smash SIGSEGVs went to the app).
//
//   fatal  Spawns kChildren copies of itself ("fatal-child"). In each, B
//          threads read compressed pages while thread A takes a fatal fault
//          smash declines (no app handler: SIG_DFL), with the SAME signal B's
//          smash faults raise (macOS SIGBUS; Linux SIGSEGV classic, SIGBUS
//          uffd), as in Firefox. Asserts every child dies of that signal
//          (not SIGILL: see chainKind in fault_handler.h), B read correct
//          data, and on macOS that the kernel reports thread A as the crashed
//          thread: the old code reset the disposition process-wide before
//          raise(), and a B fault in that window killed the process instead
//          (Firefox crash reports blamed innocent threads). The parent owns
//          the children's EXC_CRASH port (macOS), which names that thread and
//          keeps the expected deaths away from ReportCrash.
//
// From upstream #166. This branch's:
//   - no libsmash and nothing compressed are failures, not skips;
//   - chain reads the kernel's handler with the raw rt_sigaction system call:
//     sigaction() is smash's wrapper here and always answers with the
//     application's handler;
//   - fatal on Linux: upstream checks the signal the child dies of, which is
//     SIGSEGV with the old code too (whichever thread it kills). Here the
//     parent traces the children (ptrace) and looks at every SIGSEGV they are
//     about to receive. No SIGSEGV may be one a thread sent (the old code's
//     raise()): that fails the child. A child is clean when A's fault arrives
//     twice on A's thread, once for smash's handler and once as the kernel's
//     default action at the same address. A child that ends after the first
//     of the two with nothing sent was ended by another thread's fault: when
//     the kernel forces the default action on A it resets the disposition
//     for the process, and a reader whose fault signal was already on its
//     way meets SIG_DFL. Untraced that takes a reader between two steps of
//     one kernel entry on A; traced, A waits for the tracer in between, so
//     the tracer cannot say which it would have been and the child counts as
//     neither. At least one child must be clean. Exits 77 where the host
//     does not let a parent trace its child.
#include <smash/smash.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/resource.h>
#ifdef __linux__
#include <map>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#endif
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
#ifdef __APPLE__
#include <mach/mach.h>
#endif

extern char** environ;

namespace {

constexpr int kChunks = 32;
constexpr size_t kChunk = size_t{1} << 20;  // >= 1 MiB: compressible in both modes
const size_t kPage = static_cast<size_t>(sysconf(_SC_PAGESIZE));  // smash's page = the VM page
constexpr int kReaders = 4;

unsigned char* g_chunks[kChunks];

unsigned char expected(int c, size_t i) { return static_cast<unsigned char>((i / 64 + c) & 0x7f); }

using StatsFn = int (*)(SmashStats*);
StatsFn g_stats = nullptr;

unsigned long long smashStat(unsigned long long SmashStats::*f) {
    SmashStats st{};
    return g_stats && g_stats(&st) == 0 ? st.*f : 0;
}

// Allocate and fill; wait (up to 30 s) until most of it is compressed.
bool setupCompressed() {
    g_stats = reinterpret_cast<StatsFn>(dlsym(RTLD_DEFAULT, "smash_get_stats"));
    if (!g_stats) { std::puts("FAIL: libsmash not loaded"); return false; }
    for (int c = 0; c < kChunks; ++c) {
        g_chunks[c] = static_cast<unsigned char*>(std::malloc(kChunk));
        if (!g_chunks[c]) { std::puts("FAIL: malloc"); std::exit(1); }
        for (size_t i = 0; i < kChunk; ++i) g_chunks[c][i] = expected(c, i);
    }
    const unsigned long long want = kChunks * (kChunk / kPage) / 4;
    for (int t = 0; t < 300; ++t) {
        if (smashStat(&SmashStats::compressed_pages) >= want) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::printf("FAIL: compressed_pages=%llu < %llu after 30 s\n", smashStat(&SmashStats::compressed_pages), want);
    return false;
}

// B: read every chunk (one word per 512 bytes), counting pages and mismatches.
struct ReaderShared {
    std::atomic<unsigned long long> pages{0};
    std::atomic<unsigned long long> bad{0};
};
void readAll(ReaderShared* sh, int first) {
    for (int k = 0; k < kChunks; ++k) {
        const int c = (first + k) % kChunks;
        volatile unsigned char* p = g_chunks[c];
        for (size_t i = 0; i < kChunk; i += 512) {
            if (p[i] != expected(c, i)) sh->bad.fetch_add(1, std::memory_order_relaxed);
            if ((i % kPage) == 0) sh->pages.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void say(const char* s) { (void)!write(2, s, strlen(s)); }

// ── chain ────────────────────────────────────────────────────────────────
volatile int* const kProbe = reinterpret_cast<volatile int*>(0x100);  // null page
sigjmp_buf g_jmp;
pthread_t g_prober;
std::atomic<long> g_probes{0}, g_pings{0};

void appHandler(int sig, siginfo_t* si, void*) {
    // A ping: Linux marks user-sent signals with si_code <= 0; macOS reports
    // si_code 2 for them too, but with a null si_addr (the probe is 0x100).
    if (sig == SIGSEGV && (si->si_code <= 0 || si->si_addr == nullptr)) { g_pings.fetch_add(1); return; }
    if (sig == SIGSEGV && si->si_addr == reinterpret_cast<void*>(const_cast<int*>(kProbe)) &&
        pthread_equal(pthread_self(), g_prober)) {
        g_probes.fetch_add(1);
        siglongjmp(g_jmp, 1);
    }
    char b[128];
    snprintf(b, sizeof b, "FAIL: app handler got a foreign fault sig=%d code=%d addr=%p\n", sig,
             si->si_code, si->si_addr);
    say(b);
    _exit(3);
}

// The kernel's handler for SIGSEGV. On Linux past smash's sigaction wrapper,
// which answers with the application's.
void* currentSegv() {
#ifdef __linux__
    struct KSigaction { void* handler; unsigned long flags; void* restorer; unsigned long mask; } k{};
    if (syscall(SYS_rt_sigaction, SIGSEGV, nullptr, &k, sizeof(k.mask)) != 0) return nullptr;
    return k.handler;
#else
    struct sigaction cur{};
    sigaction(SIGSEGV, nullptr, &cur);
    return reinterpret_cast<void*>(cur.sa_sigaction);
#endif
}

int runChain() {
    if (!setupCompressed()) return 1;
    // A SIGSEGV a thread sends itself with SIG_DFL behind smash ends the
    // process by that signal (this branch's check).
    {
        const pid_t pid = fork();
        if (pid == 0) {
            struct rlimit no_core{0, 0};
            setrlimit(RLIMIT_CORE, &no_core);
#ifdef __linux__
            prctl(PR_SET_DUMPABLE, 0);
#endif
            pthread_kill(pthread_self(), SIGSEGV);
            _exit(9);
        }
        int st = 0;
        if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFSIGNALED(st) || WTERMSIG(st) != SIGSEGV) {
            std::printf("FAIL: a SIGSEGV sent with SIG_DFL behind smash did not end the process (status 0x%x)\n", st);
            return 1;
        }
    }
    struct sigaction sa{};
    sa.sa_sigaction = appHandler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, nullptr);
    // smash re-claims SIGSEGV at the start of its next compressor tick and
    // chains to us. Allow 10 s: a tick can outlast 2 s (nightly arm64,
    // SMASH_TRACK_EXTERNAL=1, a repeat run skipped here).
    void* smash_h = nullptr;
    for (int t = 0; t < 1000 && !smash_h; ++t) {
        void* h = currentSegv();
        if (h != reinterpret_cast<void*>(appHandler)) smash_h = h;
        else std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!smash_h) { std::puts("FAIL: the kernel's SIGSEGV handler is the application's, not smash's"); return 1; }

    g_prober = pthread_self();
    constexpr long kPings = 16, kProbes = 4000;
    for (long i = 0; i < kPings; ++i) pthread_kill(pthread_self(), SIGSEGV);
    if (currentSegv() != smash_h) {
        std::puts("FAIL: a handled user SIGSEGV changed the process-wide disposition");
        return 1;
    }

    const unsigned long long dec0 = smashStat(&SmashStats::decompress_faults);
    ReaderShared sh;
    std::vector<std::thread> readers;
    for (int r = 0; r < kReaders; ++r) readers.emplace_back(readAll, &sh, r * kChunks / kReaders);
    for (long i = 0; i < kProbes; ++i) {
        if (sigsetjmp(g_jmp, 1) == 0) (void)*kProbe;
        if (i % 256 == 0) pthread_kill(pthread_self(), SIGSEGV);
    }
    for (auto& t : readers) t.join();
    const long extra_pings = (kProbes + 255) / 256;
    const unsigned long long dec = smashStat(&SmashStats::decompress_faults) - dec0;
    std::printf("probes=%ld pings=%ld decompress_faults=%llu pages=%llu bad=%llu\n", g_probes.load(),
                g_pings.load(), dec, sh.pages.load(), sh.bad.load());
    if (g_probes.load() != kProbes || g_pings.load() != kPings + extra_pings) {
        std::puts("FAIL: app handler call count");
        return 1;
    }
    if (sh.bad.load()) { std::puts("FAIL: data mismatch"); return 1; }
    if (dec == 0) { std::puts("FAIL: readers took no smash fault"); return 1; }
    if (currentSegv() != smash_h) { std::puts("FAIL: SIGSEGV disposition changed"); return 1; }
    std::puts("PASS");
    return 0;
}

// ── fatal ────────────────────────────────────────────────────────────────
constexpr int kChildren = 6;
constexpr int kFatalReaders = 8;

struct FatalShared {
    ReaderShared rd;
    std::atomic<int> a_sig{0};
    std::atomic<int> ready{0};
    std::atomic<uint64_t> a_tid{0};     // thread A (macOS thread id, Linux tid)
    std::atomic<uint64_t> a_addr{0};    // the address A faults at (Linux)
    std::atomic<uint64_t> crash_tid{0};  // thread the kernel reported crashing (macOS)
    std::atomic<int> pid{0};
};
FatalShared* g_shs = nullptr;

// The signal B's smash faults (reads of compressed pages) raise.
int smashFaultSignal() {
#ifdef __APPLE__
    return SIGBUS;  // PROT_NONE anonymous memory
#else
    return SIGSEGV;  // PROT_NONE; this branch has no userfaultfd restore
#endif
}

// A's fatal fault, declined by smash, with signal `sig`: a PROT_NONE page of
// A's own (SIGBUS on macOS, SIGSEGV on Linux) or a shared file mapping past
// EOF (SIGBUS).
[[noreturn]] void fatalFault(int sig, volatile char* prot_none) {
#ifdef __APPLE__
    (void)sig;
    (void)*prot_none;
#else
    if (sig == SIGSEGV) {
        (void)*prot_none;
    } else {
        char name[] = "/tmp/smash_decline_XXXXXX";
        int fd = mkstemp(name);
        unlink(name);
        (void)!ftruncate(fd, static_cast<off_t>(kPage));
        auto* m = static_cast<volatile char*>(mmap(nullptr, kPage, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
        (void)!ftruncate(fd, 0);
        (void)m[0];
    }
#endif
    say("FAIL: fatal fault survived\n");
    _exit(4);
}

#ifdef __linux__
// Hang diagnostic: a child still alive after 60 s prints where each of its
// threads is (kernel wait channel, syscall, user pc) and exits 6, instead of
// the whole test timing out silently.
void dumpThreadsAndExit(int) {
    char line[512];
    DIR* d = opendir("/proc/self/task");
    while (d) {
        dirent* e = readdir(d);
        if (!e) break;
        if (e->d_name[0] == '.') continue;
        const char* files[] = {"wchan", "syscall", "stat"};
        for (const char* f : files) {
            snprintf(line, sizeof line, "/proc/self/task/%s/%s", e->d_name, f);
            int fd = open(line, O_RDONLY);
            if (fd < 0) continue;
            ssize_t n = read(fd, line, sizeof line - 2);
            close(fd);
            if (n <= 0) continue;
            line[n] = 0;
            char out[640];
            int m = snprintf(out, sizeof out, "[hang] tid %s %s: %s%s", e->d_name, f, line,
                             line[n - 1] == '\n' ? "" : "\n");
            (void)!write(2, out, static_cast<size_t>(m));
        }
    }
    _exit(6);
}
#endif

int runFatalChild(FatalShared* sh) {
#ifdef __linux__
    signal(SIGALRM, dumpThreadsAndExit);
    alarm(60);
#endif
    struct rlimit no_core{0, 0};
    setrlimit(RLIMIT_CORE, &no_core);  // the expected death needs no core file
#ifdef __linux__
    // Traced by the parent from here on, with every thread started after
    // this (the readers).
    if (ptrace(PTRACE_TRACEME, 0, nullptr, nullptr) != 0) { sh->ready.store(-2); return 77; }
    raise(SIGSTOP);
#endif
    if (!setupCompressed()) { sh->ready.store(-1); return 1; }
    // The same signal as B's smash faults: a disposition reset for A's fault
    // is a reset for B's too.
    const int a_sig = smashFaultSignal();
    sh->a_sig.store(a_sig);
    auto* prot_none = static_cast<volatile char*>(
        mmap(nullptr, kPage, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0));
#ifdef __APPLE__
    uint64_t tid = 0;
    pthread_threadid_np(nullptr, &tid);
    sh->a_tid.store(tid);
#else
    sh->a_tid.store(static_cast<uint64_t>(syscall(SYS_gettid)));
    sh->a_addr.store(reinterpret_cast<uint64_t>(prot_none));
#endif
    std::vector<std::thread> readers;
    for (int r = 0; r < kFatalReaders; ++r)
        readers.emplace_back(readAll, &sh->rd, r * kChunks / kFatalReaders);
    // Fault while the readers are mid-stream (a smash fault on every page).
    const unsigned long long total = kFatalReaders * kChunks * (kChunk / kPage);
    while (sh->rd.pages.load() < total / 8) std::this_thread::yield();
#ifdef __linux__
    // No core dump: RLIMIT_CORE does not stop a piped core_pattern (apport,
    // systemd-coredump), which on CI runners took minutes per 17 GB-VSZ
    // child. Set last: it changes /proc/self ownership.
    prctl(PR_SET_DUMPABLE, 0);
#endif
    sh->ready.store(1);
    fatalFault(a_sig, prot_none);
}

#ifdef __APPLE__
// Own the children's EXC_CRASH (inherited task exception port): their
// expected deaths never reach ReportCrash (no crash dialog, no .ips), and the
// message names the thread the kernel considers crashed.
mach_port_t g_exc_port = MACH_PORT_NULL;
void* excLoop(void*) {
#pragma pack(push, 4)
    struct Req {
        mach_msg_header_t h;
        mach_msg_body_t body;
        mach_msg_port_descriptor_t thread;
        mach_msg_port_descriptor_t task;
        NDR_record_t ndr;
        exception_type_t exc;
        mach_msg_type_number_t code_cnt;
        integer_t code[2];
        char trailer[256];
    };
#pragma pack(pop)
    for (;;) {
        Req req;
        if (mach_msg(&req.h, MACH_RCV_MSG, 0, sizeof req, g_exc_port, 0, 0) != KERN_SUCCESS) continue;
        if (req.h.msgh_bits & MACH_MSGH_BITS_COMPLEX) {
            thread_identifier_info_data_t ti{};
            mach_msg_type_number_t n = THREAD_IDENTIFIER_INFO_COUNT;
            int pid = 0;
            if (thread_info(req.thread.name, THREAD_IDENTIFIER_INFO, reinterpret_cast<thread_info_t>(&ti), &n) ==
                    KERN_SUCCESS &&
                pid_for_task(req.task.name, &pid) == KERN_SUCCESS && g_shs) {
                for (int k = 0; k < kChildren; ++k)
                    if (g_shs[k].pid.load() == pid) g_shs[k].crash_tid.store(ti.thread_id);
            }
        }
        struct { mach_msg_header_t h; NDR_record_t ndr; kern_return_t rc; } rep{};
        rep.h.msgh_bits = MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(req.h.msgh_bits), 0);
        rep.h.msgh_size = sizeof rep;
        rep.h.msgh_remote_port = req.h.msgh_remote_port;
        rep.h.msgh_id = req.h.msgh_id + 100;
        rep.ndr = NDR_record;
        rep.rc = KERN_SUCCESS;
        mach_msg(&rep.h, MACH_SEND_MSG, sizeof rep, 0, 0, 0, 0);
    }
}
void ownCrashReports() {
    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &g_exc_port);
    mach_port_insert_right(mach_task_self(), g_exc_port, g_exc_port, MACH_MSG_TYPE_MAKE_SEND);
    pthread_t t;
    pthread_create(&t, nullptr, excLoop, nullptr);
    pthread_detach(t);
    task_set_exception_ports(mach_task_self(), EXC_MASK_CRASH, g_exc_port, EXCEPTION_DEFAULT,
                             THREAD_STATE_NONE);
}
#else
void ownCrashReports() {}
#endif

// waitpid, bounded: a child not reaped 80 s after the first wait is described (Linux: each
// thread's state, wait channel and syscall from /proc) and killed, so a hang
// shows up as a diagnosable failure rather than a ctest timeout.
#ifndef __linux__
void waitChild(pid_t pid, int* st) {
    static const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(80);
    while (std::chrono::steady_clock::now() < deadline) {
        if (waitpid(pid, st, WNOHANG) == pid) return;
        usleep(10000);
    }
    std::printf("child pid %d not reaped in time\n", pid);
#ifdef __linux__
    char path[128], buf[512];
    snprintf(path, sizeof path, "/proc/%d/task", pid);
    if (DIR* d = opendir(path)) {
        while (dirent* e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            const char* files[] = {"stat", "wchan", "syscall"};
            for (const char* f : files) {
                snprintf(path, sizeof path, "/proc/%d/task/%s/%s", pid, e->d_name, f);
                int fd = open(path, O_RDONLY);
                if (fd < 0) continue;
                ssize_t n = read(fd, buf, sizeof buf - 1);
                close(fd);
                if (n <= 0) continue;
                buf[n] = 0;
                if (buf[n - 1] == '\n') buf[n - 1] = 0;
                std::printf("  tid %s %s: %s\n", e->d_name, f, buf);
            }
        }
        closedir(d);
    }
#endif
    std::fflush(stdout);
    kill(pid, SIGKILL);
    waitpid(pid, st, 0);
}
#endif


#ifdef __linux__
// What the tracer saw of one child's SIGSEGV/SIGBUS deliveries.
struct Traced {
    int a_faults = 0;   // A's fault, on A's thread: once for smash's handler, once as the default action
    int sent = 0;       // si_code <= 0: a thread sent it (raise, pthread_kill)
    int a_other = 0;    // on A's thread, at another address
    bool done = false;
    int status = 0;
    std::vector<pid_t> held;   // other threads' faults, kept back between A's two deliveries
};

int tgidOf(pid_t tid) {
    char path[64], buf[1024];
    snprintf(path, sizeof path, "/proc/%d/status", tid);
    const int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    const ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    const char* p = strstr(buf, "Tgid:");
    return p ? atoi(p + 5) : -1;
}

// Runs the children to their end, forwarding every signal, and records the
// fault signals each is about to receive. A child still alive after 80 s is
// killed (its own alarm describes it first, after 60).
//
// Between A's fault reaching smash's handler and the signal that ends the
// process, another thread's fault is kept back, not forwarded: with the
// kernel's default action pending on A and A waiting for this loop, a
// reader's fault forwarded first would end the process in A's place. That
// does not cover a reader whose fault was forwarded just before and has not
// run yet (see the top of the file). With the old code the signal that
// arrives next on A is the one it raised, and that is what fails the test.
void traceChildren(const pid_t* pids, FatalShared* shs, Traced* tr) {
    std::atomic<bool> finished{false};
    std::thread watchdog([&] {
        for (int i = 0; i < 800 && !finished.load(); ++i) usleep(100000);
        if (!finished.load()) {
            std::puts("children not reaped in 80 s: killed");
            for (int k = 0; k < kChildren; ++k) kill(pids[k], SIGKILL);
        }
    });
    std::map<pid_t, int> child_of;   // tid -> child index
    for (int k = 0; k < kChildren; ++k) child_of[pids[k]] = k;
    int alive = kChildren;
    while (alive > 0) {
        int st = 0;
        const pid_t t = waitpid(-1, &st, __WALL);
        if (t < 0) break;
        if (WIFEXITED(st) || WIFSIGNALED(st)) {
            for (int k = 0; k < kChildren; ++k)
                if (pids[k] == t && !tr[k].done) { tr[k].done = true; tr[k].status = st; --alive; }
            continue;
        }
        if (!WIFSTOPPED(st)) continue;
        const int sig = WSTOPSIG(st);
        if (st >> 16) {   // a clone event
            ptrace(PTRACE_CONT, t, nullptr, nullptr);
            continue;
        }
        if (sig == SIGSTOP) {   // the child's own, and each new thread's first stop
            ptrace(PTRACE_SETOPTIONS, t, nullptr, PTRACE_O_TRACECLONE);
            ptrace(PTRACE_CONT, t, nullptr, nullptr);
            continue;
        }
        if (sig == SIGSEGV || sig == SIGBUS) {
            auto it = child_of.find(t);
            if (it == child_of.end()) {
                const int tg = tgidOf(t);
                int k = -1;
                for (int c = 0; c < kChildren; ++c) if (pids[c] == tg) k = c;
                it = child_of.emplace(t, k).first;
            }
            siginfo_t si{};
            if (it->second >= 0 && ptrace(PTRACE_GETSIGINFO, t, nullptr, &si) == 0) {
                Traced& d = tr[it->second];
                FatalShared& sh = shs[it->second];
                const bool on_a = sh.a_tid.load() == static_cast<uint64_t>(t);
                const bool pending = d.a_faults == 1 && d.sent == 0;   // A's end is on its way
                if (!on_a && si.si_code > 0 && pending) {
                    d.held.push_back(t);
                    continue;
                }
                if (si.si_code <= 0) ++d.sent;
                else if (on_a && reinterpret_cast<uint64_t>(si.si_addr) == sh.a_addr.load()) ++d.a_faults;
                else if (on_a && sh.ready.load() == 1) ++d.a_other;
                if (on_a && d.a_faults == 1 && d.sent == 0 && !pending) {
                    // A's fault, about to reach smash's handler. Readers whose
                    // faults were forwarded a moment ago get time to take
                    // them while the handler is still smash's; from here on
                    // a reader's fault is kept back.
                    usleep(5000);
                }
                if (pending && on_a) {   // A's second signal: let it go first, then the others
                    ptrace(PTRACE_CONT, t, nullptr, static_cast<long>(sig));
                    for (pid_t h : d.held) ptrace(PTRACE_CONT, h, nullptr, static_cast<long>(sig));
                    d.held.clear();
                    continue;
                }
            }
        }
        ptrace(PTRACE_CONT, t, nullptr, static_cast<long>(sig));
    }
    finished.store(true);
    watchdog.join();
}
#endif

int runFatal(const char* self) {
    ownCrashReports();
    // Shared with the children (a file each maps by path): reader progress,
    // A's signal.
    char name[] = "/tmp/smash_decline_sh_XXXXXX";
    int fd = mkstemp(name);
    const size_t sz = sizeof(FatalShared) * kChildren;
    (void)!ftruncate(fd, static_cast<off_t>(sz));
    auto* shs = static_cast<FatalShared*>(mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    close(fd);
    for (int k = 0; k < kChildren; ++k) new (&shs[k]) FatalShared();
    g_shs = shs;
    pid_t pids[kChildren];
    for (int k = 0; k < kChildren; ++k) {
        char idx[16];
        snprintf(idx, sizeof idx, "%d", k);
        char* argv[] = {const_cast<char*>(self), const_cast<char*>("fatal-child"), idx, name, nullptr};
        if (int e = posix_spawn(&pids[k], self, nullptr, nullptr, argv, environ); e != 0) {
            std::printf("FAIL: posix_spawn (child %d): %d %s\n", k, e, std::strerror(e));
            return 1;
        }
        shs[k].pid.store(pids[k]);
    }
    int failures = 0, skipped = 0, unknown = 0;
    [[maybe_unused]] int clean = 0;
#ifdef __linux__
    Traced traced[kChildren];
    traceChildren(pids, shs, traced);
#endif
    for (int k = 0; k < kChildren; ++k) {
        int st = 0;
#ifdef __linux__
        st = traced[k].status;
#else
        waitChild(pids[k], &st);
#endif
        FatalShared& sh = shs[k];
        if (sh.ready.load() == -2) { ++skipped; continue; }   // may not be traced
        if (sh.ready.load() < 0) {
            std::printf("child %d: nothing compressed\n", k);
            ++failures;
            continue;
        }
        const int a_sig = sh.a_sig.load();
#ifdef __APPLE__
        // The EXC_CRASH message is sent before the process is reaped. If the
        // dying thread could not be identified (thread_info on it can fail
        // once the task is torn down), the attribution is unknown, not wrong.
        for (int t = 0; t < 200 && !sh.crash_tid.load(); ++t) usleep(10000);
        const uint64_t crash_tid = sh.crash_tid.load();
        const char* who = !crash_tid ? "unknown" : crash_tid == sh.a_tid.load() ? "A" : "OTHER";
#else
        // The fault itself, twice on A's thread, and nothing a thread sent.
        const Traced& d = traced[k];
        const bool clean_end = d.a_faults == 2 && d.sent == 0 && d.a_other == 0;
        const bool overtaken = d.a_faults == 1 && d.sent == 0 && d.a_other == 0;
        const char* who = clean_end ? "A" : overtaken ? "unknown" : "OTHER";
        clean += clean_end;
        std::printf("child %d: A's fault delivered %d times, sent signals %d, other faults on A %d\n", k,
                    d.a_faults, d.sent, d.a_other);
#endif
        if (!strcmp(who, "unknown")) ++unknown;
        const bool ok = WIFSIGNALED(st) && WTERMSIG(st) == a_sig && sh.ready.load() == 1 &&
                        sh.rd.bad.load() == 0 && strcmp(who, "OTHER") != 0;
        std::printf("child %d: ready=%d %s %d (expected signal %d) crashed_thread=%s reader_pages=%llu bad=%llu %s\n", k, sh.ready.load(),
                    WIFSIGNALED(st) ? "signal" : "exit", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st),
                    a_sig, who, sh.rd.pages.load(), sh.rd.bad.load(), ok ? "ok" : "WRONG");
        if (!ok) ++failures;
    }
    unlink(name);
    if (skipped == kChildren) { std::puts("SKIP: this host does not let a parent trace its children"); return 77; }
    if (skipped) { std::printf("FAIL: %d children could not be traced and others could\n", skipped); return 1; }
#ifdef __APPLE__
    if (unknown == kChildren - skipped) { std::puts("FAIL: no crash could be attributed to a thread"); return 1; }
#else
    std::printf("clean=%d overtaken=%d wrong=%d\n", clean, unknown, failures);
    if (!failures && clean == 0) { std::puts("FAIL: in no child did A's fault end the process"); return 1; }
#endif
    if (failures) { std::printf("FAIL: %d/%d children\n", failures, kChildren); return 1; }
    std::puts("PASS");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const char* mode = argc > 1 ? argv[1] : "chain";
    if (!strcmp(mode, "chain")) return runChain();
    if (!strcmp(mode, "fatal")) return runFatal(argv[0]);
    if (!strcmp(mode, "fatal-child") && argc > 3) {
        const int k = atoi(argv[2]);
        const int fd = open(argv[3], O_RDWR);
        auto* shs = static_cast<FatalShared*>(mmap(nullptr, sizeof(FatalShared) * kChildren,
                                                   PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
        if (shs == MAP_FAILED) return 5;
        return runFatalChild(&shs[k]);
    }
    std::fprintf(stderr, "usage: %s chain|fatal\n", argv[0]);
    return 2;
}
