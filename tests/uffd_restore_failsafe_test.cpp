// uffd_restore_failsafe_test.cpp — a uffd shadow reclaim must never drop the
// last copy of a page's live data.
//
// Linux uffd mode reclaims a verified-idle COMPRESSED_SHADOW page by
// UFFDIO_MOVE-ing its frame into a scratch page, decompressing the blob and
// comparing. On a mismatch (the page was written after the snapshot) the
// scratch frame is the ONLY copy of the live data and must go back into the
// page. The old code tried UFFDIO_MOVE back, then UFFDIO_COPY, and dropped
// the scratch frame (and the blob) whatever the result: on a double failure
// the page was left ACTIVE and MISSING, and the next access zero-filled it
// (silent data loss). Found by the formal audit (#157,
// model/SmashShadowReclaim.tla).
//
// SMASH_TEST_HOOKS fault injection forces every shadow verify to mismatch
// and makes the restore steps fail:
//   single  MOVE back + COPY fail, per-page path (uffdReclaim)
//   batch   MOVE back + COPY fail, batched path (reclaimBatch)
//   fatal   MOVE back + COPY + every fallback fail: the process must abort
//           loudly (SIGABRT) instead of zero-filling the page
//   zp-race MOVE back + COPY fail, and the first two /proc/self/mem writes
//           fail, so the first round maps the zero page and cannot fill it.
//           Between rounds (page lock held) an app reader and an app writer
//           touch the page. The page must stay inaccessible until the data
//           is back: the reader must never see the zero page, and the
//           writer's store must not be overwritten by the next round's
//           restore. (#159 made the page RW after a failed fill, exposing
//           the zero page; formal audit, SmashUffdMoveBack chain159_buggy.)
// single/batch/zp-race then read every page back byte for byte.
// Exits 77 (skipped) where smash does not reclaim through userfaultfd
// (non-Linux, Linux < 6.8, userfaultfd disabled).
#include "vm/vm_region.h"
#include "vm/page_state.h"
#include "vm/fault_handler.h"
#include "compress/compress_store.h"
#include "compress/compress_engine.h"
#include "compress/compressor_thread.h"
#include "core/page_map.h"
#include "core/span.h"
#include "smash/config.h"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SMASH_TEST_HOOKS
#error "uffd_restore_failsafe_test needs -DSMASH_TEST_HOOKS"
#endif

using namespace smash;

