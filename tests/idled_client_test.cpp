// idled_client_test.cpp - the smash-idled client (from upstream #100;
// src/compress/compressor_thread.h idledConnect/idledArm/idledQuery): an
// unprivileged process takes its read signal from a daemon that serves the
// idle-page bitmap over a socket (include/smash/idled_protocol.h).
//
// The real daemon needs root. This test is its own daemon: the parent, not
// preloaded, speaks the protocol on a socket and runs the same binary as a
// preloaded child with SMASH_IDLED_SOCK (the read check is on by default). The child
// allocates two blocks of 8 MiB and 100 pages (not a multiple of the
// client's arm queue, so the last arms of a tick need the flush) and names
// one "hot" to the parent.
//
//   serve: the child touches neither block again; the parent answers every
//          query for a hot page "accessed" and every other "idle", so
//          whatever the child does with the hot block it does on the
//          daemon's word alone. After 12 s the other block is compressed and
//          no page of the hot block ever was. The parent saw one REGISTER
//          for the arena, arms for the pages of both blocks, and no query
//          for a page that was not armed first.
//   drop:  the parent closes the connection at the first query, and the
//          child reads the hot block every 300 ms. The client must carry on
//          as a process without a daemon does: the arms the daemon held are
//          void (nothing can answer for them), the pages are armed PROT_NONE
//          instead, the other block is compressed and the hot one never is.
//
//   idled_client_test <libsmash> serve|drop
// Exit 77 as root, where smash uses the bitmap itself and never connects.
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "smash/idled_protocol.h"

