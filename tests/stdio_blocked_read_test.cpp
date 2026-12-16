// stdio calls that block in glibc's internal read() / write() while the
// memory the kernel will copy to or from goes cold.
//
// From upstream #183/#185/#187 (the harness and most cases); what the cases
// expect of the library, and the cases marked "this branch's", are this
// branch's.
//
// glibc moves stream data with an internal read() / write() that smash's
// read() / write() wrappers never see. A call that blocks (a pipe with no
// data yet, a server waiting for its next request on stdin; or a full pipe
// on the writing side) can sit in the kernel past the cold timeout; if the
// page the kernel is to copy to or from is made inaccessible under it, the
// copy fails when the data (or the room) arrives: EFAULT, the stream's
// error flag is set and the call returns NULL / short / EOF. On this branch
// a buffer glibc allocates is the system allocator's (StdioBufferCaller), a
// buffer the program gives with setvbuf is held while its stream has it
// (StreamHolds), and the caller's memory that glibc hands to the kernel as
// it is, is held for the call (CallPins); src/linux_syscall_wrappers.cpp.
//
// Each case parks a thread in the blocking call, waits until a neighbor
// allocation that went cold with the buffer is no longer resident (proof
// the compressor ran over this memory) and 2.5 s more, then writes the
// data (or drains the pipe) and checks the call's result.
//
// Readers, on a pipe:
//   fgets        default buffer, filled once by an earlier fgets
//   fgets_first  the stream's first fgets: glibc allocates the buffer
//                inside the call
//   fgets_big    a 1 MiB malloc'd setvbuf buffer (smash memory in
//                large-only mode too)
//   fread_direct fread of 1 MiB into a 1 MiB malloc'd buffer: glibc reads
//                straight into the caller's memory
//   getline, fgetc      on a 1 MiB setvbuf buffer
//   fscanf, fgetc_libc, getline_libc, getc_unlocked    default buffer
//   getline_setbuffer, getline_setbuf  (this branch's) the buffer given
//                with setbuffer (1 MiB) and setbuf (BUFSIZ: smash memory in
//                full mode only)
//   getline_unbuf  (this branch's) setvbuf(f, NULL, _IONBF, 0): the buffer
//                is one byte inside the FILE, which in full mode is a small
//                object of smash's
//   getline_shared (this branch's) two streams' setvbuf buffers are the two
//                parts of one block and share a page; the first stream is
//                closed, the second blocks: the close must not let the
//                shared page go
//   getline_fork (this branch's) the stream and its setvbuf buffer are set
//                up, then the process forks and the child blocks: the hold
//                has to be the child's too
//   fread_unlocked_direct  (this branch's) fread_direct through
//                fread_unlocked
// Writers, into a 4 KiB pipe nobody reads until the source has gone cold:
//   fputs_full, fprintf_full, fputc_full, fwrite_full, fclose_full
//                the pipe is full and the stream's buffer is the source
//   fputs_direct a 12 KiB malloc'd string into an empty pipe: glibc writes
//                all but the first 4 KiB straight from the caller's memory
//   fwrite_direct  (this branch's) the same through fwrite
//   fputs_unlocked_direct, fwrite_unlocked_direct  (this branch's)
//   setvbuf_release  a setvbuf buffer is held only while its stream has it:
//                after fclose it must go cold like any memory
//   release_freopen, release_setvbuf  (this branch's) the same after
//                freopen, and after the stream is given another buffer
//   release_shared (this branch's) getline_shared's two streams, the second
//                closed: its part goes cold, the page both had stays
//
// Built a second time with -DSMASH_TEST_EARLY_STDIO and linked to
// helpers/early_stdio_lib.cpp (this branch's): a library the program links
// reads a file through stdio in its constructor, before any constructor of
// a preloaded library. With the buffer's call site found in libsmash's
// constructor alone, that site had an arena by then, memoized, and the
// default-buffer cases failed like the setvbuf ones.
//
// Usage: stdio_blocked_read_test [case,...] (default: all). Linux. Run
// under LD_PRELOAD with SMASH_COLD_TIMEOUT_SEC=1 SMASH_DEFER_PHASES_MS=0.
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <string>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

