// malloc must return blocks the KERNEL can write.
//
// glibc's pthread_getattr_np does `cpuset = realloc(NULL, 32)` and then an
// internal sched_getaffinity into it. No smash interposer runs, and smash's
// fault handler only serves user-mode faults, so if the block lies on a page
// smash has made inaccessible (COMPRESSED: PROT_NONE in classic mode, uffd
// MISSING in uffd mode; or a protection arm) the kernel's write fails with
// EFAULT. Every HotSpot JVM died that way at its first thread start after the
// heap went cold ("pthread_getattr_np failed with error = 14").
//
// From upstream #201, where the test is two ways master handed out such a
// block, each a case here:
//   cache   a slot that sat in this thread's cache while its page cooled and
//           compressed, handed out by the lean malloc with no check;
//   refill  a fresh thread's refill consuming a fallback slot on a compressed
//           page (a span whose free slots are all on cold, sparse pages and no
//           empty span to redirect to: Span::consumeFallback);
// plus getattr (pthread_getattr_np in fresh threads, the JVM call) and large
// (blocks above the slab sizes, which were right already).
//
// This branch's cases:
//   recycle blocks freed while their pages are compressed and handed out
//           again at once: the free puts the slot into the thread's cache
//           and the next malloc pops it. (Upstream's frees onto a cold page
//           go past the cache, by its default placement, and its scan of
//           the caches comes a tick later; here the free does not go past,
//           and the hand-out looks at the page.)
//
//   shared  the same with several threads at once on one page: 8192 blocks
//           of 32 bytes (128 to a page) from one thread, dealt out to six
//           threads, all cold; then, page by page, every thread frees its
//           blocks of the page and mallocs as many, all at the same moment.
//           The first thread to be handed a slot brings the page back,
//           which takes tens of microseconds; a block handed to another
//           thread meanwhile must wait for that too. (A thread takes part
//           if one of 32 call sites routes it to the arena of the blocks:
//           the routing hash takes the thread, and a freed slot goes to the
//           lane of its span's arena.)
//
// Each block is written first by an inline getrandom syscall, the way
// glibc-internal code issues its syscalls, so no interposer (smash wraps
// libc's syscall()) can settle it. The case fails on any EFAULT. Before the
// write it also records whether the block's page was inaccessible at return
// (not present per /proc/self/pagemap, or in a VMA without PROT_WRITE per
// /proc/self/maps), which shows the mechanism in the negative control
// (SMASH_ALLOC_SETTLE=0).
//
// usage: malloc_kernel_write_test [cache|refill|recycle|shared|getattr|large|all] [control]
// control (run with SMASH_ALLOC_SETTLE=0): passes when the kernel's write is
// refused, fails when it is not, and is skipped when no block came back on
// an inaccessible page.
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <new>

namespace {

long rawGetrandom(void* p, size_t n) {
    long r;
#if defined(__x86_64__)
    __asm__ volatile("syscall"
                     : "=a"(r)
                     : "a"(static_cast<long>(SYS_getrandom)), "D"(p), "S"(n), "d"(1L /* GRND_NONBLOCK */)
                     : "rcx", "r11", "memory");
#elif defined(__aarch64__)
    register long x8 __asm__("x8") = SYS_getrandom;
    register long x0 __asm__("x0") = reinterpret_cast<long>(p);
    register long x1 __asm__("x1") = static_cast<long>(n);
    register long x2 __asm__("x2") = 1;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    r = x0;
#else
#error "inline syscall not implemented for this architecture"
#endif
    return r;
}

// ── Page accessibility, without touching the page ───────────────────────
char g_maps[1 << 21];

// True if the page holding p is not plain resident writable memory.
bool inaccessible(const void* p) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(p);
    int fd = open("/proc/self/pagemap", O_RDONLY);
    if (fd >= 0) {
        uint64_t e = 0;
        const off_t off = static_cast<off_t>(a / 4096 * sizeof(e));
        const bool ok = pread(fd, &e, sizeof(e), off) == static_cast<ssize_t>(sizeof(e));
        close(fd);
        if (ok && !((e >> 63) & 1)) return true;  // not present (uffd MOVE'd, or dropped)
    }
    fd = open("/proc/self/maps", O_RDONLY);
    if (fd < 0) return false;
    size_t n = 0;
    for (;;) {
        ssize_t r = read(fd, g_maps + n, sizeof(g_maps) - 1 - n);
        if (r <= 0) break;
        n += static_cast<size_t>(r);
        if (n >= sizeof(g_maps) - 1) break;
    }
    close(fd);
    g_maps[n] = 0;
    for (char* line = g_maps; line && *line;) {
        char* nl = strchr(line, '\n');
        unsigned long lo = 0, hi = 0;
        char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perms) == 3 && a >= lo && a < hi)
            return perms[1] != 'w';
        line = nl ? nl + 1 : nullptr;
    }
    return false;
}

