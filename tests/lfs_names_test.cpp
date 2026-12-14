// lfs_names_test.cpp - the large-file names of functions smash wraps.
//
// This branch's (2026-12-14). glibc gives the same function two names where
// a 32-bit system has two functions: pread and pread64, preadv and preadv64,
// getrlimit and getrlimit64, and so on. A program built with
// -D_FILE_OFFSET_BITS=64 calls the second name (the headers redirect it),
// and so does one that names it outright: Python, git, SQLite as the
// distributions build it, libuv. libsmash defined only the first, so for
// those programs the wrapper did not exist: a pread64 into a buffer that had
// been compressed returned EFAULT (SQLite: "disk I/O error"), and so did the
// rest. The other way round for prlimit: libsmash had prlimit64 and not
// prlimit.
//
// One block, every page of it compressed, then one call per name with its
// buffer (or its path) on pages of its own, 64 pages from the next one's.
// Every name is called by its symbol (an asm label), whatever the feature
// macros of this build say. The buffers and descriptors are prepared before
// the wait: a write is what keeps a page from being compressed.
//
// Not here: fstatvfs64. glibc fills its structure itself, in user mode, from
// an fstatfs into a buffer of its own; nothing of the caller's is handed to
// the kernel.
//
// Exit 0 on success, 1 on failure, 77 where smash's interface is missing.
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <initializer_list>
#include <sys/resource.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

extern "C" {
ssize_t x_pread64(int, void*, size_t, long) __asm__("pread64");
ssize_t x_pwrite64(int, const void*, size_t, long) __asm__("pwrite64");
ssize_t x_preadv64(int, const struct iovec*, int, long) __asm__("preadv64");
ssize_t x_pwritev64(int, const struct iovec*, int, long) __asm__("pwritev64");
ssize_t x_preadv64v2(int, const struct iovec*, int, long, int) __asm__("preadv64v2");
ssize_t x_pwritev64v2(int, const struct iovec*, int, long, int) __asm__("pwritev64v2");
int x_getrlimit64(int, struct rlimit*) __asm__("getrlimit64");
int x_setrlimit64(int, const struct rlimit*) __asm__("setrlimit64");
int x_prlimit(pid_t, int, const struct rlimit*, struct rlimit*) __asm__("prlimit");
int x_statvfs64(const char*, struct statvfs*) __asm__("statvfs64");
int x_fstatfs64(int, struct statfs*) __asm__("fstatfs64");
}

