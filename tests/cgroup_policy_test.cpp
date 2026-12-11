// SMASH_CGROUP under interposition, against a fake cgroup v2 directory
// (SMASH_CGROUP_ROOT, written by the test's fixture with
// tests/make_fake_cgroup.cmake: memory.current 1 MiB under a 100 MiB
// memory.max, which is the critical level). From upstream #121; the
// modes with an argument are this branch's.
//
// No argument (test_cgroup_policy_full, test_cgroup_policy_large_only):
//   * the limit is found at startup and the level is critical, by
//     smash_cgroup_info and in the stats line (SIGUSR2);
//   * idle pages that are in memory are still compressed;
//   * the store's pages are kept warm (the counter moves once there are
//     blobs);
//   * every byte reads back.
//
// "off" (test_cgroup_off): SMASH_CGROUP=0 beside the same directory. The
// policy is off (level -1), no cgroup line is printed, and idle pages are
// compressed as ever.
//
// "window" (test_cgroup_window, Linux; SMASH_LARGE_ALLOC_VM_THRESHOLD=64 KiB):
// a page that was skipped is compressed once it is in memory. One 64 KiB
// block inside one 512-page window of the arena, never written: skipped for
// several ticks. Then it is written, and must be compressed while the level
// still holds. The compressor keeps what mincore said about a window for the
// rest of the tick; kept longer, a heap this small would never be asked
// about again.
//
// "nonresident" (test_cgroup_nonresident, Linux): what the policy does with
// pages that are not in memory. Swapping a page out for real needs memory
// pressure (after MADV_PAGEOUT a page waits in the swap cache, where mincore
// still counts it, until reclaim comes by again: on a host with free memory,
// never), so the test uses the two kinds of absent page it can make anywhere:
//   * heap: 16 MiB allocated and never written are not in memory. Idle past
//     the cold timeout they are left alone (compressing one starts with
//     reading it, which is what would bring a swapped page back in) and the
//     skipped counter moves, while 16 MiB beside them that were written are
//     compressed;
//   * store: the page under one of those blobs is dropped (MADV_DONTNEED).
//     At the critical level it stays out for 4 ticks: keeping warm reads
//     resident pages only;
//   * the test then rewrites memory.current to 20 % under the limit. Once
//     the level has decayed to none (10 samples) store pages that are out
//     are asked back: the read-back counter moves, and the page is still
//     not read.
//
// "skip-always" and "skip-pressure" (test_cgroup_skip_always, the default,
// and test_cgroup_skip_pressure, SMASH_CGROUP_SKIP_SWAPPED=1; Linux; from
// upstream #135): the same two blocks with half the limit free, so at level
// none. By default a page that is not in memory is left alone whenever a
// limit is found; with =1 only at a pressure level, so here the block never
// written is taken like any idle page. The second is the control: it shows
// the scenario is one where the rule decides.
//
// "subtick" (test_cgroup_warm_subtick, SMASH_CGROUP_WARM_MS=20; from
// upstream #135): at the critical level the stores are kept warm between
// ticks too, many times a second; with 20 % headroom (level none, the
// store still kept warm) once a tick and not in between. And not while the
// kill switch is off: the switch is thrown in between, and no pass may be
// made from the inert state on.
// "nosub" (test_cgroup_warm_tick_only): without the variable, never between
// ticks. "nowarm" (test_cgroup_warm_off, SMASH_CGROUP_WARM=0 beside
// SMASH_CGROUP_WARM_MS=20): not at all.
//
// Dropping a store page destroys the blobs on it, so this mode never reads
// its data again and leaves with _exit. What it cannot show is a page
// coming back from swap (MADV_WILLNEED does nothing for a dropped page):
// that needs a real limit and a swap device.
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

using CgInfoFn = int (*)(int*, long long*, uint64_t*);
using PageInfoFn = int (*)(const void*, int*, int*, int*);
using BlobFn = void* (*)(const void*);
CgInfoFn cg_info;
PageInfoFn page_info;
BlobFn blob_for;

constexpr size_t kLargeBytes = 2 * 1024 * 1024;
constexpr size_t kNumLarge = 16;
constexpr size_t kSmallBytes = 4 * 1024;
constexpr size_t kNumSmall = 256;
size_t g_page = 4096;

