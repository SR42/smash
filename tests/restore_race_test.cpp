// restore_race_test: a page must never become accessible before its
// decompressed contents are in place.
//
// restorePageContents()'s macOS path made the page PROT_RW and only then
// copied the decompressed bytes in. Any thread that touched the page inside
// that window, without faulting, read the page's old backing (stale or zero)
// and its writes were overwritten by the copy (lost writes). The faulting
// thread itself is safe (it stays suspended until the restore is done); the
// victim is every OTHER thread: a neighbour on a shared slab page, or any
// thread while the kill-switch drain or a prefetch restores pages it owns.
//
// Built against libsmash_testhooks (SMASH_TEST_HOOKS): SMASH_TEST_RESTORE_GAP_US
// widens the window deterministically. A victim thread polls the target page's
// protection (no touch, so it never faults) and, the moment the page is
// writable, reads one byte and writes a marker. After the restore finishes the
// marker must still be there and the byte read must be the page's data.
//
//   restore_race_test fault|drain|prefetch [trials]
//     fault:    another thread faults the target page
//     drain:    smash_disable() restores every compressed page (kill switch)
//     prefetch: another thread scans the pages before the target; the
//               adaptive prefetcher restores the target as part of the stream
//
// From upstream #156, where it is macOS only (the probe reads the page's
// protection with mach_vm_region) and Linux reports SKIP. This branch runs
// it on Linux too. There the restore writes through /proc/self/mem while the
// page is inaccessible, so the test guards that order: with the page made
// accessible first (the fallback when /proc/self/mem cannot be written),
// every trial loses its write.
//
// The Linux probe: a raw pwrite64 from the page into a memfd. The kernel
// copies from an inaccessible page with EFAULT and no signal, so the victim
// never faults and never restores the page itself. (Raw: libsmash's write
// wrappers restore the page on EFAULT.) And a page is ready for a trial once
// its state is COMPRESSED (smash_page_info), not once it is inaccessible:
// here that is also what the read check's arming looks like, and a page in
// COMPRESSED_SHADOW still has its frame.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#if !defined(__APPLE__) && !defined(__linux__)
int main() {
    fprintf(stderr, "SKIP: restore_race_test has no page-protection probe for this system\n");
    return 77;
}
#else
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#else
#include <sys/mman.h>
#include <sys/syscall.h>
#endif

namespace {

struct Status {  // mirrors SmashSafetyStatus (include/smash/smash.h)
    int disabled, inert;
    unsigned long long compressed_pages, reclaimed_pages, faults, decompress_faults,
        decompress_failures, watchdog_trips;
    unsigned cold_floor_ticks, slo_multiplier_x256;
    unsigned long long fault_rate, fault_p99_us;
    char reason[128];
};
using status_fn = int (*)(Status*);
using toggle_fn = int (*)();

size_t g_pg;
unsigned char* g_buf;
size_t g_pages;

unsigned char pat(size_t page, size_t off) { return static_cast<unsigned char>(0x11 + page * 7 + off / 64); }

#ifdef __APPLE__
// Current protection of the page at `p`, or -1 if unmapped.
int protOf(const void* p) {
    mach_vm_address_t a = reinterpret_cast<mach_vm_address_t>(p);
    mach_vm_size_t sz = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj = MACH_PORT_NULL;
    if (mach_vm_region(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64,
                       reinterpret_cast<vm_region_info_t>(&info), &cnt, &obj) != KERN_SUCCESS)
        return -1;
    if (a > reinterpret_cast<mach_vm_address_t>(p)) return -1;
    return info.protection;
}

bool accessibleNow(const void* p) {
    const int pr = protOf(p);
    return pr >= 0 && (pr & VM_PROT_WRITE);
}

bool waitNone(size_t page, int timeout_s) {
    for (int i = 0; i < timeout_s * 100; ++i) {
        if (protOf(g_buf + page * g_pg) == VM_PROT_NONE) return true;
        usleep(10000);
    }
    return false;
}
#else
int g_probe_fd = -1;
using info_fn = int (*)(const void*, int*, int*, int*);
info_fn g_page_info;

// True once the kernel can read the page: one byte of it copied into the
// memfd. EFAULT, and no signal, while it is inaccessible.
bool accessibleNow(const void* p) {
    return syscall(SYS_pwrite64, g_probe_fd, p, 1, 0) == 1;
}

// The page is COMPRESSED (2): dropped, PROT_NONE, its contents in the blob.
bool waitNone(size_t page, int timeout_s) {
    for (int i = 0; i < timeout_s * 100; ++i) {
        int st = -1, cold = 0, rc = 0;
        if (g_page_info(g_buf + page * g_pg, &st, &cold, &rc) == 0 && st == 2) return true;
        usleep(10000);
    }
    return false;
}
#endif

struct Victim {
    size_t page;
    std::atomic<bool> armed{false}, done{false}, saw_rw{false};
    unsigned char read_val = 0;
    size_t off_r = 0, off_w = 0;
    uint64_t marker = 0;
};

void* victim(void* arg) {
    auto* v = static_cast<Victim*>(arg);
    unsigned char* p = g_buf + v->page * g_pg;
    v->armed.store(true);
    for (long spins = 0; spins < 200000000L; ++spins) {
        if (accessibleNow(p + v->off_r)) {
            v->read_val = *reinterpret_cast<volatile unsigned char*>(p + v->off_r);
            *reinterpret_cast<volatile uint64_t*>(p + v->off_w) = v->marker;
            v->saw_rw.store(true);
            break;
        }
    }
    v->done.store(true);
    return nullptr;
}

struct Toucher { size_t first, last; };
void* toucher(void* arg) {
    auto* t = static_cast<Toucher*>(arg);
    volatile unsigned sink = 0;
    for (size_t pg = t->first; pg <= t->last; ++pg) sink = sink + g_buf[pg * g_pg + 1];
    return nullptr;
}

}  // namespace