struct Tally {
    const char* name;
    long tries = 0, efault = 0, at_return = 0;
};

void checkBlock(Tally& t, void* p, size_t n) {
    ++t.tries;
    if (!p) return;
    if (inaccessible(p)) ++t.at_return;
    const long r = rawGetrandom(p, n);
    if (r == -EFAULT) {
        if (t.efault++ < 3) fprintf(stderr, "  %s: kernel write into fresh %zu-byte block %p: EFAULT\n", t.name, n, p);
    }
}

bool report(const Tally& t) {
    printf("%-26s kernel-write EFAULT %ld/%ld (page inaccessible at return: %ld)\n", t.name, t.efault, t.tries,
           t.at_return);
    return t.efault == 0;
}

// One call site per allocation API: smash routes by call site (and stack
// depth), so the setup and the check must allocate through the same site at
// the same depth to share spans.
enum How { kMalloc, kRealloc0, kPosixMemalign, kAlignedAlloc, kMemalign, kNew, kHows };
const char* const kHowName[kHows] = {"malloc", "realloc(NULL)", "posix_memalign(16)",
                                     "aligned_alloc(16)", "memalign(16)", "operator new"};

[[gnu::noinline]] void* site(How how, size_t s) {
    void* p = nullptr;
    switch (how) {
    case kMalloc: p = malloc(s); break;
    case kRealloc0: p = realloc(nullptr, s); break;
    case kPosixMemalign: if (posix_memalign(&p, 16, s)) p = nullptr; break;
    case kAlignedAlloc: p = aligned_alloc(16, (s + 15) & ~size_t{15}); break;
    case kMemalign: p = memalign(16, s); break;
    case kNew: p = ::operator new(s, std::nothrow); break;
    default: break;
    }
    __asm__ volatile("" ::: "memory");  // keep the call a call (distinct return address)
    return p;
}
void release(How how, void* p) {
    if (how == kNew) ::operator delete(p);
    else free(p);
}

void sleepMs(long ms) {
    struct timespec ts{ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, nullptr);
}