void fill(unsigned char* p, size_t n, size_t seed) {
    // Compressible, and not one byte repeated: a short ramp per block.
    for (size_t j = 0; j < n; ++j) p[j] = static_cast<unsigned char>((seed + (j % 61)) & 0xff);
}
bool check(const unsigned char* p, size_t n, size_t seed, const char* kind, size_t idx) {
    for (size_t j = 0; j < n; ++j) {
        const unsigned char want = static_cast<unsigned char>((seed + (j % 61)) & 0xff);
        if (p[j] != want) {
            fprintf(stderr, "FAIL: %s block %zu byte %zu reads 0x%02x, written 0x%02x\n", kind, idx, j, p[j], want);
            return false;
        }
    }
    return true;
}

// The stats line, as SIGUSR2 prints it to stderr.
std::string captureStats() {
    char path[] = "/tmp/smash-cgpolicy-XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0) return {};
    unlink(path);
    const int saved = dup(2);
    fflush(stderr);
    dup2(fd, 2);
    kill(getpid(), SIGUSR2);   // the handler runs inside kill()
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    lseek(fd, 0, SEEK_SET);
    std::string out;
    char buf[4096];
    for (ssize_t n; (n = read(fd, buf, sizeof(buf))) > 0;) out.append(buf, static_cast<size_t>(n));
    close(fd);
    return out;
}
long field(const std::string& s, const char* needle) {
    const auto pos = s.find(needle);
    if (pos == std::string::npos) return -1;
    return std::strtol(s.c_str() + pos + std::strlen(needle), nullptr, 10);
}

struct Cg { int level = -1; long long headroom = 0; uint64_t c[4] = {}; };
Cg cg() {
    Cg r;
    cg_info(&r.level, &r.headroom, r.c);
    return r;
}

// Pages of [p, p+n) by state, and how many the kernel has in memory.
struct Pages { size_t n = 0, resident_state = 0, compressed = 0, shadow = 0, in_core = 0; };
Pages pages(void* p, size_t n) {
    Pages r;
    for (size_t off = 0; off < n; off += g_page) {
        int st = 0, cold = 0, rc = 0;
        ++r.n;
        if (page_info(static_cast<char*>(p) + off, &st, &cold, &rc) != 0) continue;
        if (st == 1 || st == 4) ++r.resident_state;
        else if (st == 2) ++r.compressed;
        else if (st == 5) ++r.shadow;
    }
#ifdef __linux__
    unsigned char vec[4096];
    for (size_t off = 0; off < n; off += sizeof(vec) * g_page) {
        const size_t len = n - off < sizeof(vec) * g_page ? n - off : sizeof(vec) * g_page;
        if (mincore(static_cast<char*>(p) + off, len, vec) != 0) continue;
        for (size_t k = 0; k < len / g_page; ++k) r.in_core += vec[k] & 1;
    }
#endif
    return r;
}

int basic(const char* mode) {
    void* large[kNumLarge];
    void* small[kNumSmall];
    for (size_t i = 0; i < kNumLarge; ++i) {
        large[i] = malloc(kLargeBytes);
        if (!large[i]) return 1;
        fill(static_cast<unsigned char*>(large[i]), kLargeBytes, i);
    }
    for (size_t i = 0; i < kNumSmall; ++i) {
        small[i] = malloc(kSmallBytes);
        if (!small[i]) return 1;
        fill(static_cast<unsigned char*>(small[i]), kSmallBytes, i ^ 0x5a);
    }
    for (int i = 0; i < 5000; ++i) free(malloc(64));

    std::string stats;
    long compressed = -1;
    Cg c;
    for (int waited = 0; waited < 30; ++waited) {
        sleep(1);
        stats = captureStats();
        compressed = field(stats, " compressed=");
        c = cg();
        if (compressed > 0 && c.level == 2 && c.c[2] > 0) break;
    }
    fprintf(stderr, "cgroup_policy_test: stats: %s", stats.empty() ? "<empty>\n" : stats.c_str());
    int bad = 0;
    if (c.level != 2) {
        fprintf(stderr, "FAIL: level %d, want 2 (critical; -1 = no limit found)\n", c.level);
        ++bad;
    }
    if (field(stats, "[smash cgroup] level=") != 2) {
        fprintf(stderr, "FAIL: the stats line does not say level=2\n");
        ++bad;
    }
    if (c.headroom != (1 << 20)) {
        fprintf(stderr, "FAIL: headroom %lld, the fake cgroup has 1 MiB\n", c.headroom);
        ++bad;
    }
    if (c.c[0] == 0) { fprintf(stderr, "FAIL: no tick counted under pressure\n"); ++bad; }
    if (compressed <= 0) {
        fprintf(stderr, "FAIL: nothing compressed at the critical level (%s)\n", mode);
        ++bad;
    }
    if (c.c[2] == 0) { fprintf(stderr, "FAIL: no store page kept warm with %ld pages compressed\n", compressed); ++bad; }
    for (size_t i = 0; i < kNumLarge; ++i)
        if (!check(static_cast<unsigned char*>(large[i]), kLargeBytes, i, "large", i)) return 1;
    for (size_t i = 0; i < kNumSmall; ++i)
        if (!check(static_cast<unsigned char*>(small[i]), kSmallBytes, i ^ 0x5a, "small", i)) return 1;
    for (size_t i = 0; i < kNumLarge; ++i) free(large[i]);
    for (size_t i = 0; i < kNumSmall; ++i) free(small[i]);
    if (bad) return 1;
    fprintf(stderr, "cgroup_policy_test: PASS (%s, compressed=%ld, warm_pages=%llu)\n", mode, compressed,
            (unsigned long long)c.c[2]);
    return 0;
}

