// raw_discard_test: a discard smash's madvise interposer never sees.
//
// The Go runtime frees heap memory with RAW madvise(MADV_DONTNEED) syscalls
// (and Go 1.26 then treats the span as zeroed). On a page smash held
// compressed the zap was a no-op (the page was already MISSING / PROT_NONE)
// and the next access restored the OLD contents: go-ycsb read stale heap
// metadata ("found pointer to free object", "marked free object in span").
//
// From upstream #200. Upstream learns of an inline discard from a userfaultfd
// event of a reclaim mode this branch does not have, so here:
//
//   libc       the discard goes through libc's syscall(), which is libsmash's.
//              A compressed external region; every other page is discarded and
//              must read zero, the rest their data. Then the discarded pages
//              are rewritten, compressed again and must read the new data.
//   untracked  built as a fake Go executable (raw_discard_go_test has a
//              .go.buildinfo section), inline discards: a mapping made by the
//              executable's own code is never tracked, so never compressed,
//              and a discarded page reads zero. With "libc" as well the
//              mapping is made with syscall(SYS_mmap).
//
// An inline discard in any other program is not covered.
//
// Run with LD_PRELOAD=libsmash, SMASH_TRACK_EXTERNAL=1,
// SMASH_COLD_TIMEOUT_SEC=1.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifdef RAW_DISCARD_FAKE_GO
// What smash looks for to recognize a Go executable.
__attribute__((section(".go.buildinfo"), used)) static const char kGoBuildInfo[32] = "\xff Go buildinf:";
#endif

