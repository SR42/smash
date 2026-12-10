// A compressed page must come back on a thread, or in a handler, that the
// application has told to block every signal.
//
// smash restores a compressed page from its SIGSEGV/SIGBUS handler. A
// synchronous fault on a thread that has the signal blocked is not
// delivered: the kernel kills the process. So libsmash takes the two out of
// every mask the application hands to libc (FaultSignalsKept in
// linux_syscall_wrappers.cpp; from upstream #127 for pthread_sigmask and
// sigprocmask, found there under jemalloc's background thread).
//
// Preloaded, SMASH_LARGE_ONLY=1, cold timeout 1 s. 2 MiB is allocated,
// written and left until every page of it is COMPRESSED
// (smash_page_info); then it is read, in the way the mode names:
//
//   thread    by a thread created while the creating thread had every
//             signal blocked with pthread_sigmask (the thread inherits the
//             mask);
//   procmask  by the main thread, after sigprocmask(SIG_BLOCK, all);
//   handler   by a SIGUSR1 handler installed with sigfillset(&sa.sa_mask);
//   suspend, ppoll, pselect, epoll
//             by a SIGUSR1 handler (empty sa_mask) that runs during the
//             wait, whose mask blocks everything but SIGUSR1.
//
// Before the fix every mode died of SIGSEGV. Each mode also checks that the
// mask read back has neither signal, and that SIGUSR2, which it did block,
// is still blocked: the masks are otherwise what was asked for.
#include <dlfcn.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace {
constexpr size_t kBytes = 2u << 20;
using PageInfoFn = int (*)(const void*, int*, int*, int*);
PageInfoFn page_info;
uint8_t* g_block;
volatile uint64_t g_sum;
volatile sig_atomic_t g_in_handler_mask_ok;

uint8_t pat(size_t off) { return static_cast<uint8_t>((off >> 12) * 31 + 7); }

uint64_t expected() {
    uint64_t s = 0;
    for (size_t off = 0; off < kBytes; off += 4096) s += pat(off);
    return s;
}

uint64_t readBlock() {
    uint64_t s = 0;
    for (size_t off = 0; off < kBytes; off += 4096) s += static_cast<volatile uint8_t*>(g_block)[off];
    return s;
}

bool waitCompressed() {
    for (int t = 0; t < 400; ++t) {
        size_t c = 0;
        for (size_t off = 0; off < kBytes; off += 4096) {
            int st = 0, cold = 0, rc = 0;
            if (page_info(g_block + off, &st, &cold, &rc) == 0 && st == 2) ++c;
        }
        if (c == kBytes / 4096) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
}

// The calling thread's mask: neither fault signal, and SIGUSR2 as asked.
bool maskOk(bool usr2_blocked) {
    sigset_t cur;
    if (pthread_sigmask(SIG_BLOCK, nullptr, &cur) != 0) return false;
    return sigismember(&cur, SIGSEGV) == 0 && sigismember(&cur, SIGBUS) == 0 &&
           sigismember(&cur, SIGUSR2) == (usr2_blocked ? 1 : 0);
}

void* readerThread(void*) {
    g_in_handler_mask_ok = maskOk(true);
    g_sum = readBlock();
    return nullptr;
}

void onUsr1(int) {
    g_in_handler_mask_ok = maskOk(true);
    g_sum = readBlock();
}

int finish(const char* mode, bool mask_ok) {
    int bad = 0;
    if (g_sum != expected()) {
        fprintf(stderr, "FAIL: the block read back wrong (sum %llu, expected %llu)\n",
                (unsigned long long)g_sum, (unsigned long long)expected());
        ++bad;
    }
    if (!mask_ok) {
        fprintf(stderr, "FAIL: the mask in force was not the one asked for less SIGSEGV and SIGBUS\n");
        ++bad;
    }
    if (!bad) fprintf(stderr, "fault_signal_mask_test %s: PASS\n", mode);
    return bad ? 1 : 0;
}
}  // namespace

