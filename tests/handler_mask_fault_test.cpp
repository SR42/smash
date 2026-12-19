// handler_mask_fault_test: signal handlers and compressed pages.
//
// A synchronous fault on a thread that has SIGSEGV / SIGBUS blocked is not
// delivered: the kernel resets the action to SIG_DFL and kills the process.
// smash already keeps the fault signals out of sigprocmask / pthread_sigmask,
// but a handler's sa_mask is added to the thread's mask while it runs, and
// Go installs every handler with a full sa_mask (cgo: _cgo_sigaction ->
// sigaction). Its SIGURG preemption handler reads the M struct, which lives in
// the (externally tracked) Go heap, so go-ycsb died of SIGBUS (uffd) or
// SIGSEGV (classic reclaim) once that page was compressed.
//
// Subtests (argv[1]: all | samask | nested; default all):
//   samask   a SIGUSR1 handler installed with sigaction and a full sa_mask
//            reads a compressed mmap'd page (SIGBUS/SIGSEGV must still reach
//            smash); also SA_NODEFER with a mask of exactly {SIGSEGV, SIGBUS},
//            a handler installed with signal(), and the mask read back by
//            sigaction(sig, NULL, &old) keeps every other signal.
//   nested   an asynchronous signal that arrives while smash's fault handler
//            is restoring a page must not run inside it: the handler (full
//            sa_mask) then touches another compressed page. libsmash_testhooks'
//            restore-gap callback raises SIGUSR2 on the faulting thread from
//            inside the restore; the SIGUSR2 handler records whether the
//            restore was still in progress. Needs SMASH_TEST_RESTORE_GAP_US.
//
// Run with LD_PRELOAD / DYLD_INSERT_LIBRARIES=libsmash_testhooks,
// SMASH_TRACK_EXTERNAL=1, SMASH_COLD_TIMEOUT_SEC=1, SMASH_DEFER_PHASES_MS=0.
// Negative tests: SMASH_SIGACTION_MASK=0 (samask dies), SMASH_FAULT_MASK=0
// (nested fails).
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

namespace {

size_t g_page = 4096;
constexpr size_t kPages = 256;  // 1 MiB per region
using page_state_fn = int (*)(const void*);
page_state_fn g_page_state = nullptr;

void fill(unsigned char* b, unsigned seed) {
    for (size_t i = 0; i < kPages; ++i)
        std::memset(b + i * g_page, static_cast<int>(((i + seed) & 0xff) | 1), g_page);
}
bool checkPage(const unsigned char* b, size_t i, unsigned seed) {
    const unsigned char want = static_cast<unsigned char>(((i + seed) & 0xff) | 1);
    const unsigned char* p = b + i * g_page;
    for (size_t j = 0; j < g_page; ++j)
        if (p[j] != want) return false;
    return true;
}
bool checkAll(const unsigned char* b, unsigned seed) {
    for (size_t i = 0; i < kPages; ++i)
        if (!checkPage(b, i, seed)) return false;
    return true;
}
bool compressed(const void* p) { return g_page_state && g_page_state(p) == 2; }
size_t compressedCount(const unsigned char* b) {
    size_t n = 0;
    for (size_t i = 0; i < kPages; ++i) n += compressed(b + i * g_page);
    return n;
}
double nowSec() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}
// Wait until every page of the region is compressed (30 s cap).
bool waitCompressed(const unsigned char* b, const char* tag) {
    const double t0 = nowSec();
    while (compressedCount(b) < kPages) {
        if (nowSec() - t0 > 30) {
            fprintf(stderr, "FAIL [%s]: only %zu of %zu pages compressed in 30 s\n", tag,
                    compressedCount(b), kPages);
            return false;
        }
        usleep(100 * 1000);
    }
    return true;
}
unsigned char* mapRegion(unsigned seed) {
    void* p = mmap(nullptr, kPages * g_page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap");
        exit(1);
    }
    auto* b = static_cast<unsigned char*>(p);
    fill(b, seed);
    return b;
}

// ── samask ───────────────────────────────────────────────────────────────
struct Target { const unsigned char* b; unsigned seed; std::atomic<int> ran{0}, ok{0}; };
Target g_t1, g_t2, g_t3;

void readerInfo(int, siginfo_t*, void*) {
    g_t1.ok = checkAll(g_t1.b, g_t1.seed);
    g_t1.ran = 1;
}
void readerNodefer(int, siginfo_t*, void*) {
    g_t2.ok = checkAll(g_t2.b, g_t2.seed);
    g_t2.ran = 1;
}
void readerPlain(int) {
    g_t3.ok = checkAll(g_t3.b, g_t3.seed);
    g_t3.ran = 1;
}

