// End-to-end kill-switch test, run under LD_PRELOAD / DYLD_INSERT_LIBRARIES in
// both modes (SMASH_LARGE_ONLY=0/1) and for each trigger:
//   kill_switch_test api     smash_disable() / smash_enable()
//   kill_switch_test signal  SMASH_DISABLE_SIGNAL / SMASH_ENABLE_SIGNAL
//   kill_switch_test file    SMASH_CONTROL_FILE "disable" / "enable"
//
// Sequence:
//   1. allocate compressible large (>= 1 MiB: compressible in both modes) and
//      small chunks, each with its own byte pattern; wait until pages compress.
//   2. trigger the disable WITHOUT touching the data (so the drain, not the
//      fault handler, must restore every page); wait for "inert".
//   3. assert: compressed_pages == 0; every page of every chunk is mapped
//      PROT_READ|PROT_WRITE by the kernel (/proc/self/maps on Linux,
//      mach_vm_region on macOS); the data is byte-exact; a full read+write
//      pass plus 3 more compressor ticks induce zero smash faults and no page
//      compresses again.
//   4. re-enable with the same trigger; assert pages compress again and read
//      back byte-exact through the fault path.
//
// This branch's additions to the sequence: the drain serves no fault and
// leaves no back-off behind (a restore by the switch is not an access), every
// page's idle count is 0 once the switch is off, and with the api trigger a
// disable is acted on at once, not at the next tick. And three more runs,
// each through the API:
//   kill_switch_test restart         (SMASH_COLD_TIMEOUT_SEC=8) pages that
//      have been idle for a while lose that count when the switch goes off,
//      it stays 0 while the switch is off, and counting starts from 0 when
//      it goes on again: enabling does not compress what was idle before.
//   kill_switch_test start-disabled  (SMASH_START_DISABLED=1) off and inert
//      from the start, nothing is compressed until smash_enable().
//   kill_switch_test same-signal     (both signal variables name SIGUSR1) the
//      signal switches off, and does not switch on again: one signal does
//      one thing. ctest also wants the warning on stderr.
//   kill_switch_test protected       a page that is ACTIVE and not writable
//      is writable once inert. The test protects pages of its own to stand
//      in for the race that leaves such a page behind (a batched mprotect
//      landing on a page a fault has just restored): 300 of them, each a
//      mapping of its own, more than the sweep reads from the kernel's map
//      in one go.
#include "clobber_env.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif

namespace {

struct Status {  // mirrors SmashSafetyStatus (include/smash/smash.h)
    int disabled, inert;
    unsigned long long compressed_pages, reclaimed_pages, faults, decompress_faults, decompress_failures,
        watchdog_trips;
    unsigned cold_floor_ticks, slo_multiplier_x256;
    unsigned long long fault_rate, fault_p99_us;
    char reason[128];
};
using status_fn = int (*)(Status*);
using toggle_fn = int (*)();
using info_fn = int (*)(const void*, int*, int*, int*);
status_fn g_status;
toggle_fn g_disable, g_enable;
info_fn g_info;   // smash_page_info: state, idle count, back-off count

constexpr size_t kPage = 4096;
constexpr size_t kLargeBytes = 2 * 1024 * 1024;
constexpr size_t kNumLarge = 16;
constexpr size_t kSmallBytes = 4096;
constexpr size_t kNumSmall = 256;

unsigned char* g_large[kNumLarge];
unsigned char* g_small[kNumSmall];

unsigned char pat(size_t chunk, size_t off) {
    // Compressible (runs of 64), never all-zero, distinct per chunk.
    return static_cast<unsigned char>(1 + ((chunk * 7 + off / 64) % 251));
}
void fill(unsigned char* p, size_t n, size_t id) {
    for (size_t j = 0; j < n; ++j) p[j] = pat(id, j);
}
bool check(const unsigned char* p, size_t n, size_t id, const char* what) {
    for (size_t j = 0; j < n; ++j)
        if (p[j] != pat(id, j)) {
            fprintf(stderr, "FAIL: %s chunk %zu byte %zu = 0x%02x want 0x%02x\n", what, id, j,
                    p[j], pat(id, j));
            return false;
        }
    return true;
}
bool checkAll(const char* when) {
    for (size_t i = 0; i < kNumLarge; ++i)
        if (!check(g_large[i], kLargeBytes, i, when)) return false;
    for (size_t i = 0; i < kNumSmall; ++i)
        if (!check(g_small[i], kSmallBytes, 1000 + i, when)) return false;
    return true;
}
// Rewrite every byte with its own value: a write to every page.
void writeAll() {
    for (size_t i = 0; i < kNumLarge; ++i)
        for (size_t j = 0; j < kLargeBytes; j += kPage)
            *reinterpret_cast<volatile unsigned char*>(g_large[i] + j) = pat(i, j);
    for (size_t i = 0; i < kNumSmall; ++i)
        *reinterpret_cast<volatile unsigned char*>(g_small[i]) = pat(1000 + i, 0);
}

Status status() {
    Status s{};
    if (g_status(&s) != 0) {
        fprintf(stderr, "FAIL: smash_safety_status failed\n");
        exit(1);
    }
    return s;
}

// Is [p, p+n) entirely mapped read+write?
bool rangeIsRw(const void* p, size_t n) {
    const uintptr_t lo = reinterpret_cast<uintptr_t>(p) & ~(kPage - 1);
    const uintptr_t hi = reinterpret_cast<uintptr_t>(p) + n;
#if defined(__linux__)
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return false;
    char line[512];
    uintptr_t covered = lo;
    bool ok = true;
    while (fgets(line, sizeof(line), f)) {
        unsigned long s = 0, e = 0;
        char perms[8] = {};
        if (sscanf(line, "%lx-%lx %7s", &s, &e, perms) != 3) continue;
        if (e <= lo || s >= hi) continue;
        if (perms[0] != 'r' || perms[1] != 'w') {
            fprintf(stderr, "  non-RW VMA %lx-%lx %s overlaps [%lx,%lx)\n", s, e, perms,
                    (unsigned long)lo, (unsigned long)hi);
            ok = false;
        }
        if (s <= covered && e > covered) covered = e;
    }
    fclose(f);
    return ok && covered >= hi;
#elif defined(__APPLE__)
    mach_vm_address_t addr = lo;
    while (addr < hi) {
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info{};
        mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        mach_vm_address_t a = addr;
        if (mach_vm_region(mach_task_self(), &a, &size, VM_REGION_BASIC_INFO_64,
                           reinterpret_cast<vm_region_info_t>(&info), &cnt, &obj) != KERN_SUCCESS)
            return false;
        if (a > addr) return false;  // hole
        if ((info.protection & (VM_PROT_READ | VM_PROT_WRITE)) != (VM_PROT_READ | VM_PROT_WRITE)) {
            fprintf(stderr, "  non-RW region at %llx prot=%d\n", (unsigned long long)a,
                    info.protection);
            return false;
        }
        addr = a + size;
    }
    return true;
#else
    (void)lo; (void)hi;
    return true;
#endif
}

bool allRw() {
    for (size_t i = 0; i < kNumLarge; ++i)
        if (!rangeIsRw(g_large[i], kLargeBytes)) { fprintf(stderr, "  large %zu\n", i); return false; }
    for (size_t i = 0; i < kNumSmall; ++i)
        if (!rangeIsRw(g_small[i], kSmallBytes)) { fprintf(stderr, "  small %zu\n", i); return false; }
    return true;
}

// Every 16th page of the large chunks, through smash_page_info: the largest
// idle count and back-off count, and how many are not ACTIVE (state 1).
struct Sample { int max_cold = 0, min_cold = 1 << 30, max_recompress = 0, not_active = 0, n = 0; };
Sample samplePages() {
    Sample r;
    for (size_t i = 0; i < kNumLarge; ++i)
        for (size_t j = 0; j < kLargeBytes; j += 16 * kPage) {
            int st = 0, cold = 0, rc = 0;
            if (g_info(g_large[i] + j, &st, &cold, &rc) != 0) continue;
            ++r.n;
            if (st != 1) ++r.not_active;
            if (cold > r.max_cold) r.max_cold = cold;
            if (cold < r.min_cold) r.min_cold = cold;
            if (rc > r.max_recompress) r.max_recompress = rc;
        }
    return r;
}

double nowSec() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) / 1e9;
}

void writeControl(const char* word) {
    const char* path = getenv("SMASH_CONTROL_FILE");
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { fprintf(stderr, "FAIL: open %s\n", path); exit(1); }
    if (write(fd, word, strlen(word)) < 0) { fprintf(stderr, "FAIL: write\n"); exit(1); }
    close(fd);
}