// How many of the sampled addresses' pages are not plain resident writable
// memory (inaccessible() for many addresses: one maps read and one pagemap
// fd per call). Never touches the pages. *pages: the number of pages counted
// (a page whose address repeats back to back is counted once; one that
// recurs later is counted again, on both sides).
struct Range { unsigned long lo, hi; bool w; };
Range g_ranges[65536];
int countCold(void* const* sample, int n, int* pages) {
    int fd = open("/proc/self/maps", O_RDONLY);
    size_t len = 0;
    if (fd >= 0) {
        for (;;) {
            ssize_t r = read(fd, g_maps + len, sizeof(g_maps) - 1 - len);
            if (r <= 0) break;
            len += static_cast<size_t>(r);
            if (len >= sizeof(g_maps) - 1) break;
        }
        close(fd);
    }
    g_maps[len] = 0;
    int nr = 0;
    for (char* line = g_maps; line && *line && nr < 65536;) {
        char* nl = strchr(line, '\n');
        char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %7s", &g_ranges[nr].lo, &g_ranges[nr].hi, perms) == 3) {
            g_ranges[nr].w = perms[1] == 'w';
            ++nr;
        }
        line = nl ? nl + 1 : nullptr;
    }
    const int pm = open("/proc/self/pagemap", O_RDONLY);
    int cold = 0, distinct = 0;
    uintptr_t last = ~uintptr_t{0};
    for (int i = 0; i < n; ++i) {
        const uintptr_t pg = reinterpret_cast<uintptr_t>(sample[i]) & ~uintptr_t{4095};
        if (!sample[i] || pg == last) continue;
        last = pg;
        ++distinct;
        bool c = false;
        if (pm >= 0) {
            uint64_t e = 0;
            if (pread(pm, &e, sizeof(e), static_cast<off_t>(pg / 4096 * sizeof(e))) ==
                    static_cast<ssize_t>(sizeof(e)) && !((e >> 63) & 1))
                c = true;
        }
        if (!c) {  // maps is sorted by address: binary search
            int lo = 0, hi = nr;
            while (lo < hi) {
                const int mid = (lo + hi) / 2;
                if (g_ranges[mid].hi <= pg) lo = mid + 1;
                else hi = mid;
            }
            if (lo < nr && pg >= g_ranges[lo].lo) c = !g_ranges[lo].w;
        }
        cold += c;
    }
    if (pm >= 0) close(pm);
    if (pages) *pages = distinct;
    return cold;
}

// Wait until the sampled blocks' pages are inaccessible: at least half of
// them (`all` false: the heap has gone cold), or every one (`all` true: the
// negative control's precondition, see below). False after `limit_s` s.
bool waitCold(void* const* sample, int n, int limit_s, bool all = false) {
    for (int t = 0; t < limit_s * 4; ++t) {
        int pages = 0;
        const int cold = countCold(sample, n, &pages);
        if (all ? cold == pages : cold * 2 >= pages) return true;
        sleepMs(250);
    }
    return false;
}

// SMASH_ALLOC_SETTLE=0 (the negative control, WILL_FAIL): the case must see
// a fresh block on an inaccessible page and its kernel write fail. The setup
// forces that precondition: it waits until EVERY page a check block can come
// from is inaccessible (the cached slots' pages for cache, every page of the
// sparse spans for refill), not just most of them. If a block still came
// from an accessible page (at_return 0: e.g. the refill was redirected to a
// span this test did not fill) and no kernel write failed, the run proves
// nothing either way, and the case exits with ctest's SKIP code instead of a
// pass or a fail.
constexpr int kSkip = 77;
bool nofix() {
    const char* e = getenv("SMASH_ALLOC_SETTLE");
    return e && e[0] == '0';
}
enum Result { kPass, kFail, kSkipped };
Result verdict(const Tally& t, bool ok, const char* name) {
    if (nofix() && ok && t.at_return == 0) {
        printf("%s: precondition not reached (no fresh block on an inaccessible page): SKIP\n", name);
        return kSkipped;
    }
    return ok ? kPass : kFail;
}

// Sizes: four small classes with different slot counts per page.
const size_t kSizes[] = {32, 48, 80, 112};
constexpr int kNumSizes = sizeof(kSizes) / sizeof(kSizes[0]);
constexpr int kPerSize = 6000;
constexpr int kKeepEvery = 16;  // live fraction 1/16: below TAP's sparse cutoff

