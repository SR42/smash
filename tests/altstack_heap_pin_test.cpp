// An alternate signal stack the app mallocs (Ruby: one 16 KiB stack per
// thread) lives in smash's heap. Untouched until a signal arrives, it went
// cold and was compressed; the kernel then could not write the next signal
// frame onto it -- smash's own fault signal for any other compressed page --
// and killed the process (SIGSEGV, si_code SI_KERNEL, si_addr 0). Every
// Puma / Rails 7.2 process died this way about one cold timeout after boot.
// The sigaltstack interposers now pin a registered heap stack.
//
// Run under LD_PRELOAD / DYLD_INSERT_LIBRARIES of libsmash_testhooks (for
// smash_test_page_state; plain libsmash works on Linux) with SMASH_COLD_TIMEOUT_SEC=1
// SMASH_DEFER_PHASES_MS=0. Cases, each on its own thread and on the main
// thread:
//   1. register a malloc'd stack, let a data buffer go cold and be reclaimed,
//      then touch the buffer (smash's fault signal runs on the stack) and
//      raise an SA_ONSTACK signal (the app's handler runs on it);
//   2. replace the stack by a second malloc'd one and repeat (the old one is
//      unpinned, the new one pinned);
//   3. the thread exits (its pins are dropped).
// SMASH_ALTSTACK_PIN=0 is the negative control: the process is killed.
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <dlfcn.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
const size_t kPage = static_cast<size_t>(sysconf(_SC_PAGESIZE));
// Linux: Ruby's size (a small size class in smash's arena). macOS: MINSIGSTKSZ
// is 32 KiB, and a block that size is not in smash's VmRegion there
// (smash_test_page_state -1); 1 MiB is, in both malloc modes.
#if defined(__APPLE__)
const size_t kAltSize = 1u << 20;
#else
const size_t kAltSize = 16384;
#endif
constexpr size_t kDataSize = 4u << 20;
std::atomic<int> g_failures{0};
#define CHECK(c, ...) do { if (!(c)) { std::fprintf(stderr, "FAIL: " __VA_ARGS__); std::fputc('\n', stderr); g_failures.fetch_add(1); } } while (0)

// smash's page state (libsmash_testhooks): 2 = COMPRESSED (inaccessible).
// macOS reports pages released with MADV_FREE_REUSABLE as resident, so
// mincore alone cannot tell there; it is the fallback without the hook.
int (*g_page_state)(const void*) = nullptr;
bool resident(const void* p) {
    auto a = reinterpret_cast<uintptr_t>(p) & ~(uintptr_t{kPage} - 1);
#if defined(__APPLE__)
    char v = 0;
#else
    unsigned char v = 0;
#endif
    if (mincore(reinterpret_cast<void*>(a), kPage, &v) != 0) return true;
    return (v & 1) != 0;
}
bool compressed(const void* p) {
    if (g_page_state) return g_page_state(p) == 2;
    return !resident(p);
}

thread_local char* t_alt_lo = nullptr;
thread_local char* t_alt_hi = nullptr;
std::atomic<int> g_on_alt{0}, g_off_alt{0};
void onUsr1(int) {
    char here;
    if (&here >= t_alt_lo && &here < t_alt_hi) g_on_alt.fetch_add(1);
    else g_off_alt.fetch_add(1);
}

char* registerHeapStack() {
    char* alt = static_cast<char*>(std::malloc(kAltSize));
    if (!alt) return nullptr;
    std::memset(alt, 0x5a, kAltSize);  // resident, compressible
    stack_t ss{};
    ss.ss_sp = alt;
    ss.ss_size = kAltSize;
    if (sigaltstack(&ss, nullptr) != 0) { std::free(alt); return nullptr; }
    t_alt_lo = alt;
    t_alt_hi = alt + kAltSize;
    return alt;
}

