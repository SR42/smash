// A thread exit that frees cached thread stacks whose DTVs went cold.
//
// glibc keeps the stacks of exited threads in a cache (40 MiB by default)
// and frees the oldest when an exiting thread pushes the cache over its
// limit. That happens with every signal blocked (start_thread ->
// __nptl_deallocate_stack -> __nptl_free_stacks -> _dl_deallocate_tls),
// and _dl_deallocate_tls reads each freed stack's DTV, an object ld.so
// calloc'd when the thread was created. A cached stack's DTV is not touched
// while it waits, so smash reclaimed its page; the read faulted with the
// fault signal blocked, the kernel forced the default action, and the
// process died with SIGBUS (uffd reclaim) or SIGSEGV (PROT_NONE). Seen as
// clangd dying when it closes files (its per-file threads exit) and
// rust-analyzer / cargo dying at shutdown.
//
// The test fills the stack cache with a few exited threads (default 8 MiB
// stacks), waits until a neighbor allocation and then their DTV pages have
// been reclaimed, then runs a detached thread with a 64 MiB stack: its exit
// overflows the cache and frees the cached stacks. Without the fix the
// process is killed by a signal; with it the DTVs are system memory (ld.so's
// allocations bypass smash) and it exits 0.
//
// Built a second time with -DSMASH_TEST_EARLY_THREADS and linked to
// helpers/early_threads_lib.cpp (this branch's): the cached threads are
// started by that library's constructor. A library the program links is
// initialized before a preloaded one, so their DTVs are allocated before
// any constructor of libsmash's has run, and the first fix, which found
// ld.so's code in libsmash's constructor, left them in the arena: 4 of 4
// reclaimed and the process dead, as before.
//
// Usage: thread_exit_tls_test. Linux only. Run under LD_PRELOAD with
// SMASH_COLD_TIMEOUT_SEC=1 SMASH_DEFER_PHASES_MS=0.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(SMASH_TEST_EARLY_THREADS)
extern "C" {
extern void* g_early_dtv[4];   // helpers/early_threads_lib.cpp
extern int g_early_threads;
}
#endif

namespace {

const size_t kPage = static_cast<size_t>(sysconf(_SC_PAGESIZE));
constexpr int kCached = 4;  // 4 x (8 MiB + guard) stays under the 40 MiB cache limit

bool resident(const void* p) {
    auto a = reinterpret_cast<uintptr_t>(p) & ~(kPage - 1);
    unsigned char v = 0;
    if (mincore(reinterpret_cast<void*>(a), kPage, &v) != 0) return true;
    return (v & 1) != 0;
}

// The calling thread's DTV pointer (tcbhead_t::dtv).
void* currentDtv() {
#if defined(__x86_64__)
    void* d;
    __asm__ volatile("mov %%fs:8, %0" : "=r"(d));
    return d;
#elif defined(__aarch64__)
    void** tp = static_cast<void**>(__builtin_thread_pointer());
    return tp[0];
#else
    return nullptr;
#endif
}

void* g_dtv[kCached];
pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
int g_started = 0;
bool g_release = false;
void waitRelease() {
    pthread_mutex_lock(&g_mu);
    ++g_started;
    pthread_cond_broadcast(&g_cv);
    while (!g_release) pthread_cond_wait(&g_cv, &g_mu);
    pthread_mutex_unlock(&g_mu);
}
void* cachedThread(void* arg) {
    const int i = static_cast<int>(reinterpret_cast<intptr_t>(arg));
    g_dtv[i] = currentDtv();
    waitRelease();
    return nullptr;
}
std::atomic<int> g_big_done{0};
bool g_big_go = false;
void* bigThread(void*) {
    pthread_mutex_lock(&g_mu);
    ++g_started;
    pthread_cond_broadcast(&g_cv);
    while (!g_big_go) pthread_cond_wait(&g_cv, &g_mu);
    pthread_mutex_unlock(&g_mu);
    g_big_done.store(1);
    return nullptr;  // exits: queues its stack, the cache overflows
}
void waitStarted(int n) {
    pthread_mutex_lock(&g_mu);
    while (g_started < n) pthread_cond_wait(&g_cv, &g_mu);
    pthread_mutex_unlock(&g_mu);
}

}  // namespace

int main() {
    // Neighbor: a large allocation that goes cold with the DTVs.
    const size_t nb_len = 2u << 20;
    auto* neighbor = static_cast<unsigned char*>(std::malloc(nb_len));
    std::memset(neighbor, 0x5a, nb_len);
    // kCached threads alive at once (each gets its own stack and DTV), then
    // joined: their stacks go to glibc's cache.
#if defined(SMASH_TEST_EARLY_THREADS)
    // The library's constructor has started and joined them already.
    if (g_early_threads != kCached) {
        fprintf(stderr, "FAIL: the linked library started %d threads, not %d\n", g_early_threads, kCached);
        return 1;
    }
    for (int i = 0; i < kCached; ++i) g_dtv[i] = g_early_dtv[i];
    g_started = kCached;
#else
    pthread_t ts[kCached];
    for (int i = 0; i < kCached; ++i) {
        if (pthread_create(&ts[i], nullptr, cachedThread, reinterpret_cast<void*>(static_cast<intptr_t>(i))) != 0) {
            fprintf(stderr, "FAIL: pthread_create\n");
            return 1;
        }
    }
    waitStarted(kCached);
    pthread_mutex_lock(&g_mu);
    g_release = true;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    for (int i = 0; i < kCached; ++i) pthread_join(ts[i], nullptr);
#endif
    // The thread whose exit will overflow the cache: a 64 MiB stack, detached
    // like clangd's workers (a detached thread queues its own stack on the
    // way out, with every signal blocked; a joinable one is queued by
    // pthread_join in the joiner). Created now, so nothing allocates a DTV
    // after the cached ones go cold.
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 64u << 20);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_t big;
    if (pthread_create(&big, &a, bigThread, nullptr) != 0) {
        fprintf(stderr, "FAIL: pthread_create (64 MiB stack)\n");
        return 1;
    }
    pthread_attr_destroy(&a);
    waitStarted(kCached + 1);
    int t = 0;
    for (; t < 600 && resident(neighbor); ++t) usleep(100 * 1000);
    if (resident(neighbor)) {
        fprintf(stderr, "FAIL: the compressor never reclaimed the test memory; nothing exercised\n");
        return 1;
    }
    usleep(3000 * 1000);
    int cold = 0;
    for (int i = 0; i < kCached; ++i) cold += g_dtv[i] && !resident(g_dtv[i]);
    fprintf(stderr, "thread_exit_tls_test: neighbor reclaimed after %d ms; %d of %d cached DTV pages reclaimed\n",
            t * 100, cold, kCached);
    pthread_mutex_lock(&g_mu);
    g_big_go = true;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    for (int w = 0; w < 200 && !g_big_done.load(); ++w) usleep(10 * 1000);
    usleep(500 * 1000);  // let it exit and free the cached stacks
    if (!g_big_done.load()) {
        fprintf(stderr, "FAIL: the 64 MiB thread did not finish\n");
        return 1;
    }
    std::free(neighbor);
    fprintf(stderr, "thread_exit_tls_test: ok (the process survived freeing the cached stacks)\n");
    return 0;
}
