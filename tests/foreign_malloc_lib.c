// foreign_malloc_lib.c — a small malloc replacement that behaves like
// jemalloc where it matters to libsmash loaded behind it
// (LD_PRELOAD="libforeign_malloc.so libsmash.so"; foreign_malloc_test.c):
//   - it calls mmap / munmap with its own lock held;
//   - it registers its fork handlers at its first malloc, before any library's
//     constructor runs, and its prepare handler takes that lock;
//   - it does not define strdup, strndup, reallocarray, pvalloc, cfree or the
//     sized frees;
//   - free() of a block it did not allocate is fatal (with a message).
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define API __attribute__((visibility("default")))
#define MAGIC 0xf0e1d2c3b4a59687ull
#define MMAP_MIN (64 * 1024)

struct hdr {        // right before every block
    uint64_t magic;
    size_t usable;
    void* base;     // of the mapping, or of the arena slot
    size_t mapped;  // 0: an arena slot of class cls
    size_t cls, pad;
};
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int registered;
static void* freelist[32];
static char *bump, *bump_end;

static void prepare(void) { pthread_mutex_lock(&lock); }
static void release(void) { pthread_mutex_unlock(&lock); }
static void child(void) { pthread_mutex_init(&lock, NULL); }

static void die(const char* m) {
    if (write(2, m, strlen(m)) < 0) {}
    _exit(99);
}

static void* get(size_t align, size_t n) {
    if (!__atomic_exchange_n(&registered, 1, __ATOMIC_ACQ_REL)) pthread_atfork(prepare, release, child);
    if (align < 16) align = 16;
    const size_t need = n + sizeof(struct hdr) + align;
    if (need < n) { errno = ENOMEM; return NULL; }
    void* base;
    size_t mapped = 0, cls = 0;
    pthread_mutex_lock(&lock);
    if (need >= MMAP_MIN) {
        mapped = (need + 4095) & ~(size_t)4095;
        base = mmap(NULL, mapped, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (base == MAP_FAILED) base = NULL;
    } else {
        while (((size_t)32 << cls) < need) ++cls;
        base = freelist[cls];
        if (base) {
            freelist[cls] = *(void**)base;
        } else {
            const size_t sz = (size_t)32 << cls;
            if ((size_t)(bump_end - bump) < sz) {
                bump = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (bump == MAP_FAILED) { bump = bump_end = NULL; }
                else bump_end = bump + (1 << 20);
            }
            base = bump;
            if (base) bump += sz;
        }
    }
    pthread_mutex_unlock(&lock);
    if (!base) { errno = ENOMEM; return NULL; }
    char* p = (char*)(((uintptr_t)base + sizeof(struct hdr) + align - 1) & ~(uintptr_t)(align - 1));
    struct hdr* h = (struct hdr*)p - 1;
    const size_t total = mapped ? mapped : (size_t)32 << cls;
    *h = (struct hdr){MAGIC, (size_t)((char*)base + total - p), base, mapped, cls, 0};
    return p;
}
static struct hdr* owned(void* p) {
    struct hdr* h = (struct hdr*)p - 1;
    if (((uintptr_t)p & 15) || h->magic != MAGIC) die("FAIL: free/realloc of a block another allocator made\n");
    return h;
}

API void* malloc(size_t n) { return get(16, n); }
API void free(void* p) {
    if (!p) return;
    struct hdr h = *owned(p);
    ((struct hdr*)p - 1)->magic = 0;
    pthread_mutex_lock(&lock);
    if (h.mapped) {
        munmap(h.base, h.mapped);
    } else {
        *(void**)h.base = freelist[h.cls];
        freelist[h.cls] = h.base;
    }
    pthread_mutex_unlock(&lock);
}
API void* calloc(size_t a, size_t b) {
    size_t n;
    if (__builtin_mul_overflow(a, b, &n)) { errno = ENOMEM; return NULL; }
    void* p = get(16, n);
    if (p) memset(p, 0, n);
    return p;
}
API void* realloc(void* p, size_t n) {
    if (!p) return get(16, n);
    struct hdr* h = owned(p);
    if (n <= h->usable) return p;
    void* q = get(16, n);
    if (q) { memcpy(q, p, h->usable); free(p); }
    return q;
}
API int posix_memalign(void** out, size_t align, size_t n) {
    void* p = get(align, n);
    if (!p) return ENOMEM;
    *out = p;
    return 0;
}
API void* memalign(size_t align, size_t n) { return get(align, n); }
API void* aligned_alloc(size_t align, size_t n) { return get(align, n); }
API void* valloc(size_t n) { return get(4096, n); }
API size_t malloc_usable_size(void* p) { return p ? owned(p)->usable : 0; }
