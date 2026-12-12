// fork_restore_race_test: a fork() must never hand the child a page that a
// parent thread was half-way through restoring.
//
// A restore (handleFault, prefetchPage, ...) first makes the page accessible
// with its decompressed contents, then releases the compressed blob, then
// publishes ACTIVE. A fork() that lands in between gives the child a page
// that is accessible (the child's writes never fault) while its state still
// says COMPRESSED -- with the blob intact (point "restored") or already
// released with compressed_[] cleared (point "released"). Any later restore
// in the child (a neighbour's fault prefetching it, a futex-wait pin, the
// kill-switch drain) then decompresses the stale blob over the child's writes
// (lost update), or the empty entry, which decodes as a zero page.
//
// The window is not just theoretical: the restore's releaseBlob() takes a
// CompressStore shard lock, which the fork prepare (SmashHeap::lock) holds,
// so a thread that faults on a compressed page during the prepare parks
// inside the window until fork() has happened.
//
// Built against libsmash_testhooks (SMASH_TEST_HOOKS). Scenarios:
//   hold             the forker parks at the end of SmashHeap::lock(); a
//                    second thread then faults the target page (the natural
//                    window: no stall inside the restore itself)
//   stall-restored   a fault-path restore of the target parks after the page
//                    is accessible, before releaseBlob; then fork
//   stall-released   ... parks after releaseBlob + compressed_[] = {}
//   pf-stall-restored / pf-stall-released
//                    the same, for prefetchPage's restore of the target
//                    (a second thread faults the page after it)
//   hint-stall-restored / hint-stall-released
//                    (this branch's) the same, for the restore a hot hint
//                    makes (smash_hint_hot on the target): the restore of
//                    hints, wait pins and held ranges, which has its own
//                    place in the gate here (hintRestore)
//   detach-stall-restored
//                    (this branch's; mmap only) the same restore, made by
//                    the application's mprotect of a tracked page, which
//                    restores and untracks it (detachExternalRange)
// In the child: write a marker into the target, run one restorer, read the
// page back. Restorers: none, prefetch (fault the page before the target;
// adaptive, the default: an ascending scan up to the target), pin (pthread_mutex_lock on a mutex inside the
// target; Linux), killswitch (start the child's compressor, smash_disable()).
//
//   fork_restore_race_test <scenario> <restorer|all> [malloc|mmap]
// mmap: the buffer is an application mmap (tracked with SMASH_TRACK_EXTERNAL=1).
//
// From upstream #165. This branch's: the page states come from
// smash_page_info; a buffer smash does not manage is a skip that exits 77,
// and so is a child whose compressor never started (the kill-switch
// restorer cannot run in it; the other restorers of the same run still
// count); a stall that timed out, so that no fork met its window and no
// gate drained it either, is a failure.
#include "util/test_hooks.h"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using hooks_fn = SmashTestHooks* (*)();
using info_fn = int (*)(const void*, int*, int*, int*);
info_fn g_info;
// PageState of the page holding p; -1 if smash does not manage it.
int g_state(const void* p) {
    int st = -1, cold = 0, rc = 0;
    return g_info(p, &st, &cold, &rc) == 0 ? st : -1;
}
using toggle_fn = int (*)();
struct Status {  // mirrors SmashSafetyStatus (include/smash/smash.h)
    int disabled, inert;
    unsigned long long compressed_pages, reclaimed_pages, faults, decompress_faults,
        decompress_failures, watchdog_trips;
    unsigned cold_floor_ticks, slo_multiplier_x256;
    unsigned long long fault_rate, fault_p99_us;
    char reason[128];
};
using status_fn = int (*)(Status*);
status_fn g_status;

SmashTestHooks* H;
toggle_fn g_disable;
size_t g_pg;
unsigned char* g_buf;
size_t g_pages;
size_t g_off_mutex;  // kZone zero bytes: an initializer-compatible cond + mutex
constexpr size_t kZone = 128;
size_t g_off_w;      // marker offset

