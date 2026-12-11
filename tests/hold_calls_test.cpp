// The application's own calls after which a compressed page breaks what it
// asked the kernel for, on malloc'd memory (argv[1] = arena) and on a
// mapping of its own under SMASH_TRACK_EXTERNAL=1 (argv[1] = ext). An
// external mapping is untracked at such a call (from upstream #141, whose
// cases for it these follow); a page of the arena is held
// (CompressorThread::holdRange, this branch's). What each case failed with
// before is in agents/tests.md.
//
//   wipeonfork  MADV_WIPEONFORK on a compressed block: a fork child reads
//               zeros, then and after the block has gone cold again.
//               MADV_KEEPONFORK ends it (arena).
//   reuse       fork advice ends with the block: the next block on those
//               pages is whole in a fork child (arena).
//   dontfork    MADV_DONTFORK: the block stays out of the compressor, and so
//               does, in the child, whatever is mapped where the block is
//               not (arena).
//   populate    MADV_POPULATE_WRITE on a compressed block succeeds, and the
//               block is compressed again afterwards.
//   appuffd     the application registers a compressed block with a
//               userfaultfd of its own: the data is there, and stays.
//   race        a hold placed in the tick that is compressing the blocks
//               stops the pages that tick had already chosen (arena).
//   guard       MADV_GUARD_INSTALL (Linux 6.13) holds the block until
//               MADV_GUARD_REMOVE; refused by an older kernel, it holds
//               nothing (arena).
//   iouring     io_uring fixed buffers, through liburing's entry points
//               (a stand-in library with liburing's names and versions): a
//               compressed block can be registered, is not compressed
//               afterwards, and WRITE_FIXED writes what the block holds.
//
// argv[2], if given, runs one case. A case the host cannot run says so and
// passes; the test exits 77 when none could run.
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <initializer_list>
#include <linux/io_uring.h>
#include <linux/userfaultfd.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

struct io_uring { int ring_fd; };
extern "C" {
int io_uring_register_buffers(struct io_uring*, const struct iovec*, unsigned);
int io_uring_register_buffers_tags(struct io_uring*, const struct iovec*, const __u64*, unsigned);
int io_uring_register_buffers_update_tag(struct io_uring*, unsigned, const struct iovec*, const __u64*,
                                         unsigned);
}

