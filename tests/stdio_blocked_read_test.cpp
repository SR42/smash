// stdio calls that block in glibc's internal read() / write() while their
// buffer goes cold.
//
// glibc moves stream data with an internal read() / write() that smash's
// read() / write() wrappers never see. A call that blocks (a pipe or socket
// with no data yet, an LSP server waiting for its next request on stdin; or
// a full pipe on the writing side) can sit in the kernel past the cold
// timeout; if the compressor reclaims the buffer page under it, the kernel's
// copy fails when the data (or the pipe space) arrives: EFAULT, the stream's
// error flag is set and the call returns NULL / short / EOF (clangd under
// smash: "Transport error: Bad address", then exit). smash keeps glibc's
// FILE buffers in system memory, pins application setvbuf buffers while
// their stream lives, and pins the caller's memory that glibc hands to the
// kernel directly (see "Buffered I/O" in src/linux_syscall_wrappers.cpp).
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
//                straight into the caller's buffer (passes without the
//                caller-buffer pin too; see fputs_direct)
//   getline      getline on a pipe, 1 MiB setvbuf buffer
//   fgetc        fgetc on a pipe, 1 MiB setvbuf buffer
//   fscanf       fscanf on a pipe, default FILE buffer
//   fgetc_libc, getline_libc, getc_unlocked
//                fgetc, getline, and the getc_unlocked macro (glibc's
//                __uflow) on a pipe, default FILE buffer
//
// Writers: a FILE on a pipe the reader leaves full, so the write blocks with
// the kernel still to read the source; the source goes cold, then the
// reader drains the pipe and checks every byte arrived.
//   fputs_full   fputs + fflush: the FILE buffer is the source
//   fprintf_full fprintf + fflush: the FILE buffer is the source
//   fputc_full, fwrite_full  fputc / a short fwrite + fflush: the same
//   fclose_full  fputs, then fclose flushes into the full pipe
//   fputs_direct a 12 KiB malloc'd string into an empty 4 KiB pipe: glibc
//                writes all but the first 4 KiB straight from the caller's
//                memory, and that write blocks. It passes without smash's
//                caller-buffer pin as well (unexplained: a raw write() from a
//                reclaimed page does fail with EFAULT), so it is coverage,
//                not a negative control.
//   setvbuf_release  a setvbuf buffer is pinned only while its stream uses
//                it: after fclose it must be reclaimable again
//
// The default-buffer cases (fgets, fgets_first, fscanf, *_libc,
// getc_unlocked, fputs_full, fprintf_full, fputc_full, fwrite_full,
// fclose_full) are also run with smash's stdio probe failing
// (SMASH_STDIO_PROBE_FAIL=1, or SMASH_STDIO_SYSTEM_ALLOC=0): the stream
// buffers are then smash memory, and the fallback's per-call pins must keep
// them resident (SMASH_STDIO_FALLBACK=0 is the negative control).
//
// macOS (issue #186): libsystem_c's stdio moves the data with
// read$NOCANCEL / write$NOCANCEL (__sread / __swrite), which smash's
// syscall guard interposes and pins for the whole call. All cases but
// fputs_direct (a macOS pipe cannot be shrunk to 4 KiB, so the write does not
// block) run there; setvbuf and caller buffers are covered by the same pins.
//
// Usage: stdio_blocked_read_test [case,...] (default: all). Run under
// LD_PRELOAD / DYLD_INSERT_LIBRARIES with SMASH_COLD_TIMEOUT_SEC=1
// SMASH_DEFER_PHASES_MS=0.
#include <atomic>
#include <cerrno>
#include <dlfcn.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <string>
#include <fcntl.h>
#include <sys/mman.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif
#include <sys/wait.h>
#include <unistd.h>