constexpr int kCompressed = 2;  // PageState::COMPRESSED

unsigned char pat(size_t page, size_t off) {
    if (off >= g_off_mutex && off < g_off_mutex + kZone) return 0;
    return static_cast<unsigned char>(0x11 + page * 7 + off / 64) | 1;  // never 0
}
unsigned char* pageAt(size_t pg) { return g_buf + pg * g_pg; }

std::atomic<int> t_cmd{0};       // 0 idle, 1 touch after fork_held, 2 touch now, 3 hot hint now, 4 mprotect now
using hint_fn = void (*)(void*, size_t);
hint_fn g_hint_hot;
std::atomic<size_t> t_first{0}, t_last{0};  // pages touched, in this order (either direction)
std::atomic<int> t_done{0};

void* toucher(void*) {
    for (;;) {
        int c;
        while ((c = t_cmd.load()) == 0) usleep(100);
        if (c < 0) return nullptr;
        if (c == 1)
            while (!H->fork_held.load()) {}  // spin: the forker holds the allocator
        const size_t a = t_first.load(), z = t_last.load();
        if (c == 3 || c == 4) {
            if (c == 3) g_hint_hot(pageAt(a), g_pg);
            else mprotect(pageAt(a), g_pg, PROT_READ | PROT_WRITE);
            t_cmd.store(0);
            t_done.store(1);
            continue;
        }
        volatile unsigned char sink = 0;
        for (size_t pg = a;; pg = a <= z ? pg + 1 : pg - 1) {
            sink = sink + pageAt(pg)[1];
            if (pg == z) break;
        }
        (void)sink;
        t_cmd.store(0);
        t_done.store(1);
    }
}

void* noop(void*) { return nullptr; }

bool waitCompressed(size_t lo, size_t hi, int timeout_s) {
    for (int i = 0; i < timeout_s * 100; ++i) {
        bool all = true;
        for (size_t pg = lo; pg <= hi && all; ++pg) all = g_state(pageAt(pg)) == kCompressed;
        if (all) return true;
        usleep(10000);
    }
    return false;
}

enum Result { kOk = 0, kLost = 10, kZero = 11, kCorrupt = 12, kRestorerFail = 13, kNoCompressor = 14 };
const char* resultName(int r) {
    switch (r) {
    case kOk: return "OK";
    case kLost: return "LOST_UPDATE";
    case kZero: return "ZERO_PAGE";
    case kCorrupt: return "CORRUPT";
    case kRestorerFail: return "RESTORER_FAILED";
    case kNoCompressor: return "SKIP(child compressor never started)";
    default: return "?";
    }
}

