// large_free_plain_test.cpp: a freed VmRegion large block goes to LargeAlloc's
// block cache, which must hand it back readable, writable and present. A block
// with a monitored (PROT_READ) page skipped the mprotect until something had
// been compressed, so the next malloc returned memory the kernel cannot write
// (EFAULT outside smash's syscall wrappers).
//
//   plain       untouched by the compressor
//   readonly    one page armed PROT_READ / ACTIVE_MONITORING (test hook)
//   compressed  waits until a page is COMPRESSED (needs a short cold timeout)
//
// Each case frees the block, takes it back from the cache, and lets the kernel
// write every page with a raw read(2). Exit 0 pass, 1 fail, 77 skip (not under
// libsmash_testhooks).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    constexpr size_t kPage = 4096, kLen = size_t{1} << 20;
    constexpr int kActive = 1, kCompressed = 2, kMonitoring = 4;
    auto state = reinterpret_cast<int (*)(const void*)>(dlsym(RTLD_DEFAULT, "smash_test_page_state"));
    auto arm = reinterpret_cast<int (*)(const void*)>(dlsym(RTLD_DEFAULT, "smash_test_arm_readonly"));
    if (!state || !arm) return 77;
    const char* c = argc > 1 ? argv[1] : "plain";
    auto* b = static_cast<char*>(malloc(kLen));
    if (!b) return 1;
    memset(b, 0x5a, kLen);
    char* p = b + 5 * kPage;
    int want = kActive;
    if (!strcmp(c, "readonly")) {
        want = kMonitoring;
        if (!arm(p)) { printf("FAIL: could not arm the page\n"); return 1; }
    } else if (!strcmp(c, "compressed")) {
        want = kCompressed;
        for (int i = 0; i < 600 && state(p) != kCompressed; ++i) {
            timespec ts{0, 100000000L};
            nanosleep(&ts, nullptr);
        }
    }
    if (state(p) != want) { printf("FAIL %s: page state %d, want %d\n", c, state(p), want); return 1; }
    free(b);
    auto* q = static_cast<char*>(malloc(kLen));
    if (q != b) { printf("FAIL %s: the block was not cached (%p, %p)\n", c, (void*)b, (void*)q); return 1; }
    const int fd = open("/dev/zero", O_RDONLY);
    int bad = 0;
    for (size_t i = 0; i < kLen; i += kPage)
        if (syscall(SYS_read, fd, q + i, kPage) != static_cast<long>(kPage)) ++bad;
    for (size_t i = 0; i < kLen; ++i) bad += q[i] != 0;
    printf("%s %s: %d bad\n", bad ? "FAIL" : "PASS", c, bad);
    return bad != 0;
}