namespace {

const size_t kPage = static_cast<size_t>(sysconf(_SC_PAGESIZE));
constexpr size_t kBig = 1024 * 1024;  // large allocations below 1 MiB stayed resident in this test
const char kMsg[] = "second line\n";
constexpr size_t kDirect = 12288;  // fputs_direct: string length

// Linux: is the page resident (mincore)? macOS, where a reclaimed page stays
// mapped: is it still writable (smash protects it before reclaiming)?
bool resident(const void* p) {
    auto a = reinterpret_cast<uintptr_t>(p) & ~(kPage - 1);
#if defined(__APPLE__)
    mach_vm_address_t addr = a;
    mach_vm_size_t sz = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj;
    if (mach_vm_region(mach_task_self(), &addr, &sz, VM_REGION_BASIC_INFO_64,
                       reinterpret_cast<vm_region_info_t>(&info), &cnt, &obj) != KERN_SUCCESS || addr > a)
        return true;
    return (info.protection & VM_PROT_WRITE) != 0;
#else
    unsigned char v = 0;
    if (mincore(reinterpret_cast<void*>(a), kPage, &v) != 0) return true;
    return (v & 1) != 0;
#endif
}

// The stream's buffer (libc-specific field).
const void* bufBase(FILE* f) {
#if defined(__APPLE__)
    return f->_bf._base;
#else
    return f->_IO_buf_base;
#endif
}

enum class Op { Fgets, Fread, Getline, Fgetc, Fscanf, GetcUnlocked };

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

