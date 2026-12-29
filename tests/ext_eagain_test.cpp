// ext_eagain_test: smash's ioctls on an external page while a discard event
// is unread.
//
// External pages smash reclaims through uffd live on a second userfaultfd
// (ext_uffd_, with UFFD_FEATURE_EVENT_REMOVE). While an event on it is
// unread (a raw madvise(DONTNEED) of a registered range blocks until smash's
// reader reads it; smash's own drop of its twin scratch did too before dropTwin), the
// kernel fails every UFFDIO_COPY / ZEROPAGE / MOVE on that uffd with EAGAIN
// (ctx->mmap_changing). Each such effect runs in a shared section of
// rm_gate_ and is meant to leave the section and retry. On master the retry
// test was `gateNested()`, evaluated INSIDE the section the effect had just
// entered, so it was always true: every EAGAIN gave up at once.
//
// Subtests (argv[1]):
//   copy      the pages of a region are compressed (MISSING); a raw
//             DONTNEED of page 0 stays unread for 300 ms (rm_delay_us) while
//             the test reads the other pages. Every restore COPY meets
//             EAGAIN. Fixed: it waits for the read and succeeds. Master:
//             "[smash] UFFDIO_COPY failed (errno 11 ...)" and the fault
//             re-faults until the event is read (the data survives); the
//             ctest fails on that message.
//   moveback  a reclaim MOVEs an ext page's frame out; the verify reports a
//             write (ext_mismatch), so the frame must be MOVEd back; just
//             before, a raw DONTNEED of page 0 is made to stay unread for
//             300 ms. Fixed: the MOVE back waits for the read. Master: the
//             MOVE back gives up at once, restoreScratchLocked's 50 rounds
//             (~50 ms) of UFFDIO_COPY all fail EAGAIN too, and smash aborts
//             ("FATAL: uffd reclaim could not put page back").
//   twin_noevent  three rounds of reclaim and restore, no app discard: the
//             compressor's drops of its twin scratch must queue no REMOVE
//             event (the ctest requires "remove_events on events=0" in the
//             exit stats). Master: one event per drop (and every ext ioctl
//             meanwhile EAGAIN).
//   twin_regfail  the same with the first 4 re-registers of a dropped twin
//             range failing (twin_reg_fail hook): the next MOVE into such a
//             page gets EINVAL, registers it and retries; data intact.
//
// Run with LD_PRELOAD=libsmash_testhooks, SMASH_TRACK_EXTERNAL=1,
// SMASH_COLD_TIMEOUT_SEC=1, SMASH_DEFER_PHASES_MS=0.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "../src/util/test_hooks.h"

namespace {

constexpr size_t kPages = 256;
constexpr uint32_t kDelayUs = 300 * 1000;
size_t g_page = 4096;
using page_state_fn = int (*)(const void*);
page_state_fn g_state = nullptr;
SmashTestHooks* g_hooks = nullptr;
unsigned char* g_base = nullptr;

uint64_t word(size_t i, size_t j) { return (i * 0x9E3779B97F4A7C15ULL) ^ (j + 1); }
void fillPage(unsigned char* b, size_t i) {
    auto* w = reinterpret_cast<uint64_t*>(b + i * g_page);
    for (size_t j = 0; j < g_page / 8; ++j) w[j] = word(i, j);
}
bool pageIs(const unsigned char* b, size_t i) {
    const auto* w = reinterpret_cast<const uint64_t*>(b + i * g_page);
    for (size_t j = 0; j < g_page / 8; ++j)
        if (w[j] != word(i, j)) return false;
    return true;
}
bool pageZero(const unsigned char* b, size_t i) {
    const auto* w = reinterpret_cast<const uint64_t*>(b + i * g_page);
    for (size_t j = 0; j < g_page / 8; ++j)
        if (w[j]) return false;
    return true;
}
double nowSec() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}
size_t countState(const unsigned char* b, int st) {
    size_t n = 0;
    for (size_t i = 1; i < kPages; ++i) n += g_state(b + i * g_page) == st;
    return n;
}
// An inline syscall: smash's madvise interposer does not see it, so the
// kernel queues a REMOVE event on ext_uffd_ and blocks until it is read.
long rawDontneed(void* p, size_t len) {
#if defined(__x86_64__)
    long ret;
    asm volatile("syscall"
                 : "=a"(ret)
                 : "a"(static_cast<long>(SYS_madvise)), "D"(reinterpret_cast<long>(p)), "S"(static_cast<long>(len)),
                   "d"(static_cast<long>(MADV_DONTNEED))
                 : "rcx", "r11", "memory");
    return ret;
#else
    return syscall(SYS_madvise, p, len, MADV_DONTNEED);
#endif
}

