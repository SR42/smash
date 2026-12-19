// small_stack_fault_test: a fault taken on a coroutine stack must not run
// smash's handler on that stack.
//
// Without an alternate signal stack the kernel pushes the signal frame (with
// the xsave area, ~1-3.5 KiB on x86-64) on the faulting thread's current
// stack, and smash's fault handler (lookup, page lock, decompression, restore)
// runs below it. Coroutines, fibers and Go goroutines run on small stacks with
// no guard page below them, so a fault on a compressed page overwrote
// whatever lay under the stack: silent memory corruption. go-ycsb (Go +
// SQLite) under SMASH_TRACK_EXTERNAL=0 died of Go heap corruption ("traceback
// did not unwind completely", "found pointer to free object") in 9 of 10
// runs, 0 of 4 with SMASH_ALTSTACK=1.
//
// The test measures how deep a makecontext coroutine's stack is used. The
// stack is filled with a pattern; the deepest overwritten byte is the
// high-water mark. The coroutine runs the same loop twice: once reading a
// plain buffer (calibration: no faults), once reading compressed smash-heap
// objects (every read faults). If smash's handler ran on the coroutine stack,
// the second high-water mark is deeper by at least the signal frame. (A fixed
// small stack with a canary under it is less direct: how far the handler
// reaches depends on the platform.)
//
// Run with LD_PRELOAD / DYLD_INSERT_LIBRARIES=libsmash_testhooks,
// SMASH_TRACK_EXTERNAL=0, SMASH_COLD_TIMEOUT_SEC=1, SMASH_DEFER_PHASES_MS=0.
// Negative test: SMASH_ALTSTACK=0.
#if defined(__APPLE__) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700  // ucontext (deprecated, still functional)
#define _DARWIN_C_SOURCE   // keep MAP_ANON, RTLD_DEFAULT
#endif
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <sys/mman.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

namespace {

constexpr size_t kObj = 1024;
constexpr size_t kObjs = 2048;          // 2 MiB of small objects
constexpr size_t kCoStack = 256 * 1024; // the coroutine's stack (fits any handler)
constexpr size_t kCoStackTop = 1024;
constexpr unsigned char kFill = 0xA5;
// Slack between the two high-water marks that still counts as "same stack
// use": the two passes run the same code, so they normally match exactly.
constexpr size_t kSlack = 256;

using page_state_fn = int (*)(const void*);
page_state_fn g_page_state = nullptr;
unsigned char* g_objs[kObjs];
unsigned char g_plain[kObj];
unsigned char* g_stack = nullptr;

unsigned char pat(size_t i) { return static_cast<unsigned char>((i * 37 + 11) | 1); }
bool compressed(const void* p) { return g_page_state(p) == 2; }
double nowSec() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

ucontext_t g_main_uc, g_co_uc;
volatile bool g_calibrate = true;
volatile int g_co_bad = 0;
volatile size_t g_co_reads = 0;

// Read one byte of every object whose page is compressed: from the object
// itself (faults) or, calibrating, from a plain buffer (same code, no fault).
void coroutineBody() {
    int bad = 0;
    size_t n = 0;
    for (size_t i = 0; i < kObjs; ++i) {
        if (!compressed(g_objs[i])) continue;
        ++n;
        const unsigned char* src = g_calibrate ? g_plain : g_objs[i];
        const unsigned char want = g_calibrate ? kFill : pat(i);
        if (src[kObj / 2] != want) ++bad;
    }
    g_co_reads = n;
    g_co_bad = bad;
}

// Run the coroutine on a freshly filled stack; return its stack high-water mark.
// The fill comes after makecontext (macOS makecontext zeroes the whole stack)
// and spares its top kCoStackTop bytes (the initial frame it sets up).
size_t runCoroutine(bool calibrate) {
    g_calibrate = calibrate;
    getcontext(&g_co_uc);
    g_co_uc.uc_stack.ss_sp = g_stack;
    g_co_uc.uc_stack.ss_size = kCoStack;
    g_co_uc.uc_link = &g_main_uc;
    makecontext(&g_co_uc, coroutineBody, 0);
    std::memset(g_stack, kFill, kCoStack - kCoStackTop);
    swapcontext(&g_main_uc, &g_co_uc);
    size_t lowest = kCoStack;
    for (size_t j = 0; j < kCoStack; ++j)
        if (g_stack[j] != kFill) { lowest = j; break; }
    return kCoStack - lowest;
}

}  // namespace

int main() {
    g_page_state = reinterpret_cast<page_state_fn>(dlsym(RTLD_DEFAULT, "smash_test_page_state"));
    if (!g_page_state) {
        fprintf(stderr, "FAIL: smash_test_page_state missing (preload libsmash_testhooks)\n");
        return 1;
    }
    std::memset(g_plain, kFill, sizeof(g_plain));
    for (size_t i = 0; i < kObjs; ++i) {
        g_objs[i] = static_cast<unsigned char*>(malloc(kObj));
        std::memset(g_objs[i], pat(i), kObj);
    }
    void* m = mmap(nullptr, kCoStack, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (m == MAP_FAILED) { perror("mmap"); return 1; }
    g_stack = static_cast<unsigned char*>(m);

    // Wait until most objects sit on compressed pages.
    const double t0 = nowSec();
    size_t c = 0;
    for (;;) {
        c = 0;
        for (size_t i = 0; i < kObjs; ++i) c += compressed(g_objs[i]);
        if (c >= kObjs / 2) break;
        if (nowSec() - t0 > 60) {
            fprintf(stderr, "FAIL: only %zu of %zu objects compressed in 60 s\n", c, kObjs);
            return 1;
        }
        usleep(100 * 1000);
    }

    const size_t calib = runCoroutine(true);
    const size_t calib_reads = g_co_reads;
    const size_t faulting = runCoroutine(false);
    const size_t reads = g_co_reads;
    if (calib_reads == 0 || reads == 0) {
        fprintf(stderr, "FAIL: no compressed object left to read (%zu, %zu)\n", calib_reads, reads);
        return 1;
    }
    if (g_co_bad != 0) {
        fprintf(stderr, "FAIL: %d objects read back wrong\n", g_co_bad);
        return 1;
    }
    if (faulting > calib + kSlack) {
        fprintf(stderr,
                "FAIL: coroutine stack use %zu bytes with %zu faults vs %zu without: smash's "
                "fault handler ran on the coroutine's stack\n",
                faulting, reads, calib);
        return 1;
    }
    fprintf(stderr, "small_stack_fault_test: PASSED (stack use %zu bytes with %zu faults, %zu without)\n",
            faulting, reads, calib);
    return 0;
}
