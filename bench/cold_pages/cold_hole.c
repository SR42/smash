/* Do new objects belong in holes on cold pages?
 *   cc -O2 -o cold_hole cold_hole.c
 *   cold_hole SIZE HOLE% [MiB=128] [HOT_MiB=8]
 * One call site fills MiB of text records, frees a random HOLE% of them, and
 * idles 25 s.  The same site then allocates HOT_MiB of new records over 5 s and
 * keeps reading them, replacing 1/16 of them each second (FIFO).  The old
 * records are never touched until the end, when every one is verified.
 * Prints mean memory (MiB) over the last 15 of 35 s, and p50/p99 of
 * malloc + first write (us) for the new records. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#include <sys/resource.h>
#define ANON MAP_ANON
static double mem(void) {
    struct rusage_info_v2 r;
    if (proc_pid_rusage(getpid(), RUSAGE_INFO_V2, (rusage_info_t *)&r)) abort();
    return r.ri_phys_footprint / 1048576.0;
}
#else
#define ANON MAP_ANONYMOUS
static double mem(void) {
    long a, r;
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f || fscanf(f, "%ld %ld", &a, &r) != 2) abort();
    fclose(f);
    return r * (double)sysconf(_SC_PAGESIZE) / 1048576;
}
#endif
static uint64_t s = 88172645463325252ull;
static uint64_t rnd(void) { s ^= s << 13; s ^= s >> 7; return s ^= s << 17; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void *volatile sink;
static const char *W[] = {"error", "pending", "shipped", "customer", "invoice", "retry", "region", "address"};
static void text(char *p, size_t n, uint64_t id) {
    uint64_t x = id * 0x9e3779b97f4a7c15ull;
    char b[96];
    memcpy(p, &id, 8);
    for (size_t i = 8; i < n;) {
        size_t k = snprintf(b, sizeof b, "{\"id\":%llu,\"st\":\"%s\",\"amt\":%llu},", (unsigned long long)(x >> 40), W[x & 7],
                            (unsigned long long)(x >> 8 & 0xffff));
        if (k > n - i) k = n - i;
        memcpy(p + i, b, k);
        i += k;
        x = x * 6364136223846793005ull + 1;
    }
}
__attribute__((noinline)) static char *rec(size_t z, uint64_t id) { char *p = malloc(z); sink = p; text(p, z, id); return p; }
static int cmp(const void *a, const void *b) { float x = *(float *)a, y = *(float *)b; return (x > y) - (x < y); }
/* shared: no configuration compresses the tables */
static void *tab(size_t n) { return mmap(0, n, 3, MAP_SHARED | ANON, -1, 0); }

int main(int c, char **v) {
    size_t z = atol(v[1]), hole = atol(v[2]), M = c > 3 ? atol(v[3]) : 128, H = c > 4 ? atol(v[4]) : 8;
    size_t n = M * 1048576 / z, nh = H * 1048576 / z, nl = 0, L = nh * 4;
    uint64_t id = 1;
    char **o = tab(n * 8), **h = tab(nh * 8);
    float *lat = tab(L * 4);
    for (size_t i = 0; i < n; i++) o[i] = rec(z, id++);
    for (size_t i = 0; i < n; i++)
        if (rnd() % 100 < hole) free(o[i]), o[i] = 0;
    sleep(25);
    double idle = mem(), t0 = now(), sum = 0;
    int m = 0, sec = 0;
    size_t made = 0, head = 0;
    for (double t; (t = now() - t0) < 35;) {
        size_t want = t < 5 ? (size_t)(nh * t / 5) : nh + (size_t)(nh / 16.0 * (t - 5));
        for (; made < want; made++) {
            double a = now();
            if (made >= nh) free(h[head]);
            char *p = rec(z, id++);
            if (nl < L) lat[nl++] = (now() - a) * 1e6;
            h[head] = p;
            head = (head + 1) % nh;
        }
        for (size_t i = 0; i < (made < nh ? made : nh); i++) sink = (void *)(uintptr_t) * (volatile char *)h[i];
        if (t >= 20 && (int)t != sec) sec = (int)t, sum += mem(), m++;
        usleep(50000);
    }
    char *b = malloc(z);
    size_t live = 0;
    for (size_t i = 0; i < n; i++)
        if (o[i]) {
            uint64_t k;
            memcpy(&k, o[i], 8);
            text(b, z, i + 1);
            if (k != i + 1 || memcmp(b, o[i], z)) { puts("CORRUPT"); return 1; }
            live++;
        }
    qsort(lat, nl, 4, cmp);
    printf("idle %.1f mem %.1f p50 %.2f p99 %.2f live %.1f\n", idle, sum / m, lat[nl / 2], lat[nl * 99 / 100], live * z / 1048576.0);
}
