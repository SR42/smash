// sysguard_fdcond_test.cpp — the syscall guard applies a syscall variant
// that is specific to one kind of fd only to fds that can be that kind.
//
// syzkaller describes write() 31 ways. 28 of them are device-specific (ALSA
// sequencer, RDMA uverbs, uhid, vhost-net) and read pointers out of the data
// being written: an ALSA snd_seq_event array has a u32 length at byte 16 and
// a pointer at byte 20 of each 28-byte event. The guard used to merge every
// variant and apply all of them to every write(), so an ordinary write() of
// data holding a pointer-shaped word pinned the range that word named, and
// restored (decompressed) every compressed page in it. clangd: 1.4M pages per
// run, from ranges of 128 MiB to 4 GiB it never wrote.
//
// Now each device variant applies only when fstat says the fd is a character
// or block device (the kind its constructor, openat("/dev/snd/seq"), makes).
//
//   write_file    write() of one such record, naming a 4 MiB heap block whose
//                 pages smash compressed, to a regular file: no page of the
//                 block may be restored. Fails before the fix (all of them),
//                 and with SMASH_SYSGUARD_FDCOND=0 (the negative control).
//   write_pipe    the same into a pipe.
//   write_chr     the same to /dev/null, a character device: the device
//                 variants still apply (the guard cannot tell which device it
//                 is), so the block is pinned and restored, as before.
//   sock_ioctl    ioctl(SIOCETHTOOL) on a socket: ifreq on the stack, its
//                 ifr_data on a compressed heap page the kernel reads and
//                 writes. Only the socket-specific variant describes ifr_data;
//                 it must still apply (without the guard: EFAULT).
//
// Runs under libsmash_testhooks (smash_test_page_state). Exit 0 = pass.
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

namespace {

constexpr size_t kPage = 4096;
constexpr size_t kBlock = size_t{4} << 20;  // >= 1 MiB: smash's VmRegion
int (*page_state)(const void*) = nullptr;
constexpr int kCompressed = 2;

double now() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}
void sleepMs(int ms) {
    timespec ts{ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, nullptr);
}

long compressedPages(const char* p, size_t len) {
    long n = 0;
    for (size_t off = 0; off < len; off += kPage) n += page_state(p + off) == kCompressed;
    return n;
}

// Wait until smash compressed (nearly) all of [p, p + len). Nothing in this
// process may touch it meanwhile.
bool waitCompressed(const char* p, size_t len, int secs = 90) {
    long want = static_cast<long>(len / kPage) * 15 / 16;
    if (want < 1) want = 1;
    const double end = now() + secs;
    long got = 0;
    while (now() < end) {
        got = compressedPages(p, len);
        if (got >= want) {
            sleepMs(1500);  // let the deferred sweeper reclaim them
            return true;
        }
        sleepMs(50);
    }
    printf("  only %ld of %zu pages compressed in %d s\n", got, len / kPage, secs);
    return false;
}

// A heap block of compressible, non-zero data, compressed by smash.
char* compressedBlock() {
    auto* b = static_cast<char*>(malloc(kBlock));
    if (!b) { perror("malloc"); exit(2); }
    for (size_t i = 0; i < kBlock; ++i) b[i] = static_cast<char>('a' + (i / 64) % 7);
    if (!waitCompressed(b, kBlock)) exit(3);
    return b;
}

// One ALSA-sequencer-shaped record naming [b, b + kBlock): what the device
// variants see in the data.
void record(unsigned char rec[28], const char* b) {
    memset(rec, 0, 28);
    const uint32_t len = static_cast<uint32_t>(kBlock);
    const uintptr_t p = reinterpret_cast<uintptr_t>(b);
    memcpy(rec + 16, &len, sizeof len);
    memcpy(rec + 20, &p, sizeof p);
}

// write() rec to fd; return how many of b's pages are no longer compressed.
long restoredBy(int fd, const char* b) {
    unsigned char rec[28];
    record(rec, b);
    const long before = compressedPages(b, kBlock);
    if (write(fd, rec, sizeof rec) != static_cast<ssize_t>(sizeof rec)) {
        printf("  write: %s\n", strerror(errno));
        exit(2);
    }
    const long after = compressedPages(b, kBlock);
    printf("  block: %ld compressed pages before the write(), %ld after\n", before, after);
    return before - after;
}

