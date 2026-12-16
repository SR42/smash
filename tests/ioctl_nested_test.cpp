// ioctl_nested_test.cpp - a socket ioctl whose argument points at memory
// that has been compressed.
//
// The kernel copies an ioctl's argument, and for some requests what a
// pointer inside the argument names: SIOCGIFCONF writes the interface list
// to ifc_buf, SIOCETHTOOL reads and writes the command structure at
// ifr_data. A wrapper that warms and retries on the argument alone leaves
// those to fail with EFAULT when the memory behind the pointer is
// compressed (the sock_ioctl case of upstream #190's test, where a guard
// generated from syzkaller's descriptions knows every such pointer; here the
// two shapes of a socket's ioctls are held by hand, socketIoctl in
// linux_syscall_wrappers.cpp).
//
// Each case first makes its call with everything on the stack: a host where
// that fails (no loopback interface, no ethtool on it, a sandbox without
// sockets) cannot run the case, exit 77. Then the same call with the nested
// memory on pages that smash_page_info says are compressed.
//
//   ifconf        SIOCGIFCONF, a 64 KiB ifc_buf inside a 2 MiB block
//   ethtool       SIOCETHTOOL / ETHTOOL_GLINK on lo, the ethtool_value in
//                 the block
//   ethtool_split the same with the 8-byte structure across a page boundary
//                 (both pages compressed): the hold is of a guessed length,
//                 not of the pointer's page alone
//   ethtool_heap  the ifreq itself in the block as well, on another page
//
// Fails when: a call returns -1 (EFAULT before the fix), the list or the
// link state is not what the warm call gave, or the pages are not compressed
// within 30 s. Linux.
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

using PageInfoFn = int (*)(const void*, int*, int*, int*);
using HintFn = void (*)(void*, size_t);
PageInfoFn g_info;
HintFn g_cold;

constexpr size_t kPage = 4096;
constexpr size_t kBlock = 2u << 20;
constexpr int kCompressed = 2;

double now() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

// Every page of [p, p+len) compressed, within 30 s.
bool waitCompressed(const void* p, size_t len, const char* what) {
    const auto lo = reinterpret_cast<uintptr_t>(p) & ~(kPage - 1);
    const auto hi = (reinterpret_cast<uintptr_t>(p) + len - 1) & ~(kPage - 1);
    const size_t pages = (hi - lo) / kPage + 1;
    int st = 0, cold = 0, rc = 0;
    if (g_info(reinterpret_cast<void*>(lo), &st, &cold, &rc) != 0) {
        std::printf("FAIL: %s is not on a page smash manages\n", what);
        return false;
    }
    g_cold(reinterpret_cast<void*>(lo), pages * kPage);
    const double t0 = now();
    for (;;) {
        size_t done = 0;
        for (uintptr_t a = lo; a <= hi; a += kPage)
            done += g_info(reinterpret_cast<void*>(a), &st, &cold, &rc) == 0 && st == kCompressed;
        if (done == pages) {
            std::printf("  %s: %zu pages compressed\n", what, pages);
            return true;
        }
        if (now() - t0 > 30.0) {
            std::printf("FAIL: %s: %zu of %zu pages compressed after 30 s\n", what, done, pages);
            return false;
        }
        usleep(50 * 1000);
    }
}

// A 2 MiB block of the arena in both modes, filled; the cases use its
// middle.
char* block() {
    char* b = static_cast<char*>(std::malloc(kBlock));
    if (b) std::memset(b, 0x43, kBlock);
    return b;
}

int caseIfconf(int s) {
    char warm[4096];
    ifconf w{};
    w.ifc_len = sizeof warm;
    w.ifc_buf = warm;
    if (ioctl(s, SIOCGIFCONF, &w) != 0 || w.ifc_len < static_cast<int>(sizeof(ifreq))) {
        std::printf("SKIP: SIOCGIFCONF lists no interface here (%s, %d bytes)\n", std::strerror(errno), w.ifc_len);
        return 77;
    }
    char* b = block();
    if (!b) return 1;
    char* buf = b + (kBlock / 2);
    constexpr int kLen = 64 << 10;
    if (!waitCompressed(buf, kLen, "ifc_buf")) return 1;
    ifconf c{};
    c.ifc_len = kLen;
    c.ifc_buf = buf;
    const int r = ioctl(s, SIOCGIFCONF, &c);
    const int e = errno;
    std::printf("  ioctl(SIOCGIFCONF) = %d (%s), %d bytes (warm: %d)\n", r, r ? std::strerror(e) : "ok", c.ifc_len,
                w.ifc_len);
    if (r != 0) { std::printf("FAIL: SIOCGIFCONF into a compressed buffer: %s\n", std::strerror(e)); return 1; }
    if (c.ifc_len != w.ifc_len || std::memcmp(buf, warm, static_cast<size_t>(w.ifc_len)) != 0) {
        std::printf("FAIL: the list in the heap buffer is not the list the warm call gave\n");
        return 1;
    }
    std::free(b);
    return 0;
}

