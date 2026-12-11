// uffd_publish_race_test.cpp — an app's MADV_FREE before smash turns
// userfaultfd mode on must not leave MISSING pages in a registered range.
//
// In uffd mode every MISSING page of a range registered with smash's uffd
// must be mapped (the zero page at least): a kernel-mode access to a MISSING
// one fails with EFAULT (UFFD_FEATURE_SIGBUS + UFFD_USER_MODE_ONLY) instead of
// faulting it in. The madvise wrapper therefore turns MADV_FREE of tracked
// pages into MADV_DONTNEED and zero-fills them (a lazily freed page the
// kernel reclaims later becomes MISSING at an unknowable time), but only
// once the uffd fd was published. A MADV_FREE before that (uffdInit runs in
// libsmash's constructor; libuffd_publish_race_early.so's constructor runs
// first) stayed lazy, the compressor then registered the region, and the
// kernel's reclaim of those pages left them MISSING for good. Fixed: FREE
// becomes DONTNEED until smash knows it will never register a uffd
// (vm::g_uffd_off).
//
// The test waits for the region to be registered (smaps VmFlags "um"),
// reclaims what is lazily freed (MADV_PAGEOUT stands in for memory
// pressure), then has the kernel write every page with a raw read(2) from
// /dev/zero (raw: smash's read() wrapper touches the buffer from user mode
// first, which hides the hole; glibc's stdio, io_uring, a Go or Rust runtime
// do not go through it). Any EFAULT fails. Exits 77 where smash does not run
// in uffd mode.
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif

extern "C" {
extern std::atomic<int> uffd_race_ready;
extern void* uffd_race_block;
extern size_t uffd_race_len;
}

namespace {
constexpr size_t kPage = 4096;

// read(2) straight to the kernel: no libc, no smash wrapper.
long rawRead(int fd, void* buf, size_t n) {
#if defined(__x86_64__)
    long ret;
    asm volatile("syscall" : "=a"(ret) : "a"(static_cast<long>(SYS_read)), "D"(static_cast<long>(fd)), "S"(buf), "d"(n)
                 : "rcx", "r11", "memory");
    return ret;
#elif defined(__aarch64__)
    register long x8 asm("x8") = SYS_read;
    register long x0 asm("x0") = fd;
    register long x1 asm("x1") = reinterpret_cast<long>(buf);
    register long x2 asm("x2") = static_cast<long>(n);
    asm volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
#else
#error "uffd_publish_race_test: add a raw read for this architecture"
#endif
}

bool uffdPresent() {
    DIR* d = opendir("/proc/self/fd");
    if (!d) return false;
    bool found = false;
    char path[64], link[128];
    while (dirent* e = readdir(d)) {
        snprintf(path, sizeof path, "/proc/self/fd/%s", e->d_name);
        const ssize_t n = readlink(path, link, sizeof link - 1);
        if (n > 0) {
            link[n] = 0;
            if (strstr(link, "userfaultfd")) found = true;
        }
    }
    closedir(d);
    return found;
}

// The smaps entry of the mapping that contains `addr`: its LazyFree (kB) and
// whether its VmFlags carry "um" (registered for uffd MISSING faults).
bool smapsOf(const void* addr, long* lazy_kb, bool* um) {
    FILE* f = fopen("/proc/self/smaps", "r");
    if (!f) return false;
    char line[512];
    const unsigned long want = reinterpret_cast<unsigned long>(addr);
    bool in = false, found = false;
    while (fgets(line, sizeof line, f)) {
        unsigned long lo = 0, hi = 0;
        if (line[0] != ' ' && sscanf(line, "%lx-%lx ", &lo, &hi) == 2) {
            if (in) break;
            in = lo <= want && want < hi;
            continue;
        }
        if (!in) continue;
        found = true;
        long v = 0;
        if (sscanf(line, "LazyFree: %ld kB", &v) == 1) *lazy_kb = v;
        if (strncmp(line, "VmFlags:", 8) == 0) *um = strstr(line, " um") != nullptr;
    }
    fclose(f);
    return found;
}

int presentPages(const char* p, size_t len) {
    const int pm = open("/proc/self/pagemap", O_RDONLY);
    if (pm < 0) return -1;
    int present = 0;
    for (size_t off = 0; off < len; off += kPage) {
        uint64_t e = 0;
        if (pread(pm, &e, sizeof e, static_cast<off_t>((reinterpret_cast<uintptr_t>(p + off) / kPage) * 8)) == 8)
            present += static_cast<int>((e >> 63) & 1);
    }
    close(pm);
    return present;
}
}  // namespace

int main() {
    if (!uffd_race_ready.load() || !uffd_race_block) {
        fprintf(stderr, "FAIL: the early thread did not set up its region\n");
        return 1;
    }
    if (!uffdPresent()) {
        fprintf(stderr, "uffd_publish_race: smash is not in userfaultfd mode; skipping\n");
        return 77;
    }
    char* p = static_cast<char*>(uffd_race_block);
    const size_t len = uffd_race_len;
    const size_t pages = len / kPage;

    // Wait for the compressor to register the region (its first ticks).
    long lazy = -1;
    bool um = false;
    for (int i = 0; i < 400 && !um; ++i) {
        if (!smapsOf(p, &lazy, &um)) { fprintf(stderr, "FAIL: region not in smaps\n"); return 1; }
        if (!um) usleep(50 * 1000);
    }
    if (!um) {
        fprintf(stderr, "FAIL: the region was never registered with smash's uffd (is SMASH_TRACK_EXTERNAL off?)\n");
        return 1;
    }
    fprintf(stderr, "uffd_publish_race: region registered with smash's uffd, LazyFree %ld kB\n", lazy);
    if (syscall(SYS_madvise, p, len, MADV_PAGEOUT) != 0)
        fprintf(stderr, "  MADV_PAGEOUT: errno %d (%s)\n", errno, strerror(errno));
    smapsOf(p, &lazy, &um);
    fprintf(stderr, "  after MADV_PAGEOUT: LazyFree %ld kB, %d of %zu pages present\n", lazy, presentPages(p, len), pages);

    const int z = open("/dev/zero", O_RDONLY);
    if (z < 0) { perror("open /dev/zero"); return 1; }
    size_t bad = 0;
    for (size_t off = 0; off < len; off += kPage) {
        const long r = rawRead(z, p + off, kPage);
        if (r != static_cast<long>(kPage)) {
            if (bad < 4)
                fprintf(stderr, "  page %zu (%p): read(2) = %ld%s\n", off / kPage, static_cast<void*>(p + off), r,
                        r == -EFAULT ? " (EFAULT)" : "");
            ++bad;
        }
    }
    close(z);
    if (bad) {
        fprintf(stderr, "FAIL: %zu of %zu pages MISSING in smash's uffd range: kernel writes into them fail\n", bad,
                pages);
        return 1;
    }
    for (size_t off = 0; off < len; ++off)
        if (p[off] != 0) { fprintf(stderr, "FAIL: byte %zu not zero after read(2) from /dev/zero\n", off); return 1; }
    fprintf(stderr, "uffd_publish_race: OK (%zu pages, kernel writes succeeded)\n", pages);
    return 0;
}