const size_t kPage = static_cast<size_t>(sysconf(_SC_PAGESIZE));
constexpr size_t kBig = 1024 * 1024;  // large allocations below 1 MiB stayed resident in this test
const char kMsg[] = "second line\n";
constexpr size_t kDirect = 12288;  // fputs_direct: string length

// Is the page resident (mincore)?
bool resident(const void* p) {
    auto a = reinterpret_cast<uintptr_t>(p) & ~(kPage - 1);
    unsigned char v = 0;
    if (mincore(reinterpret_cast<void*>(a), kPage, &v) != 0) return true;
    return (v & 1) != 0;
}

// The stream's buffer (libc-specific field).
const void* bufBase(FILE* f) { return f->_IO_buf_base; }

enum class Op { Fgets, Fread, FreadUnlocked, Getline, Fgetc, Fscanf, GetcUnlocked };

struct Reader {
    FILE* f = nullptr;
    Op op = Op::Fgets;
    char* dst = nullptr;   // fread destination (kBig bytes)
    std::atomic<int> started{0};
    std::atomic<int> finished{0};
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
    case Op::FreadUnlocked: {
        flockfile(r->f);
        size_t n = fread_unlocked(r->dst, 1, kBig, r->f);
        funlockfile(r->f);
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
    case Op::Fscanf: {
        char word[32] = {};
        int n = fscanf(r->f, "%31s", word);
        r->ok = n == 1;
        if (n == 1) r->got = word;
        break;
    }
    case Op::Fgetc: {
        int c = fgetc(r->f);
        r->ok = c != EOF;
        if (c != EOF) r->got = std::string(1, static_cast<char>(c));
        break;
    }
    case Op::GetcUnlocked: {
        flockfile(r->f);
        int c = getc_unlocked(r->f);  // a macro: the refill is glibc's __uflow
        funlockfile(r->f);
        r->ok = c != EOF;
        if (c != EOF) r->got = std::string(1, static_cast<char>(c));
        break;
    }
    }
    r->err = errno;
    r->finished.store(1);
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

