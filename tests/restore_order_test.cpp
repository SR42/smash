// No store may be lost because smash made a page accessible and then went
// on writing to it (upstream #167, its issue #157). One executable, several
// modes, each in full and large-only mode (tests/CMakeLists.txt).
//
// Preloads libsmash_testhooks. Wherever a restore, or the undo of a
// compression attempt, has just made a page accessible, the library calls
// the function this program registers (smash_test_set_gap_callback) with the
// page and then sleeps SMASH_TEST_RESTORE_GAP_US. A victim thread stores a
// marker into that page inside the sleep, as any thread of an application
// may. The marker has to be there at the end, and every other byte of the
// block has to hold what it was filled with.
//
// The modes and what the library did before the fix:
//   reject     SMASH_DEFERRED_RECLAIM=0, bytes that do not compress: the
//              ratio gate hands every page back. It copied the snapshot
//              back over the page after making it writable.
//   storefail  SMASH_DEFERRED_RECLAIM=0 SMASH_TEST_FAIL_STORE=1: the blob
//              store "is full". The same copy.
//   protnone   SMASH_DEFERRED_RECLAIM=0 SMASH_P2_CHUNK=0
//              SMASH_TEST_FAIL_PROTNONE=1: the PROT_NONE that ends a
//              compression "is refused" (what vm.max_map_count does). The
//              same copy, and the blob stayed in the store: here the store
//              must also be all but empty at the end (every compression
//              was undone; a few may be on their way). With SMASH_FIXAV=0
//              SMASH_DEFER_MADVISE=0 it is the other branch that ends a
//              compression.
//   nomem      SMASH_TEST_NO_SELF_MEM=1: a fault on a compressed page with
//              no /proc/self/mem to write through. It made the page
//              accessible and then copied. Now the page is built aside and
//              moved into place, which leaves it a mapping of its own; so
//              this mode also counts the process's mappings: up by two for
//              each page faulted, and back down once those pages have gone
//              cold and been dropped again (CompressorThread::
//              dropInaccessible).
//   mprotfail  SMASH_TEST_FAIL_RESTORE_MPROTECT=N: the mprotect after the
//              write through /proc/self/mem "is refused". It fell through
//              to the same commit-then-copy.
//   resident   SMASH_SOFTDIRTY=0 SMASH_TEST_FAIL_RESIDENT_MPROTECT=N: a
//              store to a resident page that is watched for writes, with
//              the mprotect that would make it writable "refused". It
//              mapped a fresh page over the data. No victim store here (the
//              page is not accessible at that point): the hook has to have
//              fired, the stores have to arrive and every byte has to be
//              right.
//
// Upstream also runs the default restorers (fault, drain, prefetch) through
// this program; on this branch those are tests/restore_race_test.cpp.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <thread>
#include <unistd.h>

namespace {

constexpr size_t kPage = 4096;
constexpr size_t kPages = (2u << 20) / kPage;   // 2 MiB: in the arena in both modes
constexpr int kCompressed = 2;                  // PageState::COMPRESSED
constexpr size_t kMarkOff = kPage / 4 + 8;
constexpr unsigned long long kStoredSlack = 2048;   // protnone: see the measurement in agents/tests.md

unsigned char* g_buf;
bool g_random;
bool g_no_store;                       // resident: count the callbacks only
std::atomic<void*> g_pending{nullptr};
std::atomic<uint64_t> g_callbacks{0};
std::atomic<bool> g_stop{false};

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

// Stores a marker into each page the library reports as just opened.
void* victim(void*) {
    while (!g_stop.load(std::memory_order_relaxed)) {
        void* p = g_pending.exchange(nullptr, std::memory_order_acq_rel);
        if (!p) { usleep(100); continue; }
        const size_t page = static_cast<size_t>(static_cast<unsigned char*>(p) - g_buf) / kPage;
        const size_t n = g_nmarks.load();
        if (n >= kMaxMarks) continue;
        const uint64_t v = 0xA5A5000000000000ull | (static_cast<uint64_t>(n) << 16) | page;
        *reinterpret_cast<volatile uint64_t*>(g_buf + page * kPage + kMarkOff) = v;
        g_marks[n] = Mark{page, v};
        g_nmarks.store(n + 1);
    }
    return nullptr;
}

// Called by the library, from a compressor thread or from the fault handler:
// atomics only.
void gapCallback(void* page) {
    const auto a = reinterpret_cast<uintptr_t>(page), b = reinterpret_cast<uintptr_t>(g_buf);
    if (!g_buf || a < b || a >= b + kPages * kPage) return;
    g_callbacks.fetch_add(1, std::memory_order_relaxed);
    if (g_no_store) return;
    void* expected = nullptr;
    g_pending.compare_exchange_strong(expected, page);
}

using info_fn = int (*)(const void*, int*, int*, int*);
info_fn g_info;

struct Stats {   // SmashStats, include/smash/smash.h
    unsigned long long managed_bytes, compressed_pages, compressed_bytes, stored_bytes, compressions,
        decompress_faults;
};
int stateOf(const unsigned char* p) {
    int st = -1, cold = 0, rc = 0;
    return g_info(p, &st, &cold, &rc) == 0 ? st : -1;
}

double nowS() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Lines of /proc/self/maps, read with system calls only.
long vmaCount() {
    const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    static char b[1 << 16];
    long n = 0;
    for (ssize_t r; (r = read(fd, b, sizeof(b))) > 0;)
        for (ssize_t k = 0; k < r; ++k) n += b[k] == '\n';
    close(fd);
    return n;
}

}  // namespace