namespace {
constexpr size_t kPages = 8;
constexpr int kMaxTicks = 400;
CompressorThread* g_ct = nullptr;

bool faultCallback(uintptr_t addr, void*) { return g_ct->handleFault(addr); }

uint8_t pattern(size_t p, size_t k) { return static_cast<uint8_t>((k / 64 + p * 31 + 7) & 0xFF); }

// zp-race: app threads touching the page between restore rounds.
constexpr size_t kRaceOff = 100;
constexpr uint8_t kRaceVal = 0xA5;  // never a pattern() byte at kRaceOff for kPages pages
std::atomic<uint8_t*> g_race_page{nullptr};
std::atomic<int> g_race_go{0}, g_read_done{0}, g_write_done{0}, g_read_val{-1};

void waitGo() { while (!g_race_go.load()) usleep(100); }
void* raceReader(void*) {
    waitGo();
    g_read_val.store(*static_cast<volatile uint8_t*>(g_race_page.load()));  // byte 0: never 0 in pattern()
    g_read_done.store(1);
    return nullptr;
}
void* raceWriter(void*) {
    waitGo();
    static_cast<volatile uint8_t*>(g_race_page.load())[kRaceOff] = kRaceVal;
    g_write_done.store(1);
    return nullptr;
}
// Runs in the compressor (this) thread with the page lock held, after a
// restore round that left the data out of the page. Never touches the page
// itself (a fault here would wait for its own lock). An accessible page lets
// both threads finish at once; an inaccessible one makes them fault and wait
// for the lock, so give up waiting after 100 ms.
void roundCb(void* page) {
    if (g_race_go.load()) return;  // the first failed round only
    g_race_page.store(static_cast<uint8_t*>(page));
    g_race_go.store(1);
    for (int k = 0; k < 1000 && !(g_read_done.load() && g_write_done.load()); ++k) usleep(100);
}

// Runs the scenario in this process. Returns 0 pass, 1 fail, 77 skip.
int scenario(const char* mode) {
    const bool batch = strcmp(mode, "batch") == 0;
    const bool fatal = strcmp(mode, "fatal") == 0;
    const bool race = strcmp(mode, "zp-race") == 0;
    VmRegion vm;
    if (!vm.init(256 * kPageSize)) { fprintf(stderr, "FAIL: vm init\n"); return 1; }
    PageStateTable states; states.init(vm.totalPages());
    PageLockTable locks;   locks.init(vm.totalPages());
    CompressStore store;   store.init();
    CompressEngine engine; engine.init();
    PageMap page_map;      page_map.init();
    auto owner = std::make_unique<CompressorThread>();  // several MB: heap
    CompressorThread& ct = *owner;
    ct.init(&vm, &states, &locks, &store, &engine, &page_map);
    g_ct = &ct;
    vm::FaultHandler fh;
    fh.start(faultCallback, nullptr);

    auto* base = static_cast<volatile uint8_t*>(vm.allocatePages(kPages));
    if (!base) { fprintf(stderr, "FAIL: page alloc\n"); return 1; }
    Span* span = newSpanDescriptor();
    span->init(const_cast<uint8_t*>(base), kPages, 0);
    span->is_large = true;  // raw data: zeroFreeSlots leaves it alone
    page_map.setRange(reinterpret_cast<uintptr_t>(base), kPages, span);
    const size_t first = vm.pageIndex(reinterpret_cast<uintptr_t>(base));
    for (size_t p = 0; p < kPages; ++p) {
        for (size_t k = 0; k < kPageSize; ++k) base[p * kPageSize + k] = pattern(p, k);
        states.set(first + p, PageState::ACTIVE);
    }
    ct.testUffdInit();
    if (!ct.testUffdMode()) {
        fprintf(stderr, "uffd_restore_failsafe [%s]: smash is not reclaiming through userfaultfd; skipping\n", mode);
        return 77;
    }

    CompressorThread::s_test_no_rbatch_.store(!batch);
    CompressorThread::s_test_shadow_mismatch_.store(true);
    CompressorThread::s_test_restore_fail_.store(fatal ? 7 : 3);
    pthread_t rd{}, wr{};
    if (race) {
        CompressorThread::s_test_selfmem_fail_n_.store(2);
        CompressorThread::s_test_round_cb_.store(roundCb);
        pthread_create(&rd, nullptr, raceReader, nullptr);
        pthread_create(&wr, nullptr, raceWriter, nullptr);
    }
    for (int t = 0; t < kMaxTicks && CompressorThread::s_test_mismatch_restores_.load() < kPages; ++t)
        ct.compressTick();
    const uint64_t restores = CompressorThread::s_test_mismatch_restores_.load();
    CompressorThread::s_test_restore_fail_.store(0);
    CompressorThread::s_test_shadow_mismatch_.store(false);
    CompressorThread::s_test_round_cb_.store(nullptr);
    if (restores == 0) {
        fprintf(stderr, "FAIL [%s]: no shadow reclaim reached the mismatch restore in %d ticks\n", mode, kMaxTicks);
        return 1;
    }
    int race_fail = 0;
    size_t race_p = kPages;
    if (race) {
        if (!g_race_go.load()) {
            fprintf(stderr, "FAIL [%s]: no restore round failed (the injected /proc/self/mem failures were not reached)\n", mode);
            g_race_page.store(const_cast<uint8_t*>(base));  // release the threads
            g_race_go.store(1);
            ++race_fail;
        }
        pthread_join(rd, nullptr);
        pthread_join(wr, nullptr);
        race_p = (reinterpret_cast<uintptr_t>(g_race_page.load()) - reinterpret_cast<uintptr_t>(base)) / kPageSize;
        const int rv = g_read_val.load();
        if (rv != pattern(race_p, 0)) {
            fprintf(stderr, "FAIL [%s]: an app read of page %zu between restore rounds returned %d (expected %d)%s\n",
                    mode, race_p, rv, pattern(race_p, 0), rv == 0 ? ": it saw the zero page" : "");
            ++race_fail;
        }
        if (base[race_p * kPageSize + kRaceOff] != kRaceVal) {
            fprintf(stderr, "FAIL [%s]: an app store to page %zu between restore rounds was lost (byte is %d, stored %d)\n",
                    mode, race_p, base[race_p * kPageSize + kRaceOff], kRaceVal);
            ++race_fail;
        }
    }
    if (fatal) {
        fprintf(stderr, "FAIL [%s]: %llu restores failed every step and the process did not abort\n", mode,
                (unsigned long long)restores);
        // fall through: show what the page holds now
    }
    int bad_pages = 0;
    for (size_t p = 0; p < kPages; ++p) {
        size_t bad = 0, zero = 0;
        for (size_t k = 0; k < kPageSize; ++k) {
            const uint8_t v = base[p * kPageSize + k];  // a MISSING page faults in here
            const uint8_t want = (p == race_p && k == kRaceOff) ? kRaceVal : pattern(p, k);
            if (v != want) { ++bad; if (v == 0) ++zero; }
        }
        if (bad) {
            ++bad_pages;
            fprintf(stderr, "FAIL [%s]: page %zu lost its data: %zu bytes wrong (%zu zero), state %d\n", mode, p,
                    bad, zero, static_cast<int>(states.get(first + p)));
        }
    }
    fh.stop();
    g_ct = nullptr;
    if (bad_pages || fatal || race_fail) return 1;
    fprintf(stderr, "uffd_restore_failsafe [%s]: OK (%llu mismatch restores, all %zu pages intact)\n", mode,
            (unsigned long long)restores, kPages);
    return 0;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2 || (strcmp(argv[1], "single") && strcmp(argv[1], "batch") && strcmp(argv[1], "fatal") &&
                     strcmp(argv[1], "zp-race"))) {
        fprintf(stderr, "usage: %s single|batch|fatal|zp-race\n", argv[0]);
        return 2;
    }
#ifndef __linux__
    fprintf(stderr, "uffd_restore_failsafe: userfaultfd is Linux-only; skipping\n");
    return 77;
#else
    if (strcmp(argv[1], "fatal") != 0) return scenario(argv[1]);
    // The expected outcome is an abort: run it in a child.
    const pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 2; }
    if (pid == 0) {
        struct rlimit no_core{0, 0};  // the abort is expected: no core file
        setrlimit(RLIMIT_CORE, &no_core);
        _exit(scenario(argv[1]));
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) { perror("waitpid"); return 2; }
    if (WIFEXITED(st) && WEXITSTATUS(st) == 77) return 77;
    if (WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT) {
        fprintf(stderr, "uffd_restore_failsafe [fatal]: OK (aborted rather than zero-fill)\n");
        return 0;
    }
    fprintf(stderr, "FAIL [fatal]: child %s %d, expected SIGABRT\n", WIFSIGNALED(st) ? "killed by signal" : "exited",
            WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
    return 1;
#endif
}
