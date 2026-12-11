// test_resident_scan.cpp — vm::ResidentScan (src/vm/platform_mem.h, from
// upstream #134): which pages of a range hold a frame of the process's own.
//
// The RSS breakdown (SMASH_METRICS_RSS_PARTS) counts smash's metadata, its
// stores and its data pages with it. What it must not count is the shared
// zero page: a read of anonymous memory that was never written maps it, the
// kernel reports the page as present (mincore says "in core"), and the
// process's RSS does not hold it. Most of smash's per-page arrays are such
// pages wherever the compressor has read and never written them.
#include "vm/platform_mem.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

using smash::vm::ResidentScan;

static int failures = 0;
#define EXPECT(cond, ...) \
    do { if (!(cond)) { fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); ++failures; } } while (0)

static char* mapPages(size_t n, size_t ps) {
    void* p = mmap(nullptr, n * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { perror("mmap"); exit(1); }
#ifdef MADV_NOHUGEPAGE
    madvise(p, n * ps, MADV_NOHUGEPAGE);  // one page per touch, whatever the host's THP setting
#endif
    return static_cast<char*>(p);
}

int main() {
    const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    {
        // Without pagemap the scan falls back to mincore, which cannot tell
        // the zero page from a frame: the host cannot run the test.
        int fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
        if (fd < 0) { printf("SKIP: /proc/self/pagemap cannot be opened\n"); return 77; }
        close(fd);
    }
    ResidentScan rs;
    EXPECT(rs.pageSize() == ps, "pageSize() %zu, want %zu", rs.pageSize(), ps);

    // 1. Written, read only, untouched: 32 pages of each.
    {
        const size_t n = 96;
        char* m = mapPages(n, ps);
        for (size_t i = 0; i < 32; ++i) m[i * ps] = 1;
        unsigned sum = 0;
        for (size_t i = 32; i < 64; ++i) sum += *static_cast<volatile unsigned char*>(static_cast<void*>(m + i * ps));
        EXPECT(sum == 0, "untouched memory read as %u", sum);
        std::vector<int> seen(n, 0);
        rs.scan(m, n, [&](size_t k) { if (k < n) ++seen[k]; else ++failures; });
        size_t written = 0, read_only = 0, untouched = 0, twice = 0;
        for (size_t i = 0; i < n; ++i) {
            if (seen[i] > 1) ++twice;
            if (!seen[i]) continue;
            (i < 32 ? written : i < 64 ? read_only : untouched) += 1;
        }
        EXPECT(written == 32, "%zu of 32 written pages reported", written);
        EXPECT(read_only == 0, "%zu pages that were only read (the zero page) reported as resident", read_only);
        EXPECT(untouched == 0, "%zu untouched pages reported", untouched);
        EXPECT(twice == 0, "%zu pages reported more than once", twice);
        EXPECT(rs.residentBytes(m, n * ps) == 32 * ps, "residentBytes %zu, want %zu", rs.residentBytes(m, n * ps), 32 * ps);
        // A length that ends inside a page covers that page.
        EXPECT(rs.residentBytes(m + 31 * ps, 1) == ps, "one byte of a written page: %zu", rs.residentBytes(m + 31 * ps, 1));
        EXPECT(rs.residentBytes(m + 32 * ps, ps) == 0, "a read-only page: %zu", rs.residentBytes(m + 32 * ps, ps));
        munmap(m, n * ps);
    }

    // 2. A range longer than two of the scan's reads (512 entries each),
    // every third page written: each index must come back as itself.
    {
        const size_t n = 1300;
        char* m = mapPages(n, ps);
        for (size_t i = 0; i < n; i += 3) m[i * ps] = 1;
        std::vector<int> seen(n, 0);
        rs.scan(m, n, [&](size_t k) { if (k < n) ++seen[k]; else ++failures; });
        size_t wrong = 0;
        for (size_t i = 0; i < n; ++i) wrong += seen[i] != (i % 3 == 0 ? 1 : 0);
        EXPECT(wrong == 0, "%zu of %zu pages wrong across the scan's reads", wrong, n);
        // From an offset inside the range, and past its mapped end.
        size_t cnt = 0;
        rs.scan(m + 600 * ps, 700, [&](size_t k) { cnt += (600 + k) % 3 == 0; });
        EXPECT(cnt == 234, "from page 600: %zu written pages, want 234", cnt);
        munmap(m + 1000 * ps, 300 * ps);
        cnt = 0;
        rs.scan(m, n, [&](size_t) { ++cnt; });
        EXPECT(cnt == 334, "with the tail unmapped: %zu, want 334", cnt);
        munmap(m, 1000 * ps);
    }

    // 3. Nothing to scan.
    {
        size_t cnt = 0;
        rs.scan(nullptr, 0, [&](size_t) { ++cnt; });
        EXPECT(cnt == 0, "empty range reported %zu pages", cnt);
    }

    if (failures) return 1;
    printf("PASS: test_resident_scan\n");
    return 0;
}
