// stdio calls that block in glibc's internal read() while their buffer goes
// cold.
//
// glibc's fgets / fread / getline / fgetc fill a FILE's buffer (and, for a
// large fread, the caller's buffer) with an internal read() that smash's
// read() wrapper never sees. smash interposes the stdio functions; before
// this test's fix they only touched ("warmed") the buffers on entry. A call
// that then blocks (a pipe or socket with no data yet: an LSP server waiting
// for its next request on stdin) can sit in the kernel past the cold
// timeout; the compressor reclaims the buffer page under it, and when the
// data arrives the kernel's copy into the page fails: EFAULT, the stream's
// error flag is set and the call returns NULL / short (clangd under smash:
// "Transport error: Bad address", then exit).
//
// Each case parks a reader in the blocking call, waits until a neighbor
// allocation that went cold with the buffer has been reclaimed (proof the
// compressor ran over this memory) and two more cold timeouts, then writes
// the data and checks the call returned it.
//
//   fgets        fgets on a pipe, default (malloc'd, 4 KiB) FILE buffer:
//                the buffer was filled by an earlier fgets
//   fgets_first  the stream's first fgets blocks: glibc allocates the
//                buffer inside the call
//   fgets_big    the FILE buffer is a 1 MiB malloc'd setvbuf buffer (a
//                large allocation: smash memory in large-only mode too)
//   fread_direct fread of 1 MiB into a 1 MiB malloc'd buffer: glibc reads
//                straight into the caller's buffer
//   getline      getline on a pipe, 1 MiB setvbuf buffer
//   fgetc        fgetc on a pipe, 1 MiB setvbuf buffer
//
// Usage: stdio_blocked_read_test [case,...] (default: all). Linux only. Run
// under LD_PRELOAD with SMASH_COLD_TIMEOUT_SEC=1 SMASH_DEFER_PHASES_MS=0.
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <string>
#include <sys/mman.h>
#include <unistd.h>

