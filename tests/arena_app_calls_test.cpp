// What an application does with system calls to memory it got from malloc,
// once smash has compressed it.
//
// A compressed page is inaccessible and its frame is gone; its contents are
// in smash's store. The kernel knows none of that, so a call that acts on
// the page acts on an empty one:
//
//   mprotect(PROT_READ)             the page becomes readable and reads zero
//   mprotect(PROT_READ|PROT_WRITE)  the same, writable
//   madvise(MADV_DONTNEED)          nothing to drop; the next access is a
//                                   fault, and smash restores the old
//                                   contents the caller threw away
//   mlock, mlock2                   ENOMEM: the page cannot be faulted in
//
// Measured before the fix on an 8 MiB block with every page compressed, in
// both malloc modes: 2048 of 2048 pages wrong for each of the first three,
// and errno 12 from mlock. With the fix each wrapper brings the range back
// first (as smash_hint_hot does: quietly, not as a fault).
//
// Every block is waited into the state COMPRESSED before its call; a wait
// that times out fails the test. Run preloaded. mlock and mlock2 lock as much
// of their block as RLIMIT_MEMLOCK allows (half the limit, at most the
// block); with less than a page allowed they are not run and the test says
// so and exits 77 once everything else has passed.
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

namespace {

constexpr size_t kPage = 4096;
constexpr size_t kLen = 8u << 20;
constexpr size_t kPages = kLen / kPage;

using PageInfoFn = int (*)(const void*, int*, int*, int*);
PageInfoFn g_info;
int g_failures = 0;

#define FAIL(...) do { fprintf(stderr, "FAIL " __VA_ARGS__); fprintf(stderr, "\n"); ++g_failures; } while (0)

// "syscall" as the first argument: the calls are made through libc's
// syscall(), which is libsmash's own function and used to pass them straight
// to the kernel (the same pages wrong as before the wrappers).
bool g_via_syscall = false;
int appMprotect(void* a, size_t n, int prot) {
    return g_via_syscall ? static_cast<int>(syscall(SYS_mprotect, a, n, prot)) : mprotect(a, n, prot);
}
int appMadvise(void* a, size_t n, int advice) {
    return g_via_syscall ? static_cast<int>(syscall(SYS_madvise, a, n, advice)) : madvise(a, n, advice);
}

double nowSec() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

size_t compressedPages(const char* p) {
    size_t n = 0;
    for (size_t o = 0; o < kLen; o += kPage) {
        int st = 0, cold = 0, rc = 0;
        if (g_info(p + o, &st, &cold, &rc) == 0 && st == 2) ++n;
    }
    return n;
}

unsigned char want(size_t page, unsigned seed) { return static_cast<unsigned char>(((page + seed) & 0xff) | 1); }

// A page-aligned 8 MiB stretch of a malloc'd block, every page filled.
char* block(unsigned seed, void** raw) {
    *raw = malloc(kLen + kPage);
    if (!*raw) { perror("malloc"); exit(1); }
    char* p = reinterpret_cast<char*>((reinterpret_cast<uintptr_t>(*raw) + kPage - 1) & ~(uintptr_t{kPage} - 1));
    for (size_t i = 0; i < kPages; ++i) memset(p + i * kPage, want(i, seed), kPage);
    return p;
}

// Pages whose every byte is not the fill value.
size_t wrongPages(const char* p, unsigned seed) {
    size_t n = 0;
    for (size_t i = 0; i < kPages; ++i) {
        const unsigned char w = want(i, seed);
        for (size_t j = 0; j < kPage; ++j)
            if (static_cast<unsigned char>(p[i * kPage + j]) != w) { ++n; break; }
    }
    return n;
}

size_t nonZeroPages(const char* p) {
    size_t n = 0;
    for (size_t i = 0; i < kPages; ++i)
        for (size_t j = 0; j < kPage; ++j)
            if (p[i * kPage + j]) { ++n; break; }
    return n;
}

}  // namespace