int main(int argc, char** argv) {
    const char* mode = argc > 1 ? argv[1] : "fault";
    const int trials = argc > 2 ? atoi(argv[2]) : 6;
    const bool drain = !strcmp(mode, "drain"), prefetch = !strcmp(mode, "prefetch");
    if (!drain && !prefetch && strcmp(mode, "fault")) { fprintf(stderr, "usage: %s fault|drain|prefetch\n", argv[0]); return 2; }
    auto st = reinterpret_cast<status_fn>(dlsym(RTLD_DEFAULT, "smash_safety_status"));
    auto dis = reinterpret_cast<toggle_fn>(dlsym(RTLD_DEFAULT, "smash_disable"));
    auto ena = reinterpret_cast<toggle_fn>(dlsym(RTLD_DEFAULT, "smash_enable"));
    if (!st || !dis || !ena) { fprintf(stderr, "FAIL: not running under libsmash\n"); return 1; }

#ifdef __linux__
    g_page_info = reinterpret_cast<info_fn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    g_probe_fd = static_cast<int>(syscall(SYS_memfd_create, "restore_race_probe", 0));
    if (!g_page_info || g_probe_fd < 0 || ftruncate(g_probe_fd, 4096) != 0) {
        fprintf(stderr, "FAIL: no smash_page_info or no memfd for the probe\n");
        return 1;
    }
#endif
    g_pg = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    g_pages = (2u << 20) / g_pg;  // 2 MiB: a large allocation, compressible in both modes
    g_buf = static_cast<unsigned char*>(malloc(g_pages * g_pg));
    for (size_t pg = 0; pg < g_pages; ++pg)
        for (size_t j = 0; j < g_pg; ++j) g_buf[pg * g_pg + j] = pat(pg, j);

    // This branch's: trials far enough apart that one's read-ahead does not
    // reach the next one's pages, and a lead long enough for the stream to
    // reach the target (a lone fault restores nothing here, the second one
    // two pages ahead, the third four). macOS keeps upstream's numbers.
#ifdef __APPLE__
    const size_t kFirst = 8, kStep = 6, kLead = 4;
#else
    const size_t kFirst = 16, kStep = 16, kLead = 6;
#endif
    // The window is only there under libsmash_testhooks: a trial whose
    // restore took less than the gap never had it.
    const char* gap_env = getenv("SMASH_TEST_RESTORE_GAP_US");
    const long gap_us = gap_env ? atol(gap_env) : 0;
    auto nowUs = [] {
        timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<long>(ts.tv_sec) * 1000000L + ts.tv_nsec / 1000;
    };
    int lost = 0, bad_read = 0, opened = 0, ran = 0, gapped = 0, by_prefetch = 0;
    for (int k = 0; k < trials; ++k) {
        const size_t target = kFirst + static_cast<size_t>(k) * kStep;
        if (target + 2 >= g_pages) break;
        bool ready = waitNone(target, 60);
        for (size_t pg = target - kLead; ready && prefetch && pg < target; ++pg) ready = waitNone(pg, 60);
        if (!ready) {
            fprintf(stderr, "FAIL: page %zu never compressed\n", target);
            return 1;
        }
        Victim v;
        v.page = target;
        v.off_r = g_pg / 2 + 5;
        v.off_w = g_pg / 4;
        v.marker = 0xC0FFEE0000ull + static_cast<uint64_t>(k);
        pthread_t vt, tt;
        pthread_create(&vt, nullptr, victim, &v);
        while (!v.armed.load()) usleep(100);
        usleep(2000);
        Toucher t{prefetch ? target - kLead : target, prefetch ? target - 1 : target};
        const long t0 = nowUs();
        if (drain) {
            if (dis() != 0) { fprintf(stderr, "FAIL: smash_disable\n"); return 1; }
        } else {
            pthread_create(&tt, nullptr, toucher, &t);
            pthread_join(tt, nullptr);
        }
        // The restore is complete once the restoring call returned; give a
        // prefetch (restored from the toucher's fault) the same guarantee by
        // touching the target ourselves (a fault, if it is still compressed).
#ifdef __linux__
        if (prefetch) {   // was it the stream that restored the target?
            int pst = -1, cold = 0, rc = 0;
            if (g_page_info(g_buf + target * g_pg, &pst, &cold, &rc) == 0 && pst != 2) ++by_prefetch;
        }
#endif
        volatile unsigned char sync = g_buf[target * g_pg + 3];
        (void)sync;
        if (gap_us > 0 && nowUs() - t0 >= gap_us) ++gapped;
        pthread_join(vt, nullptr);
        ++ran;
        unsigned char* p = g_buf + target * g_pg;
        const uint64_t got = *reinterpret_cast<uint64_t*>(p + v.off_w);
        const unsigned char want_r = pat(target, v.off_r);
        if (v.saw_rw.load()) {
            ++opened;
            if (got != v.marker) {
                ++lost;
                fprintf(stderr, "LOST WRITE: %s trial %d page %zu: wrote %#llx while the page was being "
                        "restored, now %#llx\n", mode, k, target, (unsigned long long)v.marker,
                        (unsigned long long)got);
            }
            if (v.read_val != want_r) {
                ++bad_read;
                fprintf(stderr, "BAD READ: %s trial %d page %zu: read %#x (want %#x)%s\n", mode, k, target,
                        v.read_val, want_r, v.read_val == 0 ? " zero" : "");
            }
        }
        // Restore the page's pattern where the victim wrote, for later checks.
        for (size_t j = v.off_w; j < v.off_w + 8; ++j) p[j] = pat(target, j);
        if (drain && ena() != 0) { fprintf(stderr, "FAIL: smash_enable\n"); return 1; }
    }
    // Every page's data must be intact (the victim's marker excepted, rewritten above).
    long corrupt = 0;
    for (size_t pg = 0; pg < g_pages; ++pg)
        for (size_t j = 0; j < g_pg; ++j)
            if (g_buf[pg * g_pg + j] != pat(pg, j)) ++corrupt;
    Status s{};
    st(&s);
    // A run that could not have seen the defect is not a pass: no window
    // (not libsmash_testhooks, or no SMASH_TEST_RESTORE_GAP_US), a victim
    // that never saw its page accessible, or, in prefetch mode on Linux, a
    // target the stream never restored (the trial was a plain fault then).
    bool inert = ran == 0 || gapped < ran || opened < ran;
#ifdef __linux__
    if (prefetch && by_prefetch < ran) inert = true;
#endif
    const bool bad = lost || bad_read || corrupt;
    fprintf(stderr, "restore_race_test %s: trials=%d victim_saw_rw=%d widened=%d by_prefetch=%d lost_writes=%d "
            "bad_reads=%d corrupt_bytes=%ld faults=%llu decompress_faults=%llu -> %s\n", mode, ran, opened,
            gapped, by_prefetch, lost, bad_read, corrupt, s.faults, s.decompress_faults,
            bad ? "FAIL" : inert ? "FAIL (inert: the window was not there or not looked into)" : "PASS");
    return (bad || inert) ? 1 : 0;
}
#endif
