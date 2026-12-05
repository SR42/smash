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
// single/batch then read every page back byte for byte.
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

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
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

// Runs the scenario in this process. Returns 0 pass, 1 fail, 77 skip.
int scenario(const char* mode) {
    const bool batch = strcmp(mode, "batch") == 0;
    const bool fatal = strcmp(mode, "fatal") == 0;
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
    for (int t = 0; t < kMaxTicks && CompressorThread::s_test_mismatch_restores_.load() < kPages; ++t)
        ct.compressTick();
    const uint64_t restores = CompressorThread::s_test_mismatch_restores_.load();
    CompressorThread::s_test_restore_fail_.store(0);
    CompressorThread::s_test_shadow_mismatch_.store(false);
    if (restores == 0) {
        fprintf(stderr, "FAIL [%s]: no shadow reclaim reached the mismatch restore in %d ticks\n", mode, kMaxTicks);
        return 1;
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
            if (v != pattern(p, k)) { ++bad; if (v == 0) ++zero; }
        }
        if (bad) {
            ++bad_pages;
            fprintf(stderr, "FAIL [%s]: page %zu lost its data: %zu bytes wrong (%zu zero), state %d\n", mode, p,
                    bad, zero, static_cast<int>(states.get(first + p)));
        }
    }
    fh.stop();
    g_ct = nullptr;
    if (bad_pages || fatal) return 1;
    fprintf(stderr, "uffd_restore_failsafe [%s]: OK (%llu mismatch restores, all %zu pages intact)\n", mode,
            (unsigned long long)restores, kPages);
    return 0;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2 || (strcmp(argv[1], "single") && strcmp(argv[1], "batch") && strcmp(argv[1], "fatal"))) {
        fprintf(stderr, "usage: %s single|batch|fatal\n", argv[0]);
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