#ifdef __linux__
bool writeFile(const std::string& path, const char* text) {
    const int fd = open(path.c_str(), O_WRONLY | O_TRUNC);
    if (fd < 0) return false;
    const bool ok = write(fd, text, strlen(text)) == static_cast<ssize_t>(strlen(text));
    close(fd);
    return ok;
}
bool inCore(void* page) {
    unsigned char v = 1;
    return mincore(page, g_page, &v) != 0 || (v & 1);
}

int window() {
    constexpr size_t kBlock = 64u << 10;
    constexpr size_t kWindow = 64 * 4096;
    // A block that lies in one window. The arena starts on a window
    // boundary, so the address says so; blocks that straddle one are freed
    // once the right one is found (kept until then, or the next malloc
    // returns the same block).
    unsigned char* p = nullptr;
    void* spare[8];
    int n_spare = 0;
    for (int t = 0; t < 8 && !p; ++t) {
        unsigned char* c = static_cast<unsigned char*>(malloc(kBlock));
        if (!c) return 1;
        if (reinterpret_cast<uintptr_t>(c) % kWindow + kBlock <= kWindow) p = c;
        else spare[n_spare++] = c;
    }
    for (int i = 0; i < n_spare; ++i) free(spare[i]);
    if (!p) { fprintf(stderr, "FAIL: no 64 KiB block inside one 256 KiB window in 8 tries\n"); return 1; }
    Pages pg = pages(p, kBlock);
    if (pg.resident_state != pg.n) {
        fprintf(stderr, "FAIL: the block is not in the arena (is SMASH_LARGE_ALLOC_VM_THRESHOLD 64 KiB?)\n");
        return 1;
    }
    if (pg.in_core != 0) {
        fprintf(stderr, "SKIP: %zu of %zu pages of a block never written are in memory\n", pg.in_core, pg.n);
        return 77;
    }
    // Skipped, and then for 6 ticks more, so that every compressor thread
    // that takes this range has asked about it. (Not a count of skips: the
    // C++ runtime's own 73 KiB block is in the arena at this threshold, and
    // its unwritten pages are skipped too.)
    Cg c;
    uint64_t tick0 = 0;
    for (int t = 0; t < 300; ++t) {
        usleep(100 * 1000);
        c = cg();
        if (!tick0 && c.c[1] >= pg.n) tick0 = c.c[0];
        if (tick0 && c.c[0] >= tick0 + 6) break;
    }
    pg = pages(p, kBlock);
    if (!tick0 || c.c[0] < tick0 + 6 || pg.resident_state != pg.n || pg.in_core != 0) {
        fprintf(stderr, "FAIL: unwritten block: skipped=%llu over %llu ticks, %zu compressed, %zu in memory\n",
                (unsigned long long)c.c[1], (unsigned long long)c.c[0], pg.n - pg.resident_state, pg.in_core);
        return 1;
    }
    fill(p, kBlock, 7);
    for (int t = 0; t < 200; ++t) {
        usleep(100 * 1000);
        pg = pages(p, kBlock);
        if (pg.compressed == pg.n) break;
    }
    c = cg();
    fprintf(stderr, "cgroup_policy_test window: written after %llu skips: %zu of %zu compressed, level=%d\n",
            (unsigned long long)c.c[1], pg.compressed, pg.n, c.level);
    int bad = 0;
    if (c.level != 2) { fprintf(stderr, "FAIL: level %d, want 2\n", c.level); ++bad; }
    if (pg.compressed != pg.n) {
        fprintf(stderr, "FAIL: a block that was skipped while absent is not compressed 20 s after it was written\n");
        ++bad;
    }
    if (!check(p, kBlock, 7, "block", 0)) ++bad;
    free(p);
    if (!bad) fprintf(stderr, "cgroup_policy_test window: PASS\n");
    return bad ? 1 : 0;
}

