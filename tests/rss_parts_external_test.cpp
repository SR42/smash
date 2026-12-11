// SMASH_METRICS_RSS_PARTS=1 with SMASH_TRACK_EXTERNAL=1 (ctest:
// test_rss_parts_external; from upstream #144). The RSS-by-owner scan must
//   (1) count the resident external pages exactly as a per-page residency
//       read does (smash_rss_external_data_bytes vs the program's own
//       per-page pagemap / mincore read of its mappings), and
//   (2) read them per address run, not per page: one pagemap read per
//       page cost 165 ms per scan for 96K external pages upstream (redis
//       with its bundled jemalloc), every metrics interval. The guard is
//       the scan's own call count (smash_rss_parts_scan_calls), which the
//       per-page scan made at least one per external page.
//
// Run preloaded with SMASH_TRACK_EXTERNAL=1 SMASH_METRICS_RSS_PARTS=1
// SMASH_METRICS_INTERVAL_SEC=1 SMASH_METRICS_FILE=<path with %p> and a cold
// timeout long enough that nothing is compressed during the test.
//
// rss_parts_external_test [MiB per mapping, default 4]: a larger number is
// for measuring the scan (the line it prints carries the scan's time).

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace {

size_t g_ps = 4096;

// Resident (Linux: present and exclusively mapped, the definition the scan
// uses) pages of [p, p + n pages), read one page at a time.
size_t residentPagesPerPage(const char* p, size_t n) {
    size_t r = 0;
#ifdef __linux__
    static int fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        for (size_t i = 0; i < n; ++i) {
            uint64_t e = 0;
            const off_t off = static_cast<off_t>((reinterpret_cast<uintptr_t>(p) / g_ps + i) * 8);
            if (pread(fd, &e, 8, off) == 8 && (e >> 63 & 1) && (e >> 56 & 1)) ++r;
        }
        return r;
    }
#endif
    for (size_t i = 0; i < n; ++i) {
#ifdef __APPLE__
        char v = 0;
#else
        unsigned char v = 0;
#endif
        if (mincore(const_cast<char*>(p) + i * g_ps, g_ps, &v) == 0 && (v & 1)) ++r;
    }
    return r;
}

struct Metrics {
    bool ok = false;
    unsigned long long ext_bytes = 0, ext_pages = 0, calls = 0, scans = 0, runs = 0;
    double ext_sec = 0;
    bool whole = false;   // the file's last metric is there: not cut short
};

bool lineValue(const char* buf, const char* key, unsigned long long* out) {
    const size_t kl = std::strlen(key);
    for (const char* l = buf; l && *l; l = std::strchr(l, '\n') ? std::strchr(l, '\n') + 1 : nullptr) {
        if (std::strncmp(l, key, kl) == 0 && l[kl] == ' ') {
            *out = std::strtoull(l + kl + 1, nullptr, 10);
            return true;
        }
    }
    return false;
}

Metrics readMetrics(const char* path) {
    Metrics m;
    static char buf[1 << 16];
    FILE* f = std::fopen(path, "r");
    if (!f) return m;
    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    buf[n] = 0;
    m.ok = lineValue(buf, "smash_rss_external_data_bytes", &m.ext_bytes) &&
           lineValue(buf, "smash_rss_parts_scan_pages{range=\"external\"}", &m.ext_pages) &&
           lineValue(buf, "smash_rss_parts_scan_calls", &m.calls) &&
           lineValue(buf, "smash_rss_parts_scans_total", &m.scans) &&
           lineValue(buf, "smash_rss_parts_scan_external_runs", &m.runs);
    if (const char* l = std::strstr(buf, "\nsmash_rss_parts_scan_last_seconds{component=\"external\"} "))
        m.ext_sec = std::strtod(std::strchr(l, ' ') + 1, nullptr);
    // The file is formatted into a fixed buffer: the lines this scan added
    // must not have pushed the file's end out of it.
    m.whole = n > 0 && buf[n - 1] == '\n' && std::strstr(buf, "\nsmash_fault_service_seconds_count ") != nullptr;
    return m;
}

}  // namespace