int main(int argc, char** argv) {
    g_via_syscall = argc > 1 && !strcmp(argv[1], "syscall");
    g_info = reinterpret_cast<PageInfoFn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!g_info) {
        fprintf(stderr, "FAIL not running under libsmash (smash_page_info not found)\n");
        return 1;
    }
    enum { kRo, kRw, kPurge, kLock, kLock2, kBlocks };
    const char* const name[kBlocks] = {"mprotect(PROT_READ)", "mprotect(RW)", "madvise(MADV_DONTNEED)",
                                       "mlock", "mlock2"};
    void* raw[kBlocks];
    char* p[kBlocks];
    for (int i = 0; i < kBlocks; ++i) p[i] = block(static_cast<unsigned>(i + 1), &raw[i]);
    {
        int st = 0, cold = 0, rc = 0;
        if (g_info(p[0], &st, &cold, &rc) != 0) {
            // The block is not in the arena (SMASH_VM_GIB too small for the test?).
            fprintf(stderr, "FAIL the block is not a page smash manages\n");
            return 1;
        }
    }
    const double t0 = nowSec();
    for (;;) {
        size_t done = 0;
        for (int i = 0; i < kBlocks; ++i) done += compressedPages(p[i]) == kPages;
        if (done == kBlocks) break;
        if (nowSec() - t0 > 60) {
            for (int i = 0; i < kBlocks; ++i)
                fprintf(stderr, "  block %d: %zu of %zu pages compressed\n", i, compressedPages(p[i]), kPages);
            fprintf(stderr, "FAIL the blocks were not compressed within 60 s\n");
            return 1;
        }
        usleep(100 * 1000);
    }

    // mprotect(PROT_READ): the contents are there, and after going back to
    // read-write the block can be written.
    if (appMprotect(p[kRo], kLen, PROT_READ) != 0) FAIL("[%s]: errno=%d", name[kRo], errno);
    if (size_t n = wrongPages(p[kRo], kRo + 1)) FAIL("[%s]: %zu of %zu pages wrong", name[kRo], n, kPages);
    if (appMprotect(p[kRo], kLen, PROT_READ | PROT_WRITE) != 0) FAIL("[%s]: back to RW errno=%d", name[kRo], errno);
    memset(p[kRo], 0x5c, kLen);
    for (size_t i = 0; i < kLen; i += kPage)
        if (p[kRo][i] != 0x5c) { FAIL("[%s]: write after it lost at page %zu", name[kRo], i / kPage); break; }

    // mprotect to what the pages already are.
    if (appMprotect(p[kRw], kLen, PROT_READ | PROT_WRITE) != 0) FAIL("[%s]: errno=%d", name[kRw], errno);
    if (size_t n = wrongPages(p[kRw], kRw + 1)) FAIL("[%s]: %zu of %zu pages wrong", name[kRw], n, kPages);

    // madvise(MADV_DONTNEED): zero, as the kernel gives it for private
    // anonymous memory, and no page is left compressed (a copy kept would be
    // restored over what is written next).
    if (appMadvise(p[kPurge], kLen, MADV_DONTNEED) != 0) FAIL("[%s]: errno=%d", name[kPurge], errno);
    if (size_t n = compressedPages(p[kPurge])) FAIL("[%s]: %zu pages still compressed", name[kPurge], n);
    if (size_t n = nonZeroPages(p[kPurge])) FAIL("[%s]: %zu of %zu pages not zero", name[kPurge], n, kPages);
    for (size_t i = 0; i < kPages; ++i) memset(p[kPurge] + i * kPage, want(i, 77), kPage);
    if (size_t n = wrongPages(p[kPurge], 77)) FAIL("[%s]: %zu pages wrong after being written again", name[kPurge], n);

    // mlock, mlock2: the call succeeds and the contents are there.
    rlimit rl{};
    size_t lock_len = kLen;
    if (geteuid() != 0 && getrlimit(RLIMIT_MEMLOCK, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY &&
        rl.rlim_cur / 2 < kLen)
        lock_len = static_cast<size_t>(rl.rlim_cur / 2) & ~(kPage - 1);
    if (lock_len) {
        if (mlock(p[kLock], lock_len) != 0) FAIL("[%s]: errno=%d (%zu bytes)", name[kLock], errno, lock_len);
        if (size_t n = wrongPages(p[kLock], kLock + 1)) FAIL("[%s]: %zu of %zu pages wrong", name[kLock], n, kPages);
        munlock(p[kLock], lock_len);
        if (mlock2(p[kLock2], lock_len, 0) != 0) FAIL("[%s]: errno=%d (%zu bytes)", name[kLock2], errno, lock_len);
        if (size_t n = wrongPages(p[kLock2], kLock2 + 1)) FAIL("[%s]: %zu of %zu pages wrong", name[kLock2], n, kPages);
        munlock(p[kLock2], lock_len);
    }

    for (int i = 0; i < kBlocks; ++i) free(raw[i]);
    if (g_failures) return 1;
    if (!lock_len) {
        fprintf(stderr, "arena_app_calls_test: skipped: mlock not run (RLIMIT_MEMLOCK=%llu); the rest passed\n",
                static_cast<unsigned long long>(rl.rlim_cur));
        return 77;
    }
    fprintf(stderr, "arena_app_calls_test: PASSED (%zu bytes locked)\n", lock_len);
    return 0;
}