int main(int argc, char** argv) {
    const char* mode = argc > 1 ? argv[1] : "thread";
    page_info = reinterpret_cast<PageInfoFn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!page_info) {
        fprintf(stderr, "FAIL: libsmash is not preloaded (no smash_page_info)\n");
        return 1;
    }
    std::thread([] { free(malloc(64)); }).join();
    g_block = static_cast<uint8_t*>(malloc(kBytes));
    if (!g_block) { fprintf(stderr, "FAIL: malloc\n"); return 1; }
    for (size_t off = 0; off < kBytes; off += 4096) {
        memset(g_block + off, 0x5a, 4096);
        g_block[off] = pat(off);
    }
    sigset_t all, old;
    sigfillset(&all);

    if (!strcmp(mode, "handler")) {
        struct sigaction sa {};
        sa.sa_handler = onUsr1;
        sigfillset(&sa.sa_mask);
        if (sigaction(SIGUSR1, &sa, nullptr) != 0) { perror("sigaction"); return 1; }
    } else if (strcmp(mode, "thread") != 0 && strcmp(mode, "procmask") != 0) {
        struct sigaction sa {};
        sa.sa_handler = onUsr1;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGUSR1, &sa, nullptr) != 0) { perror("sigaction"); return 1; }
    }

    if (!waitCompressed()) {
        fprintf(stderr, "FAIL: the block was not compressed in 20 s\n");
        return 1;
    }
    fprintf(stderr, "fault_signal_mask_test %s: block compressed\n", mode);

    if (!strcmp(mode, "thread")) {
        pthread_sigmask(SIG_SETMASK, &all, &old);
        pthread_t th;
        if (pthread_create(&th, nullptr, readerThread, nullptr) != 0) { perror("pthread_create"); return 1; }
        pthread_sigmask(SIG_SETMASK, &old, nullptr);
        pthread_join(th, nullptr);
        return finish(mode, g_in_handler_mask_ok != 0);
    }
    if (!strcmp(mode, "procmask")) {
        sigprocmask(SIG_BLOCK, &all, &old);
        const bool ok = maskOk(true);
        g_sum = readBlock();
        sigprocmask(SIG_SETMASK, &old, nullptr);
        return finish(mode, ok);
    }
    if (!strcmp(mode, "handler")) {
        raise(SIGUSR1);
        return finish(mode, g_in_handler_mask_ok != 0);
    }

    // The waits: SIGUSR1 is blocked until the wait, whose mask lets it in
    // and blocks everything else. A helper sends it.
    sigset_t usr1;
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &usr1, &old);
    sigset_t wait_mask = all;
    sigdelset(&wait_mask, SIGUSR1);
    const pthread_t main_thread = pthread_self();
    std::thread helper([main_thread] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        pthread_kill(main_thread, SIGUSR1);
    });
    struct timespec ts = {10, 0};
    int rc = 0;
    if (!strcmp(mode, "suspend")) {
        rc = sigsuspend(&wait_mask);
    } else if (!strcmp(mode, "ppoll")) {
        rc = ppoll(nullptr, 0, &ts, &wait_mask);
    } else if (!strcmp(mode, "pselect")) {
        rc = pselect(0, nullptr, nullptr, nullptr, &ts, &wait_mask);
    } else if (!strcmp(mode, "epoll")) {
        const int ep = epoll_create1(0);
        struct epoll_event ev;
        rc = epoll_pwait(ep, &ev, 1, 10000, &wait_mask);
        close(ep);
    } else {
        fprintf(stderr, "usage: fault_signal_mask_test [thread|procmask|handler|suspend|ppoll|pselect|epoll]\n");
        return 2;
    }
    helper.join();
    if (rc != -1 || g_sum == 0) {
        fprintf(stderr, "FAIL: the wait returned %d without the handler having run\n", rc);
        return 1;
    }
    return finish(mode, g_in_handler_mask_ok != 0);
}