namespace {

constexpr size_t kPages = 256;
size_t g_page = 4096;
using PageInfoFn = int (*)(const void*, int*, int*, int*);
PageInfoFn g_info = nullptr;
bool g_libc = false;       // discard through syscall()
bool g_map_libc = false;   // untracked: map through syscall()
int pageState(const void* p) {   // 2 = COMPRESSED (smash_page_info, exported by libsmash)
    int st = -1;
    return g_info(p, &st, nullptr, nullptr) == 0 ? st : -1;
}

uint64_t word(size_t i, unsigned gen, size_t j) { return (uint64_t{gen} << 48) ^ (i * 0x9E3779B97F4A7C15ULL) ^ j; }
void fillPage(unsigned char* b, size_t i, unsigned gen) {
    auto* w = reinterpret_cast<uint64_t*>(b + i * g_page);
    for (size_t j = 0; j < g_page / 8; ++j) w[j] = word(i, gen, j);
}
bool pageIs(const unsigned char* b, size_t i, unsigned gen) {
    const auto* w = reinterpret_cast<const uint64_t*>(b + i * g_page);
    for (size_t j = 0; j < g_page / 8; ++j)
        if (w[j] != word(i, gen, j)) return false;
    return true;
}
bool pageZero(const unsigned char* b, size_t i) {
    const auto* w = reinterpret_cast<const uint64_t*>(b + i * g_page);
    for (size_t j = 0; j < g_page / 8; ++j)
        if (w[j]) return false;
    return true;
}
double nowSec() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}
size_t compressedCount(const unsigned char* b, size_t step, size_t first) {
    size_t n = 0;
    for (size_t i = first; i < kPages; i += step) n += pageState(b + i * g_page) == 2;
    return n;
}
// Wait until the pages first, first+step, ... are all compressed.
bool waitCompressed(const unsigned char* b, size_t step, size_t first, double secs) {
    const size_t want = (kPages - first + step - 1) / step;
    const double t0 = nowSec();
    while (compressedCount(b, step, first) < want) {
        if (nowSec() - t0 > secs) return false;
        usleep(100 * 1000);
    }
    return true;
}
// An inline syscall, as the Go runtime makes it: neither libc's madvise nor
// its syscall() (both of which smash interposes) sees it. rawDontneed goes
// through syscall() in the `libc` subtest.
long rawSyscall3(long n, long a, long b, long c) {
#if defined(__x86_64__)
    long ret;
    asm volatile("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return ret;
#elif defined(__aarch64__)
    register long x8 asm("x8") = n;
    register long x0 asm("x0") = a;
    register long x1 asm("x1") = b;
    register long x2 asm("x2") = c;
    asm volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
#else
    return syscall(n, a, b, c);
#endif
}
long rawDontneed(void* p, size_t len) {
    if (g_libc) return syscall(SYS_madvise, p, len, MADV_DONTNEED);
    return rawSyscall3(SYS_madvise, reinterpret_cast<long>(p), static_cast<long>(len), MADV_DONTNEED);
}

int testDiscard() {
    auto* b = static_cast<unsigned char*>(
        mmap(nullptr, kPages * g_page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (b == MAP_FAILED) { perror("mmap"); return 1; }
    for (size_t i = 0; i < kPages; ++i) fillPage(b, i, 1);
    if (!waitCompressed(b, 1, 0, 30)) {
        fprintf(stderr, "FAIL [libc]: only %zu of %zu pages compressed in 30 s\n", compressedCount(b, 1, 0), kPages);
        return 1;
    }
    for (size_t i = 0; i < kPages; i += 2)
        if (rawDontneed(b + i * g_page, g_page) != 0) { perror("madvise"); return 1; }
    size_t stale = 0, lost = 0;
    for (size_t i = 0; i < kPages; ++i) {
        if (i % 2 == 0) stale += !pageZero(b, i);
        else lost += !pageIs(b, i, 1);
    }
    if (stale || lost) {
        fprintf(stderr, "FAIL [libc]: after a raw DONTNEED of %zu compressed pages, %zu read old data instead of "
                        "zero; %zu untouched pages wrong\n", kPages / 2, stale, lost);
        return 1;
    }
    // Rewrite the discarded pages; they must compress again and keep the new data.
    for (size_t i = 0; i < kPages; i += 2) fillPage(b, i, 2);
    if (!waitCompressed(b, 2, 0, 30)) {
        fprintf(stderr, "FAIL [libc]: rewritten pages never compressed again (%zu of %zu)\n",
                compressedCount(b, 2, 0), kPages / 2);
        return 1;
    }
    for (size_t i = 0; i < kPages; ++i)
        if (!pageIs(b, i, i % 2 == 0 ? 2 : 1)) {
            fprintf(stderr, "FAIL [libc]: page %zu wrong after the rewrite and recompression\n", i);
            return 1;
        }
    munmap(b, kPages * g_page);
    fprintf(stderr, "raw_discard_test: libc PASSED\n");
    return 0;
}

int testUntracked() {
    const size_t len = kPages * g_page;
    auto* b = static_cast<unsigned char*>(
        g_map_libc ? reinterpret_cast<void*>(syscall(SYS_mmap, nullptr, len, PROT_READ | PROT_WRITE,
                                                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0))
                   : mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (b == MAP_FAILED) { perror("mmap"); return 1; }
    for (size_t i = 0; i < kPages; ++i) fillPage(b, i, 1);
    const bool comp = waitCompressed(b, 1, 0, 8);  // smash compresses a tracked region in ~3 s
    for (size_t i = 0; i < kPages; i += 2) rawDontneed(b + i * g_page, g_page);
    size_t stale = 0;
    for (size_t i = 0; i < kPages; i += 2) stale += !pageZero(b, i);
    if (comp || stale) {
        fprintf(stderr, "FAIL [untracked]: a Go executable's own mapping was %s; %zu of %zu "
                        "raw-discarded pages read old data\n",
                comp ? "compressed" : "not compressed", stale, kPages / 2);
        return 1;
    }
    munmap(b, kPages * g_page);
    fprintf(stderr, "raw_discard_test: untracked PASSED\n");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    g_page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    g_info = reinterpret_cast<PageInfoFn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!g_info) {
        fprintf(stderr, "FAIL: not running under libsmash (smash_page_info not found)\n");
        return 1;
    }
    const char* which = argc > 1 ? argv[1] : "libc";
    if (!std::strcmp(which, "libc")) { g_libc = true; return testDiscard(); }
    g_map_libc = argc > 2 && !std::strcmp(argv[2], "libc");
    if (!std::strcmp(which, "untracked")) return testUntracked();
    fprintf(stderr, "usage: %s libc|untracked [libc]\n", argv[0]);
    return 2;
}
