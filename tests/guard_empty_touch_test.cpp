// guard_empty_touch_test.cpp — the syscall guard must not make freed smash
// pages resident.
//
// Before a syscall, smash's guard (src/sysguard) pins every smash page its
// description says the kernel may touch, and write-touches each page that is
// not plain resident memory, so a protected or reclaimed page is restored in
// user mode before the kernel gets to it. A freed (EMPTY) page counted as
// "not plain resident", so it was touched too: one atomic `lock or $0` that
// turned its zero-page mapping into a private zero-filled frame. Nothing
// released that frame: the allocator had decommitted the page and does not
// decommit it again until it is reused, and the compressor skips EMPTY pages.
//
// The guard reaches freed pages because it over-approximates. write() has 30
// merged descriptions, one an array of 28-byte ALSA sequencer events whose
// bytes 16..19 are a length and 20..27 a pointer; the guard applies every
// variant (it cannot tell which device an fd is), so an ordinary write() of
// data holding a pointer-shaped word names [ptr, ptr + len) as kernel memory.
// clangd hit this when writing its index and preambles: 0.6 to 2.6 GB of
// freed-but-resident pages (smash_rss_part_bytes{part="data_empty"}) 160 s
// into its hot phase, different on every run.
//
// The test frees a 64 MiB block (VmRegion, released and decommitted on
// free), waits until its pages are gone, then write()s such a 28-byte record
// naming the freed block to /dev/null, and counts the block's pages that are
// resident again (/proc/self/pagemap: present and exclusively mapped). Before
// the fix: every page (16384 of 16384); after: none.
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

namespace {
constexpr size_t kPage = 4096;
constexpr size_t kLen = size_t{64} << 20;  // > 8 MiB: never cached, decommitted on free

// Pages of [p, p + len) that are present and exclusively mapped (the shared
// zero page is neither exclusive nor counted in RSS).
long privatePages(const char* p, size_t len) {
    const int pm = open("/proc/self/pagemap", O_RDONLY);
    if (pm < 0) return -1;
    long n = 0;
    uint64_t ent[512];
    for (size_t off = 0; off < len; off += sizeof ent / 8 * kPage) {
        const size_t cnt = (len - off) / kPage < 512 ? (len - off) / kPage : 512;
        const off_t pos = static_cast<off_t>((reinterpret_cast<uintptr_t>(p + off) / kPage) * 8);
        if (pread(pm, ent, cnt * 8, pos) != static_cast<ssize_t>(cnt * 8)) {
            close(pm);
            return -1;
        }
        for (size_t k = 0; k < cnt; ++k) n += ((ent[k] >> 63) & 1) && ((ent[k] >> 56) & 1);
    }
    close(pm);
    return n;
}

long rssKb() {
    FILE* f = fopen("/proc/self/statm", "r");
    long size = 0, res = 0;
    if (f) {
        if (fscanf(f, "%ld %ld", &size, &res) != 2) res = 0;
        fclose(f);
    }
    return res * static_cast<long>(sysconf(_SC_PAGESIZE)) / 1024;
}
}  // namespace

int main() {
    if (!dlsym(RTLD_DEFAULT, "smash_safety_status")) {
        fprintf(stderr, "guard_empty_touch: libsmash is not preloaded; skipping\n");
        return 77;
    }
    char* b = static_cast<char*>(malloc(kLen));
    if (!b) {
        fprintf(stderr, "FAIL: malloc(%zu)\n", kLen);
        return 1;
    }
    memset(b, 0x5a, kLen);
    const long pages = static_cast<long>(kLen / kPage);
    const long filled = privatePages(b, kLen);
    if (filled < pages / 2) {
        fprintf(stderr, "FAIL: only %ld of %ld pages resident after the fill\n", filled, pages);
        return 1;
    }
    const uintptr_t freed = reinterpret_cast<uintptr_t>(b);
    free(b);
    // Released to the VmRegion, decommitted by its background thread.
    long left = filled;
    for (int i = 0; i < 500 && left > pages / 64; ++i) {
        usleep(10 * 1000);
        left = privatePages(reinterpret_cast<const char*>(freed), kLen);
    }
    if (left > pages / 64) {
        fprintf(stderr, "FAIL: %ld of %ld pages still resident 5 s after free\n", left, pages);
        return 1;
    }
    const long rss0 = rssKb();

    // One 28-byte record: a length at 16, a pointer at 20 (an ALSA sequencer
    // event's ext data, as write()'s other descriptions see it).
    unsigned char rec[28] = {};
    const uint32_t len = static_cast<uint32_t>(kLen);
    memcpy(rec + 16, &len, sizeof len);
    memcpy(rec + 20, &freed, sizeof freed);
    const int fd = open("/dev/null", O_WRONLY);
    if (fd < 0 || write(fd, rec, sizeof rec) != static_cast<ssize_t>(sizeof rec)) {
        fprintf(stderr, "FAIL: write to /dev/null: %s\n", strerror(errno));
        return 1;
    }
    close(fd);

    const long after = privatePages(reinterpret_cast<const char*>(freed), kLen);
    const long rss1 = rssKb();
    printf("guard_empty_touch: freed 64 MiB block: %ld of %ld pages resident before the write(), %ld after; "
           "RSS %+ld kB\n",
           left, pages, after, rss1 - rss0);
    if (after < 0) {
        fprintf(stderr, "FAIL: cannot read /proc/self/pagemap\n");
        return 1;
    }
    if (after - left > pages / 16) {
        fprintf(stderr,
                "FAIL: write() made %ld freed pages resident (%ld kB) — the syscall guard touched EMPTY pages\n",
                after - left, (after - left) * static_cast<long>(kPage / 1024));
        return 1;
    }
    printf("PASS\n");
    return 0;
}