bool testSamask() {
    unsigned char* r1 = mapRegion(11);
    unsigned char* r2 = mapRegion(22);
    unsigned char* r3 = mapRegion(33);
    if (!waitCompressed(r1, "samask") || !waitCompressed(r2, "nodefer") ||
        !waitCompressed(r3, "signal"))
        return false;

    // 1. Full sa_mask, SA_SIGINFO (Go's setsig).
    g_t1.b = r1;
    g_t1.seed = 11;
    struct sigaction sa{};
    sa.sa_sigaction = readerInfo;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    sigfillset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, nullptr) != 0) { perror("sigaction"); return false; }
    struct sigaction cur{};
    sigaction(SIGUSR1, nullptr, &cur);
    if (sigismember(&cur.sa_mask, SIGINT) != 1 || sigismember(&cur.sa_mask, SIGTERM) != 1 ||
        sigismember(&cur.sa_mask, SIGUSR2) != 1) {
        fprintf(stderr, "FAIL [samask]: sa_mask lost signals other than SIGSEGV/SIGBUS\n");
        return false;
    }
    pthread_kill(pthread_self(), SIGUSR1);
    if (!g_t1.ran || !g_t1.ok) {
        fprintf(stderr, "FAIL [samask]: handler ran=%d data ok=%d\n", g_t1.ran.load(), g_t1.ok.load());
        return false;
    }
    fprintf(stderr, "handler_mask_fault_test: samask (full sa_mask) PASSED; sa_mask keeps SIGSEGV=%d SIGBUS=%d\n",
            sigismember(&cur.sa_mask, SIGSEGV), sigismember(&cur.sa_mask, SIGBUS));

    // 2. SA_NODEFER with exactly the fault signals in sa_mask.
    g_t2.b = r2;
    g_t2.seed = 22;
    struct sigaction sb{};
    sb.sa_sigaction = readerNodefer;
    sb.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sb.sa_mask);
    sigaddset(&sb.sa_mask, SIGSEGV);
    sigaddset(&sb.sa_mask, SIGBUS);
    if (sigaction(SIGUSR2, &sb, nullptr) != 0) { perror("sigaction"); return false; }
    pthread_kill(pthread_self(), SIGUSR2);
    if (!g_t2.ran || !g_t2.ok) {
        fprintf(stderr, "FAIL [nodefer]: handler ran=%d data ok=%d\n", g_t2.ran.load(), g_t2.ok.load());
        return false;
    }
    fprintf(stderr, "handler_mask_fault_test: samask (SA_NODEFER, mask {SEGV,BUS}) PASSED\n");

    // 3. signal(): glibc / libSystem install with a mask of at most the signal.
    g_t3.b = r3;
    g_t3.seed = 33;
    if (signal(SIGUSR1, readerPlain) == SIG_ERR) { perror("signal"); return false; }
    // No wrapper covers signal() (glibc calls its internal __sigaction, and
    // libSystem's signal() need not bind to the interposed sigaction): this
    // holds only because its mask never has the fault signals. Check that.
    struct sigaction cs{};
    sigaction(SIGUSR1, nullptr, &cs);
    if (sigismember(&cs.sa_mask, SIGSEGV) == 1 || sigismember(&cs.sa_mask, SIGBUS) == 1) {
        fprintf(stderr, "FAIL [signal]: signal() installed a mask with SIGSEGV/SIGBUS\n");
        return false;
    }
    pthread_kill(pthread_self(), SIGUSR1);
    if (!g_t3.ran || !g_t3.ok) {
        fprintf(stderr, "FAIL [signal]: handler ran=%d data ok=%d\n", g_t3.ran.load(), g_t3.ok.load());
        return false;
    }
    fprintf(stderr, "handler_mask_fault_test: samask (signal()) PASSED\n");
    signal(SIGUSR1, SIG_DFL);
    signal(SIGUSR2, SIG_DFL);
    munmap(r1, kPages * g_page);
    munmap(r2, kPages * g_page);
    munmap(r3, kPages * g_page);
    return true;
}

