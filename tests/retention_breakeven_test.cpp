// SMASH_RETENTION=breakeven (src/compress/retention.h): the thrash window of
// a page is the break-even gap of its bucket, stamped on the page when it is
// compressed, instead of the shared window (the cold floor). One executable,
// run in full and large-only mode (tests/CMakeLists.txt).
//
// Run with SMASH_COLD_TIMEOUT_SEC=1 (shared window 1 tick),
// SMASH_RETENTION=breakeven, SMASH_RETENTION_PRICE=0.0001 (so cheap that
// every compression's break-even gap is above the clamp),
// SMASH_RETENTION_WMAX_SEC=20, SMASH_STATS_SIGNAL=1, SMASH_DEFER_PHASES_MS=0.
//   1. Fill two 2 MiB chunks and wait until they are compressed. Their pages
//      are stamped before any bucket window exists: they keep the shared
//      1-tick window.
//   2. Wait for the coordinator to publish the bucket windows: the SIGUSR2
//      field retention_w (mean window, ticks) reaches the 20-tick clamp.
//   3. Fill a third chunk C and wait until it is compressed: its pages are
//      stamped with the 20-tick window (its bucket's, or the pooled window of
//      all buckets when C's allocation site is new to the compressor). A
//      fresh chunk, not a re-read of B: refaults that form a sequential
//      stream are never thrash.
//   4. Sleep 6 s and read one page of C: 6 ticks spent compressed is within
//      its 20-tick break-even window -> the refault is THRASH. (Without the
//      mode the 1-tick shared window classifies it benign.)
//   5. Read one page of A, compressed since step 1 with the shared window ->
//      benign: windows are per page, from the compression that admitted it.
//   6. Byte-exact read-back of the three chunks.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <signal.h>
#include <string>
#include <thread>
#include <unistd.h>

namespace {

constexpr size_t kChunk = 2 * 1024 * 1024;

std::string captureSigusr2Stats() {
    char path[] = "/tmp/smash-retention-stats-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return {};
    unlink(path);
    int saved = dup(2);
    if (saved < 0) { close(fd); return {}; }
    fflush(stderr);
    if (dup2(fd, 2) < 0) { close(saved); close(fd); return {}; }
    kill(getpid(), SIGUSR2);  // handler runs synchronously inside kill()
    fsync(fd);
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    lseek(fd, 0, SEEK_SET);
    std::string out;
    char buf[4096];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n <= 0) break;
        out.append(buf, static_cast<size_t>(n));
    }
    close(fd);
    return out;
}

long parseField(const std::string& s, const char* needle) {
    auto pos = s.find(needle);
    if (pos == std::string::npos) return -1;
    pos += std::strlen(needle);
    char* end = nullptr;
    long v = std::strtol(s.c_str() + pos, &end, 10);
    if (end == s.c_str() + pos) return -1;
    return v;
}

struct Stats { long compressed = -1, thrash = -1, refaults = -1, window = -1, stamped = -1; };

Stats readStats() {
    Stats st;
    std::string s = captureSigusr2Stats();
    st.compressed = parseField(s, "compressed=");
    st.window = parseField(s, "retention_w=");
    auto wpos = s.find("retention_w=");
    if (wpos != std::string::npos) {
        auto slash = s.find('/', wpos);
        if (slash != std::string::npos) st.stamped = std::strtol(s.c_str() + slash + 1, nullptr, 10);
    }
    auto pos = s.find("refault_thrash=");
    if (pos != std::string::npos) {
        st.thrash = parseField(s, "refault_thrash=");
        auto slash = s.find('/', pos);
        if (slash != std::string::npos) st.refaults = std::strtol(s.c_str() + slash + 1, nullptr, 10);
    }
    return st;
}

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Poll until at least `want` pages are compressed; returns the count or -1.
long waitCompressed(long want, int max_polls) {
    Stats st;
    for (int i = 0; i < max_polls; ++i) {
        st = readStats();
        if (st.compressed >= want) return st.compressed;
        sleepMs(100);
    }
    return -1;
}

}  // namespace

