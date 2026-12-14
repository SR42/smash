// guard_settle_retry_test.cpp — the syscall guard's touch of a pinned page
// whose settle failed must not give a freed page a frame, and must still make
// the caller's own page writable for the kernel.
//
// Before a syscall the guard pins each smash page of the ranges it derives
// and settles it (plain resident RW). Settling can fail (mprotect at
// vm.max_map_count); a PROT_NONE page is then restored by a read-touch, but a
// PROT_READ one (ACTIVE_MONITORING, COMPRESSED_SHADOW) needed a WRITE: one
// atomic OR of 0, after a check that the page is not yet settled. A page in
// the guard's range only by over-reach can be freed and decommitted between
// that check and the write; the write then turned its zero page into a
// private frame the allocator believes released (RSS nothing frees until the
// page is reused; model/SmashGuardTouch.tla, _readfirst_monitor_residual_buggy).
// The fix decides and settles under the page lock (Hooks::resettle) and
// writes nothing.
//
// The window is made deterministic with libsmash_testhooks:
//   smash_test_arm_readonly    arms the page PROT_READ / ACTIVE_MONITORING
//   smash_test_fail_resident   fails the next makeResidentPageWritable (the
//                              guard's settle) as at the VMA cap
//   guard_window_cb            runs right after the guard's second check of
//                              the page (test_hooks.h)
//
//   window      a 64 MiB block (VmRegion: decommitted on free); its first page
//               armed PROT_READ; write() to /dev/null of one 28-byte record
//               naming it (the ALSA sequencer variant applies to a device).
//               In the window the callback frees the block and waits until
//               the page is decommitted. Pass: the page holds no frame after
//               the write (before the fix: one private frame).
//   window_write_touch  the same with SMASH_SYSGUARD_RESETTLE=0 (the old
//               write-touch): must find the frame (the negative control).
//   own_buffer  read(/dev/zero) into the caller's own PROT_READ page with its
//               settle failing: the kernel's write must succeed (no EFAULT).
//
// Exit 0 = pass, 1 = fail, 77 = skip (not under libsmash_testhooks).
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "../src/util/test_hooks.h"

