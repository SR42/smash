// The reclaim of a compressed page at vm.max_map_count.
//
// In the default mode a compressed page keeps its frame (state
// COMPRESSED_SHADOW, read-only) until the reclaim phase has seen it
// unwritten; then the phase makes it PROT_NONE and drops the frame. A change
// of protection that splits a mapping needs a free slot in the process's
// map, and at vm.max_map_count the kernel refuses it (ENOMEM). The phase did
// not look at the result: the frame was dropped while the page was still
// readable, and from then on the page read zero, with no fault and so with
// no restore. test_external_patterns' vmacap case lost a page that way under
// UBSan with three instances running; nothing in the arena's own tests gets
// the reclaim to the cap, because the VMA guard stops it first.
//
// Here the guard is off (SMASH_VMA_MARGIN far below zero) and the reclaim is
// late (SMASH_DEFERRED_RECLAIM_DELAY=12 ticks), so the test can fill the map
// while every page of a block is in shadow:
//
//   1. a 4 MiB malloc'd block is filled and left until all its pages are
//      COMPRESSED_SHADOW;
//   2. the map is filled (a reservation with every other page made readable)
//      until the kernel refuses one more split;
//   3. after the delay the reclaim tries the block's first run, which needs
//      a split: every page must still read what was written.
//
// Without the check the first run's pages read zero. Exit 77: the map limit
// is above 1 048 576 (filling it takes too long), or the reclaim found a
// free slot after all (no page of the block went back to ACTIVE and none is
// wrong), so the refusal the test is about did not happen.
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

namespace {

constexpr size_t kPage = 4096;
constexpr size_t kLen = 4u << 20;
constexpr size_t kPages = kLen / kPage;
constexpr int kDelaySec = 12;   // SMASH_DEFERRED_RECLAIM_DELAY in the registration

using PageInfoFn = int (*)(const void*, int*, int*, int*);
PageInfoFn g_info;

double nowSec() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

long readLong(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) return -1;
    long v = -1;
    if (fscanf(f, "%ld", &v) != 1) v = -1;
    fclose(f);
    return v;
}

long vmaCount() {
    const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    long n = 0;
    static char b[65536];
    ssize_t r;
    while ((r = read(fd, b, sizeof(b))) > 0)
        for (ssize_t k = 0; k < r; ++k) n += b[k] == '\n';
    close(fd);
    return n;
}

// Pages of the block in each state (PageState's values, 0..5).
void states(const char* p, size_t out[6]) {
    for (int k = 0; k < 6; ++k) out[k] = 0;
    for (size_t o = 0; o < kLen; o += kPage) {
        int st = 0, cold = 0, rc = 0;
        if (g_info(p + o, &st, &cold, &rc) == 0 && st >= 0 && st < 6) ++out[st];
    }
}

unsigned char want(size_t page) { return static_cast<unsigned char>((page & 0xff) | 1); }

size_t wrongPages(const char* p, size_t* first) {
    size_t n = 0;
    for (size_t i = 0; i < kPages; ++i) {
        const unsigned char w = want(i);
        for (size_t j = 0; j < kPage; ++j)
            if (static_cast<unsigned char>(p[i * kPage + j]) != w) {
                if (n++ == 0) *first = i;
                break;
            }
    }
    return n;
}

void onAlarm(int) {
    static const char m[] = "FAIL: timed out (an access that never comes back?)\n";
    (void)!write(2, m, sizeof(m) - 1);
    _exit(1);
}

}  // namespace

