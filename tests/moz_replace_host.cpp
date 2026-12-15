// moz_replace_host.cpp - a stand-in for Firefox's mozjemalloc replace-malloc
// contract (memory/build/replace_malloc.h), to test smash's replace_init
// (src/integrations/moz_replace_malloc.inc) without a Firefox build.
//
// Like Firefox on Linux, this EXECUTABLE defines malloc/free/... itself, so it
// wins symbol lookup over an LD_PRELOAD'd libsmash and every library's malloc
// lands here. Each entry calls through a table that starts out pointing at the
// host's own allocator (glibc's __libc_* with a tagged header, so a pointer
// the host did not allocate is detected). At first use the host calls the weak
// replace_init(table, bridge) if some loaded object defines it -- exactly what
// mozjemalloc's init does.
//
// Asserts (run under LD_PRELOAD=libsmash.so):
//   * replace_init ran and replaced the ten malloc slots; the slots after them
//     (jemalloc_* in the real table) are untouched;
//   * every pointer the host handed out comes back to the host, and no smash
//     pointer ever reaches the host's free (tag check aborts);
//   * full mode: the test's allocations are served by smash (host serves none
//     of them; the dynamic linker's own go to the host);
//     large-only: sizes <= 16 KiB go to the host, and so does the band from
//     there to the compressible size (1 MiB), which large-only leaves with
//     the system allocator on this branch; from 1 MiB on they are smash's;
//   * data survives realloc across the small/large threshold in both directions.
// SMASH_MOZ_REPLACE=0: replace_init declines, the host serves everything.
//
// From upstream #176. Two things differ here. The band, as above (upstream
// expected every size over 16 KiB from smash). And the host blocks still live
// at the end: the loader allocates a block per thread (_dl_allocate_tls, 336
// bytes) with the process's malloc, which is the host's wherever smash does
// not serve small sizes, and this branch starts every compressor thread up
// to its cap at the start (16 or 17 of them on 8 CPUs, more on a larger
// host). Upstream allowed 16 live blocks in all; here it is one per thread
// and 8 more.
//
// And one check is this branch's: in full mode a stdio stream's buffer is
// the host's. smash leaves those buffers to the system allocator (glibc
// fills them with a read() of its own, which nothing retries on a compressed
// page), and tells them by the allocation's caller. Through the table the
// caller it sees is the real one only because the host's malloc jumps into
// the table and does not call it, as mozjemalloc's does in a release build;
// this file is compiled -O2 for that. A host that calls gives every
// allocation one call site: the buffers are smash's again, and so is the
// loss of data.
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <initializer_list>
#include <unistd.h>

#include <sys/mman.h>

extern "C" void replace_init(void* table, void** bridge) __attribute__((weak));