int main() {
    const char* lo = getenv("SMASH_LARGE_ONLY");
    const char* mode = (lo && lo[0] == '1') ? "large-only" : "full";
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const long chunk_pages = static_cast<long>(kChunk / page);

    auto* a = static_cast<unsigned char*>(std::malloc(kChunk));
    auto* b = static_cast<unsigned char*>(std::malloc(kChunk));
    if (!a || !b) { fprintf(stderr, "FAIL: malloc\n"); return 1; }
    // Compressible but not zero pages (zero pages carry no bucket window).
    for (size_t j = 0; j < kChunk; ++j) {
        a[j] = static_cast<unsigned char>(0x40 + (j / 64) % 16);
        b[j] = static_cast<unsigned char>(0x80 + (j / 64) % 16);
    }

    // 1. Both chunks compressed.
    Stats st = readStats();
    if (st.compressed < 0 || st.thrash < 0) {
        fprintf(stderr, "FAIL: SIGUSR2 stats missing compressed=/refault_thrash= (%s)\n", mode);
        return 1;
    }
    const long want = 2 * chunk_pages * 9 / 10;
    const long full = waitCompressed(want, 600);
    if (full < 0) {
        fprintf(stderr, "FAIL: chunks never compressed (want>=%ld, %s)\n", want, mode);
        return 1;
    }

    // 2. Bucket windows published (recomputed every 16 ticks).
    bool published = false;
    for (int i = 0; i < 400; ++i) {  // <= 40 s
        st = readStats();
        if (st.window >= 20) { published = true; break; }
        sleepMs(100);
    }
    if (!published) {
        fprintf(stderr, "FAIL: no break-even window published (retention_w=%ld, want 20; "
                        "-1 = field missing, %s)\n", st.window, mode);
        return 1;
    }

    // 3. A third chunk, compressed under the published windows.
    volatile unsigned sink = 0;
    auto* c = static_cast<unsigned char*>(std::malloc(kChunk));
    if (!c) { fprintf(stderr, "FAIL: malloc\n"); return 1; }
    for (size_t j = 0; j < kChunk; ++j) c[j] = static_cast<unsigned char>(0xc0 + (j / 64) % 16);
    const long stamped0 = st.stamped;
    if (waitCompressed(full + chunk_pages * 9 / 10, 600) < 0) {
        fprintf(stderr, "FAIL: chunk C never compressed (%s)\n", mode);
        return 1;
    }
    st = readStats();
    if (st.stamped < stamped0 + chunk_pages / 2) {
        fprintf(stderr, "FAIL: chunk C compressed without break-even windows "
                        "(stamped %ld -> %ld, %s)\n", stamped0, st.stamped, mode);
        return 1;
    }

    // 4. Six ticks compressed < 20-tick break-even window -> thrash.
    sleepMs(6000);
    Stats before = readStats();
    sink = sink + c[(static_cast<size_t>(chunk_pages) / 2) * page];
    Stats after = readStats();
    if (after.refaults <= before.refaults) {
        fprintf(stderr, "FAIL: reading a compressed page of C did not refault (%ld/%ld -> %ld/%ld, %s)\n",
                before.thrash, before.refaults, after.thrash, after.refaults, mode);
        return 1;
    }
    if (after.thrash <= before.thrash) {
        fprintf(stderr, "FAIL: a refault 6 s after reclaim, inside its 20 s break-even window, "
                        "was not classified thrash (refault_thrash %ld/%ld -> %ld/%ld, %s)\n",
                before.thrash, before.refaults, after.thrash, after.refaults, mode);
        return 1;
    }

    // 5. A's pages carry the shared 1-tick window of their compression.
    before = readStats();
    sink = sink + a[(static_cast<size_t>(chunk_pages) / 2 + 3) * page];
    after = readStats();
    if (after.refaults <= before.refaults) {
        fprintf(stderr, "FAIL: reading a compressed page of A did not refault (%ld/%ld -> %ld/%ld, %s)\n",
                before.thrash, before.refaults, after.thrash, after.refaults, mode);
        return 1;
    }
    if (after.thrash != before.thrash) {
        fprintf(stderr, "FAIL: a page compressed before any bucket window was classified with one "
                        "(refault_thrash %ld/%ld -> %ld/%ld, %s)\n",
                before.thrash, before.refaults, after.thrash, after.refaults, mode);
        return 1;
    }

    // 6. Integrity.
    for (size_t j = 0; j < kChunk; ++j) {
        if (a[j] != static_cast<unsigned char>(0x40 + (j / 64) % 16) ||
            b[j] != static_cast<unsigned char>(0x80 + (j / 64) % 16) ||
            c[j] != static_cast<unsigned char>(0xc0 + (j / 64) % 16)) {
            fprintf(stderr, "FAIL: byte %zu corrupted (%s)\n", j, mode);
            return 1;
        }
    }
    std::free(a);
    std::free(b);
    std::free(c);
    fprintf(stderr, "retention_breakeven_test: OK (%s) window=%ld, stamped page thrash, "
                    "unstamped page benign (final %ld/%ld)\n",
            mode, st.window, after.thrash, after.refaults);
    (void)sink;
    return 0;
}