// Let `data` go cold and be reclaimed (its pages leave RSS), check the
// registered stack stayed resident, then fault the data back in and take an
// app signal on the stack.
void coldRound(const char* who, char* data) {
    for (size_t i = 0; i < kDataSize; ++i) data[i] = static_cast<char>(i * 7 + (i >> 12));
    const char* probe = data + kDataSize / 2;
    int t = 0;
    for (; t < 300 && !compressed(probe); ++t) usleep(100 * 1000);
    CHECK(compressed(probe), "%s: data never reclaimed in 30 s (test did not exercise compression)", who);
    // One more tick or two: the stack is just as cold as the data by now.
    usleep(1500 * 1000);
    // The top 64 KiB, where the kernel pushes frames (smash pins up to 16
    // pages from the top; a larger stack's low part may be compressed).
    int alt_missing = 0;
    char* top = kAltSize <= 64 * 1024 ? t_alt_lo : t_alt_hi - 64 * 1024;
    for (char* p = top; p < t_alt_hi; p += kPage) {
        alt_missing += compressed(p) ? 1 : 0;
        if (std::getenv("ALTSTACK_TEST_VERBOSE"))
            std::fprintf(stderr, "%s: alt page %p state %d\n", who, static_cast<void*>(p),
                         g_page_state ? g_page_state(p) : -1);
    }
    CHECK(alt_missing == 0, "%s: %d page(s) of the registered alternate stack reclaimed", who, alt_missing);
    unsigned long sum = 0;
    for (size_t i = 0; i < kDataSize; i += kPage) sum += static_cast<unsigned char>(data[i]);
    unsigned long want = 0;
    for (size_t i = 0; i < kDataSize; i += kPage) want += static_cast<unsigned char>(static_cast<char>(i * 7 + (i >> 12)));
    CHECK(sum == want, "%s: data mismatch after restore", who);
    const int before = g_on_alt.load();
    raise(SIGUSR1);
    CHECK(g_on_alt.load() == before + 1, "%s: SA_ONSTACK handler did not run on the alternate stack", who);
}

void runCases(const char* who) {
    char* data = static_cast<char*>(std::malloc(kDataSize));
    if (!data) { CHECK(false, "%s: malloc", who); return; }
    char* a1 = registerHeapStack();
    CHECK(a1 != nullptr, "%s: sigaltstack #1", who);
    if (a1) coldRound(who, data);
    char* a2 = registerHeapStack();  // replaces a1
    CHECK(a2 != nullptr, "%s: sigaltstack #2", who);
    if (a2) coldRound(who, data);
    // Disable before freeing (the stack must not be registered once freed).
    stack_t off{};
    off.ss_flags = SS_DISABLE;
    off.ss_size = kAltSize;  // macOS rejects SS_DISABLE with a size below MINSIGSTKSZ
    CHECK(sigaltstack(&off, nullptr) == 0, "%s: SS_DISABLE", who);
    std::free(a1);
    std::free(a2);
    std::free(data);
}

void* threadBody(void*) {
    runCases("thread");
    // Exit with a stack still registered (Ruby's pattern): the pins go with
    // the thread.
    char* a3 = registerHeapStack();
    CHECK(a3 != nullptr, "thread: sigaltstack #3");
    return a3;
}
}  // namespace

int main() {
    g_page_state = reinterpret_cast<int (*)(const void*)>(dlsym(RTLD_DEFAULT, "smash_test_page_state"));
    struct sigaction sa{};
    sa.sa_handler = onUsr1;
    sa.sa_flags = SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, nullptr);
    pthread_t t;
    if (pthread_create(&t, nullptr, threadBody, nullptr) != 0) { std::fprintf(stderr, "FAIL: pthread_create\n"); return 1; }
    void* a3 = nullptr;
    pthread_join(t, &a3);
    std::free(a3);  // the thread is gone: its stack is no longer registered
    runCases("main");
    CHECK(g_off_alt.load() == 0, "%d SA_ONSTACK signal(s) ran off the alternate stack", g_off_alt.load());
    if (g_failures.load()) { std::fprintf(stderr, "altstack_heap_pin_test: %d failure(s)\n", g_failures.load()); return 1; }
    std::printf("altstack_heap_pin_test: PASS\n");
    return 0;
}