    if (c == "fgets_big" || c == "getline" || c == "fgetc" || c == "getline_fork") {
        bigbuf = static_cast<char*>(std::malloc(kBig));
        for (size_t i = 0; i < kBig; ++i) bigbuf[i] = static_cast<char>('a' + i % 23);  // resident, not zero
        if (setvbuf(f, bigbuf, _IOFBF, kBig) != 0) { fprintf(stderr, "FAIL: setvbuf\n"); return 1; }
    }
    if (c == "getline_setbuffer") {
        bigbuf = static_cast<char*>(std::malloc(kBig));
        for (size_t i = 0; i < kBig; ++i) bigbuf[i] = static_cast<char>('a' + i % 23);
        setbuffer(f, bigbuf, kBig);
    }
    if (c == "getline_setbuf") {   // BUFSIZ bytes: smash memory in full mode only
        bigbuf = static_cast<char*>(std::malloc(BUFSIZ));
        for (size_t i = 0; i < BUFSIZ; ++i) bigbuf[i] = static_cast<char>('a' + i % 23);
        setbuf(f, bigbuf);
    }
    if (c == "getline_unbuf" && setvbuf(f, nullptr, _IONBF, 0) != 0) {
        fprintf(stderr, "FAIL: setvbuf\n");
        return 1;
    }
    if (c == "getline_shared") {
        // One block, two streams: the first stream's buffer ends, and the
        // second's begins, 100 bytes into a page.
        const size_t cut = kBig + 100;
        bigbuf = static_cast<char*>(std::malloc(2 * kBig));
        for (size_t i = 0; i < 2 * kBig; ++i) bigbuf[i] = static_cast<char>('a' + i % 23);
        int q[2];
        if (pipe(q) != 0) { perror("pipe"); return 1; }
        FILE* other = fdopen(q[0], "r");
        if (!other || setvbuf(other, bigbuf, _IOFBF, cut) != 0 ||
            setvbuf(f, bigbuf + cut, _IOFBF, 2 * kBig - cut) != 0) {
            fprintf(stderr, "FAIL: setvbuf\n");
            return 1;
        }
        fclose(other);
        close(q[1]);
    }
    if (c == "fread_direct" || c == "fread_unlocked_direct") {
        r.dst = static_cast<char*>(std::malloc(kBig));
        for (size_t i = 0; i < kBig; ++i) r.dst[i] = static_cast<char>('a' + i % 23);  // resident, not zero
        r.op = c == "fread_direct" ? Op::Fread : Op::FreadUnlocked;
    } else if (c.compare(0, 7, "getline") == 0) {
        r.op = Op::Getline;
    } else if (c == "fgetc" || c == "fgetc_libc") {
        r.op = Op::Fgetc;
    } else if (c == "getc_unlocked") {
        r.op = Op::GetcUnlocked;
    } else if (c == "fscanf") {
        r.op = Op::Fscanf;
    }
    if (c != "fgets_first" && r.op != Op::Fread && r.op != Op::FreadUnlocked) {
        // Fill the buffer once, so the blocking call reuses a buffer that
        // last saw a write before it went cold.
        if (write(p[1], "first line\n", 11) != 11) { perror("write"); return 1; }
        char tmp[64];
        if (!fgets(tmp, sizeof tmp, f)) { fprintf(stderr, "FAIL: [%s] first fgets\n", name); return 1; }
    }
    if (c == "getline_fork") {
        // The child has the stream, its buffer and both ends of the pipe; it
        // runs the rest of the case (its compressor starts with its first
        // thread) and its exit status is the case's result.
        fflush(nullptr);
        const pid_t pid = fork();
        if (pid < 0) { perror("fork"); return 1; }
        if (pid > 0) {
            int st = 0;
            if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
                fprintf(stderr, "FAIL: [%s] the fork child: status 0x%x\n", name, st);
                return 1;
            }
            fclose(f);
            close(p[1]);
            std::free(neighbor);
            std::free(bigbuf);
            return 0;
        }
        std::memset(neighbor, 0x5b, 2u << 20);   // the child's own frames
    }
    const bool in_child = c == "getline_fork";
    pthread_t th;
    pthread_create(&th, nullptr, readerMain, &r);
    while (!r.started.load()) usleep(1000);
    usleep(200 * 1000);  // let it block in read()
    const void* target = r.dst ? static_cast<const void*>(r.dst) : bufBase(f);
    if (!coolDown(neighbor, target, name)) { if (in_child) _exit(1); return 1; }
    if (r.op == Op::Fread || r.op == Op::FreadUnlocked) {
        std::string payload(kBig, 'z');
        std::memcpy(&payload[0], kMsg, sizeof kMsg - 1);
        // Non-blocking: a reader that failed stops reading, and a blocking
        // write of the rest would then never return.
        fcntl(p[1], F_SETFL, fcntl(p[1], F_GETFL) | O_NONBLOCK);
        size_t off = 0;
        while (off < payload.size() && !r.finished.load()) {
            ssize_t w = write(p[1], payload.data() + off, payload.size() - off);
            if (w > 0) {
                off += static_cast<size_t>(w);
            } else if (w < 0 && errno == EAGAIN) {
                usleep(1000);
            } else {
                perror("write");
                return 1;
            }
        }
    } else if (write(p[1], kMsg, sizeof kMsg - 1) != static_cast<ssize_t>(sizeof kMsg - 1)) {
        perror("write");
        return 1;
    }
    pthread_join(th, nullptr);
    const std::string want = (r.op == Op::Fgetc || r.op == Op::GetcUnlocked) ? std::string(1, kMsg[0])
                             : r.op == Op::Fscanf ? std::string("second")
                             : r.dst ? std::string(kMsg, sizeof kMsg - 1).substr(0, 12)
                                                 : std::string(kMsg);
    if (!r.ok || r.got.compare(0, want.size(), want) != 0) {
        fprintf(stderr, "FAIL: [%s] blocked call returned %s (ferror=%d errno=%d %s), got \"%s\"\n", name,
                r.ok ? "data" : "nothing", ferror(f), r.err, std::strerror(r.err), r.got.c_str());
        if (in_child) _exit(1);
        return 1;
    }
    fprintf(stderr, "stdio_blocked_read_test: [%s] ok\n", name);
    if (in_child) _exit(0);
    fclose(f);
    close(p[1]);
    std::free(neighbor);
    std::free(bigbuf);
    std::free(r.dst);
    return 0;
}