// Child: only the forking thread exists. Write, restore, check, _exit.
[[noreturn]] void child(size_t target, const char* restorer, uint64_t mark) {
    unsigned char* p = pageAt(target);
    const int st0 = g_state(p);
    *reinterpret_cast<volatile uint64_t*>(p + g_off_w) = mark;
    int rc = kOk;
    if (!strcmp(restorer, "prefetch")) {
        // An ascending scan up to the target: the adaptive prefetcher's
        // stream restores the target (large-allocation interiors are only
        // prefetched by a stream).
        volatile unsigned char s = 0;
        for (size_t pg = target - 5; pg < target; ++pg) s = s + pageAt(pg)[1];
        (void)s;
    } else if (!strcmp(restorer, "pin")) {
        // A condition wait pins (and so settles) the pages under the cond
        // and the mutex unconditionally; an uncontended mutex_lock does not.
        // Both live in the page's zero zone: all-zero is their initializer,
        // whichever contents a restore puts back.
        static_assert(sizeof(pthread_cond_t) + sizeof(pthread_mutex_t) <= kZone, "zone");
        auto* c = reinterpret_cast<pthread_cond_t*>(p + g_off_mutex);
        auto* m = reinterpret_cast<pthread_mutex_t*>(p + g_off_mutex + sizeof(pthread_cond_t));
        pthread_mutex_lock(m);
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 10 * 1000 * 1000;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_nsec -= 1000000000L; ++ts.tv_sec; }
        (void)pthread_cond_timedwait(c, m, &ts);
        pthread_mutex_unlock(m);
    } else if (!strcmp(restorer, "killswitch")) {
        pthread_t t;  // the child's compressor restarts on its first thread creation
        if (pthread_create(&t, nullptr, noop, nullptr) == 0) pthread_join(t, nullptr);
        // The new coordinator comes up asynchronously; smash_disable() returns
        // 1 until it has drained every compressed page (makeInert).
        int d = 1;
        for (int i = 0; i < 300 && d != 0; ++i) {
            d = g_disable();
            if (d != 0) usleep(10000);
        }
        if (d != 0) {
            rc = kRestorerFail;
            Status ss{};
            if (g_status) g_status(&ss);
            // The request was never even taken: no coordinator runs in this
            // child (the lazy respawn on thread creation did not happen), so
            // the drain cannot be exercised here. Not this test's subject;
            // reported as a skip, loudly.
            if (!ss.disabled) rc = kNoCompressor;
            char l[200];
            int tasks = -1;
#ifdef __linux__
            if (DIR* dd = opendir("/proc/self/task")) {
                tasks = 0;
                while (struct dirent* e = readdir(dd)) tasks += e->d_name[0] != '.';
                closedir(dd);
            }
#endif
            int n = snprintf(l, sizeof(l),
                             "  child: smash_disable()=%d disabled=%d inert=%d compressed=%llu threads=%d reason=%s\n",
                             d, ss.disabled, ss.inert, ss.compressed_pages, tasks, ss.reason);
            if (n > 0) (void)!write(2, l, static_cast<size_t>(n));
        }
    }
    const uint64_t got = *reinterpret_cast<volatile uint64_t*>(p + g_off_w);
    size_t zero = 0, bad = 0;
    for (size_t j = 0; j < g_pg; ++j) {
        if (j >= g_off_w && j < g_off_w + 8) continue;
        if (j >= g_off_mutex && j < g_off_mutex + kZone) continue;
        if (p[j] == 0) ++zero;
        if (p[j] != pat(target, j)) ++bad;
    }
    const size_t checked = g_pg - 8 - kZone;
    if (rc == kOk) {
        if (got == mark && bad == 0) rc = kOk;
        else if (zero == checked) rc = kZero;
        else if (got != mark && bad == 0) rc = kLost;
        else rc = kCorrupt;
    }
    char line[256];
    int n = snprintf(line, sizeof(line),
                     "  child: state_at_fork=%d state_after=%d marker=%s bad_bytes=%zu zero_bytes=%zu\n",
                     st0, g_state(p), got == mark ? "kept" : "LOST", bad, zero);
    if (n > 0) (void)!write(2, line, static_cast<size_t>(n));
    _exit(rc);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s hold|stall-restored|stall-released|pf-stall-restored|pf-stall-released|"
                "hint-stall-restored|hint-stall-released|detach-stall-restored "
                "none|prefetch|pin|killswitch|all [malloc|mmap]\n", argv[0]);
        return 2;
    }
    const char* scen = argv[1];
    const bool use_mmap = argc > 3 && !strcmp(argv[3], "mmap");
    auto hk = reinterpret_cast<hooks_fn>(dlsym(RTLD_DEFAULT, "smash_test_hooks"));
    g_info = reinterpret_cast<info_fn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    g_disable = reinterpret_cast<toggle_fn>(dlsym(RTLD_DEFAULT, "smash_disable"));
    g_status = reinterpret_cast<status_fn>(dlsym(RTLD_DEFAULT, "smash_safety_status"));
    g_hint_hot = reinterpret_cast<hint_fn>(dlsym(RTLD_DEFAULT, "smash_hint_hot"));
    if (!hk || !g_info || !g_disable || !g_hint_hot) {
        fprintf(stderr, "FAIL: not running under libsmash_testhooks\n");
        return 1;
    }
    H = hk();
    if (!H) { fprintf(stderr, "FAIL: libsmash_testhooks has no heap\n"); return 1; }

    int where = 0, point = 0;
    bool detach = false;
    const bool hold = !strcmp(scen, "hold");
    if (!strcmp(scen, "stall-restored")) { where = 1; point = 1; }
    else if (!strcmp(scen, "stall-released")) { where = 1; point = 2; }
    else if (!strcmp(scen, "pf-stall-restored")) { where = 2; point = 1; }
    else if (!strcmp(scen, "pf-stall-released")) { where = 2; point = 2; }
    else if (!strcmp(scen, "hint-stall-restored")) { where = 3; point = 1; }
    else if (!strcmp(scen, "hint-stall-released")) { where = 3; point = 2; }
    else if (!strcmp(scen, "detach-stall-restored")) { where = 3; point = 1; detach = true; }
    else if (!hold) { fprintf(stderr, "unknown scenario %s\n", scen); return 2; }

    const char* all[] = {"none", "prefetch", "pin", "killswitch"};
    const char* one[] = {argv[2]};
    const bool every = !strcmp(argv[2], "all");
    const char** restorers = every ? all : one;
    const int nres = every ? 4 : 1;

    if (detach && !use_mmap) { fprintf(stderr, "detach-stall-restored needs mmap\n"); return 2; }

    g_pg = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    g_off_mutex = g_pg / 2;
    g_off_w = g_pg / 4;
    g_pages = (8u << 20) / g_pg;
    if (use_mmap) {
        void* m = mmap(nullptr, g_pages * g_pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        g_buf = m == MAP_FAILED ? nullptr : static_cast<unsigned char*>(m);
    } else {
        g_buf = static_cast<unsigned char*>(malloc(g_pages * g_pg));
    }
    if (!g_buf) { fprintf(stderr, "FAIL: allocation\n"); return 1; }
    for (size_t pg = 0; pg < g_pages; ++pg)
        for (size_t j = 0; j < g_pg; ++j) pageAt(pg)[j] = pat(pg, j);
    if (g_state(g_buf) < 0) {
        fprintf(stderr, "SKIP: buffer is not smash-managed (%s)\n", use_mmap ? "set SMASH_TRACK_EXTERNAL=1" : "?");
        return 77;
    }

    pthread_t tt;
    pthread_create(&tt, nullptr, toucher, nullptr);

    int failures = 0, windows = 0, skips = 0, ran = 0;
    for (int k = 0; k < nres; ++k) {
        const char* restorer = restorers[k];
#ifndef __linux__
        if (!strcmp(restorer, "pin")) {
            fprintf(stderr, "[%s/%s] SKIP: the futex-wait pin interposers are Linux-only\n", scen, restorer);
            continue;
        }
#endif
        const size_t target = 24 + static_cast<size_t>(k) * 20;
        if (target + 8 >= g_pages) break;
        if (!waitCompressed(target - 6, target + 6, 60)) {
            fprintf(stderr, "[%s/%s] FAIL: pages %zu..%zu never all compressed (state %d)\n", scen, restorer,
                    target - 6, target + 6, g_state(pageAt(target)));
            ++failures;
            continue;
        }
        const uintptr_t tp = reinterpret_cast<uintptr_t>(pageAt(target));
        // Arm.
        H->stall_release.store(0);
        H->stall_reached.store(0);
        H->stall_drained.store(0);
        H->stall_timed_out.store(0);
        H->watch_restored.store(0);
        H->watch_page.store(tp);
        H->fork_held.store(0);
        H->fork_hold_saw_restore.store(0);
        t_done.store(0);
        if (hold) {
            H->fork_hold.store(1);
            t_first.store(target);
            t_last.store(target);
            t_cmd.store(1);
        } else {
            H->stall_where.store(where);
            H->stall_point.store(point);
            H->stall_page.store(tp);
            // Prefetch scenarios scan down towards the target: the adaptive
            // prefetcher's descending stream restores the target.
            t_first.store(where == 2 ? target + 5 : target);
            t_last.store(where == 2 ? target + 1 : target);
            t_cmd.store(detach ? 4 : where == 3 ? 3 : 2);
            for (int i = 0; i < 500 && !H->stall_reached.load(); ++i) usleep(10000);
            if (!H->stall_reached.load()) {
                fprintf(stderr, "[%s/%s] FAIL: the restore never reached the stall point (state %d)\n", scen,
                        restorer, g_state(pageAt(target)));
                H->stall_page.store(0);
                ++failures;
                while (!t_done.load()) usleep(1000);
                continue;
            }
        }
        const uint64_t mark = 0xF0F0C0DE00000000ull + static_cast<uint64_t>(k);
        fflush(stderr);
        const pid_t pid = fork();
        if (pid < 0) { perror("fork"); return 1; }
        if (pid == 0) child(target, restorer, mark);
        // Parent. In the window at fork: the hold scenario's restore made the
        // page accessible before the forker let go; a stall scenario's
        // restorer was still parked (not let through by a fork gate).
        // (A stall that timed out before fork() finished its restore first:
        // the uffd fork scan waits for the page lock the stalled restorer holds.)
        const bool in_window = hold ? H->fork_hold_saw_restore.load() > 0
                                    : H->stall_drained.load() == 0 && H->stall_timed_out.load() == 0;
        windows += in_window;
        H->stall_release.store(1);
        H->fork_hold.store(0);
        int status = 0, res = -1;
        for (int i = 0; i < 6000; ++i) {  // 60 s
            const pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid) { res = WIFEXITED(status) ? WEXITSTATUS(status) : 100 + WTERMSIG(status); break; }
            usleep(10000);
        }
        if (res < 0) { kill(pid, SIGKILL); waitpid(pid, &status, 0); }
        for (int i = 0; i < 6000 && !t_done.load(); ++i) usleep(10000);
        // The parent's own copy must be intact.
        size_t pbad = 0;
        for (size_t pg = target - 6; pg <= target + 6; ++pg)
            for (size_t j = 0; j < g_pg; ++j) pbad += pageAt(pg)[j] != pat(pg, j);
        const char* rname = res < 0 ? "HANG" : res >= 100 ? "CRASH" : resultName(res);
        const bool skip = res == kNoCompressor && pbad == 0 && t_done.load();
        // The stall has to have ended by the fork meeting it or by the
        // gate's drain: one that timed out tested nothing.
        const bool inert = !hold && H->stall_timed_out.load() != 0;
        if (inert) fprintf(stderr, "[%s/%s] the stall timed out: no fork met it\n", scen, restorer);
        const bool ok = (res == kOk || skip) && pbad == 0 && t_done.load() && !inert;
        failures += !ok;
        skips += skip;
        ran += !skip;
        fprintf(stderr, "[%s/%s] child=%s parent_bad_bytes=%zu restorer_in_window_at_fork=%d -> %s\n", scen,
                restorer, rname, pbad, in_window ? 1 : 0, skip ? "SKIP" : ok ? "PASS" : "FAIL");
    }
    t_cmd.store(-1);
    pthread_join(tt, nullptr);
    fprintf(stderr, "fork_restore_race_test %s: failures=%d windows_at_fork=%d skipped=%d -> %s\n", scen, failures,
            windows, skips, failures ? "FAIL" : ran ? "PASS" : "SKIP");
    if (failures) return 1;
    return ran ? 0 : 77;
}