namespace {

constexpr uint64_t kTag = 0x686f73745f6d656dULL;  // "host_mem"
constexpr size_t kHdr = 32;                       // keeps 16/32-byte alignment

struct Table {
    void* (*malloc)(size_t);
    void* (*calloc)(size_t, size_t);
    void* (*realloc)(void*, size_t);
    void (*free)(void*);
    void* (*memalign)(size_t, size_t);
    int (*posix_memalign)(void**, size_t, size_t);
    void* (*aligned_alloc)(size_t, size_t);
    void* (*valloc)(size_t);
    size_t (*malloc_usable_size)(void*);
    size_t (*malloc_good_size)(size_t);
    // Stand-ins for the jemalloc_* / moz_arena_* slots that follow.
    void* sentinel[4];
};

std::atomic<long> host_allocs{0}, host_frees{0};

void die(const char* m) {
    (void)!write(2, m, strlen(m));
    _exit(3);
}

// Host allocator: one mmap per block, header [tag][size][base][length] just
// below the user pointer. mmap-backed like mozjemalloc (whose chunks are
// mmap'd), and deliberately NOT glibc: libsmash exports __libc_malloc & co.,
// so a host built on them would call back into smash.
void* h_alloc(size_t align, size_t n) {
    if (align < kHdr) align = kHdr;
    size_t len = (n + align + kHdr + 4095) & ~size_t{4095};
    void* m = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) return nullptr;
    char* base = static_cast<char*>(m);
    uintptr_t u = (reinterpret_cast<uintptr_t>(base) + kHdr + align - 1) & ~(uintptr_t)(align - 1);
    char* user = reinterpret_cast<char*>(u);
    auto* h = reinterpret_cast<uint64_t*>(user - kHdr);
    h[0] = kTag;
    h[1] = n;
    h[2] = reinterpret_cast<uint64_t>(base);
    h[3] = len;
    host_allocs.fetch_add(1, std::memory_order_relaxed);
    return user;
}
uint64_t* hdr(void* p) {
    auto* h = reinterpret_cast<uint64_t*>(static_cast<char*>(p) - kHdr);
    if (h[0] != kTag) {
        char buf[96];
        int n = snprintf(buf, sizeof(buf), "pointer %p (tag %llx)\n", p,
                         static_cast<unsigned long long>(h[0]));
        if (n > 0) (void)!write(2, buf, static_cast<size_t>(n));
        void* bt[32];
        backtrace_symbols_fd(bt, backtrace(bt, 32), 2);
        die("FAIL: host allocator got a pointer it did not allocate\n");
    }
    return h;
}
void h_free(void* p) {
    if (!p) return;
    uint64_t* h = hdr(p);
    h[0] = 0;
    host_frees.fetch_add(1, std::memory_order_relaxed);
    munmap(reinterpret_cast<void*>(h[2]), h[3]);
}
void* h_malloc(size_t n) { return h_alloc(16, n); }
void* h_calloc(size_t c, size_t n) {
    if (n && c > SIZE_MAX / n) return nullptr;
    void* p = h_alloc(16, c * n);
    if (p) memset(p, 0, c * n);
    return p;
}
size_t h_usable(void* p) { return p ? hdr(p)[1] : 0; }
void* h_realloc(void* p, size_t n) {
    if (!p) return h_malloc(n);
    size_t old = h_usable(p);
    void* q = h_malloc(n);
    if (q) { memcpy(q, p, old < n ? old : n); h_free(p); }
    return q;
}
void* h_memalign(size_t a, size_t n) { return h_alloc(a, n); }
int h_posix_memalign(void** out, size_t a, size_t n) {
    if (a < sizeof(void*) || (a & (a - 1)) != 0) return EINVAL;
    void* p = h_alloc(a, n);
    if (!p) return ENOMEM;
    *out = p;
    return 0;
}
void* h_aligned_alloc(size_t a, size_t n) { return h_alloc(a, n); }
void* h_valloc(size_t n) { return h_alloc(4096, n); }
size_t h_good_size(size_t n) { return n; }

Table g_table = {h_malloc, h_calloc, h_realloc, h_free, h_memalign, h_posix_memalign,
                 h_aligned_alloc, h_valloc, h_usable, h_good_size,
                 {(void*)0x11, (void*)0x22, (void*)0x33, (void*)0x44}};
std::atomic<int> g_init{0};
bool g_replaced = false;

inline Table& T() {
    if (g_init.load(std::memory_order_acquire) != 2) {
        int z = 0;
        if (g_init.compare_exchange_strong(z, 1)) {
            if (replace_init) {
                void* bridge = nullptr;
                replace_init(&g_table, &bridge);
            }
            g_replaced = g_table.malloc != h_malloc;
            g_init.store(2, std::memory_order_release);
        } else {
            while (g_init.load(std::memory_order_acquire) != 2) {}
        }
    }
    return g_table;
}

}  // namespace

