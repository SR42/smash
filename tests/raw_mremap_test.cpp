// raw_mremap_test: an mremap smash's mremap interposer never sees.
//
// A raw mremap(MREMAP_MAYMOVE) of a tracked external mapping whose pages
// smash had compressed moved their empty (uffd: MISSING) PTEs to an address
// smash did not track. Under uffd reclaim every compressed page then read
// zero at the new address; under classic reclaim the PROT_NONE pages faulted
// at an unknown address (SIGSEGV). Measured on the x86-64 test host before
// the fix: 256 of 256 compressed pages read zero, for an inline syscall and
// for libc's syscall(SYS_mremap) alike.
//
// Subtests (argv[1]; argv[2] "libc" makes the calls through libc's
// syscall(), which smash interposes, instead of an inline syscall):
//   move      MREMAP_MAYMOVE | MREMAP_FIXED to a reserved address. The pages
//             must read their data at the new address. Then each page is
//             rewritten, compressed again at the new address and must read
//             the new data; a fresh mapping placed at the old address must
//             be left alone.
//   grow      grow where an in-place grow is impossible: MAYMOVE relocates.
//   unmap     raw munmap of compressed pages, a new mapping at the address:
//             it reads zero, and its own data once compressed and restored.
//   shrink    the same with an in-place mremap shrink.
//   pingpong  move the region back and forth for a few seconds, at random
//             moments relative to the compressor, mapping a foreign region
//             at each vacated address; every page must read its data after
//             every move and the foreign regions their own.
//
// From upstream #202. On this branch the calls made through libc's syscall()
// are the wrappers' (linux_syscall_wrappers.cpp, wrappedMapCall). An inline
// system call that moves compressed pages is seen by nobody here (upstream
// learns of it from userfaultfd events of a reclaim mode this branch does not
// have) and ends in SIGSEGV: `move`, `grow` and `pingpong` are registered with
// "libc" only, `unmap` and `shrink` both ways.
//
// Run with LD_PRELOAD=libsmash, SMASH_TRACK_EXTERNAL=1,
// SMASH_COLD_TIMEOUT_SEC=1.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

