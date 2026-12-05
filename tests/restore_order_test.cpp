// restore_order_test: no store may be lost because smash made a page
// accessible before it finished writing the page's contents (issue #157).
//
// Built against libsmash_testhooks. Every place where smash makes a page
// accessible during a restore (or while undoing a compression attempt) calls
// the test hook testRestoreGap(page): it calls this program's exported
// smash_test_gap_callback(page) and then sleeps SMASH_TEST_RESTORE_GAP_US.
// A victim thread stores a marker into that page inside the sleep, as any
// application thread could. The marker must survive what smash does next;
// before #157 the compress-undo paths and the Linux restore fallbacks
// memcpy'd the old bytes over it.
//
//   restore_order_test fault|drain|prefetch|reject|protnone
//     fault     another thread faults each target page (decompress restore)
//     drain     smash_disable() restores every compressed page
//     prefetch  another thread scans the pages; adaptive prefetch restores
//     reject    incompressible pages, SMASH_DEFERRED_RECLAIM=0: every
//               attempt is a ratio reject that hands the page back
//     protnone  SMASH_DEFERRED_RECLAIM=0 SMASH_P2_CHUNK=0
//               SMASH_TEST_FAIL_PROTNONE=1: compressPage's PROT_NONE "fails"
//               (VMA cap) and the page is handed back
//     storefail SMASH_DEFERRED_RECLAIM=0 SMASH_TEST_FAIL_STORE=1: the blob
//               store "is full" and the page is handed back
//     resident  SMASH_TEST_FAIL_RESIDENT_MPROTECT=N: the first N mprotects in
//               makeResidentPageWritable (a tracking fault on a resident,
//               monitored or read-armed page) "fail"; incompressible pages
//               are stored to every 2.5 s. Its old remapPages fallback
//               replaced the live page with a zero page. No victim stores
//               here (the page is inaccessible in that window); PASS needs
//               the hook to have fired and every byte intact.
// Linux fault mode also runs with SMASH_TEST_NO_SELF_MEM=1 (restore without
// /proc/self/mem) and SMASH_TEST_FAIL_RESTORE_MPROTECT=1 (the mprotect after
// the /proc/self/mem write fails), the two restore fallbacks.
//
// PASS: the victim stored into at least one gap, no marker was lost, and
// every other byte of the buffer still holds its fill pattern.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>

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

size_t g_pg, g_pages;
unsigned char* g_buf;
bool g_random;
std::atomic<void*> g_pending{nullptr};
std::atomic<uint64_t> g_callbacks{0};
std::atomic<bool> g_stop{false};
bool g_no_store = false;  // resident mode: count callbacks, never store

constexpr size_t kMaxMarks = 4096;
struct Mark { size_t page; uint64_t value; };
Mark g_marks[kMaxMarks];
std::atomic<size_t> g_nmarks{0};

unsigned char pat(size_t page, size_t off) {
    if (!g_random) return static_cast<unsigned char>(0x11 + page * 7 + off / 64);
    uint64_t x = (page * 0x9E3779B97F4A7C15ull) ^ (off * 0xBF58476D1CE4E5B9ull) ^ 0x94D049BB133111EBull;
    x ^= x >> 31; x *= 0x9E3779B97F4A7C15ull; x ^= x >> 29;
    return static_cast<unsigned char>(x);
}
size_t markOff() { return g_pg / 4 + 8; }

void* victim(void*) {
    while (!g_stop.load(std::memory_order_relaxed)) {
        void* p = g_pending.exchange(nullptr, std::memory_order_acq_rel);
        if (!p || g_no_store) continue;
        const size_t page = (static_cast<unsigned char*>(p) - g_buf) / g_pg;
        const size_t n = g_nmarks.load();
        if (n >= kMaxMarks) continue;
        const uint64_t v = 0xA5A5000000000000ull | (n << 16) | page;
        // Same page, at most one live marker: later ones overwrite earlier.
        *reinterpret_cast<volatile uint64_t*>(g_buf + page * g_pg + markOff()) = v;
        g_marks[n] = Mark{page, v};
        g_nmarks.store(n + 1);
    }
    return nullptr;
}

struct Scan { size_t step; bool* stop; };
void* toucher(void* arg) {
    auto* s = static_cast<Scan*>(arg);
    volatile unsigned sink = 0;
    for (size_t pg = 0; pg < g_pages; pg += s->step) {
        sink = sink + g_buf[pg * g_pg + 1];
        if (s->step > 1) usleep(20000);
    }
    return nullptr;
}

}  // namespace

extern "C" __attribute__((visibility("default"), used)) void smash_test_gap_callback(void* page) {
    const auto a = reinterpret_cast<uintptr_t>(page), b = reinterpret_cast<uintptr_t>(g_buf);
    if (!g_buf || a < b || a >= b + g_pages * g_pg) return;
    g_callbacks.fetch_add(1, std::memory_order_relaxed);
    void* expected = nullptr;
    g_pending.compare_exchange_strong(expected, page);
}