int main() {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    g_info = reinterpret_cast<PageInfoFn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!g_info) {
        fprintf(stderr, "FAIL: not running under libsmash (smash_page_info not found)\n");
        return 1;
    }
    const long cap = readLong("/proc/sys/vm/max_map_count");
    if (cap <= 0 || cap > (1L << 20)) {
        printf("skipped: vm.max_map_count=%ld (filling the map would take too long)\n", cap);
        return 77;
    }
    signal(SIGALRM, onAlarm);
    alarm(170);

    void* raw = malloc(kLen + kPage);
    if (!raw) { perror("malloc"); return 1; }
    char* p = reinterpret_cast<char*>((reinterpret_cast<uintptr_t>(raw) + kPage - 1) & ~(uintptr_t{kPage} - 1));
    for (size_t i = 0; i < kPages; ++i) memset(p + i * kPage, want(i), kPage);
    {
        int st = 0, cold = 0, rc = 0;
        if (g_info(p, &st, &cold, &rc) != 0) {
            fprintf(stderr, "FAIL: the block is not a page smash manages\n");
            return 1;
        }
    }

    // 1. Every page in shadow, none reclaimed yet.
    size_t s[6];
    const double t0 = nowSec();
    for (;;) {
        states(p, s);
        if (s[5] == kPages) break;
        if (s[2] != 0) {
            fprintf(stderr, "FAIL: %zu pages were reclaimed before the block was all in shadow: "
                            "SMASH_DEFERRED_RECLAIM_DELAY=%d is not in effect\n", s[2], kDelaySec);
            return 1;
        }
        if (nowSec() - t0 > 60) {
            fprintf(stderr, "FAIL: after 60 s the block has %zu pages in shadow of %zu "
                            "(active %zu, watched %zu)\n", s[5], kPages, s[1], s[4]);
            return 1;
        }
        usleep(50 * 1000);
    }
    const double t_shadow = nowSec();

    // 2. Fill the map. Each page made readable in the middle of the
    //    reservation is two splits; the kernel refuses when the count has
    //    reached the limit, and then no further split fits anywhere.
    const long have = vmaCount();
    const size_t filler_len = static_cast<size_t>(cap - have + 64 + 2) * kPage;
    char* filler = static_cast<char*>(mmap(nullptr, filler_len, PROT_NONE,
                                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
    if (filler == MAP_FAILED) {
        fprintf(stderr, "FAIL: filler mmap errno=%d\n", errno);
        return 1;
    }
    size_t k = 1;
    for (; k * kPage < filler_len; k += 2)
        if (mprotect(filler + k * kPage, kPage, PROT_READ) != 0) break;
    const int fill_errno = errno;
    const double t_full = nowSec();
    if (k * kPage >= filler_len || fill_errno != ENOMEM) {
        fprintf(stderr, "FAIL: the map did not fill (%zu pages made readable, errno %d, limit %ld)\n",
                k / 2, fill_errno, cap);
        return 1;
    }
    states(p, s);
    printf("map full %.1f s after the block was all in shadow (%ld mappings, limit %ld); "
           "block: shadow %zu, compressed %zu, active %zu\n",
           t_full - t_shadow, vmaCount(), cap, s[5], s[2], s[1]);
    if (s[5] != kPages) {
        // The reclaim got there first: the host filled the map too slowly.
        printf("skipped: %zu pages left shadow before the map was full\n", kPages - s[5]);
        return 77;
    }

    // 3. Past the delay the reclaim has tried. Wait for a page to leave
    //    shadow (reclaimed, or handed back), at most 15 s past the delay.
    const double deadline = t_shadow + kDelaySec + 15;
    for (;;) {
        states(p, s);
        if (s[5] != kPages) break;
        if (nowSec() > deadline) break;
        usleep(100 * 1000);
    }
    usleep(1500 * 1000);   // one more tick
    states(p, s);
    size_t first = 0;
    const size_t wrong = wrongPages(p, &first);
    printf("after the reclaim: shadow %zu, compressed %zu, active %zu before the read; %zu pages wrong\n",
           s[5], s[2], s[1], wrong);
    munmap(filler, filler_len);
    if (wrong) {
        fprintf(stderr, "FAIL: %zu of %zu pages lost their contents (first: page %zu reads 0x%02x, "
                        "0x%02x written): dropped while still readable, their PROT_NONE refused\n",
                wrong, kPages, first, static_cast<unsigned char>(p[first * kPage]), want(first));
        return 1;
    }
    if (s[5] == kPages) {
        fprintf(stderr, "FAIL: no page of the block left shadow in %d s: the reclaim never tried\n",
                kDelaySec + 15);
        return 1;
    }
    if (s[1] == 0) {
        printf("skipped: the reclaim found room in the map (no page handed back, none wrong)\n");
        return 77;
    }
    // With the map as it was, the block goes on working.
    memset(p, 0x3c, kLen);
    for (size_t i = 0; i < kLen; i += kPage)
        if (p[i] != 0x3c) {
            fprintf(stderr, "FAIL: write lost at page %zu after the refused reclaim\n", i / kPage);
            return 1;
        }
    free(raw);
    printf("PASS: %zu pages handed back when their PROT_NONE was refused, none lost\n", s[1]);
    return 0;
}