// The executable's malloc family: what every library in the process binds to.
// Default visibility: the project builds with -fvisibility=hidden, and a
// hidden definition would not be exported, so libraries would not bind here.
#pragma GCC visibility push(default)
void* g_first_caller = nullptr;  // who ran the host's init (reported in main)
extern "C" {
void* malloc(size_t n) {
    if (!g_first_caller) g_first_caller = __builtin_return_address(0);
    return T().malloc(n);
}
void* calloc(size_t c, size_t n) { return T().calloc(c, n); }
void* realloc(void* p, size_t n) { return T().realloc(p, n); }
void free(void* p) { T().free(p); }
void* memalign(size_t a, size_t n) { return T().memalign(a, n); }
int posix_memalign(void** o, size_t a, size_t n) { return T().posix_memalign(o, a, n); }
void* aligned_alloc(size_t a, size_t n) { return T().aligned_alloc(a, n); }
void* valloc(size_t n) { return T().valloc(n); }
size_t malloc_usable_size(void* p) { return T().malloc_usable_size(p); }
}
#pragma GCC visibility pop

static int failures = 0;
#define CHECK(c, ...) do { if (!(c)) { std::printf("FAIL: " __VA_ARGS__); std::printf("\n"); ++failures; } } while (0)

static void fill(void* p, size_t n, unsigned seed) {
    auto* b = static_cast<unsigned char*>(p);
    for (size_t i = 0; i < n; ++i) b[i] = static_cast<unsigned char>(seed + i * 7);
}
static bool same(const void* p, size_t n, unsigned seed) {
    auto* b = static_cast<const unsigned char*>(p);
    for (size_t i = 0; i < n; ++i) if (b[i] != static_cast<unsigned char>(seed + i * 7)) return false;
    return true;
}

// Threads of this process: each has a block of the loader's.
static long threadCount() {
    long n = 0;
    if (DIR* d = opendir("/proc/self/task")) {
        while (dirent* e = readdir(d)) n += e->d_name[0] != '.';
        closedir(d);
    }
    return n;
}