int main(int argc, char** argv) {
    const char* mode = argc > 1 ? argv[1] : "fault";
    const bool fault = !strcmp(mode, "fault"), drain = !strcmp(mode, "drain"),
               prefetch = !strcmp(mode, "prefetch"), reject = !strcmp(mode, "reject"),
               protnone = !strcmp(mode, "protnone"), storefail = !strcmp(mode, "storefail"),
               resident = !strcmp(mode, "resident");
    if (!fault && !drain && !prefetch && !reject && !protnone && !storefail && !resident) {
        fprintf(stderr, "usage: %s fault|drain|prefetch|reject|protnone|storefail|resident\n", argv[0]);
        return 2;
    }
    auto st = reinterpret_cast<status_fn>(dlsym(RTLD_DEFAULT, "smash_safety_status"));
    auto dis = reinterpret_cast<toggle_fn>(dlsym(RTLD_DEFAULT, "smash_disable"));
    auto ena = reinterpret_cast<toggle_fn>(dlsym(RTLD_DEFAULT, "smash_enable"));
    if (!st || !dis || !ena) { fprintf(stderr, "FAIL: not running under libsmash\n"); return 1; }
    using setcb_fn = void (*)(void (*)(void*));
    auto setcb = reinterpret_cast<setcb_fn>(dlsym(RTLD_DEFAULT, "smash_test_set_gap_callback"));
    if (!setcb) { fprintf(stderr, "FAIL: not running under libsmash_testhooks\n"); return 1; }
    setcb(smash_test_gap_callback);

    g_pg = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    g_pages = (2u << 20) / g_pg;  // 2 MiB: a large allocation, managed in both modes
    g_random = reject || resident;
    g_no_store = resident;
    auto* buf = static_cast<unsigned char*>(malloc(g_pages * g_pg));
    for (size_t pg = 0; pg < g_pages; ++pg)
        for (size_t j = 0; j < g_pg; ++j) buf[pg * g_pg + j] = pat(pg, j);
    g_buf = buf;
    pthread_t vt;
    pthread_create(&vt, nullptr, victim, nullptr);

    Status s{};
    auto waitCompressed = [&](unsigned long long want, int secs) {
        for (int i = 0; i < secs * 20; ++i) {
            st(&s);
            if (s.reclaimed_pages >= want) return true;  // COMPRESSED (not shadow)
            usleep(50000);
        }
        return false;
    };
    const unsigned long long want = g_pages / 2;
    if (fault || prefetch) {
        if (!waitCompressed(want, 60)) { fprintf(stderr, "FAIL: never reclaimed (%llu)\n", s.reclaimed_pages); return 1; }
        Scan sc{fault ? size_t{7} : size_t{1}, nullptr};
        pthread_t tt;
        pthread_create(&tt, nullptr, toucher, &sc);
        pthread_join(tt, nullptr);
    } else if (drain) {
        for (int k = 0; k < 3; ++k) {
            if (!waitCompressed(want, 60)) { fprintf(stderr, "FAIL: never reclaimed (%llu)\n", s.reclaimed_pages); return 1; }
            if (dis() != 0 || ena() != 0) { fprintf(stderr, "FAIL: smash_disable/enable\n"); return 1; }
        }
    } else if (resident) {
        // Rewrite one byte of every page with its own value every 2.5 s: idle
        // long enough to be monitored / read-armed, then a tracking fault.
        for (int round = 0; round < 8; ++round) {
            usleep(2500000);
            for (size_t pg = 0; pg < g_pages; ++pg) {
                volatile unsigned char* q = buf + pg * g_pg + 3;
                *q = *q;
            }
        }
    } else {  // reject / protnone / storefail: the compressor hands pages back by itself
        for (int i = 0; i < 600 && g_nmarks.load() < 16; ++i) usleep(50000);
    }
    usleep(300000);  // let any in-flight restore / undo finish
    g_stop.store(true);
    pthread_join(vt, nullptr);

    // Final marker per page must be in place; every other byte must hold its fill.
    const size_t n = g_nmarks.load();
    static uint64_t last[1u << 16];
    static bool has[1u << 16];
    for (size_t k = 0; k < n; ++k) { last[g_marks[k].page] = g_marks[k].value; has[g_marks[k].page] = true; }
    long lost = 0, corrupt = 0;
    for (size_t pg = 0; pg < g_pages; ++pg) {
        unsigned char* p = buf + pg * g_pg;
        for (size_t j = 0; j < g_pg; ++j) {
            if (has[pg] && j >= markOff() && j < markOff() + 8) continue;
            if (p[j] != pat(pg, j)) ++corrupt;
        }
        if (has[pg]) {
            uint64_t got;
            memcpy(&got, p + markOff(), 8);
            if (got != last[pg]) {
                if (lost < 8)
                    fprintf(stderr, "LOST WRITE: %s page %zu: stored %#llx inside the window, now %#llx\n", mode, pg,
                            (unsigned long long)last[pg], (unsigned long long)got);
                ++lost;
            }
        }
    }
    st(&s);
    if (resident && g_callbacks.load() == 0 && s.faults == 0) {
        // No tracking fault at all: this platform never write-protects or
        // read-arms a resident page (arm64 Linux: no soft-dirty, uffd off), so
        // makeResidentPageWritable is unreachable here.
        fprintf(stderr, "SKIP: restore_order_test resident: no tracking faults on this platform\n");
        return 0;
    }
    const bool ran = resident ? g_callbacks.load() > 0 : n > 0;
    const bool ok = ran && lost == 0 && corrupt == 0;
    fprintf(stderr, "restore_order_test %s: gap_callbacks=%llu victim_stores=%zu lost_writes=%ld corrupt_bytes=%ld "
            "faults=%llu decompress_faults=%llu -> %s%s\n", mode, (unsigned long long)g_callbacks.load(), n, lost,
            corrupt, s.faults, s.decompress_faults, ok ? "PASS" : "FAIL",
            ran ? "" : " (the forced path never ran: no gap callback)");
    return ok ? 0 : 1;
}