namespace {

constexpr size_t kLen = 4u << 20;
constexpr size_t kPage = 4096;
constexpr size_t kPages = kLen / kPage;
bool g_ext = false;
int g_ran = 0;

using PageInfoFn = int (*)(const void*, int*, int*, int*);
using HoldInfoFn = int (*)(uint64_t*);
PageInfoFn g_page_info;
HoldInfoFn g_hold_info;
void (*g_hint_cold)(void*, size_t);

#define FAIL(...)                                                        \
    do {                                                                 \
        fprintf(stderr, "FAIL (%s) ", g_ext ? "ext" : "arena");          \
        fprintf(stderr, __VA_ARGS__);                                    \
        fprintf(stderr, "\n");                                           \
        return false;                                                    \
    } while (0)

void fill(unsigned char* p, unsigned seed) {
    for (size_t j = 0; j < kLen; ++j) p[j] = static_cast<unsigned char>(seed + j % 61 + (j >> 12));
}
size_t bad(const unsigned char* p, unsigned seed) {
    size_t b = 0;
    for (size_t j = 0; j < kLen; ++j) b += p[j] != static_cast<unsigned char>(seed + j % 61 + (j >> 12));
    return b;
}
size_t nonZero(const unsigned char* p) {
    size_t n = 0;
    for (size_t j = 0; j < kLen; ++j) n += p[j] != 0;
    return n;
}
// Pages smash holds compressed (COMPRESSED, or in shadow on the way there).
size_t compressed(const void* p) {
    size_t c = 0;
    for (size_t o = 0; o < kLen; o += kPage) {
        int st = 0, a = 0, b = 0;
        if (g_page_info(static_cast<const char*>(p) + o, &st, &a, &b) == 0 && (st == 2 || st == 5)) ++c;
    }
    return c;
}
// Pages smash knows at all: a page of an untracked mapping has no state.
size_t known(const void* p) {
    size_t c = 0;
    for (size_t o = 0; o < kLen; o += kPage) {
        int st = 0, a = 0, b = 0;
        if (g_page_info(static_cast<const char*>(p) + o, &st, &a, &b) == 0 && st != 0) ++c;
    }
    return c;
}
size_t fullyCompressed(const void* p) {
    size_t c = 0;
    for (size_t o = 0; o < kLen; o += kPage) {
        int st = 0, a = 0, b = 0;
        if (g_page_info(static_cast<const char*>(p) + o, &st, &a, &b) == 0 && st == 2) ++c;
    }
    return c;
}
// Pages of [p, p+kLen) in the kernel's map: those the process cannot touch
// (mapped without read or write), or all that are mapped at all.
size_t mapsPages(const void* p, bool only_inaccessible) {
    const uintptr_t lo = reinterpret_cast<uintptr_t>(p), hi = lo + kLen;
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    size_t n = 0;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        unsigned long s = 0, e = 0;
        char perms[8] = {};
        if (sscanf(line, "%lx-%lx %7s", &s, &e, perms) != 3) continue;
        if (only_inaccessible && (perms[0] != '-' || perms[1] != '-')) continue;
        const uintptr_t a = s > lo ? s : lo, z = e < hi ? e : hi;
        if (a < z) n += (z - a) / kPage;
    }
    fclose(f);
    return n;
}
size_t inaccessible(const void* p) { return mapsPages(p, true); }
bool waitCompressed(const void* p) {
    for (int t = 0; t < 600; ++t) {
        if (fullyCompressed(p) == kPages) return true;
        usleep(100 * 1000);
    }
    return false;
}
uint64_t held() {
    uint64_t n = 0;
    g_hold_info(&n);
    return n;
}
unsigned char* get() {
    if (g_ext) {
        void* m = mmap(nullptr, kLen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        return m == MAP_FAILED ? nullptr : static_cast<unsigned char*>(m);
    }
    void* p = nullptr;
    return posix_memalign(&p, kPage, kLen) == 0 ? static_cast<unsigned char*>(p) : nullptr;
}
void put(unsigned char* p) {
    if (g_ext) munmap(p, kLen);
    else free(p);
}

// The guarded block is at least as cold as a block filled after the call
// that guards it: once that one is compressed, the guarded one had its turn.
// What the guard is: no page compressed, and an arena block held whole or an
// external one unknown to smash.
bool staysOut(const char* tag, const unsigned char* p, uint64_t held_before) {
    unsigned char* ctl = get();
    if (!ctl) FAIL("[%s]: no control block", tag);
    fill(ctl, 90);
    if (!waitCompressed(ctl)) FAIL("[%s]: the control block was never compressed", tag);
    const size_t c = compressed(p);
    const size_t na = inaccessible(p);
    put(ctl);
    if (c != 0) FAIL("[%s]: %zu pages of the block were compressed again", tag, c);
    // Not watched either: a page armed for the read check is inaccessible.
    if (na != 0) FAIL("[%s]: %zu pages of the block are inaccessible (armed or watched)", tag, na);
    if (g_ext) {
        if (const size_t k = known(p); k != 0) FAIL("[%s]: %zu pages of the mapping are still tracked", tag, k);
    } else if (held() != held_before + kPages) {
        FAIL("[%s]: %llu pages held, expected %llu", tag, static_cast<unsigned long long>(held()),
             static_cast<unsigned long long>(held_before + kPages));
    }
    return true;
}

// 0: the child read zeros everywhere; 3: it read something; else its status.
int childReadsZeros(const unsigned char* p) {
    const pid_t pid = fork();
    if (pid == 0) _exit(nonZero(p) ? 3 : 0);
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 0x1000 | st;
}

bool testWipeOnFork() {
    const uint64_t h0 = g_ext ? 0 : held();
    unsigned char* p = get();
    if (!p) FAIL("[wipeonfork]: no block");
    fill(p, 5);
    if (!waitCompressed(p)) FAIL("[wipeonfork]: never compressed");
    if (madvise(p, kLen, MADV_WIPEONFORK) != 0) {
        fprintf(stderr, "hold_calls_test: wipeonfork SKIPPED (madvise errno=%d)\n", errno);
        put(p);
        return true;
    }
    if (const int rc = childReadsZeros(p); rc != 0)
        FAIL("[wipeonfork]: the fork child %s (0x%x)", rc == 3 ? "read the parent's data" : "died", rc);
    if (!staysOut("wipeonfork", p, h0)) return false;
    if (const int rc = childReadsZeros(p); rc != 0)
        FAIL("[wipeonfork]: once cold again, the fork child %s (0x%x)",
             rc == 3 ? "read the parent's data" : "died", rc);
    if (const size_t b = bad(p, 5); b != 0) FAIL("[wipeonfork]: %zu bytes of the parent's are wrong", b);
    if (!g_ext) {
        // Taken back: an ordinary block again, compressed and whole in a child.
        if (madvise(p, kLen, MADV_KEEPONFORK) != 0) FAIL("[wipeonfork]: MADV_KEEPONFORK errno=%d", errno);
        if (held() != h0) FAIL("[wipeonfork]: %llu pages still held after MADV_KEEPONFORK",
                               static_cast<unsigned long long>(held() - h0));
        if (!waitCompressed(p)) FAIL("[wipeonfork]: not compressed again after MADV_KEEPONFORK");
        const pid_t pid = fork();
        if (pid == 0) _exit(bad(p, 5) ? 3 : 0);
        int st = 0;
        waitpid(pid, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
            FAIL("[wipeonfork]: after MADV_KEEPONFORK the child's status is 0x%x", st);
    }
    put(p);
    ++g_ran;
    fprintf(stderr, "hold_calls_test: wipeonfork PASSED\n");
    return true;
}

// Arena only: the advice is the mapping's, and the mapping outlives the block.
bool testReuse() {
    if (g_ext) return true;
    for (const int adv : {MADV_WIPEONFORK, MADV_DONTFORK}) {
        const char* name = adv == MADV_WIPEONFORK ? "MADV_WIPEONFORK" : "MADV_DONTFORK";
        const uint64_t h0 = held();
        unsigned char* p = get();
        if (!p) FAIL("[reuse]: no block");
        fill(p, 11);
        if (madvise(p, kLen, adv) != 0) {
            fprintf(stderr, "hold_calls_test: reuse SKIPPED (%s errno=%d)\n", name, errno);
            put(p);
            return true;
        }
        if (held() != h0 + kPages)
            FAIL("[reuse]: %llu pages held after %s, expected %zu",
                 static_cast<unsigned long long>(held() - h0), name, kPages);
        put(p);
        if (held() != h0)
            FAIL("[reuse]: %llu pages still held after the block was freed (%s)",
                 static_cast<unsigned long long>(held() - h0), name);
        // The block that gets the first one's pages (the free map hands
        // out other runs of the size first).
        unsigned char* others[64];
        int n_others = 0;
        unsigned char* q = get();
        while (q && q != p && n_others < 64) {
            others[n_others++] = q;
            q = get();
        }
        if (q != p) FAIL("[reuse]: no block at the first one's address in %d tries", n_others);
        for (int k = 0; k < n_others; ++k) put(others[k]);
        fill(q, 12);
        const pid_t pid = fork();
        if (pid == 0) _exit(bad(q, 12) ? 3 : 0);
        int st = 0;
        waitpid(pid, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
            FAIL("[reuse]: after %s and free(), the next block in a fork child: %s (status 0x%x)", name,
                 WIFSIGNALED(st) ? "the child was killed" : "wrong contents", st);
        put(q);
    }
    ++g_ran;
    fprintf(stderr, "hold_calls_test: reuse PASSED\n");
    return true;
}

bool testDontFork() {
    const uint64_t h0 = g_ext ? 0 : held();
    unsigned char* p = get();
    if (!p) FAIL("[dontfork]: no block");
    fill(p, 21);
    if (!waitCompressed(p)) FAIL("[dontfork]: never compressed");
    if (madvise(p, kLen, MADV_DONTFORK) != 0) FAIL("[dontfork]: madvise errno=%d", errno);
    if (!staysOut("dontfork", p, h0)) return false;
    const pid_t pid = fork();
    if (pid == 0) {
        // The kernel gives the address space the child did not inherit to
        // whatever the child maps next (seen: a thread's stack). Here the
        // child maps all of it itself, first. To the child's smash these
        // are still pages of the block: held, or they would be watched,
        // armed and compressed as the block's.
        if (!g_ext) {
            if (mapsPages(p, false) != 0) _exit(10);
            void* m = mmap(p, kLen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                           -1, 0);
            if (m != p) _exit(14);
            fill(p, 24);
        }
        // The child's compressor (started again by the child's first
        // thread) goes on over a heap with that in it.
        pthread_t t;
        if (pthread_create(&t, nullptr, +[](void*) -> void* { return nullptr; }, nullptr) != 0) _exit(8);
        pthread_join(t, nullptr);
        unsigned char* q = get();
        if (!q) _exit(4);
        fill(q, 22);
        if (!waitCompressed(q)) _exit(5);
        if (bad(q, 22)) _exit(3);
        if (!g_ext) {
            // Filled after the gap was: when this one is compressed, the
            // gap's pages had their turn.
            unsigned char* c2 = get();
            if (!c2) _exit(4);
            fill(c2, 25);
            if (!waitCompressed(c2)) _exit(5);
            if (compressed(p) != 0) _exit(11);
            if (inaccessible(p) != 0) _exit(12);
            if (bad(p, 24)) _exit(13);
        }
        _exit(0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
        FAIL("[dontfork]: child status 0x%x (exit 3 wrong data, 5 a block of its own was never "
             "compressed, 10 the child has a mapping where the block was, 11 the child's compressor "
             "compressed what the child mapped there, 12 armed or watched it, 13 its contents, "
             "14 the gap could not be mapped)", st);
    if (const size_t b = bad(p, 21); b != 0) FAIL("[dontfork]: %zu bytes of the parent's are wrong", b);
    if (!g_ext) {
        if (madvise(p, kLen, MADV_DOFORK) != 0) FAIL("[dontfork]: MADV_DOFORK errno=%d", errno);
        if (held() != h0) FAIL("[dontfork]: %llu pages still held after MADV_DOFORK",
                               static_cast<unsigned long long>(held() - h0));
    }
    put(p);
    ++g_ran;
    fprintf(stderr, "hold_calls_test: dontfork PASSED\n");
    return true;
}

bool testPopulate() {
    {
        void* probe = mmap(nullptr, kPage, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        const int rc = syscall(SYS_madvise, probe, kPage, 23 /* MADV_POPULATE_WRITE */);
        munmap(probe, kPage);
        if (rc != 0) {
            fprintf(stderr, "hold_calls_test: populate SKIPPED (errno=%d: Linux 5.14)\n", errno);
            return true;
        }
    }
    unsigned char* p = get();
    if (!p) FAIL("[populate]: no block");
    fill(p, 31);
    for (const int adv : {23 /* MADV_POPULATE_WRITE */, 22 /* MADV_POPULATE_READ */}) {
        if (!waitCompressed(p)) FAIL("[populate]: never compressed (before advice %d)", adv);
        if (madvise(p, kLen, adv) != 0)
            FAIL("[populate]: madvise(%d) on a compressed block: errno=%d", adv, errno);
        if (const size_t c = compressed(p); c != 0)
            FAIL("[populate]: %zu pages still compressed after madvise(%d)", c, adv);
        if (const size_t b = bad(p, 31); b != 0) FAIL("[populate]: %zu bytes wrong after madvise(%d)", b, adv);
    }
    // Still smash's: it goes cold and is compressed like any block.
    if (!waitCompressed(p)) FAIL("[populate]: not compressed again afterwards");
    if (const size_t b = bad(p, 31); b != 0) FAIL("[populate]: %zu bytes wrong at the end", b);
    put(p);
    ++g_ran;
    fprintf(stderr, "hold_calls_test: populate PASSED\n");
    return true;
}

bool testAppUffd() {
    long fd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
    if (fd < 0) fd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK);
    uffdio_api api{};
    api.api = UFFD_API;
    // A missing page under the registration is a SIGBUS here and now, not
    // a wait for a handler thread this test does not have.
    api.features = UFFD_FEATURE_SIGBUS;
    if (fd < 0 || ioctl(static_cast<int>(fd), UFFDIO_API, &api) != 0) {
        fprintf(stderr, "hold_calls_test: appuffd SKIPPED (userfaultfd errno=%d)\n", errno);
        if (fd >= 0) close(static_cast<int>(fd));
        return true;
    }
    const uint64_t h0 = g_ext ? 0 : held();
    unsigned char* p = get();
    if (!p) FAIL("[appuffd]: no block");
    fill(p, 41);
    if (!waitCompressed(p)) FAIL("[appuffd]: never compressed");
    uffdio_register reg{};
    reg.range.start = reinterpret_cast<uintptr_t>(p);
    reg.range.len = kLen;
    reg.mode = UFFDIO_REGISTER_MODE_MISSING;
    if (ioctl(static_cast<int>(fd), UFFDIO_REGISTER, &reg) != 0) {
        const int e = errno;
        // smash's own userfaultfd has the arena (SMASH_WRITE_TRACK=uffd).
        // The kernel lets a mapping answer to one userfaultfd. What is
        // left to check is that a refused registration holds nothing.
        if (e == EBUSY && !g_ext) {
            if (held() != h0)
                FAIL("[appuffd]: %llu pages held after a refused UFFDIO_REGISTER",
                     static_cast<unsigned long long>(held() - h0));
            if (!waitCompressed(p)) FAIL("[appuffd]: not compressed again after a refused UFFDIO_REGISTER");
            fprintf(stderr, "hold_calls_test: appuffd PASSED (UFFDIO_REGISTER refused with EBUSY: "
                            "smash's write tracker has the arena; nothing is held)\n");
            put(p);
            close(static_cast<int>(fd));
            ++g_ran;
            return true;
        }
        FAIL("[appuffd]: UFFDIO_REGISTER errno=%d", e);
    }
    if (const size_t b = bad(p, 41); b != 0) FAIL("[appuffd]: %zu bytes wrong after UFFDIO_REGISTER", b);
    if (!staysOut("appuffd", p, h0)) return false;
    if (const size_t b = bad(p, 41); b != 0) FAIL("[appuffd]: %zu bytes wrong once cold again", b);
    uffdio_range un{reinterpret_cast<uintptr_t>(p), kLen};
    if (ioctl(static_cast<int>(fd), UFFDIO_UNREGISTER, &un) != 0) FAIL("[appuffd]: UFFDIO_UNREGISTER errno=%d", errno);
    if (!g_ext) {
        if (held() != h0) FAIL("[appuffd]: %llu pages still held after UFFDIO_UNREGISTER",
                               static_cast<unsigned long long>(held() - h0));
        if (!waitCompressed(p)) FAIL("[appuffd]: not compressed again after UFFDIO_UNREGISTER");
        if (const size_t b = bad(p, 41); b != 0) FAIL("[appuffd]: %zu bytes wrong at the end", b);
    }
    close(static_cast<int>(fd));
    put(p);
    ++g_ran;
    fprintf(stderr, "hold_calls_test: appuffd PASSED\n");
    return true;
}

// A hold placed in the tick that is compressing the blocks: the pages the
// tick had chosen and not yet reached are refused at their claim. Highest
// block first, since the workers come up through the arena (as
// public_api_test.cpp does it for the hot hint).
bool testRace() {
    if (g_ext) return true;
    constexpr int kBlocks = 24;
    const uint64_t h0 = held();
    unsigned char* b[kBlocks];
    for (int k = 0; k < kBlocks; ++k) {
        b[k] = get();
        if (!b[k]) FAIL("[race]: no block");
    }
    for (int k = 0; k < kBlocks; ++k) fill(b[k], 100 + k);
    size_t gone = 0;
    for (int t = 0; t < 300000 && !gone; ++t) {
        struct timespec ts = {0, 100000};
        nanosleep(&ts, nullptr);
        for (int k = 0; k < kBlocks; k += 4) gone += compressed(b[k]);
    }
    if (!gone) FAIL("[race]: no page of the blocks left the resident states in 30 s");
    size_t before = 0;
    for (int k = 0; k < kBlocks; ++k) before += compressed(b[k]);
    for (int k = kBlocks; k-- > 0;) {
        if (madvise(b[k], kLen, MADV_DONTFORK) != 0) FAIL("[race]: madvise errno=%d", errno);
        // ...and hinted cold at once: the hold brought the pages back as a
        // hot hint does, and a cold hint takes the hot mark's place. What
        // is left between a page this tick chose and its compression is
        // the hold itself, read at the claim.
        if (g_hint_cold) g_hint_cold(b[k], kLen);
    }
    fprintf(stderr, "hold_calls_test: race: held with %zu of %zu pages compressed or in shadow\n", before,
            kBlocks * kPages);
    if (before == kBlocks * kPages)
        fprintf(stderr, "hold_calls_test: race: note: the tick had reached every page; a page chosen "
                        "and not yet compressed was not part of this run\n");
    sleep(3);
    size_t after = 0;
    for (int k = 0; k < kBlocks; ++k) after += compressed(b[k]);
    if (after != 0) FAIL("[race]: %zu pages compressed after the hold (held in the tick that chose them)", after);
    if (held() != h0 + kBlocks * kPages)
        FAIL("[race]: %llu pages held, expected %zu", static_cast<unsigned long long>(held() - h0),
             kBlocks * kPages);
    for (int k = 0; k < kBlocks; ++k) {
        if (const size_t n = bad(b[k], 100 + k); n != 0) FAIL("[race]: %zu bytes of block %d wrong", n, k);
        put(b[k]);
    }
    if (held() != h0) FAIL("[race]: pages still held after the blocks were freed");
    ++g_ran;
    fprintf(stderr, "hold_calls_test: race PASSED\n");
    return true;
}

// MADV_GUARD_INSTALL is Linux 6.13. Where the kernel refuses it, nothing may
// stay held; where it takes it, the block is held until MADV_GUARD_REMOVE.
bool testGuard() {
    if (g_ext) return true;
    const uint64_t h0 = held();
    unsigned char* p = get();
    if (!p) FAIL("[guard]: no block");
    fill(p, 81);
    if (madvise(p, kLen, 102 /* MADV_GUARD_INSTALL */) != 0) {
        const int e = errno;
        if (held() != h0)
            FAIL("[guard]: %llu pages held after a refused MADV_GUARD_INSTALL (errno=%d)",
                 static_cast<unsigned long long>(held() - h0), e);
        if (const size_t b = bad(p, 81); b != 0) FAIL("[guard]: %zu bytes wrong", b);
        put(p);
        ++g_ran;
        fprintf(stderr, "hold_calls_test: guard PASSED (the kernel has no MADV_GUARD_INSTALL, errno=%d: "
                        "nothing is held)\n", e);
        return true;
    }
    if (held() != h0 + kPages)
        FAIL("[guard]: %llu pages held after MADV_GUARD_INSTALL, expected %zu",
             static_cast<unsigned long long>(held() - h0), kPages);
    if (madvise(p, kLen, 103 /* MADV_GUARD_REMOVE */) != 0) FAIL("[guard]: MADV_GUARD_REMOVE errno=%d", errno);
    if (held() != h0)
        FAIL("[guard]: %llu pages still held after MADV_GUARD_REMOVE",
             static_cast<unsigned long long>(held() - h0));
    put(p);
    ++g_ran;
    fprintf(stderr, "hold_calls_test: guard PASSED\n");
    return true;
}

// One WRITE_FIXED of the whole block from buffer `index`, raw.
struct Ring {
    int fd = -1;
    io_uring_params prm{};
    char* sq = nullptr;
    char* cq = nullptr;
    io_uring_sqe* sqes = nullptr;
    unsigned done = 0;
    bool open() {
        fd = static_cast<int>(syscall(SYS_io_uring_setup, 4, &prm));
        if (fd < 0) return false;
        const size_t sq_sz = prm.sq_off.array + prm.sq_entries * sizeof(unsigned);
        const size_t cq_sz = prm.cq_off.cqes + prm.cq_entries * sizeof(io_uring_cqe);
        sq = static_cast<char*>(mmap(nullptr, sq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd,
                                     IORING_OFF_SQ_RING));
        cq = (prm.features & IORING_FEAT_SINGLE_MMAP)
                 ? sq
                 : static_cast<char*>(mmap(nullptr, cq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
                                           fd, IORING_OFF_CQ_RING));
        sqes = static_cast<io_uring_sqe*>(mmap(nullptr, prm.sq_entries * sizeof(io_uring_sqe),
                                               PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd,
                                               IORING_OFF_SQES));
        return sq != MAP_FAILED && cq != MAP_FAILED && sqes != MAP_FAILED;
    }
    int writeFixed(int file, const void* buf, unsigned index) {
        unsigned* tail = reinterpret_cast<unsigned*>(sq + prm.sq_off.tail);
        const unsigned mask = *reinterpret_cast<unsigned*>(sq + prm.sq_off.ring_mask);
        unsigned* arr = reinterpret_cast<unsigned*>(sq + prm.sq_off.array);
        const unsigned idx = *tail & mask;
        memset(&sqes[idx], 0, sizeof(io_uring_sqe));
        sqes[idx].opcode = IORING_OP_WRITE_FIXED;
        sqes[idx].fd = file;
        sqes[idx].addr = reinterpret_cast<uintptr_t>(buf);
        sqes[idx].len = kLen;
        sqes[idx].buf_index = static_cast<uint16_t>(index);
        arr[idx] = idx;
        __atomic_store_n(tail, *tail + 1, __ATOMIC_RELEASE);
        if (syscall(SYS_io_uring_enter, fd, 1, 1, IORING_ENTER_GETEVENTS, nullptr, 0) < 0) return -errno;
        const unsigned cmask = *reinterpret_cast<unsigned*>(cq + prm.cq_off.ring_mask);
        const io_uring_cqe* cqe = reinterpret_cast<io_uring_cqe*>(cq + prm.cq_off.cqes) + (done++ & cmask);
        unsigned* head = reinterpret_cast<unsigned*>(cq + prm.cq_off.head);
        __atomic_store_n(head, *head + 1, __ATOMIC_RELEASE);
        return cqe->res;
    }
};

bool testIoUring() {
    Ring ring;
    if (!ring.open()) {
        fprintf(stderr, "hold_calls_test: iouring SKIPPED (io_uring_setup errno=%d)\n", errno);
        return true;
    }
    io_uring lib{ring.fd};
    char path[] = "/tmp/hold-calls-XXXXXX";
    const int file = mkstemp(path);
    if (file < 0) FAIL("[iouring]: mkstemp errno=%d", errno);
    unlink(path);
    unsigned char* back = static_cast<unsigned char*>(
        mmap(nullptr, kLen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    // The three entry points, a block each: registered while compressed,
    // each must end up as buffers 0, 1 and 2 of the ring.
    const uint64_t h0 = g_ext ? 0 : held();
    unsigned char* b[3] = {get(), get(), get()};
    for (int k = 0; k < 3; ++k) {
        if (!b[k]) FAIL("[iouring]: no block");
        fill(b[k], 50 + k);
    }
    for (int k = 0; k < 3; ++k)
        if (!waitCompressed(b[k])) FAIL("[iouring]: block %d never compressed", k);
    // A table of three, the first filled now (tags entry point), the
    // second and third by the update entry point; then all three once more
    // through the plain one on a second ring.
    {
        iovec iov[3] = {{b[0], kLen}, {nullptr, 0}, {nullptr, 0}};
        __u64 tags[3] = {0, 0, 0};
        if (const int rc = io_uring_register_buffers_tags(&lib, iov, tags, 3); rc != 0) {
            if (rc == -EINVAL || rc == -ENOSYS) {
                fprintf(stderr, "hold_calls_test: iouring SKIPPED (IORING_REGISTER_BUFFERS2: %d)\n", rc);
                return true;
            }
            FAIL("[iouring]: io_uring_register_buffers_tags on a compressed block: %d", rc);
        }
        iovec up[2] = {{b[1], kLen}, {b[2], kLen}};
        __u64 utags[2] = {0, 0};
        if (const int rc = io_uring_register_buffers_update_tag(&lib, 1, up, utags, 2); rc != 2)
            FAIL("[iouring]: io_uring_register_buffers_update_tag on compressed blocks: %d", rc);
    }
    if (g_ext) {
        for (int k = 0; k < 3; ++k)
            if (const size_t n = known(b[k]); n != 0)
                FAIL("[iouring]: %zu pages of registered buffer %d are still tracked", n, k);
    } else if (held() != h0 + 3 * kPages) {
        FAIL("[iouring]: %llu pages held after registering three blocks, expected %zu",
             static_cast<unsigned long long>(held() - h0), 3 * kPages);
    }
    for (int k = 0; k < 3; ++k)
        if (const size_t n = bad(b[k], 50 + k); n != 0) FAIL("[iouring]: %zu bytes of block %d wrong", n, k);
    // Cold again, then written: the kernel's frames must be the block's.
    {
        unsigned char* ctl = get();
        if (!ctl) FAIL("[iouring]: no control block");
        fill(ctl, 91);
        if (!waitCompressed(ctl)) FAIL("[iouring]: the control block was never compressed");
        put(ctl);
    }
    for (int k = 0; k < 3; ++k) {
        if (const size_t c = compressed(b[k]); c != 0)
            FAIL("[iouring]: %zu pages of registered buffer %d were compressed", c, k);
        fill(b[k], 60 + k);
        if (const int res = ring.writeFixed(file, b[k], k); res != static_cast<int>(kLen))
            FAIL("[iouring]: WRITE_FIXED from buffer %d: %d", k, res);
        if (pread(file, back, kLen, 0) != static_cast<ssize_t>(kLen)) FAIL("[iouring]: pread");
        if (const size_t n = bad(back, 60 + k); n != 0)
            FAIL("[iouring]: WRITE_FIXED from buffer %d wrote %zu bytes that are not the block's "
                 "(%zu differ from what it held when it was registered)", k, n, bad(back, 50 + k));
    }
    // The plain entry point, on a ring of its own.
    Ring ring2;
    if (!ring2.open()) FAIL("[iouring]: second ring errno=%d", errno);
    io_uring lib2{ring2.fd};
    unsigned char* c = get();
    if (!c) FAIL("[iouring]: no block");
    fill(c, 70);
    if (!waitCompressed(c)) FAIL("[iouring]: fourth block never compressed");
    iovec one{c, kLen};
    if (const int rc = io_uring_register_buffers(&lib2, &one, 1); rc != 0)
        FAIL("[iouring]: io_uring_register_buffers on a compressed block: %d", rc);
    if (g_ext ? known(c) != 0 : held() != h0 + 4 * kPages)
        FAIL("[iouring]: the block given to io_uring_register_buffers is not guarded");
    if (const size_t n = bad(c, 70); n != 0) FAIL("[iouring]: %zu bytes of the fourth block wrong", n);
    close(ring.fd);
    close(ring2.fd);
    for (int k = 0; k < 3; ++k) put(b[k]);
    put(c);
    if (!g_ext && held() != h0)
        FAIL("[iouring]: %llu pages still held after the blocks were freed",
             static_cast<unsigned long long>(held() - h0));
    munmap(back, kLen);
    close(file);
    ++g_ran;
    fprintf(stderr, "hold_calls_test: iouring PASSED\n");
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2 || (strcmp(argv[1], "arena") && strcmp(argv[1], "ext"))) {
        fprintf(stderr, "usage: hold_calls_test arena|ext [case]\n");
        return 2;
    }
    g_ext = !strcmp(argv[1], "ext");
    const char* only = argc > 2 ? argv[2] : nullptr;
    g_page_info = reinterpret_cast<PageInfoFn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    g_hold_info = reinterpret_cast<HoldInfoFn>(dlsym(RTLD_DEFAULT, "smash_hold_info"));
    g_hint_cold = reinterpret_cast<void (*)(void*, size_t)>(dlsym(RTLD_DEFAULT, "smash_hint_cold"));
    if (!g_page_info || !g_hold_info || !g_hint_cold) {
        fprintf(stderr, "FAIL: libsmash is not loaded (no smash_page_info / smash_hold_info)\n");
        return 1;
    }
    struct Case { const char* name; bool (*fn)(); };
    const Case cases[] = {{"wipeonfork", testWipeOnFork}, {"reuse", testReuse},     {"dontfork", testDontFork},
                          {"populate", testPopulate},     {"appuffd", testAppUffd}, {"guard", testGuard},
                          {"race", testRace},             {"iouring", testIoUring}};
    for (const Case& c : cases) {
        if (only && strcmp(only, c.name)) continue;
        if (!c.fn()) return 1;
    }
    if (!g_ran) {
        fprintf(stderr, "hold_calls_test: SKIPPED (no case could run on this host)\n");
        return 77;
    }
    fprintf(stderr, "hold_calls_test (%s): PASS\n", argv[1]);
    return 0;
}
