// Thrash classification for the recompression back-off: a refault counts as
// thrash only if it comes soon after the page was reclaimed (within
// SMASH_THRASH_WINDOW_TICKS ticks spent COMPRESSED). One executable, run in
// full and large-only mode (tests/CMakeLists.txt).
//
// Before this split every COMPRESSED -> ACTIVE fault bumped the page's
// recompress count and latched its bucket's bias, so one random read of a
// page that had sat compressed for minutes doubled the cold wait of its whole
// (arena, size class). The SIGUSR2 stats field refault_thrash=T/N counts the
// thrash-classified refaults T out of all decompress refaults N.
//
// Run with SMASH_COLD_TIMEOUT_SEC=1, SMASH_THRASH_WINDOW_TICKS=3,
// SMASH_STATS_SIGNAL=1, SMASH_DEFER_PHASES_MS=0.
//   1. Fill two 2 MiB chunks (large allocs: compressible in both modes) and
//      wait until they are compressed.
//   2. SOON: read one page of chunk A right after the compressed count
//      reaches its full value -> T must grow. Retried on a later page if the
//      poll missed the window (slow runner): the read page recompresses at
//      the 1-tick floor, so the full value comes back.
//   3. LATE: sleep 8 s (> 3 ticks) and read a page of chunk B, compressed
//      since step 1 -> N must grow and T must not.
//   4. Byte-exact read-back of both chunks.

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <signal.h>
#include <thread>
#include <unistd.h>

namespace {

constexpr size_t kChunk = 2 * 1024 * 1024;

// The stats are read into a static buffer: readStats must not allocate.
// Its heap blocks would come from refills in this thread, and a refill
// settles every page of its batch (settleAllocPage) -- a refault of the
// test's own heap pages inside the LATE window, classified like any other
// (one recompressed two ticks earlier counts as thrash), not the chunk-B
// refault the window is there to measure.
char g_stats[1 << 16];

// Fills g_stats (NUL-terminated); false on error.
bool captureSigusr2Stats() {
    g_stats[0] = 0;
    char path[] = "/tmp/smash-thrash-stats-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return false;
    unlink(path);
    int saved = dup(2);
    if (saved < 0) { close(fd); return false; }
    fflush(stderr);
    if (dup2(fd, 2) < 0) { close(saved); close(fd); return false; }
    kill(getpid(), SIGUSR2);  // handler runs synchronously inside kill()
    fsync(fd);
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    lseek(fd, 0, SEEK_SET);
    size_t n = 0;
    for (;;) {
        ssize_t r = read(fd, g_stats + n, sizeof(g_stats) - 1 - n);
        if (r <= 0) break;
        n += static_cast<size_t>(r);
        if (n >= sizeof(g_stats) - 1) break;
    }
    g_stats[n] = 0;
    close(fd);
    return true;
}

long parseField(const char* s, const char* needle) {
    const char* pos = std::strstr(s, needle);
    if (!pos) return -1;
    pos += std::strlen(needle);
    char* end = nullptr;
    long v = std::strtol(pos, &end, 10);
    if (end == pos) return -1;
    return v;
}

struct Stats { long compressed = -1, thrash = -1, refaults = -1; };

Stats readStats() {
    Stats st;
    captureSigusr2Stats();
    st.compressed = parseField(g_stats, "compressed=");
    if (const char* pos = std::strstr(g_stats, "refault_thrash=")) {
        st.thrash = parseField(pos, "refault_thrash=");
        if (const char* slash = std::strchr(pos, '/')) st.refaults = std::strtol(slash + 1, nullptr, 10);
    }
    return st;
}

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

}  // namespace

int main() {
    const char* lo = getenv("SMASH_LARGE_ONLY");
    const char* mode = (lo && lo[0] == '1') ? "large-only" : "full";
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const long chunk_pages = static_cast<long>(kChunk / page);

    auto* a = static_cast<unsigned char*>(std::malloc(kChunk));
    auto* b = static_cast<unsigned char*>(std::malloc(kChunk));
    if (!a || !b) { fprintf(stderr, "FAIL: malloc\n"); return 1; }
    std::memset(a, 0x5a, kChunk);
    std::memset(b, 0xa5, kChunk);

    // 1. Wait until (nearly) both chunks are compressed.
    const long want = 2 * chunk_pages * 9 / 10;
    Stats st;
    long full = -1;
    for (int i = 0; i < 600; ++i) {  // <= 60 s
        st = readStats();
        if (st.compressed < 0 || st.thrash < 0) {
            fprintf(stderr, "FAIL: SIGUSR2 stats missing compressed=/refault_thrash= (%s)\n", mode);
            return 1;
        }
        if (st.compressed >= want) { full = st.compressed; break; }
        sleepMs(100);
    }
    if (full < 0) {
        fprintf(stderr, "FAIL: chunks never compressed (compressed=%ld want>=%ld, %s)\n",
                st.compressed, want, mode);
        return 1;
    }

    // 2. SOON: refault right after reclaim -> thrash.
    volatile unsigned sink = 0;
    const long t0 = st.thrash, n0 = st.refaults;
    bool soon_ok = false;
    for (long k = 0; k < 40 && !soon_ok; ++k) {
        // Every 8th page: the fault prefetch window decompresses neighbours.
        sink = sink + a[static_cast<size_t>((k * 8) % chunk_pages) * page];
        Stats s1 = readStats();
        if (s1.thrash > t0) { soon_ok = true; st = s1; break; }
        // Missed the window: wait for the read page to recompress (1-tick
        // floor), then try the next page as soon as the count is back.
        for (int i = 0; i < 100; ++i) {
            sleepMs(50);
            s1 = readStats();
            if (s1.compressed >= full) break;
        }
        st = s1;
    }
    if (!soon_ok) {
        fprintf(stderr, "FAIL: a refault right after reclaim was not classified thrash "
                        "(refault_thrash %ld/%ld -> %ld/%ld, %s)\n",
                t0, n0, st.thrash, st.refaults, mode);
        return 1;
    }

    // 3. LATE: chunk B has been compressed for >= 8 ticks -> not thrash.
    sleepMs(8000);
    Stats before = readStats();
    sink = sink + b[(static_cast<size_t>(chunk_pages) / 2) * page];
    Stats after = readStats();
    if (after.refaults <= before.refaults) {
        fprintf(stderr, "FAIL: reading a compressed page did not refault (%ld/%ld -> %ld/%ld, %s)\n",
                before.thrash, before.refaults, after.thrash, after.refaults, mode);
        return 1;
    }
    if (after.thrash != before.thrash) {
        fprintf(stderr, "FAIL: a refault 8 s after reclaim was classified thrash "
                        "(refault_thrash %ld/%ld -> %ld/%ld, %s)\n",
                before.thrash, before.refaults, after.thrash, after.refaults, mode);
        return 1;
    }

    // 4. Integrity.
    for (size_t j = 0; j < kChunk; ++j) {
        if (a[j] != 0x5a || b[j] != 0xa5) {
            fprintf(stderr, "FAIL: byte %zu corrupted (%s)\n", j, mode);
            return 1;
        }
    }
    std::free(a);
    std::free(b);
    fprintf(stderr, "thrash_classify_test: OK (%s) soon->thrash, late->benign (final %ld/%ld)\n",
            mode, after.thrash, after.refaults);
    (void)sink;
    return 0;
}