// One function both fills (setup) and checks, so both allocate through
// site() from the same frame: same call site, same stack depth, same spans.
// setup: kPerSize blocks of size s, written, then all but every
// kKeepEvery-th freed. The kept blocks keep every page live (no span
// empties, so a refill has no empty span to redirect to) and sparse.
// The last kTail blocks it freed (tail, if not null) include every slot the
// thread's cache lane still holds (a lane is 16 deep).
// check: n fresh blocks, each first written by the kernel, then freed.
constexpr int kTail = 64;
[[gnu::noinline]] int work(How how, size_t s, bool setup, int n, void** keep, Tally* t,
                           void** tail = nullptr) {
    static void* objs[kPerSize];
    if (setup) {
        for (int i = 0; i < kPerSize; ++i) {
            objs[i] = site(how, s);
            if (objs[i]) memset(objs[i], 0x5a, s);
        }
        int nk = 0, nt = 0;
        for (int i = 0; i < kPerSize; ++i) {
            if (i % kKeepEvery == 0) {
                keep[nk++] = objs[i];
            } else {
                if (tail) tail[nt++ % kTail] = objs[i];
                release(how, objs[i]);
            }
        }
        return nk;
    }
    for (int k = 0; k < n; ++k) {
        objs[k] = site(how, s);
        checkBlock(*t, objs[k], s);
    }
    for (int k = 0; k < n; ++k) release(how, objs[k]);
    return 0;
}

constexpr int kKeepPerSize = kPerSize / kKeepEvery + 1;

// ── cache: slots parked in this thread's cache while their pages cool ────
// The frees at the end of the setup leave up to 16 slots per class in this
// thread's cache lane; the check's first 16 mallocs take them (the rest come
// from a refill).
Result caseCache() {
    static void* keep[kNumSizes][kKeepPerSize];
    static void* tail[kNumSizes * kTail];
    int nk[kNumSizes];
    for (int c = 0; c < kNumSizes; ++c)
        nk[c] = work(kMalloc, kSizes[c], true, 0, keep[c], nullptr, tail + c * kTail);
    if (!waitCold(keep[0], nk[0], 60)) {
        printf("cache: setup failed: the heap never went cold\n");
        return kFail;
    }
    // Negative control: every cached slot's page inaccessible (see nofix()).
    if (nofix() && !waitCold(tail, kNumSizes * kTail, 60, true)) {
        printf("cache: the cached slots' pages never all went cold: SKIP\n");
        return kSkipped;
    }
    Tally t{"cache (lean malloc)"};
    for (int c = 0; c < kNumSizes; ++c) work(kMalloc, kSizes[c], false, 32, nullptr, &t);
    for (int c = 0; c < kNumSizes; ++c)
        for (int i = 0; i < nk[c]; ++i) free(keep[c][i]);
    return verdict(t, report(t), "cache");
}

// ── refill: a fresh thread's first allocations ───────────────────────────
// A setup thread per allocation API leaves sparse spans in that call site's
// arena and exits (its cache drains to the slab); after the heap goes cold a
// new thread (empty cache) allocates from the same site, so its first
// refill finds only free slots on compressed pages.
struct RefillArg {
    How how;
    void** keep;
    int nk;
    Tally* t;
};
void* refillThread(void* p, bool setup) {
    auto* a = static_cast<RefillArg*>(p);
    for (int c = 0; c < kNumSizes; ++c) {
        if (setup) a->nk += work(a->how, kSizes[c], true, 0, a->keep + a->nk, nullptr);
        else work(a->how, kSizes[c], false, 24, nullptr, a->t);
    }
    return nullptr;
}
void* refillSetupThread(void* p) { return refillThread(p, true); }
void* refillCheckThread(void* p) { return refillThread(p, false); }

