// pin_storm_test.c - many threads in pthread_mutex_lock / pthread_cond_wait
// on malloc'd sync objects. On Linux smash pins each object's page for the
// wait inside the fork gate (pinWaitPage), and the pin's tryEnter nests. With
// the gate's 128 slots all held by threads about to nest, every thread spun
// in sched_yield forever (Renaissance akka-uct on HotSpot, classic reclaim;
// src/util/fork_gate.h). Linux only (macOS has no wait pins). usage: pin_storm_test THREADS SECONDS
// Prints progress once a second; exits 0 after SECONDS, 3 if no thread makes
// progress for 10 s.
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

typedef struct { pthread_mutex_t m; pthread_cond_t c; int flag; } Obj;
static Obj** objs;
static int nobj;
static atomic_long ops;
static atomic_int stop;

static void* worker(void* arg) {
    unsigned r = (unsigned)(long)arg * 2654435761u + 1;
    while (!atomic_load(&stop)) {
        r ^= r << 13; r ^= r >> 17; r ^= r << 5;
        Obj* o = objs[r % nobj];
        pthread_mutex_lock(&o->m);
        if (o->flag) {
            o->flag = 0;
            pthread_cond_broadcast(&o->c);
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 200000;
            if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
            o->flag = 1;
            pthread_cond_timedwait(&o->c, &o->m, &ts);
        }
        pthread_mutex_unlock(&o->m);
        atomic_fetch_add(&ops, 1);
        // churn the heap a little so pages go cold and warm
        void* p = malloc(64 + (r & 1023));
        ((char*)p)[0] = 1;
        free(p);
    }
    return NULL;
}

int main(int argc, char** argv) {
    int n = argc > 1 ? atoi(argv[1]) : 512;
    int secs = argc > 2 ? atoi(argv[2]) : 60;
    nobj = 64;
    objs = malloc(sizeof(Obj*) * nobj);
    for (int i = 0; i < nobj; ++i) {
        objs[i] = malloc(sizeof(Obj));
        pthread_mutex_init(&objs[i]->m, NULL);
        pthread_cond_init(&objs[i]->c, NULL);
        objs[i]->flag = 0;
    }
    pthread_t* th = malloc(sizeof(pthread_t) * n);
    for (int i = 0; i < n; ++i) pthread_create(&th[i], NULL, worker, (void*)(long)i);
    long last = 0; int still = 0;
    for (int s = 0; s < secs; ++s) {
        sleep(1);
        long now = atomic_load(&ops);
        printf("t=%d ops=%ld\n", s + 1, now - last);
        fflush(stdout);
        if (now == last) { if (++still >= 10) { printf("STALL\n"); fflush(stdout); _exit(3); } }
        else still = 0;
        last = now;
    }
    atomic_store(&stop, 1);
    for (int i = 0; i < n; ++i) pthread_join(th[i], NULL);
    printf("DONE ops=%ld\n", atomic_load(&ops));
    return 0;
}
