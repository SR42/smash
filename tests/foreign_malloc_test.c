// foreign_malloc_test.c — libsmash loaded behind another malloc replacement
// (src/linux_foreign_malloc.cpp). Run with
// LD_PRELOAD="libforeign_malloc.so libsmash.so".
//   strings  blocks from strdup, strndup, reallocarray, pvalloc, getcwd(NULL)
//            must come from the malloc that will free them. Before: smash's
//            heap (memcached under jemalloc + smash crashed at startup).
//   fork     threads allocate and free large blocks (the allocator calls mmap
//            holding its lock) while the main thread forks. Before: smash's
//            prepare handler took its mapping lock first, then the
//            allocator's waited for a thread that was waiting for smash's
//            (Valkey hung at startup in 103 of 480 runs).
#define _GNU_SOURCE
#include <dlfcn.h>
#include <malloc.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int inLib(void* fn, const char* name) {
    Dl_info i;
    return fn && dladdr(fn, &i) && i.dli_fname && strstr(i.dli_fname, name) != NULL;
}
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); puts(""); return 1; } } while (0)

static int strings(void) {
    void* (*volatile ra)(void*, size_t, size_t) = reallocarray;
    void* (*pv)(size_t) = (void* (*)(size_t))dlsym(RTLD_DEFAULT, "pvalloc");
    for (int i = 0; i < 1000; ++i) {
        char* a = strdup("a string from strdup");
        CHECK(a && !strcmp(a, "a string from strdup"), "strdup");
        a = realloc(a, 5000);
        CHECK(a && !strcmp(a, "a string from strdup"), "realloc of a strdup");
        free(a);
        char* b = strndup("0123456789", 4);
        CHECK(b && !strcmp(b, "0123"), "strndup");
        free(b);
        char* c = ra(NULL, 10, 100);
        CHECK(c, "reallocarray");
        memset(c, 7, 1000);
        c = ra(c, 100, 100);
        CHECK(c && c[999] == 7, "reallocarray growth");
        free(c);
        CHECK(!ra(NULL, SIZE_MAX / 2, 4), "reallocarray overflow");
        // A block of the other allocator, resized by reallocarray.
        char* d = malloc(100);
        memset(d, 9, 100);
        d = ra(d, 100, 100);
        CHECK(d && d[99] == 9, "reallocarray of a malloc");
        free(d);
        char* e = getcwd(NULL, 0);
        CHECK(e && e[0] == '/', "getcwd");
        free(e);
        if (pv) {
            char* f = pv(100);
            CHECK(f && ((uintptr_t)f & 4095) == 0, "pvalloc");
            memset(f, 1, 4096);
            free(f);
        }
    }
    return 0;
}

static volatile int stop;
static void* churn(void* arg) {
    unsigned s = (unsigned)(uintptr_t)arg;
    while (!stop) {
        const size_t n = 65536 + rand_r(&s) % 200000;
        char* p = malloc(n);
        if (!p) abort();
        p[0] = p[n - 1] = 1;
        free(p);
    }
    return NULL;
}
static void onAlarm(int sig) {
    (void)sig;
    static const char m[] = "FAIL fork: no progress for 30 s (deadlock)\n";
    if (write(1, m, sizeof m - 1) < 0) {}
    _exit(3);
}
static int forks(void) {
    enum { kThreads = 4, kForks = 300 };
    pthread_t t[kThreads];
    signal(SIGALRM, onAlarm);
    for (int i = 0; i < kThreads; ++i) CHECK(!pthread_create(&t[i], NULL, churn, (void*)(uintptr_t)(i + 1)), "pthread_create");
    for (int i = 0; i < kForks; ++i) {
        alarm(30);
        const pid_t c = fork();
        CHECK(c >= 0, "fork");
        if (!c) {  // the child allocates from both sides of the lock order
            alarm(20);
            for (int k = 0; k < 4; ++k) {
                char* p = malloc(100000);
                p[0] = 1;
                char* q = strdup("child");
                free(q);
                free(p);
            }
            _exit(0);
        }
        int st = 0;
        CHECK(waitpid(c, &st, 0) == c && WIFEXITED(st) && !WEXITSTATUS(st), "child %d: status 0x%x", i, st);
    }
    stop = 1;
    for (int i = 0; i < kThreads; ++i) pthread_join(t[i], NULL);
    alarm(0);
    return 0;
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 2) return 2;
    // The setup is the one described, or the test proves nothing.
    CHECK(inLib(dlsym(RTLD_DEFAULT, "malloc"), "foreign_malloc"), "malloc is not the foreign allocator's");
    CHECK(inLib(dlsym(RTLD_DEFAULT, "mmap"), "libsmash"), "mmap is not smash's");
    const int r = !strcmp(argv[1], "strings") ? strings() : forks();
    if (!r) printf("PASS %s\n", argv[1]);
    return r;
}