Result caseRefill() {
    static void* keep[kHows][kNumSizes * kKeepPerSize];
    RefillArg args[kHows];
    Tally tallies[kHows];
    for (int h = 0; h < kHows; ++h) {
        tallies[h].name = kHowName[h];
        args[h] = RefillArg{static_cast<How>(h), keep[h], 0, &tallies[h]};
        pthread_t th;
        pthread_create(&th, nullptr, refillSetupThread, &args[h]);
        pthread_join(th, nullptr);
    }
    if (!waitCold(keep[0], args[0].nk, 60)) {
        printf("refill: setup failed: the heap never went cold\n");
        return kFail;
    }
    // Negative control: every page of every sparse span inaccessible (each
    // page holds a kept block), so a refill from them can only hand out a
    // slot on an inaccessible page (see nofix()).
    if (nofix()) {
        for (int h = 0; h < kHows; ++h) {
            if (!waitCold(keep[h], args[h].nk, 60, true)) {
                printf("refill: the %s spans' pages never all went cold: SKIP\n", kHowName[h]);
                return kSkipped;
            }
        }
    }
    for (int h = 0; h < kHows; ++h) {
        pthread_t th;
        pthread_create(&th, nullptr, refillCheckThread, &args[h]);
        pthread_join(th, nullptr);
    }
    bool ok = true;
    Tally all{"refill (fresh thread)"};
    for (int h = 0; h < kHows; ++h) {
        ok &= report(tallies[h]);
        all.tries += tallies[h].tries;
        all.efault += tallies[h].efault;
        all.at_return += tallies[h].at_return;
    }
    report(all);
    for (int h = 0; h < kHows; ++h)
        for (int i = 0; i < args[h].nk; ++i) release(static_cast<How>(h), keep[h][i]);
    return verdict(all, ok, "refill");
}

// ── recycle: freed onto a compressed page, handed out again at once ──────
// Blocks that fill their pages, left until every page is compressed, then
// freed without a touch: the last frees stay in the thread's cache (up to 16
// slots a class), and the mallocs that follow pop them. One function fills, frees and checks, so that all
// three go through site() from one frame: the lane is the call site's.
constexpr int kRecycle = 1024;
[[gnu::noinline]] void recycleWork(size_t s, int step, void** blocks, Tally* t) {
    if (step == 0) {
        for (int i = 0; i < kRecycle; ++i) {
            blocks[i] = site(kMalloc, s);
            if (blocks[i]) memset(blocks[i], 0x5a, s);
        }
        return;
    }
    for (int i = 0; i < kRecycle; ++i) release(kMalloc, blocks[i]);
    void* got[16];
    for (int k = 0; k < 16; ++k) {
        got[k] = site(kMalloc, s);
        checkBlock(*t, got[k], s);
    }
    for (int k = 0; k < 16; ++k) release(kMalloc, got[k]);
}
Result caseRecycle() {
    static void* blocks[kNumSizes][kRecycle];
    for (int c = 0; c < kNumSizes; ++c) recycleWork(kSizes[c], 0, blocks[c], nullptr);
    // Every page, with or without the fix: a slot the cache hands out again
    // is one of the last freed, and which pages those are on is the
    // allocator's business.
    for (int c = 0; c < kNumSizes; ++c) {
        if (!waitCold(blocks[c], kRecycle, 60, true)) {
            printf("recycle: the blocks' pages never all went cold: SKIP\n");
            return kSkipped;
        }
    }
    Tally t{"recycle (free, malloc)"};
    for (int c = 0; c < kNumSizes; ++c) recycleWork(kSizes[c], 1, blocks[c], &t);
    return verdict(t, report(t), "recycle");
}

// ── shared: several threads handed slots of one compressed page at once ──
constexpr int kShThreads = 6, kShPerPage = 128, kShPages = 64, kShEach = 16;
constexpr size_t kShSize = 32;
volatile uintptr_t g_sh_sink;
#define SH_SITE(n)                                              \
    [[gnu::noinline]] void* shSite##n() {                       \
        void* p = malloc(kShSize);                              \
        g_sh_sink = reinterpret_cast<uintptr_t>(p) + (n);       \
        return p;                                               \
    }
#define SH_SITES4(n) SH_SITE(n##0) SH_SITE(n##1) SH_SITE(n##2) SH_SITE(n##3)
SH_SITES4(1) SH_SITES4(2) SH_SITES4(3) SH_SITES4(4) SH_SITES4(5) SH_SITES4(6) SH_SITES4(7) SH_SITES4(8)
#define SH_NAMES4(n) shSite##n##0, shSite##n##1, shSite##n##2, shSite##n##3
using ShSite = void* (*)();
ShSite const kShSites[] = {SH_NAMES4(1), SH_NAMES4(2), SH_NAMES4(3), SH_NAMES4(4),
                           SH_NAMES4(5), SH_NAMES4(6), SH_NAMES4(7), SH_NAMES4(8)};