// ── Writers ──
struct Writer {
    FILE* w = nullptr;
    std::string mode;
    const char* big = nullptr;  // fputs_direct source
    std::atomic<int> started{0};
    std::atomic<int> done{0};
    bool ok = false;
    int err = 0;
};

void* writerMain(void* arg) {
    auto* x = static_cast<Writer*>(arg);
    x->started.store(1);
    errno = 0;
    int r = 0;
    if (x->mode == "fputs_full") {
        r = fputs(kMsg, x->w);
        if (r != EOF) r = fflush(x->w);
    } else if (x->mode == "fprintf_full") {
        r = fprintf(x->w, "%s", kMsg);
        if (r >= 0) r = fflush(x->w);
    } else if (x->mode == "fputc_full") {
        for (const char* p = kMsg; *p && r != EOF; ++p) r = fputc(*p, x->w);
        if (r != EOF) r = fflush(x->w);
    } else if (x->mode == "fwrite_full") {
        r = fwrite(kMsg, 1, sizeof kMsg - 1, x->w) == sizeof kMsg - 1 ? 0 : EOF;
        if (r != EOF) r = fflush(x->w);
    } else if (x->mode == "fclose_full") {
        r = fputs(kMsg, x->w);
        FILE* w = x->w;
        if (r != EOF) r = fclose(w);
        x->err = errno;
        x->ok = r != EOF;
        x->done.store(1);
        return nullptr;
    } else if (x->mode == "fwrite_unlocked_direct") {
        flockfile(x->w);
        r = fwrite_unlocked(x->big, 1, kDirect, x->w) == kDirect ? 0 : EOF;
        if (r != EOF) r = fflush_unlocked(x->w);
        funlockfile(x->w);
    } else if (x->mode == "fputs_unlocked_direct") {
        flockfile(x->w);
        r = fputs_unlocked(x->big, x->w);
        if (r != EOF) r = fflush_unlocked(x->w);
        funlockfile(x->w);
    } else if (x->mode == "fwrite_direct") {
        r = fwrite(x->big, 1, kDirect, x->w) == kDirect ? 0 : EOF;
        if (r != EOF) r = fflush(x->w);
    } else {
        r = fputs(x->big, x->w);
        if (r != EOF) r = fflush(x->w);
    }
    x->err = errno;
    x->ok = r != EOF && r >= 0 && !ferror(x->w);
    x->done.store(1);
    return nullptr;
}

