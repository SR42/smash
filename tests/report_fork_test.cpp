// report_fork_test.cpp - a fork child's SMASH_REPORT describes the child.
//
// Run by tests/check_report_fork.sh: preloaded, SMASH_REPORT=<dir>/report.%p,
// SMASH_COLD_TIMEOUT_SEC=1. The
// parent lets 16 MiB be compressed and reads it back, so its own counters
// (compressions, decompression faults, uptime) are well above zero, then
// forks. The child exits at once, through exit(), so its inherited atexit
// handler writes report.<child pid>. That report must start from the fork:
// no compressions, no decompression faults, an uptime under a second.
// Without the reset in the child (CompressorThread::runStatsResetForFork) it
// repeats the parent's numbers.
//
// argv[1]: the directory the reports go to (the same one SMASH_REPORT names).
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

static bool readFile(const char* path, char* buf, size_t cap) {
    const int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    size_t n = 0;
    for (ssize_t r; n < cap - 1 && (r = read(fd, buf + n, cap - 1 - n)) > 0;) n += static_cast<size_t>(r);
    close(fd);
    buf[n] = '\0';
    return n > 0;
}

// The number that follows `key` in `text`, or -1.
static double numberAfter(const char* text, const char* key) {
    const char* p = std::strstr(text, key);
    return p ? std::atof(p + std::strlen(key)) : -1;
}

int main(int argc, char** argv) {
    if (argc != 2) { std::fprintf(stderr, "usage: report_fork_test <report dir>\n"); return 2; }
    using info_fn = int (*)(const void*, int*, int*, int*);
    auto page_info = reinterpret_cast<info_fn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!page_info) { std::fprintf(stderr, "FAIL: smash_page_info missing (libsmash not loaded)\n"); return 1; }

    constexpr size_t kBytes = 16u << 20, kStep = 4096;
    auto* block = static_cast<unsigned char*>(std::malloc(kBytes));
    if (!block) return 2;
    std::memset(block, 7, kBytes);

    // Wait until a page in the middle of the block is compressed (state 2 =
    // COMPRESSED), then two more seconds for the rest.
    bool compressed = false;
    for (int i = 0; i < 300 && !compressed; ++i) {
        int st = -1, cold = 0, rc = 0;
        if (page_info(block + kBytes / 2, &st, &cold, &rc) != 0) {
            std::fprintf(stderr, "FAIL: the block is not on a smash page\n");
            return 1;
        }
        compressed = st == 2;
        if (!compressed) usleep(100 * 1000);
    }
    if (!compressed) { std::fprintf(stderr, "FAIL: nothing was compressed within 30 s\n"); return 1; }
    usleep(2000 * 1000);
    unsigned long sum = 0;
    for (size_t i = 0; i < kBytes; i += kStep) sum += block[i];   // decompression faults
    if (sum != 7ul * (kBytes / kStep)) { std::fprintf(stderr, "FAIL: data\n"); return 1; }

    std::fflush(nullptr);
    const pid_t child = fork();
    if (child < 0) { std::perror("fork"); return 2; }
    if (child == 0) std::exit(0);   // normal exit: the inherited atexit report runs
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        std::fprintf(stderr, "FAIL: the child did not exit 0 (status %d)\n", status);
        return 1;
    }

    char path[512], text[8192];
    std::snprintf(path, sizeof path, "%s/report.%d", argv[1], static_cast<int>(child));
    if (!readFile(path, text, sizeof text)) {
        std::fprintf(stderr, "FAIL: the child wrote no report (%s: %s)\n", path, std::strerror(errno));
        return 1;
    }
    std::fputs(text, stdout);
    int failures = 0;
    const double ran = numberAfter(text, " ran ");
    const double comp = numberAfter(text, "compressed over the run: ");
    const double faults = numberAfter(text, "decompression faults: ");
    if (!(ran >= 0 && ran < 1.0)) { std::fprintf(stderr, "FAIL: the child's report says it ran %.1f s\n", ran); ++failures; }
    if (comp != 0) { std::fprintf(stderr, "FAIL: the child's report counts %.0f compressions\n", comp); ++failures; }
    if (faults != 0) { std::fprintf(stderr, "FAIL: the child's report counts %.0f decompression faults\n", faults); ++failures; }
    if (failures) return 1;
    std::printf("PASS: the child's report starts at the fork\n");
    std::free(block);
    return 0;
}