void* g_sh_blocks[kShPages * kShPerPage];
void* g_sh_probe[kShThreads][32];
std::atomic<int> g_sh_round{-2}, g_sh_ready{0}, g_sh_done{0}, g_sh_in{0};
struct ShArg {
    int t;
    Tally tally;
};
void* sharedThread(void* p) {
    auto* a = static_cast<ShArg*>(p);
    // A call site that pops what this thread has just freed.
    ShSite mine = nullptr;
    for (int k = 0; k < 32 && !mine; ++k) {
        void* const b = g_sh_probe[a->t][k];
        free(b);
        void* const q = kShSites[k]();
        if (q == b) mine = kShSites[k];
        // (q stays allocated either way: a probe that missed must not leave
        // a block of another arena to be handed out below.)
    }
    if (mine) g_sh_in.fetch_add(1);
    g_sh_ready.fetch_add(1);
    for (int r = 0; r < kShPages; ++r) {
        while (g_sh_round.load(std::memory_order_acquire) < r) {
#if defined(__x86_64__)
            __builtin_ia32_pause();
#endif
        }
        if (mine) {
            void** const mineOnPage = &g_sh_blocks[r * kShPerPage + a->t * kShEach];
            for (int k = 0; k < kShEach; ++k) free(mineOnPage[k]);
            for (int k = 0; k < kShEach; ++k) {
                // The kernel's write at once, with no look at the page
                // first: the look takes longer than the other thread's
                // restore, and a block handed out in the middle of that
                // restore then read as "inaccessible at return" with its
                // write gone through (1 a run, on the mutant that takes a
                // hold for a finished settle).
                mineOnPage[k] = mine();
                ++a->tally.tries;
                if (mineOnPage[k] && rawGetrandom(mineOnPage[k], kShSize) == -EFAULT) ++a->tally.efault;
            }
        }
        g_sh_done.fetch_add(1, std::memory_order_release);
    }
    return nullptr;
}
[[gnu::noinline]] void sharedFill() {
    for (auto& b : g_sh_blocks) {
        b = shSite10();
        if (b) memset(b, 0x5a, kShSize);
    }
    for (auto& row : g_sh_probe)
        for (auto& b : row) {
            b = shSite10();
            if (b) memset(b, 0x5a, kShSize);
        }
}
Result caseShared() {
    sharedFill();
    pthread_t th[kShThreads];
    static ShArg args[kShThreads];
    for (int t = 0; t < kShThreads; ++t) {
        args[t].t = t;
        args[t].tally = Tally{"shared"};
        pthread_create(&th[t], nullptr, sharedThread, &args[t]);
    }
    while (g_sh_ready.load() < kShThreads) sleepMs(10);
    const int in = g_sh_in.load();
    bool cold = in >= 2 && waitCold(g_sh_blocks, kShPages * kShPerPage, 60, true);
    for (int r = 0; r < kShPages; ++r) {
        g_sh_round.store(r, std::memory_order_release);
        while (g_sh_done.load(std::memory_order_acquire) < (r + 1) * kShThreads) sleepMs(1);
    }
    Tally sum{"shared (threads, one page)"};
    for (int t = 0; t < kShThreads; ++t) {
        pthread_join(th[t], nullptr);
        sum.tries += args[t].tally.tries;
        sum.efault += args[t].tally.efault;
        sum.at_return += args[t].tally.at_return;
    }
    if (in < 2) {
        printf("shared: %d of %d threads found a call site in the blocks' arena: SKIP\n", in, kShThreads);
        return kSkipped;
    }
    if (!cold) {
        printf("shared: the blocks' pages never all went cold: SKIP\n");
        return kSkipped;
    }
    printf("shared: %d of %d threads take part\n", in, kShThreads);
    printf("%-26s kernel-write EFAULT %ld/%ld\n", sum.name, sum.efault, sum.tries);
    return sum.efault == 0 ? kPass : kFail;
}

