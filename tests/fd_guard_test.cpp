// fd_guard_test.cpp - the descriptors smash keeps open stay smash's.
//
// This branch's (2026-12-14). smash keeps /proc/self/mem open and writes
// every restored page through it; the descriptor is a number in the
// program's table, and programs close numbers they did not open (a daemon
// closes everything above 2 when it starts) and put descriptors on numbers
// of their choice (dup2 in a fork child, for the program it is about to
// start). The number then names a file of the program's and smash went on
// writing to it: on a file that takes a write at an offset of 128 TiB (a
// tmpfs, XFS, btrfs) the restore "succeeded", the page read back as zeros,
// and the file held the page.
//
// Cases (argv[1]), each in full and in large-only mode. Each does its
// thing, creates 16 files of its own (memfd: they take such offsets), lets
// 8 MiB go cold until three quarters are compressed, and reads them back.
//   loop     close(fd) for every fd from 3 to 1023
//   range    close_range(3, ~0U, 0)
//   from     closefrom(3)
//   raw      syscall(SYS_close, fd) for the lower half of the descriptors
//            open at the start of main, syscall(SYS_close_range, ...) from
//            there on
//   dup2     dup2(file, n) for every n from 3 to 1023 that was open at
//            the start of main
//   dup3     the same with dup3(file, n, O_CLOEXEC)
//   forkdup  the 8 MiB are compressed in the parent; a fork child does what
//            dup2 does and reads them back
//   vforkdup the 8 MiB are compressed in the parent; a vfork child puts a
//            file on every number from 3 to 63, open or not (what a program
//            does for the one it is about to start), reads half of the
//            8 MiB and exits. A second vfork child puts the file on every
//            number from 64 on that is open (smash's /proc/self/mem) and
//            exits. A vfork child has the parent's memory and a table of its
//            own: the first one's restores must not go to the file, and
//            after the second smash's variables must still name the
//            parent's descriptors, not numbers that were open in the child
//            (the parent then takes every free number from 64 on for a
//            file of its own, restores the other half, compresses a second
//            8 MiB and restores that)
//
// Fails when: a byte reads back wrong; a file of the program's is not
// empty; no access decompressed a page; smash has fewer descriptors of
// /proc/self/mem than it had at the start of main; in the dup cases, the
// number does not name the program's file afterwards; nothing is compressed
// in 30 s; libsmash is not loaded.
// (What the vfork cases cannot hold: a child that takes the numbers of
// /proc/self/mem and then touches a compressed page. Its dup2 is let
// through, and that restore goes to its file.)
// Exit 77 only where memfd_create is missing. Linux only.
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_close_range
#define SYS_close_range 436
#endif

namespace {

struct Stats {
    unsigned long long managed_bytes, compressed_pages, compressed_bytes, stored_bytes, compressions,
        decompress_faults;
};
using GetStats = int (*)(Stats*);

constexpr size_t kBytes = 8u << 20;
constexpr int kFiles = 16;
int g_file[kFiles];

double now() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

// Descriptors that name /proc/<pid>/mem.
int memDescriptors(pid_t pid = getpid()) {
    char want[64];
    std::snprintf(want, sizeof(want), "/proc/%d/mem", static_cast<int>(pid));
    int n = 0;
    DIR* d = opendir("/proc/self/fd");
    if (!d) return -1;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        char path[64], link[128];
        std::snprintf(path, sizeof(path), "/proc/self/fd/%s", e->d_name);
        const ssize_t len = readlink(path, link, sizeof(link) - 1);
        if (len <= 0) continue;
        link[len] = 0;
        if (!std::strcmp(link, want)) ++n;
    }
    closedir(d);
    return n;
}

bool openFiles() {
    for (int i = 0; i < kFiles; ++i) {
        g_file[i] = static_cast<int>(syscall(SYS_memfd_create, "fd_guard_test", 0u));
        if (g_file[i] < 0) return false;
    }
    return true;
}

// The program's files must be as it left them: empty.
int filesTouched() {
    int touched = 0;
    for (int i = 0; i < kFiles; ++i) {
        struct stat st {};
        if (fstat(g_file[i], &st) != 0) {
            std::printf("  the program's descriptor %d is no longer open (%s)\n", g_file[i], std::strerror(errno));
            ++touched;
        } else if (st.st_size != 0 || st.st_blocks != 0) {
            std::printf("  the program's file on descriptor %d: size %lld, %lld blocks\n", g_file[i],
                        static_cast<long long>(st.st_size), static_cast<long long>(st.st_blocks));
            ++touched;
        }
    }
    return touched;
}