int nonresident(const char* root) {
    constexpr size_t kSet = 16u << 20;
    unsigned char* out = static_cast<unsigned char*>(malloc(kSet));   // never written
    unsigned char* in = static_cast<unsigned char*>(malloc(kSet));    // written
    if (!out || !in) return 1;
    // A third of every 4 KiB random, so that the blobs are some 1.5 KiB each
    // and every store region holds many pages of them.
    fill(in, kSet, 9);
    uint64_t x = 88172645463325252ull;
    for (size_t off = 0; off < kSet; off += 4096)
        for (size_t j = 0; j < 1408; ++j) {
            x ^= x << 13; x ^= x >> 7; x ^= x << 17;
            in[off + j] = static_cast<unsigned char>(x);
        }
    // The block is page-aligned or not: the whole pages inside it.
    unsigned char* o0 = reinterpret_cast<unsigned char*>((reinterpret_cast<uintptr_t>(out) + g_page - 1) & ~(g_page - 1));
    const size_t olen = (kSet - static_cast<size_t>(o0 - out)) & ~(g_page - 1);
    Pages po = pages(o0, olen);
    if (po.resident_state != po.n) {
        fprintf(stderr, "FAIL: the block is not in the arena, or its pages are not ACTIVE (%zu of %zu)\n",
                po.resident_state, po.n);
        return 1;
    }
    if (po.in_core != 0) {
        fprintf(stderr, "SKIP: %zu of %zu pages of a block never written are in memory\n", po.in_core, po.n);
        return 77;
    }

    // Heap: `in` is compressed, `out` is left alone.
    Pages pi;
    for (int t = 0; t < 300; ++t) {
        usleep(100 * 1000);
        pi = pages(in, kSet);
        if (pi.compressed == pi.n) break;
    }
    sleep(2);
    po = pages(o0, olen);
    Cg c = cg();
    fprintf(stderr, "cgroup_policy_test nonresident: written: %zu of %zu compressed; never written: %zu compressed, "
                    "%zu in shadow, %zu in memory; skipped=%llu\n",
            pi.compressed, pi.n, po.compressed, po.shadow, po.in_core, (unsigned long long)c.c[1]);
    int bad = 0;
    if (c.level != 2) { fprintf(stderr, "FAIL: level %d, want 2\n", c.level); ++bad; }
    if (pi.compressed != pi.n) {
        fprintf(stderr, "FAIL: %zu of %zu idle pages that were in memory are compressed\n", pi.compressed, pi.n);
        ++bad;
    }
    if (po.resident_state != po.n) {
        fprintf(stderr, "FAIL: %zu pages that were not in memory were compressed\n", po.n - po.resident_state);
        ++bad;
    }
    if (po.in_core != 0) {
        fprintf(stderr, "FAIL: %zu pages that were not in memory were brought in\n", po.in_core);
        ++bad;
    }
    if (c.c[1] == 0) { fprintf(stderr, "FAIL: the skipped counter did not move\n"); ++bad; }
    if (bad) return 1;

    // Store: drop the page under one blob. From here on no compressed page
    // of this process may be read.
    // Not a page near the start of a store region (16 MiB, aligned): the
    // region's header is there, and dropping it would break the store.
    void* blob = nullptr;
    for (size_t off = 0; off < kSet && !blob; off += g_page) {
        void* b = blob_for(in + off);
        if (b && (reinterpret_cast<uintptr_t>(b) & ((16u << 20) - 1)) >= (64u << 10) + g_page) blob = b;
    }
    if (!blob) { fprintf(stderr, "FAIL: no blob for a compressed page\n"); return 1; }
    void* bpage = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(blob) & ~(g_page - 1));
    if (madvise(bpage, g_page, MADV_DONTNEED) != 0 || inCore(bpage)) {
        fprintf(stderr, "FAIL: the store page could not be dropped\n");
        return 1;
    }
    const uint64_t warm0 = cg().c[2];
    sleep(4);
    c = cg();
    if (c.c[2] == warm0) { fprintf(stderr, "FAIL: nothing kept warm in 4 ticks\n"); ++bad; }
    if (inCore(bpage)) {
        fprintf(stderr, "FAIL: keeping warm read a store page that was not in memory (critical level)\n");
        ++bad;
    }
    if (c.c[3] != 0) {
        fprintf(stderr, "FAIL: %llu store pages asked back at the critical level\n", (unsigned long long)c.c[3]);
        ++bad;
    }
    if (bad) _exit(1);

    // Room again: 20 % under the limit. The level decays, then pages that
    // are out are asked back.
    if (!writeFile(std::string(root) + "/memory.current", "83886080\n")) {
        fprintf(stderr, "FAIL: cannot rewrite %s/memory.current\n", root);
        _exit(1);
    }
    for (int t = 0; t < 400; ++t) {
        usleep(100 * 1000);
        c = cg();
        if (c.level == 0 && c.c[3] > 0) break;
    }
    fprintf(stderr, "cgroup_policy_test nonresident: with 20 %% headroom: level=%d readback_pages=%llu\n",
            c.level, (unsigned long long)c.c[3]);
    if (c.level != 0) { fprintf(stderr, "FAIL: level %d with 20 %% headroom after 40 s, want 0\n", c.level); ++bad; }
    if (c.c[3] == 0) { fprintf(stderr, "FAIL: no store page asked back with room to spare\n"); ++bad; }
    if (inCore(bpage)) { fprintf(stderr, "FAIL: a store page that was not in memory was read\n"); ++bad; }
    if (!bad) fprintf(stderr, "cgroup_policy_test nonresident: PASS\n");
    fflush(stderr);
    _exit(bad ? 1 : 0);
}