bool waitFor(const char* what, int sec, bool (*pred)(const Status&)) {
    for (int ms = 0; ms < sec * 1000; ms += 50) {
        if (pred(status())) return true;
        usleep(50 * 1000);
    }
    fprintf(stderr, "FAIL: timed out after %d s waiting for %s\n", sec, what);
    return false;
}

}  // namespace

int main(int argc, char** argv) {
    clobberEnvIfAsked();   // TEST_CLOBBER_ENV=1: the *_clobbered_env tests
    const std::string run = argc > 1 ? argv[1] : "api";
    // The extra runs use the API as their trigger.
    const std::string mech = (run == "signal" || run == "file") ? run : "api";
    const char* lo = getenv("SMASH_LARGE_ONLY");
    const char* mode = lo && lo[0] == '1' ? "large-only" : "full";
    fprintf(stderr, "kill_switch_test: run=%s mode=%s\n", run.c_str(), mode);

    g_status = reinterpret_cast<status_fn>(dlsym(RTLD_DEFAULT, "smash_safety_status"));
    g_disable = reinterpret_cast<toggle_fn>(dlsym(RTLD_DEFAULT, "smash_disable"));
    g_enable = reinterpret_cast<toggle_fn>(dlsym(RTLD_DEFAULT, "smash_enable"));
    g_info = reinterpret_cast<info_fn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!g_status || !g_disable || !g_enable || !g_info) {
        fprintf(stderr, "FAIL: smash safety API not exported (not running under libsmash?)\n");
        return 1;
    }
    if (run == "start-disabled") {
        Status s = status();
        if (!s.disabled || !s.inert || std::strncmp(s.reason, "startup", 7) != 0) {
            fprintf(stderr, "FAIL: SMASH_START_DISABLED=1 but disabled=%d inert=%d reason=\"%s\"\n",
                    s.disabled, s.inert, s.reason);
            return 1;
        }
    }
    if (mech == "file") writeControl("enable");

    for (size_t i = 0; i < kNumLarge; ++i) {
        g_large[i] = static_cast<unsigned char*>(malloc(kLargeBytes));
        fill(g_large[i], kLargeBytes, i);
    }
    for (size_t i = 0; i < kNumSmall; ++i) {
        g_small[i] = static_cast<unsigned char*>(malloc(kSmallBytes));
        fill(g_small[i], kSmallBytes, 1000 + i);
    }
    for (int i = 0; i < 5000; ++i) free(malloc(64));  // past any warmup gate

    if (run == "same-signal") {
        raise(SIGUSR1);
        if (!waitFor("the signal to switch smash off", 5,
                     [](const Status& s2) { return s2.disabled && s2.inert; }))
            return 1;
        raise(SIGUSR1);
        sleep(2);
        Status s = status();
        if (!s.disabled) {
            fprintf(stderr, "FAIL: the disable signal switched smash on again\n");
            return 1;
        }
        fprintf(stderr, "kill_switch_test: PASS (same-signal, %s)\n", mode);
        return 0;
    }

    if (run == "start-disabled") {
        sleep(4);   // several cold timeouts
        Status s = status();
        if (s.compressed_pages != 0 || !s.disabled || !s.inert) {
            fprintf(stderr, "FAIL: started disabled, yet compressed=%llu disabled=%d inert=%d\n",
                    s.compressed_pages, s.disabled, s.inert);
            return 1;
        }
        if (!allRw()) { fprintf(stderr, "FAIL: a page was protected while disabled\n"); return 1; }
        if (g_enable() != 0) { fprintf(stderr, "FAIL: smash_enable()\n"); return 1; }
        if (!waitFor("pages to be reclaimed after enable", 40,
                     [](const Status& s2) { return s2.reclaimed_pages >= 1024; }))
            return 1;
        if (!checkAll("after enable")) return 1;
        fprintf(stderr, "kill_switch_test: PASS (start-disabled, %s)\n", mode);
        return 0;
    }

    if (run == "restart") {
        // The cold timeout is long here: the pages only grow idle.
        sleep(4);
        Sample a = samplePages();
        if (a.n == 0 || a.min_cold < 2) {
            fprintf(stderr, "SKIP: pages did not grow idle (%d sampled, least idle count %d)\n",
                    a.n, a.min_cold);
            return 77;
        }
        if (g_disable() != 0) { fprintf(stderr, "FAIL: smash_disable()\n"); return 1; }
        Sample b = samplePages();
        if (b.max_cold != 0 || b.not_active != 0) {
            fprintf(stderr, "FAIL: switch off, yet idle count up to %d (was %d..%d), %d pages not ACTIVE\n",
                    b.max_cold, a.min_cold, a.max_cold, b.not_active);
            return 1;
        }
        sleep(2);
        b = samplePages();
        if (b.max_cold != 0) {
            fprintf(stderr, "FAIL: idle time was counted while the switch was off (up to %d)\n", b.max_cold);
            return 1;
        }
        if (g_enable() != 0) { fprintf(stderr, "FAIL: smash_enable()\n"); return 1; }
        Sample c = samplePages();
        if (c.max_cold > 1) {
            fprintf(stderr, "FAIL: switch on again and idle counts start at %d, not 0\n", c.max_cold);
            return 1;
        }
        sleep(3);
        Sample d = samplePages();
        Status s = status();
        if (d.min_cold < 1 || d.max_cold > 5 || s.compressed_pages != 0) {
            fprintf(stderr, "FAIL: 3 s after enabling: idle counts %d..%d (want 1..5), compressed=%llu\n",
                    d.min_cold, d.max_cold, s.compressed_pages);
            return 1;
        }
        fprintf(stderr, "kill_switch_test: idle counts %d..%d -> 0 (off) -> %d..%d 3 s after on\n",
                a.min_cold, a.max_cold, d.min_cold, d.max_cold);
        if (!checkAll("after restart")) return 1;
        fprintf(stderr, "kill_switch_test: PASS (restart, %s)\n", mode);
        return 0;
    }

    // Wait for RECLAIMED pages (frame dropped, PROT_NONE / uffd-MISSING), not
    // just shadow copies: the drain must exercise real decompress-in-place.
    if (!waitFor("pages to be reclaimed", 40,
                 [](const Status& s) { return s.reclaimed_pages >= 1024; }))
        return 1;
    if (run == "protected") {
        // ACTIVE pages that are not writable: written (so restored, if
        // compressed), then protected by the test itself. Every fourth page
        // of the first chunks, so that each is a mapping of its own.
        for (size_t k = 0; k < 300; ++k) {
            const size_t c = k / 100, off = (4 * (k % 100) + 8) * kPage;
            volatile unsigned char* q = g_large[c] + off;
            *q = pat(c, off);
            if (mprotect(const_cast<unsigned char*>(q), kPage, PROT_READ) != 0) {
                fprintf(stderr, "FAIL: mprotect\n");
                return 1;
            }
        }
    }
    Status s0 = status();
    fprintf(stderr, "kill_switch_test: compressed=%llu (reclaimed=%llu) before disable\n",
            s0.compressed_pages, s0.reclaimed_pages);

    // 2. Disable. No data access until the drain has finished.
    if (mech == "api") {
        int rc = g_disable();
        if (rc != 0) { fprintf(stderr, "FAIL: smash_disable() = %d\n", rc); return 1; }
    } else if (mech == "signal") {
        kill(getpid(), SIGUSR1);
    } else {
        writeControl("disable");
    }
    if (!waitFor("inert", 30, [](const Status& s) { return s.disabled && s.inert; })) return 1;
    Status s1 = status();
    fprintf(stderr, "kill_switch_test: disabled (reason=\"%s\") compressed=%llu faults=%llu\n",
            s1.reason, s1.compressed_pages, s1.faults);
    if (s1.compressed_pages != 0) {
        fprintf(stderr, "FAIL: %llu pages still compressed after the drain\n", s1.compressed_pages);
        return 1;
    }
    const char* want = mech == "api" ? "api" : mech == "signal" ? "signal" : "control-file";
    if (std::strncmp(s1.reason, want, std::strlen(want)) != 0) {
        fprintf(stderr, "FAIL: reason \"%s\", want \"%s\"\n", s1.reason, want);
        return 1;
    }
    // The drain is not an access: no fault was served for it, and no page
    // carries a back-off or an idle count out of it. (A few faults are the
    // test's own: in full mode its stdio and the control file's write touch
    // small blocks on pages that were compressed. The drain is thousands.)
    if ((s1.faults - s0.faults) * 8 > s0.compressed_pages) {
        fprintf(stderr, "FAIL: the drain of %llu pages was counted as %llu faults\n",
                s0.compressed_pages, s1.faults - s0.faults);
        return 1;
    }
    {
        // The protected run wrote to pages itself: those faults count.
        Sample d = samplePages();
        if (run == "protected") d.max_recompress = 0;
        // SMASH_MODE=compress_only: the blocks are the system allocator's,
        // outside the arena, and smash_page_info does not answer for them.
        const char* sm = getenv("SMASH_MODE");
        const bool external = sm && std::strcmp(sm, "compress_only") == 0;
        if ((d.n == 0 && !external) || d.not_active != 0 || d.max_recompress != 0 || d.max_cold != 0) {
            fprintf(stderr, "FAIL: after the drain, of %d sampled pages %d are not ACTIVE; "
                            "back-off count up to %d, idle count up to %d (want 0, 0)\n",
                    d.n, d.not_active, d.max_recompress, d.max_cold);
            return 1;
        }
    }
    // 3. Inert: kernel protections are plain RW, data is exact, no faults.
    if (!allRw()) { fprintf(stderr, "FAIL: protected page left after the drain\n"); return 1; }
    if (!checkAll("after drain")) return 1;
    writeAll();
    sleep(3);  // >= 3 compressor ticks while disabled
    if (!checkAll("after disabled ticks")) return 1;
    writeAll();
    Status s2 = status();
    if (s2.faults != s1.faults) {
        fprintf(stderr, "FAIL: %llu smash faults induced while disabled\n", s2.faults - s1.faults);
        return 1;
    }
    if (s2.compressed_pages != 0 || !s2.disabled) {
        fprintf(stderr, "FAIL: compressed=%llu disabled=%d while disabled\n", s2.compressed_pages,
                s2.disabled);
        return 1;
    }
    if (!allRw()) { fprintf(stderr, "FAIL: protection re-applied while disabled\n"); return 1; }
    fprintf(stderr, "kill_switch_test: inert OK (0 faults across a full read+write pass + 3 s)\n");

    // A request is acted on when it is made, not at the next tick (a tick
    // is a second apart): eight more rounds, each disable timed.
    if (run == "api") {
        double worst = 0;
        for (int k = 0; k < 8; ++k) {
            if (g_enable() != 0) { fprintf(stderr, "FAIL: smash_enable() in round %d\n", k); return 1; }
            usleep((37 + 113 * k) * 1000);   // not in step with the tick
            const double t0 = nowSec();
            if (g_disable() != 0) { fprintf(stderr, "FAIL: smash_disable() in round %d\n", k); return 1; }
            const double dt = nowSec() - t0;
            if (dt > worst) worst = dt;
        }
        fprintf(stderr, "kill_switch_test: slowest of 8 disables %.0f ms\n", worst * 1000);
        if (worst > 0.5) {
            fprintf(stderr, "FAIL: a disable took %.0f ms: it waited for a tick\n", worst * 1000);
            return 1;
        }
    }

    // 4. Re-enable: compression resumes and the data survives it.
    if (mech == "api") {
        int rc = g_enable();
        if (rc != 0) { fprintf(stderr, "FAIL: smash_enable() = %d\n", rc); return 1; }
    } else if (mech == "signal") {
        kill(getpid(), SIGUSR2);
    } else {
        writeControl("enable");
    }
    if (!waitFor("re-enable", 10, [](const Status& s) { return !s.disabled; })) return 1;
    if (!waitFor("pages to be reclaimed again", 40,
                 [](const Status& s) { return s.reclaimed_pages >= 1024; }))
        return 1;
    Status s3 = status();
    if (!checkAll("after re-enable")) return 1;
    Status s4 = status();
    fprintf(stderr, "kill_switch_test: re-enabled, reclaimed=%llu, read-back faults=%llu\n",
            s3.reclaimed_pages, s4.faults - s3.faults);
    if (s4.decompress_faults == s3.decompress_faults) {
        fprintf(stderr, "FAIL: read-back of reclaimed pages took no decompress fault\n");
        return 1;
    }
    if (s4.decompress_failures != 0) {
        fprintf(stderr, "FAIL: %llu decompression failures\n", s4.decompress_failures);
        return 1;
    }
    fprintf(stderr, "kill_switch_test: PASS (%s, %s)\n", run.c_str(), mode);
    return 0;
}