namespace {

const size_t kPage = static_cast<size_t>(sysconf(_SC_PAGESIZE));
constexpr size_t kBig = 1024 * 1024;  // large allocations below 1 MiB stayed resident in this test
const char kMsg[] = "second line\n";

bool resident(const void* p) {
    auto a = reinterpret_cast<uintptr_t>(p) & ~(kPage - 1);
    unsigned char v = 0;
    if (mincore(reinterpret_cast<void*>(a), kPage, &v) != 0) return true;
    return (v & 1) != 0;
}

enum class Op { Fgets, Fread, Getline, Fgetc };

struct Reader {
    FILE* f = nullptr;
    Op op = Op::Fgets;
    char* dst = nullptr;   // fread destination (kBig bytes)
    std::atomic<int> started{0};
    bool ok = false;
    int err = 0;
    std::string got;
};

void* readerMain(void* arg) {
    auto* r = static_cast<Reader*>(arg);
    r->started.store(1);
    errno = 0;
    switch (r->op) {
    case Op::Fgets: {
        char line[256];
        char* s = fgets(line, sizeof line, r->f);
        r->ok = s != nullptr;
        if (s) r->got = s;
        break;
    }
    case Op::Fread: {
        size_t n = fread(r->dst, 1, kBig, r->f);
        r->ok = n == kBig;
        if (n) r->got.assign(r->dst, n < 32 ? n : 32);
        break;
    }
    case Op::Getline: {
        char* line = nullptr;
        size_t cap = 0;
        ssize_t n = getline(&line, &cap, r->f);
        r->ok = n > 0;
        if (n > 0) r->got.assign(line, static_cast<size_t>(n));
        free(line);
        break;
    }
    case Op::Fgetc: {
        int c = fgetc(r->f);
        r->ok = c != EOF;
        if (c != EOF) r->got = std::string(1, static_cast<char>(c));
        break;
    }
    }
    r->err = errno;
    return nullptr;
}

// Wait until the neighbor is reclaimed, then two more cold timeouts.
bool coolDown(const void* neighbor, const void* target, const char* what) {
    int t = 0;
    for (; t < 600 && resident(neighbor); ++t) usleep(100 * 1000);
    if (resident(neighbor)) {
        fprintf(stderr, "FAIL: [%s] the compressor never reclaimed the test memory; nothing exercised\n", what);
        return false;
    }
    usleep(2500 * 1000);
    fprintf(stderr, "stdio_blocked_read_test: [%s] neighbor reclaimed after %d ms; buffer page %s\n", what, t * 100,
            target ? (resident(target) ? "resident" : "reclaimed") : "n/a");
    return true;
}

int runCase(const char* name) {
    const std::string c = name;
    int p[2];
    if (pipe(p) != 0) { perror("pipe"); return 1; }
    FILE* f = fdopen(p[0], "r");
    if (!f) { perror("fdopen"); return 1; }
    Reader r;
    r.f = f;
    char* bigbuf = nullptr;
    // Neighbor: a large allocation that goes cold with the buffer.
    auto* neighbor = static_cast<unsigned char*>(std::malloc(2u << 20));
    std::memset(neighbor, 0x5a, 2u << 20);

    if (c == "fgets_big" || c == "getline" || c == "fgetc") {
        bigbuf = static_cast<char*>(std::malloc(kBig));
        for (size_t i = 0; i < kBig; ++i) bigbuf[i] = static_cast<char>('a' + i % 23);  // resident, not zero
        if (setvbuf(f, bigbuf, _IOFBF, kBig) != 0) { fprintf(stderr, "FAIL: setvbuf\n"); return 1; }
    }
    if (c == "fread_direct") {
        r.dst = static_cast<char*>(std::malloc(kBig));
        for (size_t i = 0; i < kBig; ++i) r.dst[i] = static_cast<char>('a' + i % 23);  // resident, not zero
        r.op = Op::Fread;
    } else if (c == "getline") {
        r.op = Op::Getline;
    } else if (c == "fgetc") {
        r.op = Op::Fgetc;
    }
    if (c != "fgets_first" && c != "fread_direct") {
        // Fill the buffer once, so the blocking call reuses a buffer that
        // last saw a write before it went cold.
        if (write(p[1], "first line\n", 11) != 11) { perror("write"); return 1; }
        char tmp[64];
        if (!fgets(tmp, sizeof tmp, f)) { fprintf(stderr, "FAIL: [%s] first fgets\n", name); return 1; }
    }
    pthread_t th;
    pthread_create(&th, nullptr, readerMain, &r);
    while (!r.started.load()) usleep(1000);
    usleep(200 * 1000);  // let it block in read()
    const void* target = r.dst ? static_cast<const void*>(r.dst) : static_cast<const void*>(f->_IO_buf_base);
    if (!coolDown(neighbor, target, name)) return 1;
    if (r.op == Op::Fread) {
        std::string payload(kBig, 'z');
        std::memcpy(&payload[0], kMsg, sizeof kMsg - 1);
        size_t off = 0;
        while (off < payload.size()) {
            ssize_t w = write(p[1], payload.data() + off, payload.size() - off);
            if (w <= 0) { perror("write"); return 1; }
            off += static_cast<size_t>(w);
        }
    } else if (write(p[1], kMsg, sizeof kMsg - 1) != static_cast<ssize_t>(sizeof kMsg - 1)) {
        perror("write");
        return 1;
    }
    pthread_join(th, nullptr);
    const std::string want = r.op == Op::Fgetc ? std::string(1, kMsg[0])
                             : r.op == Op::Fread ? std::string(kMsg, sizeof kMsg - 1).substr(0, 12)
                                                 : std::string(kMsg);
    if (!r.ok || r.got.compare(0, want.size(), want) != 0) {
        fprintf(stderr, "FAIL: [%s] blocked call returned %s (ferror=%d errno=%d %s), got \"%s\"\n", name,
                r.ok ? "data" : "nothing", ferror(f), r.err, std::strerror(r.err), r.got.c_str());
        return 1;
    }
    fprintf(stderr, "stdio_blocked_read_test: [%s] ok\n", name);
    fclose(f);
    close(p[1]);
    std::free(neighbor);
    std::free(bigbuf);
    std::free(r.dst);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const char* all = "fgets,fgets_first,fgets_big,fread_direct,getline,fgetc";
    std::string list = argc > 1 ? argv[1] : all;
    int fails = 0;
    size_t pos = 0;
    while (pos <= list.size()) {
        size_t e = list.find(',', pos);
        if (e == std::string::npos) e = list.size();
        std::string one = list.substr(pos, e - pos);
        if (!one.empty()) fails += runCase(one.c_str());
        pos = e + 1;
    }
    if (fails) {
        fprintf(stderr, "stdio_blocked_read_test: %d case(s) FAILED\n", fails);
        return 1;
    }
    fprintf(stderr, "stdio_blocked_read_test: all passed\n");
    return 0;
}
