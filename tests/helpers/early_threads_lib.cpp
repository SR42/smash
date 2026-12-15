// early_threads_lib.cpp - a library the test program links, whose
// constructor starts four threads and joins them (thread_exit_tls_test.cpp,
// -DSMASH_TEST_EARLY_THREADS). The loader initializes it before a preloaded
// library, so the threads' DTVs are allocated, by ld.so through the
// process's malloc, before any constructor of libsmash's has run. Their
// stacks stay in glibc's cache.
#include <pthread.h>
#include <cstdint>

extern "C" {
__attribute__((visibility("default"))) void* g_early_dtv[4];
__attribute__((visibility("default"))) int g_early_threads = 0;
}

namespace {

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

pthread_barrier_t g_all_alive;

void* record(void* arg) {
    g_early_dtv[reinterpret_cast<intptr_t>(arg)] = currentDtv();
    pthread_barrier_wait(&g_all_alive);   // all four alive at once: four stacks
    return nullptr;
}

__attribute__((constructor)) void startEarlyThreads() {
    pthread_t t[4];
    pthread_barrier_init(&g_all_alive, nullptr, 5);
    int n = 0;
    for (intptr_t i = 0; i < 4; ++i) n += pthread_create(&t[i], nullptr, record, reinterpret_cast<void*>(i)) == 0;
    if (n != 4) return;   // the test reports the count
    pthread_barrier_wait(&g_all_alive);
    for (pthread_t th : t) pthread_join(th, nullptr);
    pthread_barrier_destroy(&g_all_alive);
    g_early_threads = n;
}

}  // namespace
