// Preloaded ahead of <allocator>:libsmash by bench_app_contrast.py. libsmash
// exports strdup & co. (from its own heap) and jemalloc / mimalloc do not, so
// without this the program would free smash's strings with the other allocator.
//   cc -O2 -shared -fPIC -fno-builtin -o strdup_shim.so strdup_shim.c
#include <errno.h>
#include <stdlib.h>
#include <string.h>
char* strndup(const char* s, size_t n) {
    size_t k = strnlen(s, n);
    char* p = malloc(k + 1);
    if (p) { memcpy(p, s, k); p[k] = 0; }
    return p;
}
char* strdup(const char* s) { return strndup(s, strlen(s)); }
void* reallocarray(void* p, size_t n, size_t m) {
    size_t t;
    if (__builtin_mul_overflow(n, m, &t)) { errno = ENOMEM; return NULL; }
    return realloc(p, t);
}