// A third of every 4 KiB random: blobs of some 1.5 KiB, many store pages.
void fillMixed(unsigned char* p, size_t n, size_t seed) {
    fill(p, n, seed);
    uint64_t x = 88172645463325252ull + seed;
    for (size_t off = 0; off < n; off += 4096)
        for (size_t j = 0; j < 1408; ++j) {
            x ^= x << 13; x ^= x >> 7; x ^= x << 17;
            p[off + j] = static_cast<unsigned char>(x);
        }
}
bool waitLevel(int want, int tenths) {
    for (int t = 0; t < tenths; ++t) {
        if (cg().level == want) return true;
        usleep(100 * 1000);
    }
    return cg().level == want;
}

// Pages that are not in memory, with half the limit free.
int skipMode(const char* root, bool always) {
    const char* name = always ? "skip-always" : "skip-pressure";
    if (!writeFile(std::string(root) + "/memory.current", "52428800\n")) {
        fprintf(stderr, "FAIL: cannot rewrite %s/memory.current\n", root);
        return 1;
    }
    // The fixture's directory is at the critical level, and a level holds
    // for 10 samples after its last trigger.
    if (!waitLevel(0, 400)) { fprintf(stderr, "FAIL: level %d with half the limit free, want 0\n", cg().level); return 1; }
    const uint64_t skipped0 = cg().c[1];
    constexpr size_t kSet = 16u << 20;
    unsigned char* out = static_cast<unsigned char*>(malloc(kSet));   // never written
    unsigned char* in = static_cast<unsigned char*>(malloc(kSet));    // written
    if (!out || !in) return 1;
    fillMixed(in, kSet, 9);
    unsigned char* o0 = reinterpret_cast<unsigned char*>((reinterpret_cast<uintptr_t>(out) + g_page - 1) & ~(g_page - 1));
    const size_t olen = (kSet - static_cast<size_t>(o0 - out)) & ~(g_page - 1);
    Pages po = pages(o0, olen);
    if (po.resident_state != po.n) {
        fprintf(stderr, "FAIL: the block is not in the arena, or its pages are not ACTIVE (%zu of %zu)\n",
                po.resident_state, po.n);
        return 1;
    }
    if (po.in_core != 0) {
        fprintf(stderr, "SKIP: %zu of %zu pages of a block never written are in memory\n", po.in_core, po.n);
        return 77;
    }
    Pages pi;
    for (int t = 0; t < 300; ++t) {
        usleep(100 * 1000);
        pi = pages(in, kSet);
        po = pages(o0, olen);
        if (pi.compressed == pi.n && (always || po.compressed == po.n)) break;
    }
    if (always) sleep(3);   // ticks in which the other block could be taken
    po = pages(o0, olen);
    const Cg c = cg();
    const uint64_t skipped = c.c[1] - skipped0;
    fprintf(stderr, "cgroup_policy_test %s: level=%d; written: %zu of %zu compressed; never written: "
                    "%zu compressed, %zu in memory; skipped=%llu\n",
            name, c.level, pi.compressed, pi.n, po.compressed, po.in_core, (unsigned long long)skipped);
    int bad = 0;
    if (c.level != 0) { fprintf(stderr, "FAIL: level %d, want 0\n", c.level); ++bad; }
    if (pi.compressed != pi.n) {
        fprintf(stderr, "FAIL: %zu of %zu idle pages that were in memory are compressed\n", pi.compressed, pi.n);
        ++bad;
    }
    if (always) {
        if (po.resident_state != po.n) {
            fprintf(stderr, "FAIL: %zu pages that were not in memory were compressed\n", po.n - po.resident_state);
            ++bad;
        }
        if (po.in_core != 0) { fprintf(stderr, "FAIL: %zu pages that were not in memory were brought in\n", po.in_core); ++bad; }
        if (skipped == 0) { fprintf(stderr, "FAIL: the skipped counter did not move\n"); ++bad; }
    } else {
        if (po.compressed != po.n) {
            fprintf(stderr, "FAIL: SMASH_CGROUP_SKIP_SWAPPED=1 at level none: %zu of %zu absent pages were taken\n",
                    po.compressed, po.n);
            ++bad;
        }
        if (skipped != 0) { fprintf(stderr, "FAIL: %llu pages skipped at level none\n", (unsigned long long)skipped); ++bad; }
    }
    for (size_t off = 0; off < olen; off += g_page)
        if (o0[off] != 0) { fprintf(stderr, "FAIL: a byte never written reads %d\n", o0[off]); ++bad; break; }
    if (!bad) fprintf(stderr, "cgroup_policy_test %s: PASS\n", name);
    return bad ? 1 : 0;
}