namespace {
constexpr size_t kPages = 256;
size_t g_page = 4096;
using PageInfoFn = int (*)(const void*, int*, int*, int*);
PageInfoFn g_info = nullptr;
int pageState(const void* p) {   // 2 = COMPRESSED (smash_page_info, exported by libsmash)
    int st = -1;
    return g_info(p, &st, nullptr, nullptr) == 0 ? st : -1;
}
bool g_libc = false;

long rawSyscall6(long n, long a, long b, long c, long d, long e, long f) {
#if defined(__x86_64__)
    long ret;
    register long r10 asm("r10") = d;
    register long r8 asm("r8") = e;
    register long r9 asm("r9") = f;
    asm volatile("syscall"
                 : "=a"(ret)
                 : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                 : "rcx", "r11", "memory");
    return ret;
#elif defined(__aarch64__)
    register long x8 asm("x8") = n;
    register long x0 asm("x0") = a;
    register long x1 asm("x1") = b;
    register long x2 asm("x2") = c;
    register long x3 asm("x3") = d;
    register long x4 asm("x4") = e;
    register long x5 asm("x5") = f;
    asm volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
#else
#error unsupported
#endif
}
// The call under test: inline, or through libc's syscall(). -errno on error.
long sys(long n, long a, long b, long c, long d, long e, long f) {
    if (!g_libc) return rawSyscall6(n, a, b, c, d, e, f);
    const long r = syscall(n, a, b, c, d, e, f);
    return r == -1 ? -errno : r;
}
bool sysErr(long r) { return r < 0 && r > -4096; }
unsigned char* rawMremap(void* old, size_t olen, size_t nlen, int flags, void* to) {
    return reinterpret_cast<unsigned char*>(sys(SYS_mremap, reinterpret_cast<long>(old), static_cast<long>(olen),
                                                static_cast<long>(nlen), flags, reinterpret_cast<long>(to), 0));
}

uint64_t word(size_t i, size_t j, uint64_t gen) { return (i * 0x9E3779B97F4A7C15ULL) ^ (j + 1) ^ (gen << 56); }
void fillPage(unsigned char* b, size_t i, uint64_t gen) {
    auto* w = reinterpret_cast<uint64_t*>(b + i * g_page);
    for (size_t j = 0; j < g_page / 8; ++j) w[j] = word(i, j, gen);
}
int pageCheck(const unsigned char* b, size_t i, uint64_t gen) {  // 0 ok, 1 zero, 2 other
    const auto* w = reinterpret_cast<const uint64_t*>(b + i * g_page);
    bool zero = true, ok = true;
    for (size_t j = 0; j < g_page / 8; ++j) {
        if (w[j]) zero = false;
        if (w[j] != word(i, j, gen)) ok = false;
    }
    return ok ? 0 : zero ? 1 : 2;
}
bool checkAll(const char* what, const unsigned char* b, uint64_t gen) {
    size_t zero = 0, other = 0;
    for (size_t i = 0; i < kPages; ++i) {
        const int c = pageCheck(b, i, gen);
        zero += c == 1;
        other += c == 2;
    }
    if (zero || other) {
        fprintf(stderr, "FAIL [%s]: %zu of %zu pages read zero, %zu wrong\n", what, zero, kPages, other);
        return false;
    }
    return true;
}
double nowSec() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}
size_t compressedCount(const unsigned char* b) {
    size_t n = 0;
    for (size_t i = 0; i < kPages; ++i) n += pageState(b + i * g_page) == 2;
    return n;
}
bool waitCompressed(const char* what, const unsigned char* b, size_t want) {
    const double t0 = nowSec();
    while (compressedCount(b) < want) {
        if (nowSec() - t0 > 30) {
            fprintf(stderr, "FAIL [%s]: only %zu of %zu pages compressed in 30 s\n", what, compressedCount(b), want);
            return false;
        }
        usleep(50 * 1000);
    }
    return true;
}
unsigned char* mapRegion(size_t len) {
    void* p = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? nullptr : static_cast<unsigned char*>(p);
}
// A raw anonymous mapping at `at` (smash does not see it).
unsigned char* foreignAt(void* at, size_t len) {
    const long r = rawSyscall6(SYS_mmap, reinterpret_cast<long>(at), static_cast<long>(len), PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    return sysErr(r) ? nullptr : reinterpret_cast<unsigned char*>(r);
}
bool foreignOk(const unsigned char* f, size_t len, unsigned char v) {
    for (size_t k = 0; k < len; ++k)
        if (f[k] != v) return false;
    return true;
}

int testMove(bool grow) {
    const char* what = grow ? "grow" : "move";
    const size_t len = kPages * g_page;
    unsigned char* b = mapRegion(len);
    if (!b) { perror("mmap"); return 1; }
    // A guard right after it, so an in-place grow is impossible.
    (void)mmap(b + len, g_page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    for (size_t i = 0; i < kPages; ++i) fillPage(b, i, 1);
    if (!waitCompressed(what, b, kPages)) return 1;
    unsigned char* nb;
    if (grow) {
        nb = rawMremap(b, len, 2 * len, MREMAP_MAYMOVE, nullptr);
    } else {
        void* dst = mmap(nullptr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        nb = rawMremap(b, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, dst);
    }
    if (sysErr(reinterpret_cast<long>(nb)) || nb == b) {
        fprintf(stderr, "FAIL [%s]: mremap returned %p\n", what, static_cast<void*>(nb));
        return 1;
    }
    if (!checkAll(what, nb, 1)) return 1;
    // A foreign region where the pages were; then compress the moved pages
    // again at their new address and restore them.
    unsigned char* f = foreignAt(b, len);
    if (f) memset(f, 0x5a, len);
    for (size_t i = 0; i < kPages; ++i) fillPage(nb, i, 2);
    if (grow)  // the new tail: never touched, reads zero
        for (size_t k = len; k < 2 * len; k += g_page)
            if (nb[k] != 0) { fprintf(stderr, "FAIL [grow]: tail not zero\n"); return 1; }
    if (!waitCompressed(what, nb, kPages)) return 1;
    if (!checkAll(what, nb, 2)) return 1;
    if (f && !foreignOk(f, len, 0x5a)) {
        fprintf(stderr, "FAIL [%s]: the mapping placed at the old address was changed\n", what);
        return 1;
    }
    fprintf(stderr, "raw_mremap_test %s%s: PASS\n", what, g_libc ? " (libc syscall)" : "");
    return 0;
}

// A raw munmap (or an in-place mremap shrink) of compressed pages, then a
// new tracked mapping at the same address: smash must not take the new
// pages for the old ones.
int testUnmap(bool shrink) {
    const char* what = shrink ? "shrink" : "unmap";
    const size_t len = kPages * g_page;
    unsigned char* b = mapRegion(2 * len);
    if (!b) { perror("mmap"); return 1; }
    for (size_t i = 0; i < 2 * kPages; ++i) fillPage(b, i, 1);
    if (!waitCompressed(what, b + len, kPages)) return 1;
    long r = shrink ? reinterpret_cast<long>(rawMremap(b, 2 * len, len, 0, nullptr))
                    : sys(SYS_munmap, reinterpret_cast<long>(b + len), static_cast<long>(len), 0, 0, 0, 0);
    if (sysErr(r)) { fprintf(stderr, "FAIL [%s]: errno %ld\n", what, -r); return 1; }
    void* p = mmap(b + len, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p != b + len) { fprintf(stderr, "SKIP [%s]: could not map at the old address\n", what); return 77; }
    unsigned char* nb = b + len;
    for (size_t i = 0; i < kPages; ++i)
        if (pageCheck(nb, i, 0) != 1) {
            fprintf(stderr, "FAIL [%s]: page %zu of the new mapping is not zero\n", what, i);
            return 1;
        }
    for (size_t i = 0; i < kPages; ++i) fillPage(nb, i, 3);
    if (!waitCompressed(what, nb, kPages)) return 1;
    if (!checkAll(what, nb, 3)) return 1;
    fprintf(stderr, "raw_mremap_test %s%s: PASS\n", what, g_libc ? " (libc syscall)" : "");
    return 0;
}

int testPingPong() {
    const size_t len = kPages * g_page;
    unsigned char* a = mapRegion(len);
    if (!a) { perror("mmap"); return 1; }
    static uint64_t gen[kPages];
    for (size_t i = 0; i < kPages; ++i) fillPage(a, i, gen[i] = 1);
    if (!waitCompressed("pingpong", a, kPages / 2)) return 1;
    unsigned char* cur = a;
    unsigned char* foreign[64] = {};
    int nf = 0;
    unsigned seed = 12345;
    auto rnd = [&] { seed = seed * 1103515245 + 12345; return seed >> 16; };
    size_t moves = 0, max_comp = 0;
    const double t0 = nowSec();
    while (nowSec() - t0 < 8) {
        void* dst = mmap(nullptr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        unsigned char* nb = rawMremap(cur, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, dst);
        if (sysErr(reinterpret_cast<long>(nb))) {
            fprintf(stderr, "FAIL [pingpong]: mremap errno %ld\n", -reinterpret_cast<long>(nb));
            return 1;
        }
        ++moves;
        // Something else at the vacated address, as a later mmap would.
        if (nf < 64) {
            if (unsigned char* f = foreignAt(cur, len)) {
                memset(f, 0xa0 + nf % 16, len);
                foreign[nf++] = f;
            }
        }
        cur = nb;
        const size_t c = compressedCount(cur);
        if (c > max_comp) max_comp = c;
        // Touch only a few pages per move, so the rest go cold and are
        // compressed (and their snapshot / reclaim / restore race the moves).
        for (int k = 0; k < 4; ++k) {
            const size_t i = rnd() % kPages;
            const int r = pageCheck(cur, i, gen[i]);
            if (r) {
                fprintf(stderr, "FAIL [pingpong]: page %zu read %s after %zu moves\n", i, r == 1 ? "zero" : "wrong data",
                        moves);
                return 1;
            }
            if (rnd() % 4 == 0) fillPage(cur, i, ++gen[i]);
        }
        usleep(rnd() % 40000);  // 0-40 ms: land anywhere in a tick
    }
    for (size_t i = 0; i < kPages; ++i)
        if (const int r = pageCheck(cur, i, gen[i])) {
            fprintf(stderr, "FAIL [pingpong]: page %zu read %s at the end (%zu moves)\n", i,
                    r == 1 ? "zero" : "wrong data", moves);
            return 1;
        }
    for (int k = 0; k < nf; ++k)
        if (!foreignOk(foreign[k], len, static_cast<unsigned char>(0xa0 + k % 16))) {
            fprintf(stderr, "FAIL [pingpong]: foreign mapping %d was changed\n", k);
            return 1;
        }
    fprintf(stderr, "raw_mremap_test pingpong%s: PASS (%zu moves, up to %zu pages compressed at a move)\n",
            g_libc ? " (libc syscall)" : "", moves, max_comp);
    return 0;
}
}  // namespace

int main(int argc, char** argv) {
    g_page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    g_info = reinterpret_cast<PageInfoFn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!g_info) { fprintf(stderr, "FAIL: not running under libsmash (smash_page_info not found)\n"); return 1; }
    const char* mode = argc > 1 ? argv[1] : "move";
    g_libc = argc > 2 && !std::strcmp(argv[2], "libc");
    if (!std::strcmp(mode, "move")) return testMove(false);
    if (!std::strcmp(mode, "grow")) return testMove(true);
    if (!std::strcmp(mode, "pingpong")) return testPingPong();
    if (!std::strcmp(mode, "unmap")) return testUnmap(false);
    if (!std::strcmp(mode, "shrink")) return testUnmap(true);
    fprintf(stderr, "usage: raw_mremap_test move|grow|unmap|shrink|pingpong [libc]\n");
    return 2;
}