int main(int argc, char** argv) {
    g_ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const size_t map_mib = argc > 1 ? static_cast<size_t>(std::atoi(argv[1])) : 4;
    const char* tmpl = std::getenv("SMASH_METRICS_FILE");
    if (!tmpl || !std::strstr(tmpl, "%p")) {
        std::fprintf(stderr, "FAIL: SMASH_METRICS_FILE (with %%p) not set\n");
        return 1;
    }
    char path[1024];
    {
        const char* at = std::strstr(tmpl, "%p");
        std::snprintf(path, sizeof(path), "%.*s%d%s", static_cast<int>(at - tmpl), tmpl,
                      static_cast<int>(getpid()), at + 2);
    }

    // Four mappings, touched differently: every other page, all, the first
    // quarter, none.
    constexpr int kMaps = 4;
    const size_t pages = (map_mib << 20) / g_ps;
    char* m[kMaps];
    for (int k = 0; k < kMaps; ++k) {
        void* p = mmap(nullptr, pages * g_ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) { std::perror("mmap"); return 1; }
        m[k] = static_cast<char*>(p);
    }
    for (size_t i = 0; i < pages; ++i) {
        if (i % 2 == 0) std::memset(m[0] + i * g_ps, 0x11 + static_cast<int>(i & 7), g_ps);
        std::memset(m[1] + i * g_ps, 0x22 + static_cast<int>(i & 7), g_ps);
        if (i < pages / 4) std::memset(m[2] + i * g_ps, 0x33, g_ps);
    }

    // Two scans that started after the writes, then compare with a per-page
    // read taken right after the metrics file was rewritten.
    Metrics base = readMetrics(path);
    Metrics got;
    size_t ref = 0;
    for (int t = 0; t < 400; ++t) {
        usleep(50 * 1000);
        got = readMetrics(path);
        if (got.ok && got.scans >= base.scans + 2) {
            ref = 0;
            for (int k = 0; k < kMaps; ++k) ref += residentPagesPerPage(m[k], pages);
            break;
        }
    }
    if (!got.ok || got.scans < base.scans + 2) {
        std::fprintf(stderr, "FAIL: metrics file %s not refreshed (RSS_PARTS metrics missing?)\n", path);
        return 1;
    }
    const unsigned long long want = static_cast<unsigned long long>(ref) * g_ps;
    const unsigned long long touched = (pages / 2 + pages + pages / 4) * g_ps;
    std::printf("external: scan %llu bytes, per-page read %llu bytes (touched %llu); "
                "%llu external pages examined in %llu runs with %llu calls, %.3f ms\n",
                got.ext_bytes, want, touched, got.ext_pages, got.runs, got.calls, got.ext_sec * 1e3);

    int rc = 0;
    if (got.ext_pages < static_cast<unsigned long long>(kMaps) * pages) {
        std::fprintf(stderr, "FAIL: %llu external pages examined < %zu mapped: not tracked?\n",
                     got.ext_pages, kMaps * pages);
        rc = 1;
    }
    if (want < touched) {
        std::fprintf(stderr, "FAIL: per-page reference %llu < touched %llu\n", want, touched);
        rc = 1;
    }
    // Exact for our own mappings; other external mappings of the process
    // (runtime, libc) can only add.
    constexpr unsigned long long kOtherSlack = 2ull << 20;
    if (got.ext_bytes < want || got.ext_bytes > want + kOtherSlack) {
        std::fprintf(stderr, "FAIL: external resident bytes %llu not within [%llu, %llu]\n",
                     got.ext_bytes, want, want + kOtherSlack);
        rc = 1;
    }
    // Per-run reads: the per-page scan issued >= one call per external page.
    if (got.calls * 8 > got.ext_pages) {
        std::fprintf(stderr, "FAIL: %llu scan calls for %llu external pages (per-page reads?)\n",
                     got.calls, got.ext_pages);
        rc = 1;
    }
    if (!got.whole) {
        std::fprintf(stderr, "FAIL: the metrics file is cut short (its last metric is missing)\n");
        rc = 1;
    }
    for (int k = 0; k < kMaps; ++k) munmap(m[k], pages * g_ps);
    if (rc == 0) std::printf("PASS: RSS-by-owner external scan\n");
    return rc;
}