int runWriteCase(const char* name) {
    const std::string c = name;
    int p[2];
    if (pipe(p) != 0) { perror("pipe"); return 1; }
#if defined(F_SETPIPE_SZ)
    (void)fcntl(p[1], F_SETPIPE_SZ, 4096);  // a small pipe: easy to fill
#endif
    FILE* w = fdopen(p[1], "w");
    if (!w) { perror("fdopen"); return 1; }
    auto* neighbor = static_cast<unsigned char*>(std::malloc(2u << 20));
    std::memset(neighbor, 0x5a, 2u << 20);
    // Prime: the stream allocates its buffer and writes through it once.
    fputs("x", w);
    fflush(w);
    char sink[65536];
    if (read(p[0], sink, sizeof sink) != 1) { fprintf(stderr, "FAIL: [%s] prime\n", name); return 1; }
    char* bigp = nullptr;
    if (c.size() > 7 && c.compare(c.size() - 7, 7, "_direct") == 0) {
        bigp = static_cast<char*>(std::malloc(kBig));
        for (size_t i = 0; i + 1 < kBig; ++i) bigp[i] = static_cast<char>('a' + i % 23);
        bigp[kDirect] = 0;  // a 12 KiB string inside a 1 MiB allocation
    }
    // Fill the pipe. For fputs_direct leave it empty: glibc copies the first
    // 4 KiB of the string into the stream buffer and flushes it (that fills
    // the 4 KiB pipe), then writes the rest straight from the caller's
    // memory, which blocks with the kernel still to read it.
    size_t filled = 0;
    if (!bigp) {
        const int fl = fcntl(p[1], F_GETFL);
        fcntl(p[1], F_SETFL, fl | O_NONBLOCK);
        for (;;) {
            ssize_t n = write(p[1], sink, sizeof sink);
            if (n <= 0) break;
            filled += static_cast<size_t>(n);
        }
        fcntl(p[1], F_SETFL, fl);
    }
    // What the drain must find, taken now: the string is not read again
    // from this thread until the writer has returned. (Upstream's test
    // measured it after the cool-down, strlen() brought its pages back, and
    // fputs_direct passed with no hold on anything.)
    const size_t want = filled + (bigp ? kDirect : sizeof kMsg - 1);
    const std::string expect_end = bigp ? std::string(bigp + kDirect - 32, 32) : std::string(kMsg);
    Writer x;
    x.w = w;
    x.mode = c;
    x.big = bigp;
    pthread_t th;
    pthread_create(&th, nullptr, writerMain, &x);
    while (!x.started.load()) usleep(1000);
    usleep(200 * 1000);  // let it block in write()
    if (x.done.load()) {
        fprintf(stderr, "FAIL: [%s] the writer did not block (pipe not full)\n", name);
        return 1;
    }
    const void* target = bigp ? static_cast<const void*>(bigp + 8192) : bufBase(w);
    if (!coolDown(neighbor, target, name)) return 1;
    if (bigp)
        fprintf(stderr, "stdio_blocked_read_test: [%s] string pages resident: %d %d %d\n", name,
                resident(bigp), resident(bigp + 4096), resident(bigp + 8192));
    // Drain: the filler, then the writer's bytes.
    std::string tail;
    size_t got = 0;
    fcntl(p[0], F_SETFL, fcntl(p[0], F_GETFL) | O_NONBLOCK);
    for (int spins = 0; spins < 5000 && (got < want || !x.done.load()); ++spins) {
        ssize_t n = read(p[0], sink, sizeof sink);
        if (n > 0) {
            got += static_cast<size_t>(n);
            tail.append(sink, static_cast<size_t>(n));
            if (tail.size() > 16384) tail.erase(0, tail.size() - 16384);
        } else {
            usleep(1000);
        }
    }
    pthread_join(th, nullptr);
    const bool data_ok = got == want && tail.size() >= expect_end.size() &&
                         tail.compare(tail.size() - expect_end.size(), expect_end.size(), expect_end) == 0;
    if (!x.ok || !data_ok) {
        fprintf(stderr, "FAIL: [%s] blocked write %s (errno=%d %s); drained %zu of %zu bytes\n", name,
                x.ok ? "returned ok" : "failed", x.err, std::strerror(x.err), got, want);
        return 1;
    }
    fprintf(stderr, "stdio_blocked_read_test: [%s] ok\n", name);
    if (c != "fclose_full") fclose(w);
    close(p[0]);
    std::free(neighbor);
    std::free(bigp);
    return 0;
}

