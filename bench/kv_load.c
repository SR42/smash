// Closed-loop RESP load generator for bench_malloc_contrast.py.
//
// Unlike redis-benchmark / memtier defaults, values are JSON-like records with
// varied sizes and mixed-entropy fields (not one repeated byte, not pure random
// text), every GET is verified, and updates change a value's size, so the
// server frees and allocates while most of its heap is cold.
//
//   kv_load <port> fill  <keys> <conns>
//   kv_load <port> serve <keys> <conns> <secs> <get%> <zipf|hot|uniform> <seed>
//
// serve: the rest of the operations are SETs with a new version (new size).
// zipf: YCSB-style scrambled Zipfian, theta 0.99 (hot keys scattered over the
// heap). hot: 95% of requests to the last 5% of the keys loaded. Prints one
// line: ops, ops_s, p50_us, p99_us, p999_us, misses, bad.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <math.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { MAXV = 4096, BUF = 1 << 16, NB = 64 * 32 };
static int port, conns, secs, getpct, fill;
static long keys;
static const char* dist = "zipf";
static uint64_t seed0 = 1;
static double zetan, zeta_eta, zeta_alpha;
static const double theta = 0.99;

static uint64_t mix(uint64_t x) {
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL; x ^= x >> 33; return x;
}
static uint64_t rnd(uint64_t* s) { *s += 0x9e3779b97f4a7c15ULL; return mix(*s); }
static double frnd(uint64_t* s) { return (rnd(s) >> 11) * 0x1.0p-53; }
static uint64_t now_ns(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

static const char* W[] = {"error", "pending", "shipped", "customer", "invoice", "retry",
    "region", "address", "delivered", "account", "warehouse", "priority", "returned", "active"};

// Record for (key, version). Size 100..~3500 bytes, skewed small.
static int mkval(char* b, long key, uint32_t ver) {
    uint64_t s = mix((uint64_t)key * 1000003u + ver);
    double u = frnd(&s);
    int want = 100 + (int)(3000.0 * u * u * u);
    int n = sprintf(b, "{\"id\":%ld,\"ver\":%u,\"uuid\":\"%016llx%016llx\",\"ts\":%llu,\"log\":[",
                    key, ver, (unsigned long long)rnd(&s), (unsigned long long)rnd(&s),
                    1700000000ULL + rnd(&s) % 90000000ULL);
    while (n < want)
        n += sprintf(b + n, "{\"st\":\"%s\",\"who\":\"%s\",\"n\":%llu,\"amt\":%.2f},",
                     W[rnd(&s) % 14], W[rnd(&s) % 14], (unsigned long long)(rnd(&s) % 1000000),
                     (double)(rnd(&s) % 1000000) / 100.0);
    return n + sprintf(b + n, "null]}");
}
static int checkval(const char* v, int n, long key) {
    long k; unsigned ver; char tmp[MAXV + 256];
    char head[64]; int h = n < 63 ? n : 63;
    memcpy(head, v, (size_t)h); head[h] = 0;
    if (sscanf(head, "{\"id\":%ld,\"ver\":%u,", &k, &ver) != 2 || k != key) return 0;
    return mkval(tmp, key, ver) == n && memcmp(tmp, v, (size_t)n) == 0;
}

static long pick(uint64_t* s) {
    if (*dist == 'u') return (long)(rnd(s) % (uint64_t)keys);
    if (*dist == 'h') {
        long hot = keys / 20 ? keys / 20 : 1;
        return rnd(s) % 100 < 95 ? keys - 1 - (long)(rnd(s) % (uint64_t)hot)
                                 : (long)(rnd(s) % (uint64_t)keys);
    }
    double u = frnd(s), uz = u * zetan;
    long r = uz < 1 ? 0 : uz < 1 + pow(0.5, theta) ? 1
           : (long)((double)keys * pow(zeta_eta * u - zeta_eta + 1, zeta_alpha));
    if (r >= keys) r = keys - 1;
    return (long)(mix((uint64_t)r + 77) % (uint64_t)keys);
}

typedef struct { int id; uint64_t ops, miss, bad; uint32_t h[NB]; } T;
static int bucket(uint64_t us10) {  // log2 with 32 sub-buckets, unit 0.1 us
    if (us10 < 32) return (int)us10;
    int e = 63 - __builtin_clzll(us10);
    int b = (e - 4) * 32 + (int)((us10 >> (e - 5)) & 31);
    return b < NB ? b : NB - 1;
}
static double unbucket(int b) {
    if (b < 32) return b / 10.0;
    int e = b / 32 + 4; return (double)((32ULL + (uint64_t)(b % 32)) << (e - 5)) / 10.0;
}
static void die(const char* m) { fprintf(stderr, "kv_load: %s\n", m); exit(1); }
static void sendall(int fd, const char* b, size_t n) {
    while (n) { ssize_t k = write(fd, b, n); if (k <= 0) die("write"); b += k; n -= (size_t)k; }
}
// One reply into buf; bulk payload at *v, length returned (-1 nil, 0 status).
static int reply(int fd, char* buf, char** v) {
    size_t n = 0; char* e;
    for (;;) {
        ssize_t k = read(fd, buf + n, BUF - 1 - n);
        if (k <= 0) die("server closed the connection");
        n += (size_t)k; buf[n] = 0;
        if (!(e = strstr(buf, "\r\n"))) continue;
        if (*buf == '-') die(buf);
        if (*buf != '$') return 0;
        long len = atol(buf + 1);
        if (len < 0) return -1;
        size_t need = (size_t)(e + 2 - buf) + (size_t)len + 2;
        if (need > BUF - 1) die("reply too large");
        if (n >= need) { *v = e + 2; return (int)len; }
    }
}
static int mkset(char* q, long k, uint32_t ver) {
    char key[32], v[MAXV + 256]; int kl = sprintf(key, "rec:%ld", k), vl = mkval(v, k, ver);
    int n = sprintf(q, "*3\r\n$3\r\nSET\r\n$%d\r\n%s\r\n$%d\r\n", kl, key, vl);
    memcpy(q + n, v, (size_t)vl); memcpy(q + n + vl, "\r\n", 2);
    return n + vl + 2;
}
static void* run(void* a) {
    T* t = a; char *q = malloc(BUF), *r = malloc(BUF), *v = NULL;
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (void*)&sa, sizeof sa)) die("connect");
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (fill) {  // key ranges in order, one per connection
        long lo = keys * t->id / conns, hi = keys * (t->id + 1) / conns;
        for (long k = lo; k < hi; ++k) {
            sendall(fd, q, (size_t)mkset(q, k, 0)); reply(fd, r, &v); t->ops++;
        }
        return NULL;
    }
    uint64_t s = mix(seed0 * 7919 + (uint64_t)t->id), end = now_ns() + (uint64_t)secs * 1000000000ULL, t0;
    while ((t0 = now_ns()) < end) {
        long k = pick(&s); int get = (int)(rnd(&s) % 100) < getpct, n;
        if (get) {
            char key[32]; int kl = sprintf(key, "rec:%ld", k);
            n = sprintf(q, "*2\r\n$3\r\nGET\r\n$%d\r\n%s\r\n", kl, key);
        } else n = mkset(q, k, (uint32_t)rnd(&s));
        t0 = now_ns();
        sendall(fd, q, (size_t)n);
        int len = reply(fd, r, &v);
        t->h[bucket((now_ns() - t0) / 100)]++; t->ops++;
        if (get) { if (len < 0) t->miss++; else if (!checkval(v, len, k)) t->bad++; }
    }
    return NULL;
}
int main(int c, char** v) {
    if (c < 5) die("usage: port fill|serve keys conns [secs get% dist seed]");
    port = atoi(v[1]); fill = !strcmp(v[2], "fill"); keys = atol(v[3]); conns = atoi(v[4]);
    if (!fill) {
        if (c < 9) die("serve needs secs get% dist seed");
        secs = atoi(v[5]); getpct = atoi(v[6]); dist = v[7]; seed0 = strtoull(v[8], 0, 10);
        double z2 = 1 + pow(0.5, theta);
        for (long i = 1; i <= keys; ++i) zetan += pow((double)i, -theta);
        zeta_alpha = 1 / (1 - theta);
        zeta_eta = (1 - pow(2.0 / (double)keys, 1 - theta)) / (1 - z2 / zetan);
    }
    T* ts = calloc((size_t)conns, sizeof *ts); pthread_t* p = calloc((size_t)conns, sizeof *p);
    uint64_t t0 = now_ns();
    for (int i = 0; i < conns; ++i) { ts[i].id = i; if (pthread_create(&p[i], 0, run, &ts[i])) die("thread"); }
    uint64_t ops = 0, miss = 0, bad = 0, cum = 0; static uint64_t h[NB];
    for (int i = 0; i < conns; ++i) {
        pthread_join(p[i], 0); ops += ts[i].ops; miss += ts[i].miss; bad += ts[i].bad;
        for (int b = 0; b < NB; ++b) h[b] += ts[i].h[b];
    }
    double el = (double)(now_ns() - t0) / 1e9, q[3] = {0, 0, 0}, f[3] = {.5, .99, .999};
    for (int b = 0, j = 0; b < NB && !fill; ++b) {
        cum += h[b];
        while (j < 3 && (double)cum >= f[j] * (double)ops && ops) q[j++] = unbucket(b);
    }
    printf("ops=%llu ops_s=%.0f p50_us=%.1f p99_us=%.1f p999_us=%.1f misses=%llu bad=%llu\n",
           (unsigned long long)ops, (double)ops / el, q[0], q[1], q[2],
           (unsigned long long)miss, (unsigned long long)bad);
    return bad ? 3 : 0;
}
