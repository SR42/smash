// bench_prefetch_scan: fault-prefetch workload (sequential scan vs random access
// over a cold, compressed heap). Run under the preloaded libsmash:
//
//   SMASH_COLD_TIMEOUT_SEC=2 SMASH_REPORT=out.%p LD_PRELOAD=libsmash.so \
//       ./bench_prefetch_scan [--mb 256] [--obj 512] [--cool 12] [--rand-frac 0.05]
//
// Fill: --mb MiB of --obj-byte objects (512 B: slab pages in full mode;
// >= 1 MiB: large VmRegion spans in both modes), compressible text, chained
// in allocation order. Then, each after a --cool second idle window so the
// heap is compressed again:
//   seq  — read every object in allocation order (a scan),
//   rand — read --rand-frac of the objects in random order (point lookups),
// verifying every byte read against the fill. METRIC lines report wall time,
// throughput and RSS after each phase; smash's own fault and prefetch counts
// are in the SMASH_REPORT file.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>
#include <dlfcn.h>
#ifdef __APPLE__
#include <mach/mach.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

static double rssMb() {
#ifdef __APPLE__
    mach_task_basic_info info;
    mach_msg_type_number_t n = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &n) != KERN_SUCCESS) return 0;
    return info.resident_size / 1048576.0;
#else
    // open/read into a stack buffer: no stdio FILE (heap-allocated, so its
    // buffer may sit on a page smash has compressed).
    char buf[128];
    int fd = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    long pages = 0, res = 0;
    if (sscanf(buf, "%ld %ld", &pages, &res) != 2) return -1;
    return res * (double)sysconf(_SC_PAGESIZE) / 1048576.0;
#endif
}

// smash_get_stats() from the preloaded libsmash, if any: decompression
// faults per phase. -1 when smash is not loaded.
struct SmashStatsAbi {
    unsigned long long managed_bytes, compressed_pages, compressed_bytes, stored_bytes,
        compressions, decompress_faults;
};
static long long smashFaults() {
    using Fn = int (*)(SmashStatsAbi*);
    static Fn fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "smash_get_stats"));
    SmashStatsAbi st{};
    if (!fn || fn(&st) != 0) return -1;
    return static_cast<long long>(st.decompress_faults);
}

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint64_t rnd() {
    rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17;
    return rng_state;
}

// Compressible but object-specific content: words from a small vocabulary
// plus the object index, so a misplaced page cannot verify.
static void fill(char* p, size_t n, size_t idx) {
    static const char* const kWords[] = {"alpha ", "bravo ", "charlie ", "delta ", "echo ",
                                         "foxtrot ", "golf ", "hotel ", "india ", "juliet "};
    size_t off = 0, w = idx;
    while (off < n) {
        const char* s = kWords[w++ % 10];
        size_t l = strlen(s);
        if (off + l > n) l = n - off;
        memcpy(p + off, s, l);
        off += l;
    }
    if (n >= sizeof(idx)) memcpy(p, &idx, sizeof(idx));
}

static bool check(const char* p, size_t n, size_t idx, char* scratch) {
    fill(scratch, n, idx);
    return memcmp(p, scratch, n) == 0;
}

int main(int argc, char** argv) {
    size_t total_mb = 256, obj = 512;
    int cool = 12;
    double rand_frac = 0.05;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--mb") && i + 1 < argc) total_mb = strtoul(argv[++i], nullptr, 10);
        else if (!strcmp(argv[i], "--obj") && i + 1 < argc) obj = strtoul(argv[++i], nullptr, 10);
        else if (!strcmp(argv[i], "--cool") && i + 1 < argc) cool = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--rand-frac") && i + 1 < argc) rand_frac = atof(argv[++i]);
        else { fprintf(stderr, "usage: %s [--mb N] [--obj BYTES] [--cool SEC] [--rand-frac F]\n", argv[0]); return 2; }
    }
    const size_t count = total_mb * 1048576 / obj;
    std::vector<char*> objs(count);
    char* scratch = static_cast<char*>(malloc(obj));
    using clk = std::chrono::steady_clock;
    auto secs = [](clk::time_point a, clk::time_point b) { return std::chrono::duration<double>(b - a).count(); };

    auto t0 = clk::now();
    for (size_t i = 0; i < count; ++i) {
        objs[i] = static_cast<char*>(malloc(obj));
        fill(objs[i], obj, i);
    }
    printf("METRIC objects %zu\nMETRIC obj_bytes %zu\nMETRIC fill_sec %.3f\nMETRIC fill_rss_mb %.1f\n",
           count, obj, secs(t0, clk::now()), rssMb());
    fflush(stdout);

    long bad = 0;
    std::this_thread::sleep_for(std::chrono::seconds(cool));
    printf("METRIC cold_rss_mb %.1f\n", rssMb());
    long long f0 = smashFaults();
    t0 = clk::now();
    for (size_t i = 0; i < count; ++i) bad += !check(objs[i], obj, i, scratch);
    double s = secs(t0, clk::now());
    long long f1 = smashFaults();
    printf("METRIC seq_sec %.3f\nMETRIC seq_mb_per_s %.1f\nMETRIC seq_rss_mb %.1f\nMETRIC seq_faults %lld\n",
           s, total_mb / s, rssMb(), f0 < 0 ? -1 : f1 - f0);
    fflush(stdout);

    std::this_thread::sleep_for(std::chrono::seconds(cool));
    printf("METRIC cold2_rss_mb %.1f\n", rssMb());
    const size_t nrand = std::max<size_t>(1, (size_t)(count * rand_frac));
    std::vector<double> lat(nrand);
    f0 = smashFaults();
    t0 = clk::now();
    for (size_t k = 0; k < nrand; ++k) {
        const size_t i = rnd() % count;
        auto a = clk::now();
        bad += !check(objs[i], obj, i, scratch);
        lat[k] = std::chrono::duration<double, std::micro>(clk::now() - a).count();
    }
    s = secs(t0, clk::now());
    f1 = smashFaults();
    std::sort(lat.begin(), lat.end());
    printf("METRIC rand_n %zu\nMETRIC rand_sec %.3f\nMETRIC rand_p50_us %.2f\nMETRIC rand_p99_us %.2f\n"
           "METRIC rand_rss_mb %.1f\nMETRIC rand_faults %lld\n",
           nrand, s, lat[nrand / 2], lat[(size_t)(nrand * 0.99)], rssMb(), f0 < 0 ? -1 : f1 - f0);
    // RSS a few seconds later: prefetched-but-unused pages still resident?
    std::this_thread::sleep_for(std::chrono::seconds(cool));
    printf("METRIC rand_settle_rss_mb %.1f\n", rssMb());
    printf("METRIC verify_errors %ld\nMETRIC workload_done 1\n", bad);
    fflush(stdout);
    for (char* p : objs) free(p);
    free(scratch);
    return bad ? 1 : 0;
}