unsigned char* fill() {
    auto* d = static_cast<unsigned char*>(std::malloc(kBytes));
    if (!d) return nullptr;
    for (size_t i = 0; i < kBytes; ++i) d[i] = static_cast<unsigned char>(i % 61);
    return d;
}

bool waitCompressed(GetStats get, Stats* st) {
    const unsigned long long want = kBytes / 4096 * 3 / 4;
    const double t0 = now();
    for (;;) {
        if (get(st) != 0) return false;
        if (st->compressed_pages >= want) return true;
        if (now() - t0 > 30.0) {
            std::printf("  %llu of %zu pages compressed after 30 s\n", st->compressed_pages, kBytes / 4096);
            return false;
        }
        usleep(100 * 1000);
    }
}

size_t wrongBytes(const unsigned char* d) {
    size_t bad = 0;
    for (size_t i = 0; i < kBytes; ++i)
        if (d[i] != static_cast<unsigned char>(i % 61)) ++bad;
    return bad;
}

// dup2/dup3 of a file of the program's onto every number from 3 to 1023
// that is open (smash keeps /proc/self/mem at 512 and above). Returns the
// failures.
int dupOver(bool three) {
    int failures = 0, done = 0;
    // Under a limit of 1024 descriptors, whatever the host's is: the walk
    // below then takes every number up to the limit, a descriptor of smash's
    // that made room by moving up ends against it, and has to find its room
    // below. (With the limit a million, as on the host this was written on,
    // it moved past 1023 and out of the walk: the test passed with a
    // moveAway that could not move down, and failed on a host whose limit
    // is the usual 1024.)
    {
        struct rlimit rl {};
        if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur > 1024) {
            rl.rlim_cur = 1024;
            setrlimit(RLIMIT_NOFILE, &rl);
        }
    }
    const int src = static_cast<int>(syscall(SYS_memfd_create, "fd_guard_src", 0u));
    if (src < 0) return 1;
    struct stat want {};
    fstat(src, &want);
    for (int n = 3; n < 1024; ++n) {
        if (n == src || fcntl(n, F_GETFD) < 0) continue;
        const int r = three ? dup3(src, n, O_CLOEXEC) : dup2(src, n);
        struct stat got {};
        if (r != n || fstat(n, &got) != 0 || got.st_ino != want.st_ino || got.st_dev != want.st_dev) {
            std::printf("  dup%d(%d, %d) returned %d (%s); the number does not name the program's file\n",
                        three ? 3 : 2, src, n, r, r < 0 ? std::strerror(errno) : "ok");
            ++failures;
        }
        ++done;
    }
    std::printf("  put the program's file on %d numbers that were open\n", done);
    if (done == 0) {
        std::puts("  no descriptor from 3 to 1023 was open: smash keeps none there and the case tests nothing");
        ++failures;
    }
    // (the file is empty and stays one of "the program's files" through src)
    g_file[0] = src;
    return failures;
}