// A setvbuf buffer is pinned while its stream may use it, and only then.
int runReleaseCase(const char* name) {
    int p[2];
    if (pipe(p) != 0) { perror("pipe"); return 1; }
    FILE* f = fdopen(p[0], "r");
    auto* neighbor = static_cast<unsigned char*>(std::malloc(2u << 20));
    std::memset(neighbor, 0x5a, 2u << 20);
    char* buf = static_cast<char*>(std::malloc(kBig));
    for (size_t i = 0; i < kBig; ++i) buf[i] = static_cast<char>('a' + i % 23);
    if (setvbuf(f, buf, _IOFBF, kBig) != 0) { fprintf(stderr, "FAIL: [%s] setvbuf\n", name); return 1; }
    if (write(p[1], "first line\n", 11) != 11) { perror("write"); return 1; }
    char tmp[64];
    if (!fgets(tmp, sizeof tmp, f)) { fprintf(stderr, "FAIL: [%s] fgets\n", name); return 1; }
    const std::string how = name;
    if (how == "release_freopen") {
        // (freopen closes the descriptor and forgets the buffer.)
        if (!(f = freopen("/dev/null", "r", f))) { fprintf(stderr, "FAIL: [%s] freopen\n", name); return 1; }
    } else if (how == "release_setvbuf") {
        // The stream takes another buffer: the first is let go.
        static char second[BUFSIZ];
        if (setvbuf(f, second, _IOFBF, sizeof second) != 0) { fprintf(stderr, "FAIL: [%s] setvbuf\n", name); return 1; }
    } else {
        fclose(f);
        f = nullptr;
    }
    close(p[1]);
    // The stream has let the buffer go: it is ordinary memory again and goes cold.
    for (size_t i = 0; i < kBig; ++i) buf[i] = static_cast<char>('b' + i % 19);
    std::memset(neighbor, 0x5b, 2u << 20);
    int t = 0;
    for (; t < 600 && resident(neighbor); ++t) usleep(100 * 1000);
    for (int u = 0; u < 50 && resident(buf); ++u) usleep(100 * 1000);
    const bool reclaimed = !resident(buf);
    if (!reclaimed && !resident(neighbor)) {
        fprintf(stderr, "FAIL: [%s] the buffer stayed resident after the stream let it go (still held)\n", name);
        return 1;
    }
    if (resident(neighbor)) {
        fprintf(stderr, "FAIL: [%s] the compressor never reclaimed the test memory; nothing exercised\n", name);
        return 1;
    }
    for (size_t i = 0; i < kBig; ++i)
        if (buf[i] != static_cast<char>('b' + i % 19)) { fprintf(stderr, "FAIL: [%s] data\n", name); return 1; }
    fprintf(stderr, "stdio_blocked_read_test: [%s] ok (buffer reclaimed once the stream let it go)\n", name);
    if (f) fclose(f);
    std::free(buf);
    std::free(neighbor);
    return 0;
}