namespace {
constexpr size_t kPage = 4096;
constexpr size_t kLen = size_t{64} << 20;
constexpr int kEmpty = 0, kMonitoring = 4;

int (*page_state)(const void*) = nullptr;
int (*arm_readonly)(const void*) = nullptr;
void (*fail_resident)(long long) = nullptr;
SmashTestHooks* hooks = nullptr;

// Is the page at p present and exclusively mapped (a private frame)? Raw
// syscalls: this also runs inside the guard's window.
int privateFrame(const void* p) {
    const int pm = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/proc/self/pagemap", O_RDONLY | O_CLOEXEC));
    if (pm < 0) return -1;
    uint64_t ent = 0;
    const off_t pos = static_cast<off_t>(reinterpret_cast<uintptr_t>(p) / kPage * 8);
    const long n = syscall(SYS_pread64, pm, &ent, sizeof ent, pos);
    syscall(SYS_close, pm);
    if (n != static_cast<long>(sizeof ent)) return -1;
    return ((ent >> 63) & 1) && ((ent >> 56) & 1);
}

void sleepMs(int ms) {
    timespec ts{ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, nullptr);
}

void* g_block = nullptr;
int g_decommitted = 0;
// In the window: free the block, wait until its first page is EMPTY and
// holds no frame (the VmRegion decommit thread: PROT_RW, MADV_DONTNEED).
void windowFree(uintptr_t page) {
    free(g_block);
    for (int i = 0; i < 500; ++i) {
        if (page_state(reinterpret_cast<void*>(page)) == kEmpty && privateFrame(reinterpret_cast<void*>(page)) == 0) {
            g_decommitted = 1;
            return;
        }
        sleepMs(10);
    }
}

// expect_frame: the negative control (SMASH_SYSGUARD_RESETTLE=0, the old
// write-touch): pass only if the window was reached AND the page got a frame.
int caseWindow(bool expect_frame) {
    auto* b = static_cast<char*>(malloc(kLen));
    if (!b) return 2;
    memset(b, 0x5a, kLen);
    char* p = reinterpret_cast<char*>((reinterpret_cast<uintptr_t>(b) + kPage - 1) & ~(kPage - 1));
    if (!arm_readonly(p) || page_state(p) != kMonitoring) {
        printf("FAIL window: could not arm the page PROT_READ (state %d)\n", page_state(p));
        return 1;
    }
    g_block = b;
    hooks->guard_window_checks.store(0);
    hooks->guard_window_fired.store(0);
    hooks->guard_window_cb.store(windowFree);
    hooks->guard_window_page.store(reinterpret_cast<uintptr_t>(p));
    unsigned char rec[28] = {};
    const uint32_t len = static_cast<uint32_t>(kPage);
    const uintptr_t v = reinterpret_cast<uintptr_t>(p);
    memcpy(rec + 16, &len, sizeof len);
    memcpy(rec + 20, &v, sizeof v);
    const int fd = open("/dev/null", O_WRONLY);
    fail_resident(1);  // the guard's settle of the page fails
    const ssize_t w = write(fd, rec, sizeof rec);
    fail_resident(0);
    close(fd);
    hooks->guard_window_page.store(0);
    const int frame = privateFrame(p);
    printf("  window: write=%zd fired=%d decommitted=%d state after=%d private frame after=%d\n", w,
           hooks->guard_window_fired.load(), g_decommitted, page_state(p), frame);
    if (w != static_cast<ssize_t>(sizeof rec) || hooks->guard_window_fired.load() != 1 || !g_decommitted) {
        printf("FAIL window: the window was not reached (the test did not run)\n");
        return 1;
    }
    if (expect_frame) {
        if (frame != 1) {
            printf("FAIL window_write_touch: the old write-touch left no frame (the test cannot see the bug)\n");
            return 1;
        }
        printf("PASS window_write_touch (the old write-touch gives the freed page a frame)\n");
        return 0;
    }
    if (frame != 0) {
        printf("FAIL window: the guard gave a freed, decommitted page a private frame\n");
        return 1;
    }
    printf("PASS window\n");
    return 0;
}

int caseOwnBuffer() {
    auto* b = static_cast<char*>(malloc(kLen));
    if (!b) return 2;
    memset(b, 0x5a, kLen);
    char* p = reinterpret_cast<char*>((reinterpret_cast<uintptr_t>(b) + kPage - 1) & ~(kPage - 1));
    if (!arm_readonly(p) || page_state(p) != kMonitoring) {
        printf("FAIL own_buffer: could not arm the page PROT_READ (state %d)\n", page_state(p));
        return 1;
    }
    const int fd = open("/dev/zero", O_RDONLY);
    fail_resident(1);
    const ssize_t r = read(fd, p, kPage);
    const int e = errno;
    fail_resident(0);
    close(fd);
    printf("  own_buffer: read=%zd (%s) first byte=%d state after=%d\n", r, r < 0 ? strerror(e) : "ok", p[0],
           page_state(p));
    if (r != static_cast<ssize_t>(kPage) || p[0] != 0) {
        printf("FAIL own_buffer\n");
        return 1;
    }
    free(b);
    printf("PASS own_buffer\n");
    return 0;
}
}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    page_state = reinterpret_cast<int (*)(const void*)>(dlsym(RTLD_DEFAULT, "smash_test_page_state"));
    arm_readonly = reinterpret_cast<int (*)(const void*)>(dlsym(RTLD_DEFAULT, "smash_test_arm_readonly"));
    fail_resident = reinterpret_cast<void (*)(long long)>(dlsym(RTLD_DEFAULT, "smash_test_fail_resident"));
    auto get = reinterpret_cast<SmashTestHooks* (*)()>(dlsym(RTLD_DEFAULT, "smash_test_hooks"));
    if (!page_state || !arm_readonly || !fail_resident || !get) {
        fprintf(stderr, "guard_settle_retry: not under libsmash_testhooks; skipping\n");
        return 77;
    }
    hooks = get();
    const char* c = argc > 1 ? argv[1] : "window";
    if (!strcmp(c, "window")) return caseWindow(false);
    if (!strcmp(c, "window_write_touch")) return caseWindow(true);
    if (!strcmp(c, "own_buffer")) return caseOwnBuffer();
    fprintf(stderr, "unknown case %s\n", c);
    return 2;
}