int vforkCase(GetStats get) {
    const int mem_before = memDescriptors();
    const int src = static_cast<int>(syscall(SYS_memfd_create, "fd_guard_src", 0u));
    if (src < 0 || !openFiles()) { std::perror("FAIL: memfd_create"); return 1; }
    unsigned char* data = fill();
    Stats before{};
    if (!data || !waitCompressed(get, &before)) { std::puts("FAIL vforkdup: nothing was compressed"); return 1; }

    // volatile: the child writes these in the parent's frame.
    volatile int child_bad_dup = 0;
    volatile size_t child_wrong = 0;
    const pid_t pid = vfork();
    if (pid < 0) { std::perror("FAIL: vfork"); return 1; }
    if (pid == 0) {
        for (int n = 3; n < 64; ++n)
            if (n != src && dup2(src, n) != n) child_bad_dup = child_bad_dup + 1;
        size_t wrong = 0;
        for (size_t i = 0; i < kBytes / 2; ++i) wrong += data[i] != static_cast<unsigned char>(i % 61);
        child_wrong = wrong;
        _exit(0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    int failures = 0;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) { std::printf("  the vfork child ended with status 0x%x\n", status); ++failures; }

    // The second child: the numbers smash's descriptors have, and no access
    // to anything compressed.
    volatile int child_took = 0;
    const pid_t pid2 = vfork();
    if (pid2 < 0) { std::perror("FAIL: vfork"); return 1; }
    if (pid2 == 0) {
        for (int n = 64; n < 1024; ++n)
            if (fcntl(n, F_GETFD) >= 0 && dup2(src, n) == n) child_took = child_took + 1;
        _exit(0);
    }
    waitpid(pid2, &status, 0);
    std::printf("  the second vfork child put its file on %d numbers from 64 on\n", static_cast<int>(child_took));
    if (child_took == 0) { std::puts("  smash keeps no descriptor there: the second child tested nothing"); ++failures; }
    // The numbers a move in that child would have left in smash's variables
    // are free in this table (wherever they are: each move in the child's
    // loop lands on a number the loop comes to later): every free number
    // from 64 to 1100, or to the limit, goes to a file of the program's.
    for (;;) {
        const int n = fcntl(g_file[1], F_DUPFD_CLOEXEC, 64);
        if (n < 0 || n >= 1100) break;
    }
    if (child_bad_dup) { std::printf("  %d of the child's dup2 calls did not return their number\n", static_cast<int>(child_bad_dup)); ++failures; }
    if (child_wrong) { std::printf("  %zu bytes read wrong in the vfork child\n", static_cast<size_t>(child_wrong)); ++failures; }
    Stats mid{};
    get(&mid);
    std::printf("  %llu accesses decompressed a page in the vfork child\n", mid.decompress_faults - before.decompress_faults);
    if (mid.decompress_faults == before.decompress_faults) { std::puts("  the child's reads decompressed nothing"); ++failures; }

    // The parent: the rest of the block, and a whole second round.
    size_t bad = wrongBytes(data);
    if (bad) { std::printf("  %zu of %zu bytes read back wrong in the parent\n", bad, kBytes); ++failures; }
    std::free(data);
    data = fill();
    Stats second{};
    if (!data || !waitCompressed(get, &second)) { std::puts("  the second 8 MiB were not compressed"); ++failures; }
    bad = data ? wrongBytes(data) : 0;
    if (bad) { std::printf("  %zu of %zu bytes of the second block read back wrong\n", bad, kBytes); ++failures; }
    failures += filesTouched();
    struct stat st {};
    if (fstat(src, &st) != 0 || st.st_size != 0) {
        std::printf("  the file the child put on its numbers: size %lld\n", static_cast<long long>(st.st_size));
        ++failures;
    }
    const int mem_after = memDescriptors();
    if (mem_after != mem_before) {
        std::printf("  the parent had %d descriptors of /proc/self/mem, %d now\n", mem_before, mem_after);
        ++failures;
    }
    if (failures) { std::printf("FAIL vforkdup: %d failures\n", failures); return 1; }
    std::puts("PASS vforkdup");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const char* mode = argc > 1 ? argv[1] : "loop";
    const auto get = reinterpret_cast<GetStats>(dlsym(RTLD_DEFAULT, "smash_get_stats"));
    Stats st{};
    if (!get || get(&st) != 0) {
        std::puts("FAIL: not running under libsmash (smash_get_stats is missing or reports no compressor)");
        return 1;
    }
    {
        const int probe = static_cast<int>(syscall(SYS_memfd_create, "fd_guard_probe", 0u));
        if (probe < 0) { std::perror("SKIP: memfd_create"); return 77; }
        syscall(SYS_close, probe);
    }
    const int mem_before = memDescriptors();
    std::printf("descriptors of /proc/self/mem at the start of main: %d\n", mem_before);
    if (mem_before <= 0) {
        std::puts("FAIL: smash holds no descriptor of /proc/self/mem: the test has nothing to take away");
        return 1;
    }

    if (!std::strcmp(mode, "vforkdup")) return vforkCase(get);

    int failures = 0;
    const bool forkdup = !std::strcmp(mode, "forkdup");
    unsigned char* data = nullptr;
    Stats before{};
    if (forkdup) {
        // Compressed here, restored in the child.
        data = fill();
        if (!data || !waitCompressed(get, &before)) { std::puts("FAIL: nothing was compressed"); return 1; }
        const pid_t pid = fork();
        if (pid < 0) { std::perror("FAIL: fork"); return 1; }
        if (pid == 0) {
            const int mem_child = memDescriptors();
            // The parent's are the parent's memory: the child's handler must
            // have closed its copies (smash's own close is not refused).
            // Counted before the numbers are taken.
            const int theirs = memDescriptors(getppid());
            int f = dupOver(false);
            for (int i = 1; i < kFiles; ++i) g_file[i] = static_cast<int>(syscall(SYS_memfd_create, "fd_guard_test", 0u));
            const size_t bad = wrongBytes(data);
            if (bad) { std::printf("  %zu of %zu bytes read back wrong in the child\n", bad, kBytes); ++f; }
            f += filesTouched();
            const int mem_now = memDescriptors();
            if (mem_now < mem_child) {
                std::printf("  the child had %d descriptors of /proc/self/mem, %d now\n", mem_child, mem_now);
                ++f;
            }
            if (theirs != 0) {
                std::printf("  the child holds %d descriptors of its parent's /proc/<pid>/mem\n", theirs);
                ++f;
            }
            Stats after{};
            get(&after);
            std::printf("  %llu accesses decompressed a page in the child\n", after.decompress_faults);
            if (after.decompress_faults == 0) { std::puts("  no access decompressed a page"); ++f; }
            _exit(f ? 1 : 0);
        }
        int status = 0;
        if (waitpid(pid, &status, 0) != pid) { std::perror("FAIL: waitpid"); return 1; }
        if (WIFSIGNALED(status)) { std::printf("FAIL forkdup: the child died of signal %d\n", WTERMSIG(status)); return 1; }
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) { std::puts("FAIL forkdup"); return 1; }
        std::puts("PASS forkdup");
        return 0;
    }

    bool files_open = false;
    if (!std::strcmp(mode, "loop")) {
        int refused = 0;
        for (int fd = 3; fd < 1024; ++fd) {
            const bool was_open = fcntl(fd, F_GETFD) >= 0;
            if (close(fd) != 0 && was_open) ++refused;
        }
        std::printf("  close() refused %d descriptors that were open\n", refused);
    } else if (!std::strcmp(mode, "range")) {
        if (close_range(3, ~0u, 0) != 0) { std::perror("SKIP: close_range"); return 77; }
    } else if (!std::strcmp(mode, "from")) {
        closefrom(3);
    } else if (!std::strcmp(mode, "raw")) {
        // Both calls must meet descriptors of smash's: half of those open
        // now go to the one, the rest to the other.
        int open_now = 0, split = 3;
        for (int fd = 3; fd < 1024; ++fd) open_now += fcntl(fd, F_GETFD) >= 0;
        for (int seen = 0; split < 1024 && seen < (open_now + 1) / 2; ++split) seen += fcntl(split, F_GETFD) >= 0;
        for (int fd = 3; fd < split; ++fd) syscall(SYS_close, fd);
        if (syscall(SYS_close_range, static_cast<unsigned>(split), ~0u, 0) != 0) {
            std::perror("SKIP: close_range");
            return 77;
        }
    } else if (!std::strcmp(mode, "dup2") || !std::strcmp(mode, "dup3")) {
        failures += dupOver(mode[3] == '3');
        for (int i = 1; i < kFiles; ++i) g_file[i] = static_cast<int>(syscall(SYS_memfd_create, "fd_guard_test", 0u));
        files_open = true;
    } else {
        std::printf("usage: %s loop|range|from|raw|dup2|dup3|forkdup|vforkdup\n", argv[0]);
        return 2;
    }
    if (!files_open && !openFiles()) { std::perror("FAIL: memfd_create"); return 1; }
    std::printf("  the program's files have descriptors %d to %d\n", g_file[0] < g_file[1] ? g_file[0] : g_file[1],
                g_file[kFiles - 1]);

    data = fill();
    if (!data) { std::puts("FAIL: malloc"); return 1; }
    if (!waitCompressed(get, &before)) { std::printf("FAIL %s: the 8 MiB were not compressed\n", mode); return 1; }
    const size_t bad = wrongBytes(data);
    Stats after{};
    get(&after);
    std::printf("  %llu pages compressed; %llu accesses decompressed a page on the way back\n", before.compressed_pages,
                after.decompress_faults - before.decompress_faults);
    if (bad) { std::printf("  %zu of %zu bytes read back wrong\n", bad, kBytes); ++failures; }
    if (after.decompress_faults == before.decompress_faults) { std::puts("  no access decompressed a page"); ++failures; }
    failures += filesTouched();
    const int mem_after = memDescriptors();
    if (mem_after < mem_before) {
        std::printf("  smash had %d descriptors of /proc/self/mem at the start of main, %d now\n", mem_before, mem_after);
        ++failures;
    }
    std::free(data);
    if (failures) { std::printf("FAIL %s: %d failures\n", mode, failures); return 1; }
    std::printf("PASS %s\n", mode);
    return 0;
}
