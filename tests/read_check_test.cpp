// read_check_test.cpp - the read check (from upstream #100, default on): under a
// tracker that sees only writes (soft-dirty, uffd-wp), a page that reaches
// the cold floor is watched for reads for a tick before it is compressed
// (src/compress/compressor_thread.h armReadBatch, readCheckPassed).
//
// Two 8 MiB blocks, cold timeout 2 s. One is never touched again; the other
// has one byte of every page read every 300 ms and is never written. After
// 14 s the untouched block must be compressed, and no page of the read block
// may ever have been seen compressed or in shadow (sampled before every
// round of reads; a compressed page stays in shadow for two ticks and then
// compressed until it is read). Without the check the read block is
// compressed after 2 s and every page of it faults back. A page's
// recompression count says nothing here: a read of an armed page raises it
// too, which is the check's back-off.
//
//   read_check_test on    expects the above (the default)
//   read_check_test off   the control, SMASH_READ_CHECK=0: the read block
//                         must have been restored, or the test shows nothing
//   read_check_test slow  SMASH_READ_CHECK_TICKS=3 and a read every 2 s: a
//                         page armed for one tick would pass between two
//                         reads; armed for three it never does
//   read_check_test stop  cold timeout 1 s; the reads stop after 5 s, and the
//                         read block must then be compressed within 30 s. A
//                         page read while armed at a floor of one tick was
//                         given the PROT_READ tracker's re-arm wait, which
//                         nothing counts down under soft-dirty: it stayed
//                         ACTIVE at cold count 0 for ever
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <unistd.h>

