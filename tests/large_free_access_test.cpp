// A large block freed while the compressor has its pages, and handed out again,
// must be memory the kernel can write.
//
// From upstream #218 (large_free_plain_test.cpp there), on this branch's own
// states and paths. A block that has gone cold is watched before it is
// compressed: PROT_READ under a tracker that needs it, PROT_NONE by the read
// check. Freed in that state it was called reusable, because no page of it was
// COMPRESSED, and went back without a restore: the next malloc returned it
// PROT_NONE. A store by the program is a fault smash answers; a store by the
// kernel (a system call no wrapper of smash's sees) is EFAULT.
//
//   usage: large_free_access_test <watched|shadow|compressed> <block KiB> [shrink|kept]
//
// Four blocks are filled and left until three quarters of their pages are in
// the state named (smash_page_info), then freed. 40 are allocated at once (a
// mid-size bin hands out its chunk's untouched slots first), and the kernel
// writes the first bytes of every page by an inline getrandom. `shrink`: the
// blocks are twice the size and a realloc to half gives their tails back
// instead of a free. `kept`: a freed run is reused as it is (sub-arenas, the run
// cache), so what the old block held must still be there.
//
// Exit 1: a write was refused, or the pages never got to the state. 77: no
// freed page was handed out again, so nothing was tested.
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>

namespace {
constexpr size_t kPage = 4096;
constexpr int kBlocks = 4, kFresh = kBlocks + 36;

long rawGetrandom(void* p, size_t n) {
    long r;
#if defined(__x86_64__)
    __asm__ volatile("syscall" : "=a"(r)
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

// One call site for the blocks that go cold and those that follow: a mid-size
// bin belongs to the call site's arena.
[[gnu::noinline]] char* block(size_t n) {
    char* const p = static_cast<char*>(malloc(n));
    __asm__ volatile("" ::: "memory");
    return p;
}

uintptr_t pageUp(uintptr_t a) { return (a + kPage - 1) & ~(kPage - 1); }
}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    const int want = !strcmp(argv[1], "watched") ? 4 : !strcmp(argv[1], "shadow") ? 5 : 2;
    const size_t size = strtoul(argv[2], nullptr, 0) * 1024;
    const bool shrink = argc > 3 && !strcmp(argv[3], "shrink");
    const bool kept = argc > 3 && !strcmp(argv[3], "kept");
    auto info = reinterpret_cast<int (*)(const void*, int*, int*, int*)>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!info) { fprintf(stderr, "FAIL: not running under libsmash\n"); return 1; }

    const size_t len = shrink ? 2 * size : size;
    char* b[kBlocks];
    uintptr_t lo[kBlocks], hi[kBlocks];   // the pages that are given back
    for (int i = 0; i < kBlocks; ++i) {
        b[i] = block(len);
        if (!b[i]) return 1;
        for (size_t o = 0; o < len; ++o) b[i][o] = static_cast<char>((o >> 9) + i);
        lo[i] = pageUp(reinterpret_cast<uintptr_t>(b[i]) + (shrink ? size : 0));
        hi[i] = (reinterpret_cast<uintptr_t>(b[i]) + len) & ~(kPage - 1);
    }
    size_t in_state = 0, pages = 0;
    const time_t t0 = time(nullptr);
    for (;;) {
        in_state = pages = 0;
        for (int i = 0; i < kBlocks; ++i)
            for (uintptr_t a = lo[i]; a < hi[i]; a += kPage) {
                int st = -1;
                ++pages;
                if (info(reinterpret_cast<void*>(a), &st, nullptr, nullptr) == 0 && st == want) ++in_state;
            }
        if (in_state * 4 >= pages * 3) break;
        if (time(nullptr) - t0 > 40) {
            printf("FAIL: %zu of %zu pages %s after 40 s\n", in_state, pages, argv[1]);
            return 1;
        }
        timespec ts{0, 1000000};
        nanosleep(&ts, nullptr);
    }
    for (int i = 0; i < kBlocks; ++i) {
        if (shrink) {
            char* const q = static_cast<char*>(realloc(b[i], size));
            if (q != b[i]) { printf("SKIP: realloc moved a block it shrank\n"); return 77; }
        } else {
            free(b[i]);
        }
    }
    char* n[kFresh];
    for (int k = 0; k < kFresh; ++k) n[k] = block(size);
    long reused = 0, refused = 0, other = 0, old_bytes = 0;
    for (int k = 0; k < kFresh; ++k) {
        if (!n[k]) return 1;
        for (size_t o = 0; o < size; o += kPage) {
            const auto a = reinterpret_cast<uintptr_t>(n[k] + o);
            for (int i = 0; i < kBlocks; ++i) reused += a >= lo[i] && a < hi[i];
            const long r = rawGetrandom(n[k] + o, 16);
            if (r == -EFAULT) ++refused;
            else if (r != 16) ++other;
            // (the fill's value at byte 512 is 1 to 4 plus 8 a page, never 0)
            if (kept && r == 16) old_bytes += n[k][o + 512] != 0;
        }
    }
    printf("%s: %zu of %zu pages %s when freed, %ld handed out again, %ld kernel writes refused (%ld other errors)\n",
           refused || other ? "FAIL" : "ok", in_state, pages, argv[1], reused, refused, other);
    if (refused || other) return 1;
    if (!reused) { printf("SKIP: no freed page came back\n"); return 77; }
    if (kept && !old_bytes) { printf("FAIL: the freed runs were dropped, not reused as they were\n"); return 1; }
    // What the program writes is there to read, and freeing it all is fine.
    for (int k = 0; k < kFresh; ++k) memset(n[k], 0x30 + k, size);
    for (int k = 0; k < kFresh; ++k)
        for (size_t o = 0; o < size; o += 512)
            if (n[k][o] != 0x30 + k) { printf("FAIL: block %d byte %zu\n", k, o); return 1; }
    for (int k = 0; k < kFresh; ++k) free(n[k]);
    printf("PASS\n");
    return 0;
}