int caseWriteFile() {
    char* b = compressedBlock();
    char path[] = "/tmp/smash_fdcond_XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp"); return 2; }
    unlink(path);
    const long r = restoredBy(fd, b);
    close(fd);
    if (r > 0) {
        printf("FAIL write_file: an ordinary write() restored %ld pages it never names as a buffer\n", r);
        return 1;
    }
    printf("PASS write_file\n");
    return 0;
}

int caseWritePipe() {
    char* b = compressedBlock();
    int p[2];
    if (pipe(p) != 0) { perror("pipe"); return 2; }
    const long r = restoredBy(p[1], b);
    close(p[0]);
    close(p[1]);
    if (r > 0) {
        printf("FAIL write_pipe: a write() into a pipe restored %ld pages it never names as a buffer\n", r);
        return 1;
    }
    printf("PASS write_pipe\n");
    return 0;
}

int caseWriteChr() {
    char* b = compressedBlock();
    const int fd = open("/dev/null", O_WRONLY);
    if (fd < 0) { perror("/dev/null"); return 2; }
    const long r = restoredBy(fd, b);
    close(fd);
    // A device could be the ALSA sequencer: its variant applies, the block
    // is pinned (and so restored) for the call.
    if (r < static_cast<long>(kBlock / kPage) / 2) {
        printf("FAIL write_chr: the device variants did not apply to a character device (%ld pages restored)\n", r);
        return 1;
    }
    printf("PASS write_chr\n");
    return 0;
}

int caseSockIoctl() {
    // ifr_data on its own heap object, compressed; ifreq on the stack.
    auto* ev = static_cast<ethtool_value*>(malloc(kBlock));
    if (!ev) return 2;
    memset(ev, 0x11, kBlock);
    ev->cmd = ETHTOOL_GLINK;
    ev->data = 0x5a5a5a5a;
    if (!waitCompressed(reinterpret_cast<const char*>(ev), kPage)) return 3;
    const int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) { perror("socket"); return 2; }
    ifreq ifr{};
    strncpy(ifr.ifr_name, "lo", IFNAMSIZ - 1);
    ifr.ifr_data = reinterpret_cast<char*>(ev);
    printf("  ifr_data page state before: %d\n", page_state(ev));
    const int r = ioctl(s, SIOCETHTOOL, &ifr);
    const int e = errno;
    close(s);
    printf("  ioctl(SIOCETHTOOL, ETHTOOL_GLINK, lo) = %d (%s), link=%u\n", r, r ? strerror(e) : "ok", ev->data);
    if (r != 0 || ev->data != 1) {
        printf("FAIL sock_ioctl\n");
        return 1;
    }
    printf("PASS sock_ioctl\n");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) { fprintf(stderr, "usage: %s <case>\n", argv[0]); return 2; }
    page_state = reinterpret_cast<int (*)(const void*)>(dlsym(RTLD_DEFAULT, "smash_test_page_state"));
    if (!page_state) {
        printf("FAIL: smash_test_page_state not found (run under libsmash_testhooks)\n");
        return 2;
    }
    const char* c = argv[1];
    printf("case %s (SMASH_SYSGUARD=%s SMASH_SYSGUARD_FDCOND=%s)\n", c,
           getenv("SMASH_SYSGUARD") ? getenv("SMASH_SYSGUARD") : "default",
           getenv("SMASH_SYSGUARD_FDCOND") ? getenv("SMASH_SYSGUARD_FDCOND") : "default");
    if (!strcmp(c, "write_file")) return caseWriteFile();
    if (!strcmp(c, "write_pipe")) return caseWritePipe();
    if (!strcmp(c, "write_chr")) return caseWriteChr();
    if (!strcmp(c, "sock_ioctl")) return caseSockIoctl();
    fprintf(stderr, "unknown case %s\n", c);
    return 2;
}