// ── nested ───────────────────────────────────────────────────────────────
unsigned char* g_victim = nullptr;   // the page whose restore raises SIGUSR2
unsigned char* g_other = nullptr;    // compressed region the handler reads
pthread_t g_main;
std::atomic<int> g_armed{0}, g_in_restore{0}, g_nested_ran{0}, g_nested_in_restore{-1},
    g_nested_ok{0}, g_callbacks{0};

extern "C" void gapCallback(void* page) {
    if (!g_armed.load() || page != g_victim || !pthread_equal(pthread_self(), g_main)) return;
    g_armed = 0;
    g_callbacks.fetch_add(1);
    g_in_restore = 1;
    pthread_kill(pthread_self(), SIGUSR2);  // delivered now if smash's handler lets it in
    g_in_restore = 0;
}
void nestedHandler(int, siginfo_t*, void*) {
    g_nested_in_restore = g_in_restore.load();
    g_nested_ok = checkAll(g_other, 44);
    g_nested_ran = 1;
}

bool testNested() {
    using setcb_fn = void (*)(void (*)(void*));
    auto setcb = reinterpret_cast<setcb_fn>(dlsym(RTLD_DEFAULT, "smash_test_set_gap_callback"));
    if (!setcb) {
        fprintf(stderr, "FAIL [nested]: smash_test_set_gap_callback missing (preload libsmash_testhooks)\n");
        return false;
    }
    if (!getenv("SMASH_TEST_RESTORE_GAP_US")) {
        fprintf(stderr, "FAIL [nested]: set SMASH_TEST_RESTORE_GAP_US\n");
        return false;
    }
    g_main = pthread_self();
    unsigned char* v = mapRegion(55);
    g_other = mapRegion(44);
    if (!waitCompressed(v, "nested victim") || !waitCompressed(g_other, "nested other")) return false;
    struct sigaction sa{};
    sa.sa_sigaction = nestedHandler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigfillset(&sa.sa_mask);
    if (sigaction(SIGUSR2, &sa, nullptr) != 0) { perror("sigaction"); return false; }
    g_victim = v + 7 * g_page;
    setcb(gapCallback);
    g_armed = 1;
    const bool victim_ok = checkPage(v, 7, 55);  // faults; smash restores the page
    setcb(nullptr);
    if (!g_callbacks.load()) {
        fprintf(stderr, "FAIL [nested]: the restore never reached the gap callback\n");
        return false;
    }
    if (!g_nested_ran.load()) {
        fprintf(stderr, "FAIL [nested]: SIGUSR2 handler never ran\n");
        return false;
    }
    if (g_nested_in_restore.load() != 0) {
        fprintf(stderr, "FAIL [nested]: the SIGUSR2 handler ran inside smash's fault handler (restore in progress)\n");
        return false;
    }
    if (!victim_ok || !g_nested_ok.load() || !checkAll(v, 55)) {
        fprintf(stderr, "FAIL [nested]: data wrong (victim %d, other %d)\n", victim_ok, g_nested_ok.load());
        return false;
    }
    signal(SIGUSR2, SIG_DFL);
    fprintf(stderr, "handler_mask_fault_test: nested PASSED\n");
    munmap(v, kPages * g_page);
    munmap(g_other, kPages * g_page);
    return true;
}

// Watchdog: without the fix a fault with SIGSEGV blocked kills the process
// on Linux but can spin forever on macOS (the kernel retries the faulting
// instruction), so a hang must fail too. (A forked child cannot be used: its
// pages are not compressed.)
std::atomic<const char*> g_phase{"start"};
void* watchdog(void*) {
    sleep(150);
    fprintf(stderr, "FAIL [%s]: still running after 150 s (hung in a fault?)\n", g_phase.load());
    _exit(1);
}

}  // namespace

int main(int argc, char** argv) {
    g_page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    g_page_state = reinterpret_cast<page_state_fn>(dlsym(RTLD_DEFAULT, "smash_test_page_state"));
    if (!g_page_state) {
        fprintf(stderr, "FAIL: smash_test_page_state missing (preload libsmash_testhooks)\n");
        return 1;
    }
    const char* which = argc > 1 ? argv[1] : "all";
    const bool all = !std::strcmp(which, "all");
    pthread_t wd;
    pthread_create(&wd, nullptr, watchdog, nullptr);
    pthread_detach(wd);
    g_phase = "samask";
    if ((all || !std::strcmp(which, "samask")) && !testSamask()) return 1;
    g_phase = "nested";
    if ((all || !std::strcmp(which, "nested")) && !testNested()) return 1;
    fprintf(stderr, "handler_mask_fault_test: PASSED\n");
    return 0;
}