// Keeping the store warm between ticks. kind: 0 SMASH_CGROUP_WARM_MS set,
// 1 not set, 2 SMASH_CGROUP_WARM=0.
int subtick(const char* root, int kind) {
    using WarmFn = int (*)(uint64_t*);
    const auto warm_info = reinterpret_cast<WarmFn>(dlsym(RTLD_DEFAULT, "smash_cgroup_warm_info"));
    if (!warm_info) { fprintf(stderr, "FAIL: libsmash lacks smash_cgroup_warm_info\n"); return 1; }
    constexpr size_t kSet = 16u << 20;
    unsigned char* in = static_cast<unsigned char*>(malloc(kSet));
    if (!in) return 1;
    fillMixed(in, kSet, 3);
    Pages pi;
    for (int t = 0; t < 300; ++t) {
        usleep(100 * 1000);
        pi = pages(in, kSet);
        if (pi.compressed == pi.n) break;
    }
    if (pi.compressed != pi.n) {
        fprintf(stderr, "FAIL: %zu of %zu idle pages compressed after 30 s\n", pi.compressed, pi.n);
        return 1;
    }
    auto subs = [&] { uint64_t v = 0; warm_info(&v); return v; };
    int bad = 0;
    Cg c0 = cg();
    uint64_t s0 = subs();
    sleep(3);
    Cg c1 = cg();
    uint64_t s1 = subs();
    fprintf(stderr, "cgroup_policy_test subtick(%d): critical, 3 s: %llu passes between ticks, %llu pages read, level=%d\n",
            kind, (unsigned long long)(s1 - s0), (unsigned long long)(c1.c[2] - c0.c[2]), c1.level);
    if (c1.level != 2) { fprintf(stderr, "FAIL: level %d, want 2\n", c1.level); ++bad; }
    if (kind == 2) {
        if (s1 != 0 || c1.c[2] != 0) { fprintf(stderr, "FAIL: SMASH_CGROUP_WARM=0, and the store was read\n"); ++bad; }
    } else if (kind == 1) {
        if (s1 != 0) { fprintf(stderr, "FAIL: passes between ticks without SMASH_CGROUP_WARM_MS\n"); ++bad; }
        if (c1.c[2] == c0.c[2]) { fprintf(stderr, "FAIL: nothing kept warm in 3 ticks\n"); ++bad; }
    } else {
        // 20 ms apart is 150 in 3 s; the coordinator sleeps in 10 ms steps,
        // and the host may be busy. Once a tick would be 3.
        if (s1 - s0 < 30) { fprintf(stderr, "FAIL: %llu passes between ticks in 3 s, want 30 or more\n", (unsigned long long)(s1 - s0)); ++bad; }
        // 16 MiB at some 1.5 KiB a page is a store of 1500 pages, and the
        // three ticks read 4500 by themselves: a pass must read its share.
        if (c1.c[2] - c0.c[2] < (s1 - s0) * 512) {
            fprintf(stderr, "FAIL: %llu passes read %llu pages of a store of some 1500\n",
                    (unsigned long long)(s1 - s0), (unsigned long long)(c1.c[2] - c0.c[2]));
            ++bad;
        }
        if (c1.c[3] != 0) { fprintf(stderr, "FAIL: store pages asked back at the critical level\n"); ++bad; }
    }
    if (kind != 0 || bad) {
        if (!bad) fprintf(stderr, "cgroup_policy_test subtick(%d): PASS\n", kind);
        return bad ? 1 : 0;
    }
    // The kill switch: off means nothing of the policy runs, between ticks
    // either. The level is still critical (the directory has not changed).
    {
        using Toggle = int (*)();
        const auto off = reinterpret_cast<Toggle>(dlsym(RTLD_DEFAULT, "smash_disable"));
        const auto on = reinterpret_cast<Toggle>(dlsym(RTLD_DEFAULT, "smash_enable"));
        if (!off || !on) { fprintf(stderr, "FAIL: libsmash lacks smash_disable/smash_enable\n"); return 1; }
        off();
        for (int t = 0; t < 100; ++t) {
            usleep(100 * 1000);
            pi = pages(in, kSet);
            if (pi.compressed == 0 && pi.shadow == 0) break;
        }
        usleep(300 * 1000);   // the drain is done; a pass in flight is over
        s0 = subs();
        sleep(2);
        s1 = subs();
        fprintf(stderr, "cgroup_policy_test subtick: switch off, 2 s: %llu passes between ticks, %zu pages compressed\n",
                (unsigned long long)(s1 - s0), pi.compressed);
        if (pi.compressed != 0) { fprintf(stderr, "FAIL: %zu pages still compressed 10 s after smash_disable\n", pi.compressed); ++bad; }
        if (s1 != s0) { fprintf(stderr, "FAIL: %llu passes between ticks while the kill switch is off\n", (unsigned long long)(s1 - s0)); ++bad; }
        on();
        for (int t = 0; t < 300; ++t) {
            usleep(100 * 1000);
            pi = pages(in, kSet);
            if (pi.compressed == pi.n) break;
        }
        if (pi.compressed != pi.n) { fprintf(stderr, "FAIL: %zu of %zu pages compressed 30 s after smash_enable\n", pi.compressed, pi.n); ++bad; }
        s0 = subs();
        sleep(1);
        if (subs() == s0) { fprintf(stderr, "FAIL: no pass between ticks after smash_enable, at the critical level\n"); ++bad; }
        if (bad) return 1;
    }
    // 20 % under the limit: no pressure level once the hold is over, and
    // the store is still kept warm (under 25 %), by the tick alone.
    if (!writeFile(std::string(root) + "/memory.current", "83886080\n")) {
        fprintf(stderr, "FAIL: cannot rewrite %s/memory.current\n", root);
        return 1;
    }
    if (!waitLevel(0, 400)) { fprintf(stderr, "FAIL: level %d with 20 %% headroom, want 0\n", cg().level); return 1; }
    sleep(2);   // a pass in flight when the level changed
    c0 = cg();
    s0 = subs();
    sleep(4);
    c1 = cg();
    s1 = subs();
    pi = pages(in, kSet);
    fprintf(stderr, "cgroup_policy_test subtick: level none, 4 s: %llu passes between ticks, %llu pages read\n",
            (unsigned long long)(s1 - s0), (unsigned long long)(c1.c[2] - c0.c[2]));
    if (s1 != s0) { fprintf(stderr, "FAIL: %llu passes between ticks at level none\n", (unsigned long long)(s1 - s0)); ++bad; }
    if (c1.c[2] == c0.c[2]) { fprintf(stderr, "FAIL: the tick kept nothing warm with 20 %% headroom\n"); ++bad; }
    if (pi.compressed != pi.n) { fprintf(stderr, "FAIL: the block did not stay compressed (%zu of %zu)\n", pi.compressed, pi.n); ++bad; }
    if (!bad) fprintf(stderr, "cgroup_policy_test subtick: PASS\n");
    return bad ? 1 : 0;
}
#endif

}  // namespace