int main(int argc, char** argv) {
    const bool slow = argc > 1 && std::strcmp(argv[1], "slow") == 0;
    const bool stop = argc > 1 && std::strcmp(argv[1], "stop") == 0;
    const bool on = slow || stop || (argc > 1 && std::strcmp(argv[1], "on") == 0);
    const char* mode = slow ? "slow" : stop ? "stop" : on ? "on" : "off";
    const int period_ms = slow ? 2000 : 300;
    const int total_ms = slow ? 18000 : stop ? 5100 : 14000;
    using info_fn = int (*)(const void*, int*, int*, int*);
    using tracker_fn = const char* (*)();
    auto page_info = reinterpret_cast<info_fn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    auto tracker = reinterpret_cast<tracker_fn>(dlsym(RTLD_DEFAULT, "smash_write_tracker"));
    if (!page_info || !tracker) { std::fprintf(stderr, "FAIL: diagnostic exports missing (libsmash not loaded)\n"); return 1; }
    const char* rc = std::getenv("SMASH_READ_CHECK");
    if (on ? rc != nullptr : !(rc && rc[0] == '0')) {
        std::fprintf(stderr, "FAIL: mode '%s' needs SMASH_READ_CHECK %s\n", mode, on ? "unset (the default)" : "=0");
        return 1;
    }
    const char* rt = std::getenv("SMASH_READ_CHECK_TICKS");
    if (slow != (rt && std::atoi(rt) == 3)) {
        std::fprintf(stderr, "FAIL: SMASH_READ_CHECK_TICKS must be 3 in mode slow and unset otherwise\n");
        return 1;
    }
    const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const size_t bytes = size_t{8} << 20;
    const size_t pages = bytes / ps;
    auto* idle = static_cast<unsigned char*>(std::malloc(bytes));
    auto* read = static_cast<unsigned char*>(std::malloc(bytes));
    if (!idle || !read) return 1;
    auto val = [](size_t off) { return static_cast<unsigned char>((off >> 12) * 5 + (off >> 6)); };
    for (size_t off = 0; off < bytes; off += 64) { idle[off] = val(off); read[off] = val(off + 7); }
    int st0 = 0, c0 = 0, r0 = 0;
    if (page_info(idle, &st0, &c0, &r0) != 0 || page_info(read, &st0, &c0, &r0) != 0) {
        std::fprintf(stderr, "FAIL: the blocks are not in the arena\n");
        return 1;
    }

    unsigned long sum = 0;
    size_t seen_compressed = 0;   // most pages of the read block seen compressed at once
    for (int ms = 0; ms < total_ms; ms += period_ms) {
        usleep(static_cast<useconds_t>(period_ms) * 1000);
        size_t now = 0;
        for (size_t off = 0; off < bytes; off += ps) {
            int st = 0, c = 0, r = 0;
            if (page_info(read + off, &st, &c, &r) == 0 && (st == 2 || st == 5)) ++now;
        }
        if (now > seen_compressed) seen_compressed = now;
        for (size_t off = 0; off < bytes; off += ps) sum += static_cast<volatile unsigned char*>(read)[off + 128];
    }
    int stop_waited = 0;
    size_t stop_compressed = 0;
    if (stop) {
        for (; stop_waited < 30000 && stop_compressed < pages * 95 / 100; stop_waited += 250) {
            usleep(250000);
            stop_compressed = 0;
            for (size_t off = 0; off < bytes; off += ps) {
                int st = 0, c = 0, r = 0;
                if (page_info(read + off, &st, &c, &r) == 0 && st == 2) ++stop_compressed;
            }
        }
        std::printf("read_check stop: %zu of %zu pages of the read block compressed %d ms after the last read\n",
                    stop_compressed, pages, stop_waited);
    }
    size_t idle_compressed = 0, read_backed_off = 0;
    for (size_t off = 0; off < bytes; off += ps) {
        int st = 0, c = 0, r = 0;
        if (page_info(idle + off, &st, &c, &r) == 0 && st == 2) ++idle_compressed;
        if (page_info(read + off, &st, &c, &r) == 0 && r > 0) ++read_backed_off;
    }
    std::printf("read_check %s: tracker %s; untouched block %zu of %zu pages compressed; read block: "
                "at most %zu pages seen compressed or in shadow at once, %zu backed off\n",
                mode, tracker(), idle_compressed, pages, seen_compressed, read_backed_off);
    int failures = 0;
    if (std::strcmp(tracker(), "softdirty") != 0 && std::strcmp(tracker(), "uffd") != 0) {
        std::printf("SKIP: the write tracker is %s; the read check is for soft-dirty and uffd-wp\n", tracker());
        return 77;
    }
    if (idle_compressed < pages * 95 / 100) {
        std::fprintf(stderr, "FAIL: the untouched block was not compressed in %d s\n", total_ms / 1000);
        ++failures;
    }
    if (on && seen_compressed != 0) {
        std::fprintf(stderr, "FAIL: pages read every %d ms were compressed\n", period_ms);
        ++failures;
    }
    if (stop && stop_compressed < pages * 95 / 100) {
        std::fprintf(stderr, "FAIL: the read block was not compressed within 30 s of its last read\n");
        ++failures;
    }
    if (on && !slow && !stop && read_backed_off < pages * 95 / 100) {
        // Each page was armed and read: that must count like a fault back,
        // or the page is armed again at every return to the floor.
        std::fprintf(stderr, "FAIL: only %zu of %zu pages read while armed were backed off\n", read_backed_off, pages);
        ++failures;
    }
    if (!on && (seen_compressed < pages / 2 || read_backed_off < pages / 2)) {
        std::fprintf(stderr, "FAIL (control): without the read check the read block was not compressed and restored; "
                             "the test shows nothing\n");
        ++failures;
    }
    size_t bad = 0;
    for (size_t off = 0; off < bytes; off += 64) bad += (idle[off] != val(off)) + (read[off] != val(off + 7));
    if (bad) { std::fprintf(stderr, "FAIL: %zu bytes wrong\n", bad); ++failures; }
    (void)sum;
    std::free(idle);
    std::free(read);
    if (failures) { std::fprintf(stderr, "read_check: %d failure(s)\n", failures); return 1; }
    std::printf("read_check: all tests passed\n");
    return 0;
}