// which: 0 the structure inside a page, 1 across a page boundary, 2 the
// ifreq in the block too.
int caseEthtool(int s, int which) {
    ethtool_value wv{};
    wv.cmd = ETHTOOL_GLINK;
    wv.data = 0x5a5a5a5a;
    ifreq wr{};
    std::strncpy(wr.ifr_name, "lo", IFNAMSIZ - 1);
    wr.ifr_data = reinterpret_cast<char*>(&wv);
    if (ioctl(s, SIOCETHTOOL, &wr) != 0) {
        std::printf("SKIP: SIOCETHTOOL / ETHTOOL_GLINK on lo: %s\n", std::strerror(errno));
        return 77;
    }
    char* b = block();
    if (!b) return 1;
    char* mid = b + (kBlock / 2);                       // page aligned: the block is
    mid = reinterpret_cast<char*>(reinterpret_cast<uintptr_t>(mid) & ~(kPage - 1));
    auto* ev = reinterpret_cast<ethtool_value*>(which == 1 ? mid + kPage - 4 : mid + 128);
    ethtool_value init{};
    init.cmd = ETHTOOL_GLINK;
    init.data = 0x5a5a5a5a;
    std::memcpy(ev, &init, sizeof init);
    ifreq stack_req{};
    ifreq* req = &stack_req;
    if (which == 2) req = reinterpret_cast<ifreq*>(mid + 16 * kPage + 64);
    std::memset(req, 0, sizeof *req);
    std::strncpy(req->ifr_name, "lo", IFNAMSIZ - 1);
    req->ifr_data = reinterpret_cast<char*>(ev);
    if (!waitCompressed(ev, sizeof *ev, "ethtool_value")) return 1;
    if (which == 2 && !waitCompressed(req, sizeof *req, "ifreq")) return 1;
    const int r = ioctl(s, SIOCETHTOOL, req);
    const int e = errno;
    ethtool_value got;
    std::memcpy(&got, ev, sizeof got);
    std::printf("  ioctl(SIOCETHTOOL, ETHTOOL_GLINK, lo) = %d (%s), link=%u (warm: %u)\n", r,
                r ? std::strerror(e) : "ok", got.data, wv.data);
    if (r != 0) { std::printf("FAIL: SIOCETHTOOL with a compressed ifr_data: %s\n", std::strerror(e)); return 1; }
    if (got.data != wv.data) { std::printf("FAIL: link state %u, the warm call gave %u\n", got.data, wv.data); return 1; }
    std::free(b);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const char* mode = argc > 1 ? argv[1] : "ifconf";
    g_info = reinterpret_cast<PageInfoFn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    g_cold = reinterpret_cast<HintFn>(dlsym(RTLD_DEFAULT, "smash_hint_cold"));
    if (!g_info || !g_cold) {
        std::puts("FAIL: not running under libsmash (smash_page_info or smash_hint_cold is missing)");
        return 1;
    }
    const int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        std::printf("SKIP: socket(AF_INET): %s\n", std::strerror(errno));
        return 77;
    }
    int rc = 2;
    if (!std::strcmp(mode, "ifconf")) rc = caseIfconf(s);
    else if (!std::strcmp(mode, "ethtool")) rc = caseEthtool(s, 0);
    else if (!std::strcmp(mode, "ethtool_split")) rc = caseEthtool(s, 1);
    else if (!std::strcmp(mode, "ethtool_heap")) rc = caseEthtool(s, 2);
    else std::printf("usage: %s ifconf|ethtool|ethtool_split|ethtool_heap\n", argv[0]);
    close(s);
    if (rc == 0) std::printf("ioctl_nested_test [%s]: PASS\n", mode);
    return rc;
}
