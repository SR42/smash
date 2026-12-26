/* Where does object size matter?  objmix SCENARIO SIZE [MiB]
 *  plain: cold text.   free: Redis-like random text, a random half freed.
 *  hot: 5% of the objects, from their own call site, are read continuously.
 *  mix: half text, half random bytes, from two call sites.
 * Objects of all sites are allocated interleaved.  Prints the mean RSS (MiB) of
 * the last 10 s of 30 s. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
static uint64_t s = 88172645463325252ull;
static uint64_t rnd(void) { s ^= s << 13; s ^= s >> 7; return s ^= s << 17; }
static void *volatile sink;
/* Distinct bodies: GCC otherwise folds the three into one call site. */
#define SITE(f, k) __attribute__((noinline, noclone, no_icf)) static char *f(size_t n) { char *p = malloc(n); sink = p + k; return p; }
SITE(cold_site, 1) SITE(hot_site, 2) SITE(random_site, 3)
static const char *W[] = {"error", "pending", "shipped", "customer", "invoice", "retry", "region", "address"};
static void text(char *p, size_t n) {
    char b[128];
    for (size_t i = 0; i < n;) {
        size_t k = snprintf(b, sizeof b, "{\"id\":%lu,\"st\":\"%s\",\"who\":\"%s\",\"amt\":%lu},", rnd() % 100000000, W[rnd() % 8], W[rnd() % 8], rnd() % 100000);
        if (k > n - i) k = n - i;
        memcpy(p + i, b, k); i += k;
    }
}
static void rawbytes(char *p, size_t n) { for (size_t i = 0; i < n; i += 8) { uint64_t v = rnd(); memcpy(p + i, &v, 8); } }
static void printable(char *p, size_t n) { for (size_t i = 0; i < n; i++) p[i] = '0' + rnd() % 64; }
static double rss(void) {
    long a, r; FILE *f = fopen("/proc/self/statm", "r"); if (!f || fscanf(f, "%ld %ld", &a, &r) != 2) abort(); fclose(f); return r * 4096.0 / 1048576;
}
/* Which arena did each site get, and how many pages hold objects of two sites? */
static void check(char **o, uint8_t *st, size_t n, size_t z) {
    int (*arena)(const void *) = (int (*)(const void *))dlsym(RTLD_DEFAULT, "smash_arena_for");
    uintptr_t lo = -1ul, hi = 0; static size_t c[3][300];
    for (size_t i = 0; i < n; i++) { uintptr_t p = (uintptr_t)o[i] >> 12; if (p < lo) lo = p; if (p > hi) hi = p; }
    uint8_t *m = mmap(0, hi - lo + 4, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    for (size_t i = 0; i < n; i++) {
        c[st[i]][arena ? arena(o[i]) + 1 : 0]++;
        for (uintptr_t p = (uintptr_t)o[i] >> 12; p <= ((uintptr_t)o[i] + z - 1) >> 12; p++) m[p - lo] |= 1 << st[i];
    }
    size_t pages = 0, mixed = 0;
    for (uintptr_t i = 0; i <= hi - lo; i++) if (m[i]) pages++, mixed += !!(m[i] & (m[i] - 1));
    printf("pages %zu, mixed-site %.1f%%; arenas", pages, 100.0 * mixed / pages);
    for (int s = 0; s < 3; s++) for (int a = 0; a < 300; a++) if (c[s][a]) printf(" %s:%d(%zu)", s ? s == 1 ? "hot" : "random" : "cold", a - 1, c[s][a]);
    puts("");
}
int main(int c, char **v) {
    char k = v[1][0]; size_t z = atol(v[2]), n = (c > 3 ? atol(v[3]) : 128) * 1048576 / z, nh = 0;
    /* shared: no configuration compresses or counts it once unmapped */
    char **o = mmap(0, n * 8, 3, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    char **hot = mmap(0, n * 8, 3, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    uint8_t *st = mmap(0, n, 3, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (size_t i = 0; i < n; i++) {
        if (k == 'h' && rnd() % 20 == 0) { text(o[i] = hot_site(z), z); hot[nh++] = o[i]; st[i] = 1; }
        else if (k == 'm' && rnd() % 2) rawbytes(o[i] = random_site(z), z), st[i] = 2;
        else { o[i] = cold_site(z); if (k == 'f') printable(o[i], z); else text(o[i], z); }
    }
    if (k == 'f') for (size_t i = 0; i < n; i++) if (rnd() % 2) free(o[i]);
    if (getenv("OBJMIX_CHECK")) { check(o, st, n, z); return 0; }
    munmap(o, n * 8);
    double sum = 0, base = nh * 8 / 1048576.0; int m = 0; time_t t0 = time(0), last = 0;
    for (time_t t; (t = time(0)) < t0 + 30;) {
        for (size_t i = 0; i < nh; i++) sink = (void *)*(uint64_t volatile *)hot[i];
        if (t != last && t >= t0 + 20) sum += rss() - base, m++;
        last = t; usleep(50000);
    }
    printf("%.1f\n", sum / m);
}