    if (c == "fgets_big" || c == "getline" || c == "fgetc") {
        bigbuf = static_cast<char*>(std::malloc(kBig));
        for (size_t i = 0; i < kBig; ++i) bigbuf[i] = static_cast<char>('a' + i % 23);  // resident, not zero
        if (setvbuf(f, bigbuf, _IOFBF, kBig) != 0) { fprintf(stderr, "FAIL: setvbuf\n"); return 1; }
    }
    if (c == "fread_direct") {
        r.dst = static_cast<char*>(std::malloc(kBig));
        for (size_t i = 0; i < kBig; ++i) r.dst[i] = static_cast<char>('a' + i % 23);  // resident, not zero
        r.op = Op::Fread;
    } else if (c == "getline" || c == "getline_libc") {
        r.op = Op::Getline;
    } else if (c == "fgetc" || c == "fgetc_libc") {
        r.op = Op::Fgetc;
    } else if (c == "getc_unlocked") {
        r.op = Op::GetcUnlocked;
    } else if (c == "fscanf") {
        r.op = Op::Fscanf;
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
    const void* target = r.dst ? static_cast<const void*>(r.dst) : bufBase(f);
    if (!coolDown(neighbor, target, name)) return 1;
    if (r.op == Op::Fread) {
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
    if (c == "fputs_direct") {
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
    const size_t want = filled + (bigp ? std::strlen(bigp) : sizeof kMsg - 1);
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
    const std::string expect_end = bigp ? std::string(bigp + kDirect - 32, 32) : std::string(kMsg);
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
    fclose(f);
    close(p[1]);
    // The stream is gone: the buffer is ordinary memory again and goes cold.
    for (size_t i = 0; i < kBig; ++i) buf[i] = static_cast<char>('b' + i % 19);
    std::memset(neighbor, 0x5b, 2u << 20);
    int t = 0;
    for (; t < 600 && resident(neighbor); ++t) usleep(100 * 1000);
    for (int u = 0; u < 50 && resident(buf); ++u) usleep(100 * 1000);
    const bool reclaimed = !resident(buf);
    if (!reclaimed && !resident(neighbor)) {
        fprintf(stderr, "FAIL: [%s] the buffer stayed resident after fclose (pin not released)\n", name);
        return 1;
    }
    if (resident(neighbor)) {
        fprintf(stderr, "FAIL: [%s] the compressor never reclaimed the test memory; nothing exercised\n", name);
        return 1;
    }
    for (size_t i = 0; i < kBig; ++i)
        if (buf[i] != static_cast<char>('b' + i % 19)) { fprintf(stderr, "FAIL: [%s] data\n", name); return 1; }
    fprintf(stderr, "stdio_blocked_read_test: [%s] ok (buffer reclaimed after fclose)\n", name);
    std::free(buf);
    std::free(neighbor);
    return 0;
}

}  // namespace

// probe_sites: in each of kProbeRuns fresh processes, smash's probe found all
// three stream allocation sites (fopen's FILE, its buffer, fdopen's FILE) and
// left the fallback off. Before the arena-memo fix the probe missed the FILE
// site in 28 of 60 starts of this test on the x86-64 test host (an allocation served from
// a memo entry made before the probe, not recorded).
constexpr int kProbeRuns = 20;
int probeOnce() {
    using SitesFn = int (*)();
    auto sites = reinterpret_cast<SitesFn>(dlsym(RTLD_DEFAULT, "smash_stdio_alloc_sites"));
    auto fallback = reinterpret_cast<SitesFn>(dlsym(RTLD_DEFAULT, "smash_stdio_fallback"));
    if (!sites) { fprintf(stderr, "FAIL: [probe_sites] not running under smash\n"); return 1; }
    const int n = sites();
    const int fb = fallback ? fallback() : 0;
    if (n < 3 || fb) {
        fprintf(stderr, "FAIL: [probe_sites] probe found %d site(s) (want 3), fallback %s\n", n, fb ? "on" : "off");
        return 1;
    }
    return 0;
}
int probeSites(const char* self) {
    int fails = 0;
    for (int i = 0; i < kProbeRuns; ++i) {
        pid_t pid = fork();
        if (pid == 0) {
            execl(self, self, "probe_once", static_cast<char*>(nullptr));
            _exit(127);
        }
        int st = 0;
        if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) ++fails;
    }
    if (fails) {
        fprintf(stderr, "FAIL: [probe_sites] %d of %d starts\n", fails, kProbeRuns);
        return 1;
    }
    fprintf(stderr, "stdio_blocked_read_test: [probe_sites] ok (%d starts)\n", kProbeRuns);
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "probe_once") return probeOnce();
    if (argc > 1 && std::string(argv[1]) == "probe_sites") return probeSites("/proc/self/exe");
    // smash's startup probe must have found glibc's stream allocation sites
    // (unless the test turns that off): say so, rather than report the EFAULT
    // that follows.
    using SitesFn = int (*)();
    const char* off = getenv("SMASH_STDIO_SYSTEM_ALLOC");
    // When the probe failed smash pins stream buffers per call instead
    // (smash_stdio_fallback() == 1).
    auto fallback = reinterpret_cast<SitesFn>(dlsym(RTLD_DEFAULT, "smash_stdio_fallback"));
    const int fb = fallback ? fallback() : 0;
    fprintf(stderr, "stdio_blocked_read_test: smash stdio fallback %s\n", fb ? "on" : "off");
    if (auto sites = reinterpret_cast<SitesFn>(dlsym(RTLD_DEFAULT, "smash_stdio_alloc_sites"));
        sites && !(off && off[0] == '0')) {
        const int n = sites();
        fprintf(stderr, "stdio_blocked_read_test: smash found %d stdio allocation site(s)\n", n);
#if defined(__linux__)
        if (n < 2 && !fb && !getenv("SMASH_STDIO_PROBE_FAIL")) {
            fprintf(stderr, "FAIL: smash's stdio probe found %d allocation site(s) (want the FILE and "
                            "its buffer): stream buffers stay in smash's heap\n", n);
            return 1;
        }
#endif
    }
    const char* all = "fgets,fgets_first,fgets_big,fread_direct,getline,fgetc,fscanf,fgetc_libc,"
                      "getline_libc,getc_unlocked,fputs_full,fprintf_full,fputc_full,fwrite_full,"
                      "fclose_full,fputs_direct,setvbuf_release";
    std::string list = argc > 1 ? argv[1] : all;
    int fails = 0;
    size_t pos = 0;
    while (pos <= list.size()) {
        size_t e = list.find(',', pos);
        if (e == std::string::npos) e = list.size();
        std::string one = list.substr(pos, e - pos);
        if (one.empty()) {
        } else if (one == "fputs_full" || one == "fprintf_full" || one == "fputc_full" || one == "fwrite_full" ||
                   one == "fclose_full" || one == "fputs_direct") {
            fails += runWriteCase(one.c_str());
        } else if (one == "setvbuf_release") {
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