int main(int argc, char** argv) {
    const char* mode = argc > 1 ? argv[1] : "";
    const bool reject = !strcmp(mode, "reject"), storefail = !strcmp(mode, "storefail"),
               protnone = !strcmp(mode, "protnone"), nomem = !strcmp(mode, "nomem"),
               mprotfail = !strcmp(mode, "mprotfail"), resident = !strcmp(mode, "resident");
    const bool fault = nomem || mprotfail;
    if (!reject && !storefail && !protnone && !fault && !resident) {
        fprintf(stderr, "usage: %s reject|storefail|protnone|nomem|mprotfail|resident\n", argv[0]);
        return 2;
    }
    g_info = reinterpret_cast<info_fn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    using setcb_fn = void (*)(void (*)(void*));
    using count_fn = uint64_t (*)();
    auto setcb = reinterpret_cast<setcb_fn>(dlsym(RTLD_DEFAULT, "smash_test_set_gap_callback"));
    auto reopens = reinterpret_cast<count_fn>(dlsym(RTLD_DEFAULT, "smash_test_reopens"));
    if (!g_info || !setcb || !reopens) {
        fprintf(stderr, "FAIL: not running under libsmash_testhooks\n");
        return 1;
    }

    g_random = reject || resident;
    g_no_store = resident;
    auto* buf = static_cast<unsigned char*>(malloc(kPages * kPage));
    if (!buf) { fprintf(stderr, "FAIL: malloc\n"); return 1; }
    if (reinterpret_cast<uintptr_t>(buf) % kPage) {
        // A large block starts on a page; anything else is not what this
        // test is about.
        fprintf(stderr, "FAIL: the block does not start on a page (%p)\n", static_cast<void*>(buf));
        return 1;
    }
    for (size_t pg = 0; pg < kPages; ++pg)
        for (size_t j = 0; j < kPage; ++j) buf[pg * kPage + j] = pat(pg, j);
    if (stateOf(buf + 64 * kPage) < 0) {
        fprintf(stderr, "SKIP: the block is not in the arena (smash_page_info says so)\n");
        return 77;
    }
    g_buf = buf;
    setcb(gapCallback);
    pthread_t vt;
    pthread_create(&vt, nullptr, victim, nullptr);

    int vma_failures = 0;
    if (fault) {
        // Half the block COMPRESSED, then a fault on every 7th page from
        // this thread: the victim is another one.
        const double t0 = nowS();
        size_t comp = 0;
        while (nowS() - t0 < 60) {
            comp = 0;
            for (size_t pg = 0; pg < kPages; ++pg) comp += stateOf(buf + pg * kPage) == kCompressed;
            if (comp >= kPages / 2) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (comp < kPages / 2) {
            fprintf(stderr, "FAIL: only %zu of %zu pages were compressed in 60 s\n", comp, kPages);
            return 1;
        }
        const long v0 = vmaCount();
        volatile unsigned sink = 0;
        size_t faulted = 0;
        for (size_t pg = 0; pg < kPages; pg += 7) {
            faulted += stateOf(buf + pg * kPage) == kCompressed;
            sink = sink + buf[pg * kPage + 1];
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (nomem) {
            // Each of those pages is a mapping between two others now. They
            // go cold again (they came back at once, so after twice the
            // floor and more), and the mappings have to go with them.
            const long v1 = vmaCount();
            const double t1 = nowS();
            size_t back = 0;
            while (nowS() - t1 < 90) {
                back = 0;
                for (size_t pg = 0; pg < kPages; pg += 7) back += stateOf(buf + pg * kPage) == kCompressed;
                if (back * 7 >= kPages) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            const long v2 = vmaCount();
            fprintf(stderr, "nomem: mappings %ld, %ld after %zu faults, %ld with the pages compressed again\n", v0,
                    v1, faulted, v2);
            if (back * 7 < kPages) {
                fprintf(stderr, "FAIL: the faulted pages were not compressed again in 90 s (%zu)\n", back);
                ++vma_failures;
            } else if (v0 < 0 || v1 - v0 < static_cast<long>(faulted)) {
                // A kernel that merges a moved mapping, or no /proc: there
                // is nothing to repair, and nothing to see.
                fprintf(stderr, "note: the faults did not leave a mapping each; the count is not checked\n");
            } else if (v2 - v0 > static_cast<long>(faulted) / 4) {
                fprintf(stderr, "FAIL: the mappings of pages restored without /proc/self/mem outlive the pages' use\n");
                ++vma_failures;
            }
        }
    } else if (resident) {
        // One byte of every page rewritten with its own value every 2.5 s:
        // idle long enough to be watched, then a store.
        for (int round = 0; round < 6; ++round) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2500));
            for (size_t pg = 0; pg < kPages; ++pg) {
                volatile unsigned char* q = buf + pg * kPage + 3;
                *q = *q;
            }
        }
    } else {
        // The compressor hands pages back by itself.
        const double t0 = nowS();
        while (nowS() - t0 < 30 && g_nmarks.load() < 16)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));   // whatever is in flight
    g_stop.store(true);
    pthread_join(vt, nullptr);

    // The last marker stored into each page has to be there; every other
    // byte has to hold its fill.
    const size_t n = g_nmarks.load();
    static uint64_t last[kPages];
    static bool has[kPages];
    for (size_t k = 0; k < n; ++k) { last[g_marks[k].page] = g_marks[k].value; has[g_marks[k].page] = true; }
    long lost = 0, corrupt = 0;
    for (size_t pg = 0; pg < kPages; ++pg) {
        const unsigned char* p = buf + pg * kPage;
        for (size_t j = 0; j < kPage; ++j) {
            if (has[pg] && j >= kMarkOff && j < kMarkOff + 8) continue;
            if (p[j] != pat(pg, j)) {
                if (corrupt < 4)
                    fprintf(stderr, "CORRUPT: %s page %zu byte %zu: %#x, filled with %#x\n", mode, pg, j,
                            static_cast<unsigned>(p[j]), static_cast<unsigned>(pat(pg, j)));
                ++corrupt;
            }
        }
        if (has[pg]) {
            uint64_t got;
            memcpy(&got, p + kMarkOff, 8);
            if (got != last[pg]) {
                if (lost < 8)
                    fprintf(stderr, "LOST WRITE: %s page %zu: stored %#llx inside the window, now %#llx\n", mode,
                            pg, static_cast<unsigned long long>(last[pg]), static_cast<unsigned long long>(got));
                ++lost;
            }
        }
    }
    const uint64_t cbs = g_callbacks.load();
    unsigned long long stored = 0;
    if (protnone) {
        using stats_fn = int (*)(Stats*);
        auto stats = reinterpret_cast<stats_fn>(dlsym(RTLD_DEFAULT, "smash_get_stats"));
        Stats st{};
        if (!stats || stats(&st) != 0) { fprintf(stderr, "FAIL: smash_get_stats\n"); return 1; }
        stored = st.stored_bytes;
    }
    // The forced path has to have run: a store in a window, or for resident
    // a refused mprotect on a page of the block.
    const bool ran = resident ? cbs > 0 : n > 0;
    const bool leak = stored > kStoredSlack;
    if (leak)
        fprintf(stderr, "LEAK: %llu bytes of compressed copies in the store after every compression was undone\n",
                stored);
    const bool ok = ran && lost == 0 && corrupt == 0 && !leak && vma_failures == 0;
    fprintf(stderr,
            "restore_order_test %s: reopens=%llu callbacks=%llu victim_stores=%zu lost_writes=%ld "
            "corrupt_bytes=%ld stored=%llu -> %s%s\n",
            mode, static_cast<unsigned long long>(reopens()), static_cast<unsigned long long>(cbs), n, lost,
            corrupt, stored, ok ? "PASS" : "FAIL", ran ? "" : " (the forced path never ran)");
    return ok ? 0 : 1;
}
