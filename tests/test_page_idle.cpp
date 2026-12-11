// test_page_idle.cpp — vm::folioHeadPfn (src/vm/page_idle.h, from upstream
// #133) against a flags file made here.
//
// The idle-page bitmap keeps one bit per large folio, at its head frame, so
// the compressor's read check, smash-idled and smash-estimate all turn a
// page's frame number into its folio's head with this function, reading
// /proc/kpageflags. That file is root's, and so is everything that uses the
// result: this is the part that can be checked without root, with a file of
// the same layout (one 64-bit flags word per frame).
#include "vm/page_idle.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>
#include <vector>

using namespace smash::vm;

static int failures = 0;
static void expect(int fd, uint64_t pfn, uint64_t want, const char* what) {
    const uint64_t got = folioHeadPfn(fd, pfn);
    if (got != want) {
        fprintf(stderr, "FAIL: %s: head of %llu is %llu, want %llu\n", what,
                (unsigned long long)pfn, (unsigned long long)got, (unsigned long long)want);
        ++failures;
    }
}

int main() {
    // Frames 0..4095: base pages, except
    //   a 2 MiB folio at 1024 (head, 511 tails),
    //   a 16 KiB folio at 1536, right behind it (head, 3 tails),
    //   tails at 2000..2003 with no head below them (a base page at 1999),
    //   a 2 MiB folio at 3584 that runs to the end of the file.
    std::vector<uint64_t> f(4096, 0);
    auto folio = [&](size_t head, size_t n) {
        f[head] = kKpfCompoundHead;
        for (size_t i = 1; i < n; ++i) f[head + i] = kKpfCompoundTail;
    };
    folio(1024, 512);
    folio(1536, 4);
    for (size_t i = 2000; i < 2004; ++i) f[i] = kKpfCompoundTail;
    folio(3584, 512);

    char path[] = "/tmp/smash-kpf-XXXXXX";
    const int wfd = mkstemp(path);
    if (wfd < 0) { perror("mkstemp"); return 1; }
    const size_t bytes = f.size() * sizeof(uint64_t);
    if (write(wfd, f.data(), bytes) != static_cast<ssize_t>(bytes)) { perror("write"); return 1; }
    close(wfd);
    const int fd = open(path, O_RDONLY);
    unlink(path);
    if (fd < 0) { perror("open"); return 1; }

    expect(fd, 500, 500, "a base page");
    expect(fd, 1024, 1024, "a head");
    expect(fd, 1025, 1024, "the first tail");
    expect(fd, 1087, 1024, "a tail 63 frames in");
    expect(fd, 1088, 1024, "a tail 64 frames in (one read's worth)");
    expect(fd, 1089, 1024, "a tail 65 frames in");
    expect(fd, 1535, 1024, "the last tail of a 2 MiB folio");
    expect(fd, 1536, 1536, "the head of the folio behind it");
    expect(fd, 1539, 1536, "a tail of the small folio, not the large one's");
    expect(fd, 1540, 1540, "the base page after it");
    expect(fd, 2002, 2002, "a tail with a base page where its head should be");
    expect(fd, 4095, 3584, "the last frame of the file");
    expect(fd, 3583, 3583, "the base page in front of a head");
    // No answer: the frame itself, never a guess.
    expect(fd, 0, 0, "frame 0 (not present)");
    expect(fd, 5000, 5000, "a frame past the end of the file");
    expect(-1, 1300, 1300, "no flags file");
    close(fd);

    if (failures) { fprintf(stderr, "page_idle: %d failures\n", failures); return 1; }
    fprintf(stderr, "page_idle: folio heads OK\n");
    return 0;
}