namespace {

using PageInfoFn = int (*)(const void*, int*, int*, int*);
using HintFn = void (*)(void*, size_t);
PageInfoFn g_info;
HintFn g_cold;

constexpr size_t kPage = 4096;
constexpr int kCompressed = 2;
constexpr size_t kStride = 64 * kPage;   // from one call's pages to the next's
constexpr size_t kIo = 3 * kPage;        // a read or a write: three pages
constexpr int kCalls = 12;

int g_failures = 0;

double now() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

int stateOf(const void* p) {
    int st = -1, cold = 0, rc = 0;
    return g_info(p, &st, &cold, &rc) == 0 ? st : -1;
}

// The file's byte at `off`, and what a buffer that is written out holds.
unsigned char fileByte(size_t off) { return static_cast<unsigned char>((off / 16) * 7 + 3); }
unsigned char outByte(size_t off) { return static_cast<unsigned char>((off / 16) * 5 + 1); }

// Every page of [p, p+len) is compressed at this moment: the call that
// follows meets what the test is about.
bool cold(const void* p, size_t len, const char* name) {
    for (size_t o = 0; o < len; o += kPage) {
        const int st = stateOf(static_cast<const char*>(p) + o);
        if (st != kCompressed) {
            std::printf("FAIL: %s: its page %zu is in state %d before the call, not compressed\n", name,
                        o / kPage, st);
            ++g_failures;
            return false;
        }
    }
    return true;
}

void result(const char* name, bool ok, long ret, int err, const char* what) {
    if (ok) {
        std::printf("  %-12s ok\n", name);
        return;
    }
    std::printf("FAIL: %s returned %ld (%s): %s\n", name, ret, ret < 0 ? std::strerror(err) : "no error", what);
    ++g_failures;
}

bool holdsFile(const char* buf) {
    for (size_t i = 0; i < kIo; ++i)
        if (static_cast<unsigned char>(buf[i]) != fileByte(i)) return false;
    return true;
}

// The first three pages of `fd` are what a written buffer holds. Read into
// memory that is not smash's.
bool fileHoldsOut(int fd) {
    static char back[kIo];
    if (pread(fd, back, kIo, 0) != static_cast<ssize_t>(kIo)) return false;
    for (size_t i = 0; i < kIo; ++i)
        if (static_cast<unsigned char>(back[i]) != outByte(i)) return false;
    return true;
}

int tempFile(char* path_out) {
    std::strcpy(path_out, "/tmp/smash_lfs_names_XXXXXX");
    return mkstemp(path_out);
}

}  // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    g_info = reinterpret_cast<PageInfoFn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    g_cold = reinterpret_cast<HintFn>(dlsym(RTLD_DEFAULT, "smash_hint_cold"));
    if (!g_info || !g_cold) {
        std::printf("FAIL: smash_page_info or smash_hint_cold not found: no libsmash in this process\n");
        return 1;
    }

    const size_t len = kCalls * kStride + kStride;
    char* const block = static_cast<char*>(malloc(len));
    if (!block || stateOf(block) < 0) {
        std::printf("FAIL: a block of %zu bytes is not on pages smash manages\n", len);
        return 1;
    }
    auto at = [&](int call) { return block + kStride / 2 + static_cast<size_t>(call) * kStride; };

    // Everything the calls need, before the wait.
    for (size_t i = 0; i < len; ++i) block[i] = static_cast<char>((i / 64) & 0x7f);
    char src_path[64], dst_path[4][64];
    const int src = tempFile(src_path);
    int dst[4];
    for (int i = 0; i < 4; ++i) dst[i] = tempFile(dst_path[i]);
    if (src < 0 || dst[0] < 0 || dst[1] < 0 || dst[2] < 0 || dst[3] < 0) {
        std::printf("FAIL: mkstemp: %s\n", std::strerror(errno));
        return 1;
    }
    {
        static char content[kIo];
        for (size_t i = 0; i < kIo; ++i) content[i] = static_cast<char>(fileByte(i));
        if (write(src, content, kIo) != static_cast<ssize_t>(kIo)) {
            std::printf("FAIL: writing the source file: %s\n", std::strerror(errno));
            return 1;
        }
    }
    // Calls 1, 3, 5 write their buffers out; 7 and 9 hand limits in; 10 is a path.
    for (int call : {1, 3, 5})
        for (size_t i = 0; i < kIo; ++i) at(call)[i] = static_cast<char>(outByte(i));
    struct rlimit ref{};
    getrlimit(RLIMIT_NOFILE, &ref);
    std::memcpy(at(7), &ref, sizeof(ref));
    std::memcpy(at(9), &ref, sizeof(ref));
    std::strcpy(at(10), "/tmp");

    g_cold(block, len);
    const double t0 = now();
    for (;;) {
        size_t done = 0;
        for (size_t o = 0; o < len; o += kPage) done += stateOf(block + o) == kCompressed;
        if (done == len / kPage) break;
        if (now() - t0 > 40.0) {
            std::printf("FAIL: %zu of %zu pages compressed after 40 s\n", done, len / kPage);
            return 1;
        }
        usleep(50 * 1000);
    }
    std::printf("  %zu pages compressed\n", len / kPage);

    // 0: pread64
    if (cold(at(0), kIo, "pread64")) {
        errno = 0;
        const ssize_t r = x_pread64(src, at(0), kIo, 0);
        const int e = errno;
        result("pread64", r == static_cast<ssize_t>(kIo) && holdsFile(at(0)), r, e, "not the file's three pages");
    }
    // 1: pwrite64
    if (cold(at(1), kIo, "pwrite64")) {
        errno = 0;
        const ssize_t r = x_pwrite64(dst[0], at(1), kIo, 0);
        const int e = errno;
        result("pwrite64", r == static_cast<ssize_t>(kIo) && fileHoldsOut(dst[0]), r, e, "the file does not hold the buffer");
    }
    // 2: preadv64
    if (cold(at(2), kIo, "preadv64")) {
        const struct iovec iov = {at(2), kIo};
        errno = 0;
        const ssize_t r = x_preadv64(src, &iov, 1, 0);
        const int e = errno;
        result("preadv64", r == static_cast<ssize_t>(kIo) && holdsFile(at(2)), r, e, "not the file's three pages");
    }
    // 3: pwritev64
    if (cold(at(3), kIo, "pwritev64")) {
        const struct iovec iov = {at(3), kIo};
        errno = 0;
        const ssize_t r = x_pwritev64(dst[1], &iov, 1, 0);
        const int e = errno;
        result("pwritev64", r == static_cast<ssize_t>(kIo) && fileHoldsOut(dst[1]), r, e, "the file does not hold the buffer");
    }
    // 4: preadv64v2
    if (cold(at(4), kIo, "preadv64v2")) {
        const struct iovec iov = {at(4), kIo};
        errno = 0;
        const ssize_t r = x_preadv64v2(src, &iov, 1, 0, 0);
        const int e = errno;
        result("preadv64v2", r == static_cast<ssize_t>(kIo) && holdsFile(at(4)), r, e, "not the file's three pages");
    }
    // 5: pwritev64v2
    if (cold(at(5), kIo, "pwritev64v2")) {
        const struct iovec iov = {at(5), kIo};
        errno = 0;
        const ssize_t r = x_pwritev64v2(dst[2], &iov, 1, 0, 0);
        const int e = errno;
        result("pwritev64v2", r == static_cast<ssize_t>(kIo) && fileHoldsOut(dst[2]), r, e, "the file does not hold the buffer");
    }
    // 6: getrlimit64
    if (cold(at(6), sizeof(struct rlimit), "getrlimit64")) {
        errno = 0;
        const int r = x_getrlimit64(RLIMIT_NOFILE, reinterpret_cast<struct rlimit*>(at(6)));
        const int e = errno;
        result("getrlimit64", r == 0 && std::memcmp(at(6), &ref, sizeof(ref)) == 0, r, e, "not the limit");
    }
    // 7: setrlimit64
    if (cold(at(7), sizeof(struct rlimit), "setrlimit64")) {
        errno = 0;
        const int r = x_setrlimit64(RLIMIT_NOFILE, reinterpret_cast<const struct rlimit*>(at(7)));
        const int e = errno;
        result("setrlimit64", r == 0, r, e, "the limit it has was refused");
    }
    // 8: prlimit, the old limit out
    if (cold(at(8), sizeof(struct rlimit), "prlimit (out)")) {
        errno = 0;
        const int r = x_prlimit(0, RLIMIT_NOFILE, nullptr, reinterpret_cast<struct rlimit*>(at(8)));
        const int e = errno;
        result("prlimit out", r == 0 && std::memcmp(at(8), &ref, sizeof(ref)) == 0, r, e, "not the limit");
    }
    // 9: prlimit, the new limit in
    if (cold(at(9), sizeof(struct rlimit), "prlimit (in)")) {
        errno = 0;
        const int r = x_prlimit(0, RLIMIT_NOFILE, reinterpret_cast<const struct rlimit*>(at(9)), nullptr);
        const int e = errno;
        result("prlimit in", r == 0, r, e, "the limit it has was refused");
    }
    // 10: statvfs64, the path
    if (cold(at(10), 8, "statvfs64")) {
        struct statvfs sv{};
        errno = 0;
        const int r = x_statvfs64(at(10), &sv);
        const int e = errno;
        result("statvfs64", r == 0 && sv.f_bsize != 0, r, e, "no answer for /tmp");
    }
    // 11: fstatfs64
    if (cold(at(11), sizeof(struct statfs), "fstatfs64")) {
        errno = 0;
        const int r = x_fstatfs64(src, reinterpret_cast<struct statfs*>(at(11)));
        const int e = errno;
        result("fstatfs64", r == 0 && reinterpret_cast<struct statfs*>(at(11))->f_bsize != 0, r, e, "no answer");
    }

    close(src);
    unlink(src_path);
    for (int i = 0; i < 4; ++i) {
        close(dst[i]);
        unlink(dst_path[i]);
    }
    free(block);
    if (g_failures) {
        std::printf("%d of %d calls failed\n", g_failures, kCalls);
        return 1;
    }
    std::printf("PASS\n");
    return 0;
}
