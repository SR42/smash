// Observe (dry-run) mode end-to-end test: SMASH_MODE=observe under
// DYLD_INSERT_LIBRARIES / LD_PRELOAD, registered twice (SMASH_LARGE_ONLY=0/1)
// so full and large-only mode run byte-identical assertions.
//
// Regions (all >= 1 MiB chunks, so they live in the compressible VmRegion in
// BOTH modes):
//   cold     48 MiB, compressible, written once  -> must be projected
//   retouch  16 MiB, compressible, written once, rewritten after it has been
//            projected as reclaimed               -> must count refaults
//   hot      16 MiB, rewritten every 100 ms       -> must NOT be projected
// Small 4 KiB chunks (slab in full mode, system malloc in large-only) are
// written once and read back.
//
// Asserts, from the SMASH_OBSERVE_REPORT JSON (rewritten every second):
//   - would_compress_bytes covers >= 80% of cold+retouch and stays below
//     cold+retouch+hot/2 (the hot region is not projected);
//   - rewriting the retouch region yields refaults_write >= 80% of its pages;
//   - nothing was actually compressed (SIGUSR2 stats: compressed=0 shadow=0)
//     and RSS still holds every region (pages were never dropped);
//   - every byte of every region reads back exactly as written.
// And, on this branch:
//   - a page is snapshotted once, not at every tick it stays cold;
//   - under a tracker that protects nothing (soft-dirty, uffd) no page is
//     watched (SIGUSR2 stats: monitor=0), so no read can fault;
//   - reading the projected cold region: with no read tracking
//     (read_tracking "none") nothing changes, since a dry run protects
//     nothing and cannot see a read; with read tracking (the idle bitmap,
//     root) the reads are counted as refaults;
//   - freeing the regions takes them out of the projection;
//   - a region that is read every 100 ms and never written (8 MiB): with no
//     read tracking its pages go on counting as cold (smash_page_info), which
//     is what shows that no read of them ever faulted; a page made PROT_NONE
//     to look for reads, as a run makes it at the floor, starts again at 0
//     with every read. With read tracking they must not count as cold;
//   - 8 MiB of random bytes is counted as rejected by the ratio gate.

#include "clobber_env.h"
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <string>
#include <time.h>
#include <unistd.h>

namespace {

constexpr size_t kMiB = 1024 * 1024;
constexpr size_t kChunk = 2 * kMiB;
constexpr size_t kNumCold = 24, kNumRetouch = 8, kNumHot = 8, kNumReadHot = 4, kNumRandom = 4;
constexpr size_t kSmallBytes = 4096, kNumSmall = 256;
static const size_t kPage = static_cast<size_t>(sysconf(_SC_PAGESIZE));

// Compressible but not trivially so: a repeating 64-byte record keyed by seed.
void fill(unsigned char* p, size_t n, unsigned seed) {
    for (size_t i = 0; i < n; ++i)
        p[i] = static_cast<unsigned char>((i % 64) < 8 ? seed + (i / 4096) : (i % 64));
}
bool check(const unsigned char* p, size_t n, unsigned seed, const char* what, size_t idx) {
    for (size_t i = 0; i < n; ++i) {
        unsigned char want = static_cast<unsigned char>((i % 64) < 8 ? seed + (i / 4096) : (i % 64));
        if (p[i] != want) {
            fprintf(stderr, "FAIL: %s chunk %zu byte %zu got 0x%02x want 0x%02x\n",
                    what, idx, i, p[i], want);
            return false;
        }
    }
    return true;
}

double now() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

std::string slurp(const char* path) {
    std::string out;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return out;
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) out.append(buf, static_cast<size_t>(n));
    close(fd);
    return out;
}

long long jsonInt(const std::string& js, const char* key) {
    std::string k = std::string("\"") + key + "\":";
    size_t pos = js.find(k);
    if (pos == std::string::npos) return -1;
    return std::strtoll(js.c_str() + pos + k.size(), nullptr, 10);
}

unsigned char* g_readhot[kNumReadHot];
volatile unsigned g_sink;

void touchHot(unsigned char** hot, unsigned gen) {
    for (size_t c = 0; c < kNumHot; ++c)
        for (size_t off = 0; off < kChunk; off += kPage)
            hot[c][off + 8] = static_cast<unsigned char>(gen + c);  // byte 8: outside fill's key bytes
    for (size_t c = 0; c < kNumReadHot; ++c)
        for (size_t off = 0; off < kChunk; off += kPage) g_sink = g_sink + g_readhot[c][off + 9];
}

