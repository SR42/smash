/* LD_PRELOAD over glibc: live and freed bytes by requested size and call site,
 * one JSON line to $SIZEHIST_OUT every 5 s.  gcc -O2 -shared -fPIC sizehist.c -o libsizehist.so -ldl */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
extern void *__libc_malloc(size_t), *__libc_calloc(size_t, size_t), *__libc_realloc(void *, size_t), *__libc_memalign(size_t, size_t);
extern void __libc_free(void *);
#define SH 256
#define SLOTS (1u << 19)
#define SITES 4096
#define NB 24 /* bucket b: size <= 8<<b */
struct ent { uintptr_t p; uint32_t sz, site; };
static struct ent *tab;
static atomic_flag lk[SH];
static _Atomic uintptr_t sites[SITES];
static _Atomic uint64_t freed[NB], lost;
static uint64_t live[SITES][NB], cnt[NB];
static int bucket(size_t n) { int b = 0; while (b < NB - 1 && n > (8ull << b)) b++; return b; }
static uint64_t mix(uintptr_t p) { uint64_t h = (p >> 4) * 0x9e3779b97f4a7c15ull; return h ^ (h >> 29); }
static uint32_t site(uintptr_t ra) {
    for (uint32_t i = mix(ra << 4) % SITES, k = 0; k < SITES; k++, i = (i + 1) % SITES) {
        uintptr_t c = sites[i];
        if (c == ra || (!c && (atomic_compare_exchange_strong(&sites[i], &c, ra) || c == ra))) return i;
    }
    return 0;
}
static void lock(int s) { while (atomic_flag_test_and_set_explicit(&lk[s], memory_order_acquire)) ; }
static void add(void *q, size_t n, void *ra) {
    if (!q || !tab) return;
    uint64_t h = mix((uintptr_t)q); int s = h % SH; uint32_t i = (h >> 8) % SLOTS, st = site((uintptr_t)ra);
    struct ent *t = tab + (size_t)s * SLOTS;
    lock(s);
    uint32_t k = 0;
    while (t[i].p > 1 && k++ < SLOTS) i = (i + 1) % SLOTS;
    if (t[i].p <= 1) t[i] = (struct ent){(uintptr_t)q, n > UINT32_MAX ? UINT32_MAX : n, st}; else lost++;
    atomic_flag_clear_explicit(&lk[s], memory_order_release);
}
static void del(void *q) {
    if (!q || !tab) return;
    uint64_t h = mix((uintptr_t)q); int s = h % SH; uint32_t i = (h >> 8) % SLOTS;
    struct ent *t = tab + (size_t)s * SLOTS;
    lock(s);
    for (uint32_t k = 0; t[i].p && k < SLOTS; k++, i = (i + 1) % SLOTS)
        if (t[i].p == (uintptr_t)q) { freed[bucket(t[i].sz)] += t[i].sz; t[i].p = t[(i + 1) % SLOTS].p ? 1 : 0; break; }
    atomic_flag_clear_explicit(&lk[s], memory_order_release);
}
#define RA __builtin_return_address(0)
void *malloc(size_t n) { void *q = __libc_malloc(n); add(q, n, RA); return q; }
void *calloc(size_t a, size_t b) { void *q = __libc_calloc(a, b); add(q, a * b, RA); return q; }
void *realloc(void *p, size_t n) { del(p); void *q = __libc_realloc(p, n); add(q, n, RA); return q; }
void free(void *p) { int e = errno; del(p); __libc_free(p); errno = e; }
void *memalign(size_t a, size_t n) { void *q = __libc_memalign(a, n); add(q, n, RA); return q; }
void *aligned_alloc(size_t a, size_t n) { void *q = __libc_memalign(a, n); add(q, n, RA); return q; }
int posix_memalign(void **r, size_t a, size_t n) { void *q = __libc_memalign(a, n); if (!q) return ENOMEM; add(q, n, RA); *r = q; return 0; }
#define NEW(name, ...) void *name(size_t n, ##__VA_ARGS__) { void *q = __libc_malloc(n ? n : 1); if (!q) abort(); add(q, n, RA); return q; }
NEW(_Znwm) NEW(_Znam) NEW(_ZnwmRKSt9nothrow_t, void *x) NEW(_ZnamRKSt9nothrow_t, void *x)
#define ANEW(name, ...) void *name(size_t n, size_t a, ##__VA_ARGS__) { void *q = __libc_memalign(a, n); if (!q) abort(); add(q, n, RA); return q; }
ANEW(_ZnwmSt11align_val_t) ANEW(_ZnamSt11align_val_t)
static void *dump(void *path) {
    for (;;) {
        sleep(5);
        memset(live, 0, sizeof live); memset(cnt, 0, sizeof cnt);
        for (size_t i = 0; i < (size_t)SH * SLOTS; i++)
            if (tab[i].p > 1) { int b = bucket(tab[i].sz); live[tab[i].site][b] += tab[i].sz; cnt[b]++; }
        FILE *f = fopen(path, "a");
        if (!f) continue;
        fprintf(f, "{\"t\":%ld,\"lost\":%lu,\"count\":[", (long)time(0), (unsigned long)lost);
        for (int b = 0; b < NB; b++) fprintf(f, "%s%lu", b ? "," : "", (unsigned long)cnt[b]);
        fprintf(f, "],\"freed\":[");
        for (int b = 0; b < NB; b++) fprintf(f, "%s%lu", b ? "," : "", (unsigned long)freed[b]);
        fprintf(f, "],\"live\":[");
        for (int i = 0, first = 1; i < SITES; i++) for (int b = 0; b < NB; b++) if (live[i][b] > 65536) {
            Dl_info d = {0}; dladdr((void *)sites[i], &d);
            const char *m = d.dli_fname ? strrchr(d.dli_fname, '/') : 0;
            fprintf(f, "%s[%d,%lu,\"%s+%lx %s\"]", first ? "" : ",", b, (unsigned long)live[i][b], m ? m + 1 : "?",
                    (unsigned long)(sites[i] - (uintptr_t)d.dli_fbase), d.dli_sname ? d.dli_sname : "");
            first = 0;
        }
        fprintf(f, "]}\n"); fclose(f);
    }
    return 0;
}
__attribute__((constructor)) static void init(void) {
    char *o = getenv("SIZEHIST_OUT"), *w = getenv("SIZEHIST_EXE"), exe[512] = {0};
    if (!o || readlink("/proc/self/exe", exe, 511) < 0 || (w && !strstr(exe, w))) return;
    void *m = mmap(0, (size_t)SH * SLOTS * sizeof(struct ent), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (m == MAP_FAILED) return;
    tab = m;
    pthread_t t; pthread_create(&t, 0, dump, strdup(o)); pthread_detach(t);
}