// The discarding thread: created up front (the reclaim callback runs in a
// smash thread holding a page lock; it only flips a flag).
std::atomic<int> g_go{0}, g_done{0};
std::atomic<double> g_disc_secs{0};
void* discarder(void*) {
    while (!g_go.load(std::memory_order_acquire)) usleep(100);
    const double t0 = nowSec();
    if (rawDontneed(g_base, g_page) != 0) perror("madvise");
    g_disc_secs.store(nowSec() - t0);
    g_done.store(1, std::memory_order_release);
    return nullptr;
}

std::atomic<int> g_cb_fired{0};
void movedCb(uintptr_t) {
    if (g_cb_fired.fetch_add(1) != 0) return;
    g_go.store(1, std::memory_order_release);
    usleep(30 * 1000);  // the madvise is now blocked on its unread event
}

int setup(const char* name) {
    g_base = static_cast<unsigned char*>(
        mmap(nullptr, kPages * g_page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (g_base == MAP_FAILED) { perror("mmap"); return 1; }
    for (size_t i = 0; i < kPages; ++i) fillPage(g_base, i);
    (void)name;
    return 0;
}

int testCopy() {
    if (setup("copy")) return 1;
    pthread_t th;
    pthread_create(&th, nullptr, discarder, nullptr);
    const double t0 = nowSec();
    while (countState(g_base, 2) < kPages - 1) {  // COMPRESSED (MISSING)
        if (nowSec() - t0 > 30) {
            fprintf(stderr, "FAIL [copy]: only %zu of %zu pages compressed in 30 s\n", countState(g_base, 2),
                    kPages - 1);
            return 1;
        }
        usleep(100 * 1000);
    }
    g_hooks->rm_delay_us.store(kDelayUs);
    g_go.store(1, std::memory_order_release);
    usleep(50 * 1000);  // the discard is blocked: every ext ioctl fails EAGAIN
    const double r0 = nowSec();
    size_t bad = 0;
    for (size_t i = 1; i < kPages; ++i) bad += !pageIs(g_base, i);
    const double r1 = nowSec();
    pthread_join(th, nullptr);
    g_hooks->rm_delay_us.store(0);
    const bool z = pageZero(g_base, 0);
    fprintf(stderr, "ext_eagain_test: copy: discard blocked %.0f ms, restores took %.0f ms\n",
            g_disc_secs.load() * 1e3, (r1 - r0) * 1e3);
    if (bad || !z) {
        fprintf(stderr, "FAIL [copy]: %zu pages wrong after restore; discarded page %s\n", bad,
                z ? "zero" : "NOT zero");
        return 1;
    }
    fprintf(stderr, "ext_eagain_test: copy PASSED\n");
    return 0;
}

int testMoveback() {
    if (setup("moveback")) return 1;
    pthread_t th;
    pthread_create(&th, nullptr, discarder, nullptr);
    g_hooks->rm_delay_us.store(kDelayUs);
    g_hooks->ext_mismatch.store(1);
    g_hooks->ext_moved_cb.store(movedCb);
    const double t0 = nowSec();
    while (!g_done.load(std::memory_order_acquire)) {
        if (nowSec() - t0 > 60) {
            fprintf(stderr, "FAIL [moveback]: no ext reclaim in 60 s (callback fired %d)\n", g_cb_fired.load());
            return 1;
        }
        usleep(10 * 1000);
    }
    pthread_join(th, nullptr);
    g_hooks->ext_moved_cb.store(nullptr);
    g_hooks->rm_delay_us.store(0);
    usleep(300 * 1000);
    g_hooks->ext_mismatch.store(0);
    size_t bad = 0;
    for (size_t i = 1; i < kPages; ++i) bad += !pageIs(g_base, i);
    fprintf(stderr, "ext_eagain_test: moveback: discard blocked %.0f ms, reclaims seen %d\n",
            g_disc_secs.load() * 1e3, g_cb_fired.load());
    if (bad || !pageZero(g_base, 0)) {
        fprintf(stderr, "FAIL [moveback]: %zu pages wrong; discarded page %s\n", bad,
                pageZero(g_base, 0) ? "zero" : "NOT zero");
        return 1;
    }
    fprintf(stderr, "ext_eagain_test: moveback PASSED\n");
    return 0;
}

// Wait until every page but 0 is COMPRESSED (reclaimed: its frame was MOVEd
// into the twin scratch and the twin dropped). False after `secs`.
bool waitCompressed(const char* name, double secs) {
    const double t0 = nowSec();
    while (countState(g_base, 2) < kPages - 1) {
        if (nowSec() - t0 > secs) {
            fprintf(stderr, "FAIL [%s]: only %zu of %zu pages compressed in %.0f s\n", name, countState(g_base, 2),
                    kPages - 1, secs);
            return false;
        }
        usleep(100 * 1000);
    }
    return true;
}

// Reclaim, restore, reclaim again, with no discard by the app: smash's own
// drops of the twin scratch must not generate REMOVE events (each one blocks
// the compressor until the reader reads it and makes every ext ioctl fail
// EAGAIN meanwhile). The ctest checks the exit stats: "remove_events on
// events=0". `fails` (twin_regfail): the first re-registers of a dropped
// twin range fail; the MOVEs into it register it again.
int testReclaim(const char* name, int fails) {
    if (setup(name)) return 1;
    if (fails) g_hooks->twin_reg_fail.store(fails);  // (a library without the hook: twin_noevent only)
    for (int round = 0; round < 3; ++round) {
        if (!waitCompressed(name, 60)) return 1;
        size_t bad = 0;
        for (size_t i = 1; i < kPages; ++i) bad += !pageIs(g_base, i);  // restores every page
        if (bad) {
            fprintf(stderr, "FAIL [%s]: %zu pages wrong after restore (round %d)\n", name, bad, round);
            return 1;
        }
    }
    const int left = fails ? g_hooks->twin_reg_fail.load() : 0;
    fprintf(stderr, "ext_eagain_test: %s: 3 rounds of reclaim and restore; forced re-register failures left %d\n",
            name, left > 0 ? left : 0);
    if (fails && left > 0) {
        fprintf(stderr, "FAIL [%s]: the forced re-register failures were not reached\n", name);
        return 1;
    }
    fprintf(stderr, "ext_eagain_test: %s PASSED\n", name);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    g_page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    g_state = reinterpret_cast<page_state_fn>(dlsym(RTLD_DEFAULT, "smash_test_page_state"));
    auto get = reinterpret_cast<SmashTestHooks* (*)()>(dlsym(RTLD_DEFAULT, "smash_test_hooks"));
    if (!g_state || !get || !(g_hooks = get())) {
        fprintf(stderr, "FAIL: smash test hooks missing (preload libsmash_testhooks)\n");
        return 1;
    }
    const char* which = argc > 1 ? argv[1] : "copy";
    if (!std::strcmp(which, "copy")) return testCopy();
    if (!std::strcmp(which, "moveback")) return testMoveback();
    if (!std::strcmp(which, "twin_noevent")) return testReclaim(which, 0);
    if (!std::strcmp(which, "twin_regfail")) return testReclaim(which, 4);
    fprintf(stderr, "usage: %s copy|moveback|twin_noevent|twin_regfail\n", argv[0]);
    return 2;
}
