// A thread whose first allocation is the realloc glibc's pthread_getattr_np
// makes (for the affinity mask) while it holds the thread's descriptor lock.
// That is exactly what a Ruby thread does first (native_thread_init_stack ->
// get_stack -> pthread_getattr_np). smash used to resolve the thread's stack
// base lazily, on its first malloc, by calling pthread_getattr_np(self):
// nested inside glibc's, it waited on the lock its own caller held, and the
// thread hung forever (every Puma / Rails 7.2 thread, under LD_PRELOAD).
// Run under LD_PRELOAD=libsmash.so. A watchdog fails the test instead of
// letting it hang.
#include <pthread.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
constexpr int kThreads = 16;
constexpr int kTimeoutSec = 20;
std::atomic<int> g_done{0};

void* body(void*) {
    // First thing on the thread: no allocation before this call.
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) != 0) return reinterpret_cast<void*>(1);
    void* addr = nullptr;
    size_t size = 0;
    const int rc = pthread_attr_getstack(&attr, &addr, &size);
    pthread_attr_destroy(&attr);
    if (rc != 0 || !addr || !size) return reinterpret_cast<void*>(1);
    // The stack really contains this frame.
    const auto here = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
    const auto lo = reinterpret_cast<uintptr_t>(addr);
    if (here < lo || here >= lo + size) return reinterpret_cast<void*>(1);
    void* p = malloc(100);
    if (!p) return reinterpret_cast<void*>(1);
    std::memset(p, 0x5a, 100);
    free(p);
    g_done.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
}

void* watchdog(void*) {
    sleep(kTimeoutSec);
    char buf[160];
    const int n = std::snprintf(buf, sizeof(buf),
        "FAIL: only %d of %d threads got past pthread_getattr_np in %d s (deadlock)\n",
        g_done.load(), kThreads, kTimeoutSec);
    if (n > 0) (void)!write(2, buf, static_cast<size_t>(n));
    _exit(1);
}
}  // namespace

int main() {
    pthread_t wd;
    if (pthread_create(&wd, nullptr, watchdog, nullptr) != 0) return 2;
    pthread_detach(wd);
    for (int round = 0; round < 4; ++round) {
        pthread_t t[kThreads / 4];
        for (auto& th : t)
            if (pthread_create(&th, nullptr, body, nullptr) != 0) { std::fprintf(stderr, "FAIL: pthread_create\n"); return 1; }
        for (auto& th : t) {
            void* r = nullptr;
            pthread_join(th, &r);
            if (r) { std::fprintf(stderr, "FAIL: a thread's own stack query failed\n"); return 1; }
        }
    }
    if (g_done.load() != kThreads) { std::fprintf(stderr, "FAIL: %d/%d\n", g_done.load(), kThreads); return 1; }
    std::printf("thread_getattr_first_alloc_test: PASS (%d threads)\n", kThreads);
    return 0;
}