// Two streams' buffers are the two parts of one block and share a page. The
// second stream is closed: its part goes cold, the shared page stays, since
// the first stream still has it.
int runSharedReleaseCase(const char* name) {
    int p[2], q[2];
    if (pipe(p) != 0 || pipe(q) != 0) { perror("pipe"); return 1; }
    FILE* first = fdopen(p[0], "r");
    FILE* second = fdopen(q[0], "r");
    auto* neighbor = static_cast<unsigned char*>(std::malloc(2u << 20));
    std::memset(neighbor, 0x5a, 2u << 20);
    const size_t cut = kBig + 100;
    char* buf = static_cast<char*>(std::malloc(2 * kBig));
    for (size_t i = 0; i < 2 * kBig; ++i) buf[i] = static_cast<char>('a' + i % 23);
    if (!first || !second || setvbuf(first, buf, _IOFBF, cut) != 0 ||
        setvbuf(second, buf + cut, _IOFBF, 2 * kBig - cut) != 0) {
        fprintf(stderr, "FAIL: [%s] setvbuf\n", name);
        return 1;
    }
    fclose(second);
    close(q[1]);
    const char* shared = buf + cut;           // on the page both had
    const char* seconds = buf + cut + 64 * kPage;   // well inside the second's part
    int t = 0;
    for (; t < 600 && resident(neighbor); ++t) usleep(100 * 1000);
    for (int u = 0; u < 50 && resident(seconds); ++u) usleep(100 * 1000);
    usleep(2500 * 1000);
    const bool s_res = resident(shared), o_res = resident(seconds), f_res = resident(buf);
    fprintf(stderr, "stdio_blocked_read_test: [%s] resident: first's part %d, shared page %d, second's part %d\n",
            name, f_res, s_res, o_res);
    if (resident(neighbor)) {
        fprintf(stderr, "FAIL: [%s] the compressor never reclaimed the test memory; nothing exercised\n", name);
        return 1;
    }
    if (o_res) {
        fprintf(stderr, "FAIL: [%s] the closed stream's part stayed resident (still held)\n", name);
        return 1;
    }
    if (!s_res || !f_res) {
        fprintf(stderr, "FAIL: [%s] the open stream's buffer was let go with the closed one's\n", name);
        return 1;
    }
    fprintf(stderr, "stdio_blocked_read_test: [%s] ok\n", name);
    fclose(first);
    close(p[1]);
    std::free(buf);
    std::free(neighbor);
    return 0;
}

}  // namespace

#if defined(SMASH_TEST_EARLY_STDIO)
extern "C" int g_early_stdio;   // helpers/early_stdio_lib.cpp
#endif

int main(int argc, char** argv) {
#if defined(SMASH_TEST_EARLY_STDIO)
    if (g_early_stdio != 1) {
        fprintf(stderr, "FAIL: the linked library's constructor read nothing through stdio\n");
        return 1;
    }
#endif
    const char* all = "fgets,fgets_first,fgets_big,fread_direct,fread_unlocked_direct,getline,fgetc,fscanf,"
                      "fgetc_libc,getline_libc,getc_unlocked,getline_unbuf,getline_setbuffer,getline_setbuf,"
                      "getline_shared,getline_fork,fputs_full,fprintf_full,fputc_full,fwrite_full,"
                      "fclose_full,fputs_direct,fputs_unlocked_direct,fwrite_direct,fwrite_unlocked_direct,"
                      "setvbuf_release,release_freopen,release_setvbuf,release_shared";
    std::string list = argc > 1 ? argv[1] : all;
    int fails = 0;
    size_t pos = 0;
    while (pos <= list.size()) {
        size_t e = list.find(',', pos);
        if (e == std::string::npos) e = list.size();
        std::string one = list.substr(pos, e - pos);
        if (one.empty()) {
        } else if (one == "fputs_full" || one == "fprintf_full" || one == "fputc_full" || one == "fwrite_full" ||
                   one == "fclose_full" || (one.size() > 7 && one.compare(one.size() - 7, 7, "_direct") == 0 &&
                                            one.compare(0, 5, "fread") != 0)) {
            fails += runWriteCase(one.c_str());
        } else if (one == "release_shared") {
            fails += runSharedReleaseCase(one.c_str());
        } else if (one == "setvbuf_release" || one.compare(0, 8, "release_") == 0) {
            fails += runReleaseCase(one.c_str());
        } else {
            fails += runCase(one.c_str());
        }
        pos = e + 1;
    }
    if (fails) {
        fprintf(stderr, "stdio_blocked_read_test: %d case(s) FAILED\n", fails);
        return 1;
    }
    fprintf(stderr, "stdio_blocked_read_test: all passed\n");
    return 0;
}