int main(int argc, char** argv) {
    const char* lo = getenv("SMASH_LARGE_ONLY");
    const char* mode = (lo && lo[0] == '1') ? "large-only" : "full";
    const char* root = getenv("SMASH_CGROUP_ROOT");
    if (!root) { fprintf(stderr, "FAIL: SMASH_CGROUP_ROOT is not set\n"); return 1; }
    cg_info = reinterpret_cast<CgInfoFn>(dlsym(RTLD_DEFAULT, "smash_cgroup_info"));
    page_info = reinterpret_cast<PageInfoFn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    blob_for = reinterpret_cast<BlobFn>(dlsym(RTLD_DEFAULT, "smash_compressed_blob_for"));
    if (!cg_info || !page_info || !blob_for) {
        fprintf(stderr, "FAIL: libsmash is not preloaded, or lacks smash_cgroup_info\n");
        return 1;
    }
    g_page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    if (argc > 1 && !strcmp(argv[1], "off")) {
        unsigned char* p = static_cast<unsigned char*>(malloc(4u << 20));
        if (!p) return 1;
        fill(p, 4u << 20, 5);
        Pages pg;
        for (int t = 0; t < 300; ++t) {
            usleep(100 * 1000);
            pg = pages(p, 4u << 20);
            if (pg.compressed == pg.n) break;
        }
        const std::string stats = captureStats();
        const Cg c = cg();
        int bad = 0;
        if (c.level != -1) { fprintf(stderr, "FAIL: level %d with SMASH_CGROUP=0, want -1\n", c.level); ++bad; }
        if (stats.find("[smash cgroup]") != std::string::npos) {
            fprintf(stderr, "FAIL: a cgroup line in the stats with SMASH_CGROUP=0\n");
            ++bad;
        }
        if (stats.find("[smash stats]") == std::string::npos) { fprintf(stderr, "FAIL: no stats line\n"); ++bad; }
        if (c.c[0] | c.c[1] | c.c[2] | c.c[3]) { fprintf(stderr, "FAIL: the policy's counters moved\n"); ++bad; }
        if (pg.compressed != pg.n) {
            fprintf(stderr, "FAIL: %zu of %zu idle pages compressed\n", pg.compressed, pg.n);
            ++bad;
        }
        if (!check(p, 4u << 20, 5, "large", 0)) ++bad;
        free(p);
        if (!bad) fprintf(stderr, "cgroup_policy_test off: PASS\n");
        return bad ? 1 : 0;
    }
    if (argc > 1 && !strcmp(argv[1], "window")) {
#ifdef __linux__
        return window();
#else
        fprintf(stderr, "SKIP: Linux only\n");
        return 77;
#endif
    }
    if (argc > 1 && !strcmp(argv[1], "nonresident")) {
#ifdef __linux__
        return nonresident(root);
#else
        fprintf(stderr, "SKIP: Linux only\n");
        return 77;
#endif
    }
#ifdef __linux__
    if (argc > 1 && !strcmp(argv[1], "skip-always")) return skipMode(root, true);
    if (argc > 1 && !strcmp(argv[1], "skip-pressure")) return skipMode(root, false);
    if (argc > 1 && !strcmp(argv[1], "subtick")) return subtick(root, 0);
    if (argc > 1 && !strcmp(argv[1], "nosub")) return subtick(root, 1);
    if (argc > 1 && !strcmp(argv[1], "nowarm")) return subtick(root, 2);
#endif
    if (argc > 1) { fprintf(stderr, "FAIL: unknown mode %s\n", argv[1]); return 1; }
    return basic(mode);
}
