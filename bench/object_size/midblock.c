/* Costs and benefits of compressing 16 KiB - 1 MiB blocks.  midblock KiB
 * One JSON line: churn (ns per malloc + touch every page + free), sys (ns per
 * 1-block pread of page cache into a live buffer), rss after fill, rss once
 * cold with the first page of every block read continuously, and the p50/p99
 * time (us) to read one whole cold block, and one cold page of a block. */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e9 + t.tv_nsec; }
static uint64_t s = 88172645463325252ull;
static uint64_t rnd(void) { s ^= s << 13; s ^= s >> 7; return s ^= s << 17; }
static double rss(void) { long a, r; FILE *f = fopen("/proc/self/statm", "r"); if (!f || fscanf(f, "%ld %ld", &a, &r) != 2) abort(); fclose(f); return r / 256.0; }
static int cmp(const void *a, const void *b) { double x = *(double *)a, y = *(double *)b; return (x > y) - (x < y); }
static volatile uint64_t sink;
static void rd(char *p, size_t n) { uint64_t t = 0; for (size_t i = 0; i < n; i += 64) t += *(uint64_t *)(p + i); sink += t; }
static void pct(const char *k, double *v, int n) { qsort(v, n, 8, cmp); printf(", \"%s_p50_us\": %.1f, \"%s_p99_us\": %.1f", k, v[n / 2] / 1e3, k, v[n * 99 / 100] / 1e3); }
int main(int c, char **v) {
    size_t z = (c > 1 ? atol(v[1]) : 64) << 10, n = (128u << 20) / z; char tmp[] = "/tmp/midXXXXXX";
    double t = now(); int it = 0;
    for (; now() - t < 1e9; it++) { char *p = malloc(z); for (size_t i = 0; i < z; i += 4096) p[i] = 1; sink += p[z / 2]; free(p); }
    printf("{\"kib\": %zu, \"churn_ns\": %.0f", z >> 10, (now() - t) / it);
    int fd = mkstemp(tmp); unlink(tmp); char *b = malloc(z); memset(b, 7, z); if (write(fd, b, z) != (ssize_t)z) abort();
    t = now(); for (it = 0; now() - t < 1e9; it++) if (pread(fd, b, z, 0) != (ssize_t)z) abort();
    printf(", \"sys_ns\": %.0f", (now() - t) / it);
    char **o = malloc(n * 8); static const char *W[] = {"error", "pending", "shipped", "customer", "invoice", "retry", "region", "address"};
    for (size_t i = 0; i < n; i++) {
        o[i] = malloc(z);
        for (size_t k = 0; k + 96 < z;) k += snprintf(o[i] + k, 96, "{\"id\":%lu,\"st\":\"%s\",\"who\":\"%s\",\"amt\":%lu},", rnd() % 100000000, W[rnd() % 8], W[rnd() % 8], rnd() % 100000);
    }
    printf(", \"rss_fill\": %.0f", rss());
    for (t = now(); now() - t < 25e9; usleep(100000)) for (size_t i = 0; i < n; i++) sink += *(uint64_t *)o[i];
    printf(", \"rss_cold\": %.0f", rss());
    enum { M = 60 }; static double a[M], d[M];
    for (int i = 0; i < M; i++) { char *p = o[(i * 2 + 1) * n / (2 * M + 1)]; t = now(); rd(p, z); a[i] = now() - t; }
    for (int i = 0; i < M; i++) { char *p = o[(i * 2 + 2) * n / (2 * M + 1)] + z / 2; t = now(); rd(p, 4096); d[i] = now() - t; }
    pct("block", a, M); pct("page", d, M); puts("}");
}
