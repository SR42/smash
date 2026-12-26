/* Ground truth for call-site segregation: preload AHEAD of the allocator under
 * test.  Records every live object's size and call chain; every 5 s writes which
 * arena smash gave each chain and how many pages hold objects of several sites.
 * gcc -O2 -shared -fPIC sitecheck.c -o libsitecheck.so -ldl */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
static void *(*r_malloc)(size_t), *(*r_calloc)(size_t, size_t), *(*r_realloc)(void *, size_t), *(*r_memalign)(size_t, size_t);
static void (*r_free)(void *);
static void resolve(void) {
    r_calloc = dlsym(RTLD_NEXT, "calloc"); r_realloc = dlsym(RTLD_NEXT, "realloc"); r_memalign = dlsym(RTLD_NEXT, "memalign");
    r_free = dlsym(RTLD_NEXT, "free"); r_malloc = dlsym(RTLD_NEXT, "malloc");
}
#define SH 256
#define SLOTS (1u << 18)
#define CH (1u << 21)
#define K 3
struct ent { uintptr_t p; uint32_t sz, ch; };
struct chain { _Atomic uint64_t h; uintptr_t f[K]; _Atomic int ready; };
static struct ent *tab;
static struct chain *chains;
static atomic_flag lk[SH];
static _Atomic uint64_t lost;
/* read by the diagnostic libsmash: the application's return address */
__attribute__((visibility("default"))) __thread void *sitecheck_ra __attribute__((tls_model("initial-exec")));
static __thread int in __attribute__((tls_model("initial-exec")));
static uint64_t mx(uint64_t h) { h *= 0x9e3779b97f4a7c15ull; return h ^ (h >> 29); }
static uint32_t chain(void *ra) {
    void *b[K + 8]; int n = backtrace(b, K + 8), i = 0;
    while (i < n && b[i] != ra) i++;
    uintptr_t f[K] = {(uintptr_t)ra};
    for (int j = 1; j < K && i + j < n; j++) f[j] = (uintptr_t)b[i + j];
    uint64_t h = 7; for (int j = 0; j < K; j++) h = mx(h ^ f[j]);
    h |= 1;
    for (uint32_t s = h % CH, k = 0; k < CH; k++, s = (s + 1) % CH) {
        uint64_t c = chains[s].h;
        if (!c && atomic_compare_exchange_strong(&chains[s].h, &c, h)) { memcpy(chains[s].f, f, sizeof f); chains[s].ready = 1; return s; }
        if (c == h) return s;
    }
    lost++; return 0;
}
static void lock(int s) { while (atomic_flag_test_and_set_explicit(&lk[s], memory_order_acquire)) ; }
static void add(void *q, size_t n, void *ra) {
    if (!q || !tab || in) return;
    in = 1; uint32_t c = chain(ra); in = 0;
    uint64_t h = mx((uintptr_t)q >> 4); int s = h % SH; uint32_t i = (h >> 8) % SLOTS, k = 0;
    struct ent *t = tab + (size_t)s * SLOTS;
    lock(s);
    while (t[i].p > 1 && k++ < SLOTS) i = (i + 1) % SLOTS;
    if (t[i].p <= 1) t[i] = (struct ent){(uintptr_t)q, n > UINT32_MAX ? UINT32_MAX : n, c}; else lost++;
    atomic_flag_clear_explicit(&lk[s], memory_order_release);
}
static void del(void *q) {
    if (!q || !tab) return;
    uint64_t h = mx((uintptr_t)q >> 4); int s = h % SH; uint32_t i = (h >> 8) % SLOTS;
    struct ent *t = tab + (size_t)s * SLOTS;
    lock(s);
    for (uint32_t k = 0; t[i].p && k < SLOTS; k++, i = (i + 1) % SLOTS)
        if (t[i].p == (uintptr_t)q) { t[i].p = t[(i + 1) % SLOTS].p ? 1 : 0; break; }
    atomic_flag_clear_explicit(&lk[s], memory_order_release);
}
#define R(f) ({ if (!r_malloc) resolve(); f; })
#define RA __builtin_return_address(0)
#define CALL(e) ({ sitecheck_ra = RA; void *q_ = (e); sitecheck_ra = 0; q_; })
void *malloc(size_t n) { void *q = CALL(R(r_malloc)(n)); add(q, n, RA); return q; }
void *calloc(size_t a, size_t b) { void *q = CALL(R(r_calloc)(a, b)); add(q, a * b, RA); return q; }
void *realloc(void *p, size_t n) { del(p); void *q = CALL(R(r_realloc)(p, n)); add(q, n, RA); return q; }
void free(void *p) { int e = errno; del(p); R(r_free)(p); errno = e; }
void *memalign(size_t a, size_t n) { void *q = CALL(R(r_memalign)(a, n)); add(q, n, RA); return q; }
void *aligned_alloc(size_t a, size_t n) { void *q = CALL(R(r_memalign)(a, n)); add(q, n, RA); return q; }
int posix_memalign(void **r, size_t a, size_t n) { void *q = CALL(R(r_memalign)(a, n)); if (!q) return ENOMEM; add(q, n, RA); *r = q; return 0; }
#define NEW(name, ...) void *name(size_t n, ##__VA_ARGS__) { void *q = CALL(R(r_malloc)(n ? n : 1)); if (!q) abort(); add(q, n, RA); return q; }
NEW(_Znwm) NEW(_Znam) NEW(_ZnwmRKSt9nothrow_t, void *x) NEW(_ZnamRKSt9nothrow_t, void *x)
#define ANEW(name, ...) void *name(size_t n, size_t a, ##__VA_ARGS__) { void *q = CALL(R(r_memalign)(a, n)); if (!q) abort(); add(q, n, RA); return q; }
ANEW(_ZnwmSt11align_val_t) ANEW(_ZnamSt11align_val_t)
#define PG (1u << 23)
struct pg { uintptr_t p; uint64_t h[3]; uint8_t mix[3]; };
struct agg { uint64_t key, bytes; };
#define AG (1u << 18)
static int cls(size_t n) { int b = 0; while (n > (16ull << b) && b < 20) b++; return b; }
static void frame(FILE *f, uintptr_t a) {
    Dl_info d = {0}; if (a) dladdr((void *)a, &d);
    const char *m = d.dli_fname ? strrchr(d.dli_fname, '/') : 0;
    fprintf(f, "%s:%lx:%s", m ? m + 1 : "?", (unsigned long)(a - (uintptr_t)d.dli_fbase), d.dli_sname ? d.dli_sname : "");
}
static void *dump(void *path) {
    in = 1;
    int (*arena)(const void *) = (int (*)(const void *))dlsym(RTLD_DEFAULT, "smash_arena_for");
    struct pg *pt = mmap(0, PG * sizeof *pt, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    struct agg *ag = mmap(0, AG * sizeof *ag, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    for (;;) {
        sleep(5);
        madvise(pt, PG * sizeof *pt, MADV_DONTNEED); madvise(ag, AG * sizeof *ag, MADV_DONTNEED);
        uint64_t pages = 0, mixed[3] = {0}, small = 0, total = 0;
        for (size_t i = 0; i < (size_t)SH * SLOTS; i++) {
            struct ent e = tab[i];
            if (e.p <= 1 || !chains[e.ch].ready) continue;
            total += e.sz;
            int a = arena ? arena((void *)e.p) : -2;
            uint64_t key = 1 + (((uint64_t)e.ch << 24) | ((uint64_t)(a + 2) << 8) | cls(e.sz));
            for (uint32_t s = mx(key) % AG;; s = (s + 1) % AG) { if (!ag[s].key) ag[s].key = key; if (ag[s].key == key) { ag[s].bytes += e.sz; break; } }
            if (e.sz > 2048) continue;
            small += e.sz;
            uint64_t h = 7, hh[3]; for (int l = 0; l < 3; l++) hh[l] = h = mx(h ^ chains[e.ch].f[l]);
            uintptr_t pg = e.p >> 12;
            for (uint32_t s = mx(pg) % PG, k = 0; k < PG; s = (s + 1) % PG, k++) {
                if (!pt[s].p) { pt[s].p = pg; memcpy(pt[s].h, hh, sizeof hh); pages++; break; }
                if (pt[s].p == pg) { for (int l = 0; l < 3; l++) if (pt[s].h[l] != hh[l] && !pt[s].mix[l]) pt[s].mix[l] = 1, mixed[l]++; break; }
            }
        }
        FILE *f = fopen(path, "a"); if (!f) continue;
        fprintf(f, "{\"t\":%ld,\"lost\":%lu,\"total\":%lu,\"small\":%lu,\"pages\":%lu,\"mixed\":[%lu,%lu,%lu],\"live\":[", (long)time(0), (unsigned long)lost,
                (unsigned long)total, (unsigned long)small, (unsigned long)pages, (unsigned long)mixed[0], (unsigned long)mixed[1], (unsigned long)mixed[2]);
        for (uint32_t s = 0, first = 1; s < AG; s++) if (ag[s].bytes > 65536) {
            uint64_t k = ag[s].key - 1; struct chain *c = &chains[k >> 24];
            fprintf(f, "%s[%lu,%d,%d,[", first ? "" : ",", (unsigned long)ag[s].bytes, 16 << (int)(k & 255), (int)((k >> 8) & 0xffff) - 2); first = 0;
            for (int j = 0; j < K; j++) { fprintf(f, j ? ",\"" : "\""); frame(f, c->f[j]); fprintf(f, "\""); }
            fprintf(f, "]]");
        }
        fprintf(f, "]}\n"); fclose(f);
    }
    return 0;
}
__attribute__((constructor)) static void init(void) {
    char *o = getenv("SIZEHIST_OUT"), *w = getenv("SIZEHIST_EXE"), exe[512] = {0};
    if (!o || readlink("/proc/self/exe", exe, 511) < 0 || (w && !strstr(exe, w))) return;
    void *b[4]; backtrace(b, 4);
    chains = mmap(0, CH * sizeof *chains, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    void *m = mmap(0, (size_t)SH * SLOTS * sizeof(struct ent), 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (m == MAP_FAILED) return;
    tab = m;
    pthread_t t; pthread_create(&t, 0, dump, strdup(o)); pthread_detach(t);
}