int main() {
    free(malloc(1));  // trigger init
    const char* lo_env = std::getenv("SMASH_LARGE_ONLY");
    const bool large_only = lo_env && lo_env[0] == '1';
    const char* off = std::getenv("SMASH_MOZ_REPLACE");
    const bool expect_replaced = !(off && off[0] == '0');
    std::printf("replaced=%d expect=%d large_only=%d\n", g_replaced, expect_replaced, large_only);
    {
        Dl_info di{};
        if (g_first_caller && dladdr(g_first_caller, &di))
            std::printf("first malloc caller: %s (%s)\n", di.dli_sname ? di.dli_sname : "?",
                        di.dli_fname ? di.dli_fname : "?");
    }
    CHECK(g_replaced == expect_replaced, "replace_init installed=%d, expected %d", g_replaced, expect_replaced);
    CHECK(g_table.sentinel[0] == (void*)0x11 && g_table.sentinel[3] == (void*)0x44,
          "slots after the malloc group were modified");

    const size_t sizes[] = {1, 24, 200, 4096, 16384, 16385, 100000, 1u << 20, 9u << 20};
    constexpr int kRounds = 64;
    long a0 = host_allocs.load();
    long small_host = 0, band_host = 0, large_host = 0;
    void* ptrs[kRounds][sizeof(sizes) / sizeof(sizes[0])];
    for (int r = 0; r < kRounds; ++r) {
        for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
            long before = host_allocs.load();
            void* p = (r & 1) ? calloc(1, sizes[i]) : malloc(sizes[i]);
            CHECK(p != nullptr, "alloc %zu", sizes[i]);
            if (host_allocs.load() != before)
                (sizes[i] <= 16384 ? small_host : sizes[i] < (1u << 20) ? band_host : large_host)++;
            fill(p, sizes[i] < 4096 ? sizes[i] : 4096, static_cast<unsigned>(r * 31 + i));
            ptrs[r][i] = p;
        }
    }
    for (int r = 0; r < kRounds; ++r)
        for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
            CHECK(same(ptrs[r][i], sizes[i] < 4096 ? sizes[i] : 4096, static_cast<unsigned>(r * 31 + i)),
                  "data size %zu round %d", sizes[i], r);
            CHECK(malloc_usable_size(ptrs[r][i]) >= sizes[i], "usable_size %zu", sizes[i]);
            free(ptrs[r][i]);
        }
    std::printf("host served: small=%ld band=%ld large=%ld (of %d, %d and %d)\n", small_host,
                band_host, large_host, kRounds * 5, kRounds * 2, kRounds * 2);
    if (!expect_replaced) {
        CHECK(small_host == kRounds * 5 && band_host == kRounds * 2 && large_host == kRounds * 2,
              "host should serve everything when declined");
    } else if (large_only) {
        CHECK(small_host == kRounds * 5, "large-only: small sizes should go to the host");
        CHECK(band_host == kRounds * 2,
              "large-only: sizes under the compressible one should go to the host");
        CHECK(large_host == 0, "large-only: large sizes should go to smash");
    } else {
        // The test's own allocations only: what the dynamic linker allocates
        // (a DTV, a TLS block, at a lazy binding inside this loop) is the
        // system allocator's by design, and that is the host here (RtldText,
        // from upstream #182).
        CHECK(small_host == 0 && band_host == 0 && large_host == 0,
              "full mode: host served %ld of the test's allocations", small_host + band_host + large_host);
        (void)a0;
    }

    // realloc across the 16 KiB threshold, both directions, preserving data.
    for (int r = 0; r < 32; ++r) {
        size_t n = 100;
        void* p = malloc(n);
        fill(p, n, static_cast<unsigned>(r));
        const size_t steps[] = {20000, 2u << 20, 3000, 64, 50000, 10};
        for (size_t s : steps) {
            size_t keep = n < s ? n : s;
            p = realloc(p, s);
            CHECK(p && same(p, keep, static_cast<unsigned>(r)), "realloc %zu -> %zu", n, s);
            fill(p, s, static_cast<unsigned>(r));
            n = s;
        }
        free(p);
    }
    // A stream's buffer comes from the host and goes back to it, in full
    // mode too (see the head of this file). The FILE itself is an ordinary
    // block: smash's in full mode, the host's otherwise.
    {
        const long al = host_allocs.load(), fr = host_frees.load();
        FILE* f = fopen("/proc/self/stat", "r");
        char line[64] = {0};
        CHECK(f && fgets(line, sizeof(line), f) && line[0] != 0, "reading a stream");
        const long got = host_allocs.load() - al;
        if (f) fclose(f);
        const long back = host_frees.load() - fr;
        const long want = (expect_replaced && !large_only) ? 1 : 2;
        std::printf("stream: host blocks=%ld freed=%ld (want %ld)\n", got, back, want);
        CHECK(got == want && back == want,
              "a stream took %ld host blocks and gave back %ld, expected %ld", got, back, want);
    }
    // Aligned family.
    for (size_t a : {16, 64, 4096, 65536}) {
        void* p = nullptr;
        CHECK(posix_memalign(&p, a, 5000) == 0 && (reinterpret_cast<uintptr_t>(p) % a) == 0,
              "posix_memalign %zu", a);
        free(p);
        void* q = aligned_alloc(a, 3 * a);
        CHECK(q && (reinterpret_cast<uintptr_t>(q) % a) == 0, "aligned_alloc %zu", a);
        free(q);
    }
    void* bad = nullptr;
    CHECK(posix_memalign(&bad, 3, 64) == EINVAL, "posix_memalign(3) should be EINVAL");

    long live = host_allocs.load() - host_frees.load();
    std::printf("host allocs=%ld frees=%ld\n", host_allocs.load(), host_frees.load());
    // Blocks that last as long as the process: the loader's block for each
    // thread, and a handful (a stdio buffer, libstdc++'s exception pool).
    const long threads = threadCount();
    std::printf("host live blocks=%ld threads=%ld\n", live, threads);
    CHECK(live >= 0 && live < threads + 8, "host live blocks=%ld with %ld threads (misrouted or leaked frees)",
          live, threads);
    if (failures) { std::printf("%d failure(s)\n", failures); return 1; }
    std::puts("PASS");
    return 0;
}