namespace {

using namespace smash::idled;
constexpr size_t kBytes = (size_t{8} << 20) + 100 * 4096;

bool readAll(int fd, void* p, size_t n) {
    auto* c = static_cast<char*>(p);
    while (n) {
        ssize_t r = read(fd, c, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        c += r;
        n -= static_cast<size_t>(r);
    }
    return true;
}
bool writeAll(int fd, const void* p, size_t n) {
    auto* c = static_cast<const char*>(p);
    while (n) {
        ssize_t r = send(fd, c, n, MSG_NOSIGNAL);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        c += r;
        n -= static_cast<size_t>(r);
    }
    return true;
}

int child(bool drop, int report_fd) {
    using info_fn = int (*)(const void*, int*, int*, int*);
    auto page_info = reinterpret_cast<info_fn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!page_info) { std::fprintf(stderr, "FAIL: smash_page_info missing (libsmash not loaded)\n"); return 1; }
    const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const size_t pages = kBytes / ps;
    auto* hot = static_cast<unsigned char*>(std::malloc(kBytes));
    auto* cold = static_cast<unsigned char*>(std::malloc(kBytes));
    if (!hot || !cold) return 1;
    auto val = [](size_t off) { return static_cast<unsigned char>((off >> 12) * 5 + (off >> 6)); };
    for (size_t off = 0; off < kBytes; off += 64) { hot[off] = val(off + 7); cold[off] = val(off); }
    int st = 0, c = 0, r = 0;
    if (page_info(hot, &st, &c, &r) != 0 || page_info(cold, &st, &c, &r) != 0) {
        std::fprintf(stderr, "FAIL: the blocks are not in the arena\n");
        return 1;
    }
    uint64_t range[2] = {reinterpret_cast<uintptr_t>(hot), kBytes};
    if (write(report_fd, range, sizeof(range)) != static_cast<ssize_t>(sizeof(range))) return 1;
    close(report_fd);

    size_t hot_seen = 0;
    for (int ms = 0; ms < 12000; ms += 300) {
        usleep(300000);
        size_t now = 0;
        for (size_t off = 0; off < kBytes; off += ps)
            if (page_info(hot + off, &st, &c, &r) == 0 && (st == 2 || st == 5)) ++now;
        if (now > hot_seen) hot_seen = now;
        if (drop) {
            volatile unsigned char sink = 0;
            for (size_t off = 0; off < kBytes; off += ps) sink = sink + hot[off];
        }
    }
    size_t cold_compressed = 0, hot_compressed = 0;
    for (size_t off = 0; off < kBytes; off += ps) {
        if (page_info(cold + off, &st, &c, &r) == 0 && st == 2) ++cold_compressed;
        if (page_info(hot + off, &st, &c, &r) == 0 && st == 2) ++hot_compressed;
    }
    std::printf("idled_client %s (child): other block %zu of %zu pages compressed; hot block %zu compressed, "
                "at most %zu compressed or in shadow at once\n",
                drop ? "drop" : "serve", cold_compressed, pages, hot_compressed, hot_seen);
    int failures = 0;
    if (cold_compressed < pages * 95 / 100) {
        std::fprintf(stderr, "FAIL: the block the daemon called idle was not compressed in 12 s\n");
        ++failures;
    }
    if (!drop && hot_seen != 0) {
        std::fprintf(stderr, "FAIL: pages the daemon called accessed were compressed\n");
        ++failures;
    }
    if (drop && hot_seen != 0) {
        std::fprintf(stderr, "FAIL: with the daemon gone, pages read every 300 ms were compressed\n");
        ++failures;
    }
    size_t bad = 0;
    for (size_t off = 0; off < kBytes; off += 64) bad += (hot[off] != val(off + 7)) + (cold[off] != val(off));
    if (bad) { std::fprintf(stderr, "FAIL: %zu bytes wrong\n", bad); ++failures; }
    std::fflush(stdout);
    return failures ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
#if !defined(__linux__)
    std::printf("SKIP: Linux only\n");
    return 77;
#else
    if (argc >= 4 && std::strcmp(argv[1], "child") == 0)
        return child(std::strcmp(argv[2], "drop") == 0, std::atoi(argv[3]));
    if (argc < 3) { std::fprintf(stderr, "usage: idled_client_test <libsmash> serve|drop\n"); return 1; }
    if (geteuid() == 0) {
        std::printf("SKIP: as root smash reads the idle bitmap itself and never connects to a daemon\n");
        return 77;
    }
    const bool drop = std::strcmp(argv[2], "drop") == 0;

    char dir[] = "/tmp/smash-idled-test-XXXXXX";
    if (!mkdtemp(dir)) { std::perror("mkdtemp"); return 1; }
    const std::string path = std::string(dir) + "/sock";
    int ls = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    std::strncpy(sa.sun_path, path.c_str(), sizeof(sa.sun_path) - 1);
    if (ls < 0 || bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0 || listen(ls, 4) != 0) {
        std::perror("socket/bind/listen");
        return 1;
    }
    int rp[2];
    if (pipe(rp) != 0) return 1;

    const pid_t pid = fork();
    if (pid == 0) {
        close(ls);
        close(rp[0]);
        setenv("LD_PRELOAD", argv[1], 1);
        setenv("SMASH_IDLED_SOCK", path.c_str(), 1);
        unsetenv("SMASH_READ_CHECK");
        setenv("SMASH_LARGE_ONLY", "1", 1);
        setenv("SMASH_COLD_TIMEOUT_SEC", "2", 1);
        setenv("SMASH_DEFER_PHASES_MS", "0", 1);
        unsetenv("SMASH_IDLE_READ_TRACK");
        char fdbuf[16];
        std::snprintf(fdbuf, sizeof(fdbuf), "%d", rp[1]);
        char child_arg[] = "child";
        char* args[] = {argv[0], child_arg, argv[2], fdbuf, nullptr};
        execv("/proc/self/exe", args);
        _exit(127);
    }
    close(rp[1]);

    // The daemon. One client; give it 20 s to connect.
    timeval tv{20, 0};
    setsockopt(ls, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int cs = accept(ls, nullptr, nullptr);
    uint64_t base = 0, npages = 0, hot_base = 0, hot_len = 0;
    uint64_t registers = 0, arms = 0, queries = 0, unarmed_queries = 0, bad_index = 0, hot_answers = 0;
    std::vector<uint8_t> armed;
    std::vector<uint32_t> idx;
    std::vector<uint8_t> out;
    bool have_hot = false, dropped = false;
    while (cs >= 0) {
        Req q{};
        if (!readAll(cs, &q, sizeof(q))) break;
        if (q.magic != kMagic || q.n > kMaxBatch) { ++bad_index; break; }
        if (q.op == kOpRegister) {
            uint64_t a[2];
            if (!readAll(cs, a, sizeof(a))) break;
            base = a[0];
            npages = a[1];
            ++registers;
            armed.assign(npages, 0);
            Resp r{0, 0};
            if (!writeAll(cs, &r, sizeof(r))) break;
            continue;
        }
        idx.resize(q.n);
        if (q.n && !readAll(cs, idx.data(), q.n * sizeof(uint32_t))) break;
        if (!have_hot) {
            // The child names its hot block before any page can reach the floor.
            uint64_t range[2];
            if (readAll(rp[0], range, sizeof(range))) { hot_base = range[0]; hot_len = range[1]; have_hot = true; }
        }
        auto isHot = [&](uint32_t i) {
            const uint64_t addr = base + uint64_t{i} * 4096;
            return have_hot && addr >= hot_base && addr < hot_base + hot_len;
        };
        if (q.op == kOpArm) {
            for (uint32_t i : idx) {
                if (i >= npages) { ++bad_index; continue; }
                armed[i] = 1;
                ++arms;
            }
            Resp r{0, q.n};
            if (!writeAll(cs, &r, sizeof(r))) break;
        } else if (q.op == kOpQuery) {
            if (drop) { dropped = true; break; }
            out.resize(q.n);
            for (uint32_t k = 0; k < q.n; ++k) {
                const uint32_t i = idx[k];
                if (i >= npages) { ++bad_index; out[k] = 1; continue; }
                ++queries;
                if (!armed[i]) ++unarmed_queries;
                out[k] = isHot(i) ? 1 : 0;
                hot_answers += out[k];
                if (out[k]) armed[i] = 0;   // the bit stays clear until the page is armed again
            }
            Resp r{0, q.n};
            if (!writeAll(cs, &r, sizeof(r)) || (q.n && !writeAll(cs, out.data(), q.n))) break;
        } else {
            ++bad_index;
            break;
        }
    }
    if (cs >= 0) close(cs);
    close(ls);
    int status = 0;
    waitpid(pid, &status, 0);
    unlink(path.c_str());
    rmdir(dir);

    std::printf("idled_client %s (daemon): %llu REGISTER (base %#llx, %llu pages), %llu pages armed, %llu queried "
                "(%llu answered accessed, %llu never armed), %llu malformed%s\n",
                drop ? "drop" : "serve", static_cast<unsigned long long>(registers),
                static_cast<unsigned long long>(base), static_cast<unsigned long long>(npages),
                static_cast<unsigned long long>(arms), static_cast<unsigned long long>(queries),
                static_cast<unsigned long long>(hot_answers), static_cast<unsigned long long>(unarmed_queries),
                static_cast<unsigned long long>(bad_index), dropped ? "; connection dropped at the first query" : "");
    int failures = 0;
    if (cs < 0) { std::fprintf(stderr, "FAIL: the client never connected\n"); ++failures; }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        std::fprintf(stderr, "FAIL: the child failed (status %#x)\n", status);
        ++failures;
    }
    if (registers != 1 || npages == 0) { std::fprintf(stderr, "FAIL: expected one REGISTER for the arena\n"); ++failures; }
    if (bad_index) { std::fprintf(stderr, "FAIL: malformed requests or indices outside the range\n"); ++failures; }
    const uint64_t block_pages = kBytes / 4096;
    if (arms == 0) { std::fprintf(stderr, "FAIL: no page was armed\n"); ++failures; }
    if (!drop) {
        if (arms < 2 * block_pages) { std::fprintf(stderr, "FAIL: fewer arms than the two blocks have pages\n"); ++failures; }
        if (queries < 2 * block_pages) { std::fprintf(stderr, "FAIL: fewer queries than the two blocks have pages\n"); ++failures; }
        if (unarmed_queries) { std::fprintf(stderr, "FAIL: the client asked about pages it had not armed\n"); ++failures; }
        if (hot_answers < block_pages) { std::fprintf(stderr, "FAIL: the hot block was not asked about\n"); ++failures; }
    } else if (!dropped) {
        std::fprintf(stderr, "FAIL: no query arrived to drop the connection at\n");
        ++failures;
    }
    if (failures) { std::fprintf(stderr, "idled_client: %d failure(s)\n", failures); return 1; }
    std::printf("idled_client: all tests passed\n");
    return 0;
#endif
}