// ── getattr: the JVM's call, in fresh threads after the heap went cold ───
void* getattrThread(void* p) {
    // One malloc first, from another call site: on upstream master the
    // thread's first arena lookup asks for the stack base with
    // pthread_getattr_np, which deadlocks with itself when that first lookup
    // is the realloc inside pthread_getattr_np (fixed here: test_thread_getattr).
    free(site(kMalloc, 16));
    pthread_attr_t at;
    const int rc = pthread_getattr_np(pthread_self(), &at);
    if (!rc) pthread_attr_destroy(&at);
    *static_cast<int*>(p) = rc;
    return nullptr;
}
bool caseGetattr() {
    static void* keep[kNumSizes][kKeepPerSize];
    int nk[kNumSizes];
    for (int c = 0; c < kNumSizes; ++c) nk[c] = work(kRealloc0, kSizes[c], true, 0, keep[c], nullptr);
    if (!waitCold(keep[0], nk[0], 60)) {
        printf("getattr: setup failed: the heap never went cold\n");
        return false;
    }
    long fails = 0;
    for (int k = 0; k < 64; ++k) {
        int rc = 0;
        pthread_t th;
        pthread_create(&th, nullptr, getattrThread, &rc);
        pthread_join(th, nullptr);
        if (rc && fails++ < 3) fprintf(stderr, "  pthread_getattr_np: %s\n", strerror(rc));
    }
    printf("%-26s failed %ld/64\n", "pthread_getattr_np", fails);
    for (int c = 0; c < kNumSizes; ++c)
        for (int i = 0; i < nk[c]; ++i) free(keep[c][i]);
    return fails == 0;
}

// ── large: blocks above the slab sizes, reused after going cold ──────────
bool caseLarge() {
    const size_t sizes[] = {20000, 300000, size_t{2} << 20};
    void* sample[3];
    for (int k = 0; k < 3; ++k) {
        sample[k] = malloc(sizes[k]);
        memset(sample[k], 0x5a, sizes[k]);
    }
    void* hold = malloc(size_t{4} << 20);  // something that goes cold, to wait on
    memset(hold, 0x5a, size_t{4} << 20);
    for (int k = 0; k < 3; ++k) free(sample[k]);
    void* probe[1] = {hold};
    if (!waitCold(probe, 1, 60)) {
        printf("large: setup failed: the heap never went cold\n");
        return false;
    }
    Tally t{"large"};
    for (int k = 0; k < 3; ++k) {
        void* p = malloc(sizes[k]);
        checkBlock(t, p, 4096);
        checkBlock(t, static_cast<char*>(p) + sizes[k] - 4096, 4096);
        free(p);
    }
    free(hold);
    return report(t);
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const char* which = argc > 1 ? argv[1] : "all";
    const bool all = !strcmp(which, "all");
    const bool control = argc > 2 && !strcmp(argv[2], "control");
    bool ok = true, skipped = false;
    auto note = [&](Result r) { ok &= r != kFail; skipped |= r == kSkipped; };
    if (all || !strcmp(which, "cache")) note(caseCache());
    if (all || !strcmp(which, "refill")) note(caseRefill());
    if (all || !strcmp(which, "recycle")) note(caseRecycle());
    if (all || !strcmp(which, "shared")) note(caseShared());
    if (all || !strcmp(which, "getattr")) note(caseGetattr() ? kPass : kFail);
    if (all || !strcmp(which, "large")) note(caseLarge() ? kPass : kFail);
    // A skip only where it can decide nothing else: a negative-control run
    // that never reached its precondition and saw no failure.
    if (ok && skipped) {
        printf("SKIP\n");
        return kSkip;
    }
    if (control) {
        printf("control: %s\n", ok ? "FAIL (no write was refused)" : "PASS (the kernel's write was refused)");
        return ok ? 1 : 0;
    }
    printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
