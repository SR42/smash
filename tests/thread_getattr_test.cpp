// A thread whose first allocation is made inside pthread_getattr_np.
//
// glibc's pthread_getattr_np takes the thread's lock and, holding it,
// reallocs a buffer for the affinity mask. When that realloc is the
// thread's first allocation of the kind that is routed by call site, smash
// wants the thread's stack base for it, and used to get it from
// pthread_getattr_np for the same thread: which waited for the lock its own
// caller holds. Rust's std (to 1.76 at least) calls pthread_getattr_np as
// the first thing a spawned thread does, so every Rust program with a
// thread hung in full mode.
//
// 16 threads, each calling pthread_getattr_np on itself before anything
// else, and checking that the stack it reports holds a local variable.
// Then 16 more that ask for ANOTHER thread's attributes first (the main
// thread's), which takes that thread's lock and reallocs the same way. All
// must finish within 20 s.
//
// Run preloaded, in both modes (the large-only run is a control: a 32-byte
// realloc is the system allocator's there).

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <pthread.h>
#include <unistd.h>

namespace {

pthread_t g_main;

void* selfFirst(void*) {
    pthread_attr_t a;
    if (pthread_getattr_np(pthread_self(), &a) != 0) return reinterpret_cast<void*>(1L);
    void* addr = nullptr;
    size_t size = 0;
    int local = 0;
    long bad = 0;
    if (pthread_attr_getstack(&a, &addr, &size) != 0) bad = 2;
    const auto lo = reinterpret_cast<unsigned long>(addr);
    const auto me = reinterpret_cast<unsigned long>(&local);
    if (!bad && (me < lo || me >= lo + size)) bad = 3;
    pthread_attr_destroy(&a);
    void* p = std::malloc(100);          // and the thread allocates afterwards
    if (!p) bad = 4;
    std::free(p);
    return reinterpret_cast<void*>(bad);
}

void* otherFirst(void*) {
    pthread_attr_t a;
    if (pthread_getattr_np(g_main, &a) != 0) return reinterpret_cast<void*>(1L);
    pthread_attr_destroy(&a);
    void* p = std::malloc(100);
    const long bad = p ? 0 : 4;
    std::free(p);
    return reinterpret_cast<void*>(bad);
}

}  // namespace

int main() {
    if (!std::getenv("LD_PRELOAD")) {
        fprintf(stderr, "thread_getattr_test: FAIL: not preloaded\n");
        return 1;
    }
    g_main = pthread_self();
    constexpr int kN = 16;
    for (int round = 0; round < 2; ++round) {
        pthread_t th[kN];
        for (int i = 0; i < kN; ++i)
            if (pthread_create(&th[i], nullptr, round == 0 ? selfFirst : otherFirst, nullptr) != 0) {
                perror("pthread_create");
                return 1;
            }
        timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 20;
        for (int i = 0; i < kN; ++i) {
            void* ret = nullptr;
            const int rc = pthread_timedjoin_np(th[i], &ret, &until);
            if (rc == ETIMEDOUT) {
                fprintf(stderr,
                        "thread_getattr_test: FAIL: a thread that calls pthread_getattr_np (%s) first hangs\n",
                        round == 0 ? "on itself" : "on another thread");
                _exit(1);
            }
            if (rc != 0 || ret != nullptr) {
                fprintf(stderr, "thread_getattr_test: FAIL: round %d thread %d: join %d, result %ld\n", round, i, rc,
                        reinterpret_cast<long>(ret));
                _exit(1);
            }
        }
    }
    fprintf(stderr, "thread_getattr_test: PASS\n");
    return 0;
}