// Capture the SIGUSR2 stats line (SMASH_STATS_SIGNAL=1) via a temp file in cwd.
std::string sigusr2Stats() {
    char path[] = "observe-stats-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return {};
    unlink(path);
    int saved = dup(2);
    dup2(fd, 2);
    kill(getpid(), SIGUSR2);
    usleep(100 * 1000);
    dup2(saved, 2);
    close(saved);
    lseek(fd, 0, SEEK_SET);
    std::string out;
    char buf[1024];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) out.append(buf, static_cast<size_t>(n));
    close(fd);
    return out;
}

std::string jsonStr(const std::string& js, const char* key) {
    std::string k = std::string("\"") + key + "\": \"";
    size_t pos = js.find(k);
    if (pos == std::string::npos) return {};
    size_t end = js.find('"', pos + k.size());
    return end == std::string::npos ? std::string() : js.substr(pos + k.size(), end - pos - k.size());
}

long long statField(const std::string& line, const char* key) {
    std::string k = std::string(" ") + key + "=";
    size_t pos = line.find(k);
    if (pos == std::string::npos) return -1;
    return std::strtoll(line.c_str() + pos + k.size(), nullptr, 10);
}

}  // namespace

int main() {
    clobberEnvIfAsked();   // TEST_CLOBBER_ENV=1: the *_clobbered_env tests
    const char* report = getenv("SMASH_OBSERVE_REPORT");
    const char* mode = getenv("SMASH_MODE");
    if (!report || !mode || strcmp(mode, "observe") != 0) {
        fprintf(stderr, "FAIL: needs SMASH_MODE=observe and SMASH_OBSERVE_REPORT\n");
        return 1;
    }
    unlink(report);
    const bool large_only = getenv("SMASH_LARGE_ONLY") && getenv("SMASH_LARGE_ONLY")[0] == '1';
    fprintf(stderr, "observe_mode_test: mode=%s\n", large_only ? "large-only" : "full");

    unsigned char* cold[kNumCold];
    unsigned char* retouch[kNumRetouch];
    unsigned char* hot[kNumHot];
    unsigned char* small[kNumSmall];
    for (size_t c = 0; c < kNumCold; ++c) { cold[c] = static_cast<unsigned char*>(malloc(kChunk)); fill(cold[c], kChunk, 1 + c); }
    for (size_t c = 0; c < kNumRetouch; ++c) { retouch[c] = static_cast<unsigned char*>(malloc(kChunk)); fill(retouch[c], kChunk, 101 + c); }
    for (size_t c = 0; c < kNumHot; ++c) { hot[c] = static_cast<unsigned char*>(malloc(kChunk)); fill(hot[c], kChunk, 201 + c); }
    for (size_t c = 0; c < kNumSmall; ++c) { small[c] = static_cast<unsigned char*>(malloc(kSmallBytes)); fill(small[c], kSmallBytes, 7 + c); }
    for (size_t c = 0; c < kNumReadHot; ++c) { g_readhot[c] = static_cast<unsigned char*>(malloc(kChunk)); fill(g_readhot[c], kChunk, 51 + c); }
    unsigned char* rnd[kNumRandom];
    {
        uint64_t x = 88172645463325252ULL;
        for (size_t c = 0; c < kNumRandom; ++c) {
            rnd[c] = static_cast<unsigned char*>(malloc(kChunk));
            for (size_t i = 0; i < kChunk; i += 8) {
                x ^= x << 13; x ^= x >> 7; x ^= x << 17;
                memcpy(rnd[c] + i, &x, 8);
            }
        }
    }
    using info_fn = int (*)(const void*, int*, int*, int*);
    auto page_info = reinterpret_cast<info_fn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!page_info) { fprintf(stderr, "FAIL: smash_page_info not found (not running under libsmash)\n"); return 1; }

    const long long cold_b = static_cast<long long>((kNumCold + kNumRetouch) * kChunk);
    const long long hot_b = static_cast<long long>(kNumHot * kChunk);

    // Phase 1: wait until cold+retouch are projected as reclaimed.
    unsigned gen = 0;
    std::string js;
    long long would = 0;
    const double t0 = now();
    while (now() - t0 < 45.0) {
        touchHot(hot, ++gen);
        usleep(100 * 1000);
        js = slurp(report);
        would = jsonInt(js, "would_compress_bytes");
        if (would >= cold_b * 8 / 10) break;
    }
    fprintf(stderr, "phase1 report: %s", js.c_str());
    if (would < cold_b * 8 / 10) {
        fprintf(stderr, "FAIL: would_compress_bytes=%lld < 80%% of cold %lld\n", would, cold_b);
        return 1;
    }
    // Let a few more ticks pass with the hot region hot; it must stay out.
    for (int k = 0; k < 30; ++k) { touchHot(hot, ++gen); usleep(100 * 1000); }
    js = slurp(report);
    would = jsonInt(js, "would_compress_bytes");
    const long long readhot_b = static_cast<long long>(kNumReadHot * kChunk);
    if (would > cold_b + readhot_b + hot_b / 2) {
        fprintf(stderr, "FAIL: would_compress_bytes=%lld includes the hot region (cold %lld, hot %lld)\n",
                would, cold_b, hot_b);
        return 1;
    }
    if (jsonInt(js, "projected_saving_bytes") <= 0) {
        fprintf(stderr, "FAIL: projected_saving_bytes <= 0\n");
        return 1;
    }
    // Nothing really compressed or dropped.
    std::string st = sigusr2Stats();
    fprintf(stderr, "stats: %s", st.c_str());
    if (statField(st, "compressed") != 0 || statField(st, "shadow") != 0 ||
        statField(st, "compressing") > 1) {
        fprintf(stderr, "FAIL: observe mode compressed pages for real\n");
        return 1;
    }
    const std::string wtrack = jsonStr(js, "write_tracking"), rtrack = jsonStr(js, "read_tracking");
    if ((wtrack == "softdirty" || wtrack == "uffd") && statField(st, "monitor") != 0) {
        fprintf(stderr, "FAIL: %lld pages are watched under %s tracking: observe mode protected them\n",
                statField(st, "monitor"), wtrack.c_str());
        return 1;
    }
    // One snapshot per page: a projected page is not offered again.
    const long long cold_pages = cold_b / static_cast<long long>(kPage);
    if (jsonInt(js, "snapshots") > cold_pages * 2) {
        fprintf(stderr, "FAIL: %lld snapshots for %lld cold pages: projected pages are compressed again\n",
                jsonInt(js, "snapshots"), cold_pages);
        return 1;
    }
    // The region that is only read.
    {
        size_t counting = 0, sampled = 0;
        for (size_t c = 0; c < kNumReadHot; ++c)
            for (size_t off = 0; off < kChunk; off += 16 * kPage, ++sampled) {
                int pst = 0, pcold = 0, prc = 0;
                if (page_info(g_readhot[c] + off, &pst, &pcold, &prc) == 0 && pcold >= 4) ++counting;
            }
        fprintf(stderr, "read-hot region: %zu of %zu sampled pages have counted 4 ticks cold (read_tracking=%s)\n",
                counting, sampled, rtrack.c_str());
        if (rtrack == "none" && counting < sampled * 8 / 10) {
            fprintf(stderr, "FAIL: pages that are only read do not count as cold with no read tracking: "
                            "their reads faulted\n");
            return 1;
        }
        if (rtrack != "none" && counting > sampled * 2 / 10) {
            fprintf(stderr, "FAIL: pages read every 100 ms count as cold with %s read tracking\n", rtrack.c_str());
            return 1;
        }
    }
    // The random region fails the ratio gate, and is counted so.
    if (jsonInt(js, "rejected") <= 0) {
        fprintf(stderr, "FAIL: 8 MiB of random bytes and no page rejected by the ratio gate\n");
        return 1;
    }
    const long long rss = jsonInt(js, "rss_bytes");
    if (rss < (cold_b + hot_b) * 9 / 10) {
        fprintf(stderr, "FAIL: rss_bytes=%lld < 90%% of the allocated footprint %lld (pages dropped?)\n",
                rss, cold_b + hot_b);
        return 1;
    }

    // Phase 1b: read the cold region, one byte per page.
    {
        const long long read_pages = static_cast<long long>(kNumCold * kChunk / kPage);
        const long long r0 = jsonInt(js, "refaults_read"), w0 = jsonInt(js, "refaults_write");
        volatile unsigned sink = 0;
        for (size_t c = 0; c < kNumCold; ++c)
            for (size_t off = 0; off < kChunk; off += kPage) sink = sink + cold[c][off + 100];
        const bool sees_reads = rtrack != "none";
        long long dr = 0, dw = 0;
        const double tr = now();
        while (now() - tr < (sees_reads ? 30.0 : 3.0)) {
            touchHot(hot, ++gen);
            usleep(100 * 1000);
            js = slurp(report);
            dr = jsonInt(js, "refaults_read") - r0;
            dw = jsonInt(js, "refaults_write") - w0;
            if (sees_reads && dr >= read_pages * 8 / 10) break;
        }
        fprintf(stderr, "phase1b: read_tracking=%s refaults_read +%lld refaults_write +%lld would=%lld\n",
                rtrack.c_str(), dr, dw, jsonInt(js, "would_compress_bytes"));
        if (sees_reads) {
            if (dr < read_pages * 8 / 10) {
                fprintf(stderr, "FAIL: %lld pages read with %s read tracking, refaults_read grew by %lld\n",
                        read_pages, rtrack.c_str(), dr);
                return 1;
            }
        } else if (dr + dw > read_pages / 20 || jsonInt(js, "would_compress_bytes") < cold_b * 8 / 10) {
            fprintf(stderr, "FAIL: reading the cold region changed the projection with no read tracking "
                            "(refaults +%lld, would_compress_bytes=%lld): something faulted\n",
                    dr + dw, jsonInt(js, "would_compress_bytes"));
            return 1;
        }
    }

    // Phase 2: rewrite the retouch region -> projected refaults.
    const long long rf0 = jsonInt(js, "refaults_write");
    for (size_t c = 0; c < kNumRetouch; ++c) fill(retouch[c], kChunk, 101 + c);  // same bytes, still a write
    const long long want_rf = static_cast<long long>(kNumRetouch * kChunk / kPage) * 8 / 10;
    long long rf = rf0;
    const double t1 = now();
    while (now() - t1 < 20.0) {
        touchHot(hot, ++gen);
        usleep(100 * 1000);
        js = slurp(report);
        rf = jsonInt(js, "refaults_write");
        if (rf - rf0 >= want_rf) break;
    }
    fprintf(stderr, "phase2 report: %s", js.c_str());
    if (rf - rf0 < want_rf) {
        fprintf(stderr, "FAIL: refaults_write grew by %lld, want >= %lld\n", rf - rf0, want_rf);
        return 1;
    }

    // Integrity: observe mode never changes data.
    for (size_t c = 0; c < kNumCold; ++c) if (!check(cold[c], kChunk, 1 + c, "cold", c)) return 1;
    for (size_t c = 0; c < kNumRetouch; ++c) if (!check(retouch[c], kChunk, 101 + c, "retouch", c)) return 1;
    for (size_t c = 0; c < kNumSmall; ++c) if (!check(small[c], kSmallBytes, 7 + c, "small", c)) return 1;
    for (size_t c = 0; c < kNumHot; ++c)
        for (size_t off = 0; off < kChunk; off += kPage)
            if (hot[c][off + 8] != static_cast<unsigned char>(gen + c)) {
                fprintf(stderr, "FAIL: hot chunk %zu page %zu lost a write\n", c, off / kPage);
                return 1;
            }
    // Phase 3: freed pages leave the projection.
    js = slurp(report);
    const long long freed0 = jsonInt(js, "freed_while_compressed");
    const long long staged0 = jsonInt(js, "would_compress_bytes") / static_cast<long long>(kPage);
    for (auto* p : cold) free(p);
    for (auto* p : retouch) free(p);
    for (auto* p : hot) free(p);
    for (auto* p : small) free(p);
    for (auto* p : g_readhot) free(p);
    for (auto* p : rnd) free(p);
    long long would3 = -1, freed3 = 0;
    const double t3 = now();
    while (now() - t3 < 15.0) {
        usleep(200 * 1000);
        js = slurp(report);
        would3 = jsonInt(js, "would_compress_bytes");
        freed3 = jsonInt(js, "freed_while_compressed") - freed0;
        if (would3 >= 0 && would3 < cold_b / 10 && freed3 >= staged0 * 8 / 10) break;
    }
    fprintf(stderr, "phase3: would_compress_bytes=%lld freed_while_compressed +%lld (of %lld projected)\n",
            would3, freed3, staged0);
    if (would3 < 0 || would3 >= cold_b / 10 || freed3 < staged0 * 8 / 10) {
        fprintf(stderr, "FAIL: freed regions are still projected\n");
        return 1;
    }
    fprintf(stderr, "PASS: observe mode (%s)\n", large_only ? "large-only" : "full");
    return 0;
}
