// libsmash_noopt keeps freed slots' old bytes (no deferred zeroing). Its pages
// must still be reclaimed: the check before a frame is dropped once zeroed the
// live copy only, so every page with a freed slot failed it and stayed
// resident, and the ablation measured that instead of the missing zeroing.
//
// Fills small text objects, frees every other one, waits for the pages to go
// cold and asserts that most of them are reclaimed; then checks the survivors.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <signal.h>
#include <string>
#include <unistd.h>

namespace {

constexpr size_t kBytes = 256;
constexpr size_t kObjects = 64 * 1024;  // 16 MiB
constexpr long kPages = static_cast<long>(kObjects * kBytes / 4096);

void fill(char* p, size_t i) {
    for (size_t j = 0; j < kBytes; j += 32) std::snprintf(p + j, 32, "object %08zu field %08zu;", i, j);
}

// The stats line smash writes to stderr on SIGUSR2 (delivered inside kill()).
std::string stats() {
    char path[] = "/tmp/smash-ablation-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return {};
    unlink(path);
    int saved = dup(2);
    dup2(fd, 2);
    kill(getpid(), SIGUSR2);
    dup2(saved, 2);
    close(saved);
    lseek(fd, 0, SEEK_SET);
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof buf);
    close(fd);
    return n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string();
}

long field(const std::string& s, const char* name) {
    auto at = s.find(name);
    return at == std::string::npos ? -1 : std::strtol(s.c_str() + at + std::strlen(name), nullptr, 10);
}

}  // namespace

int main() {
    static char* o[kObjects];
    for (size_t i = 0; i < kObjects; ++i) {
        o[i] = static_cast<char*>(std::malloc(kBytes));
        if (!o[i]) return 1;
        fill(o[i], i);
    }
    for (size_t i = 0; i < kObjects; i += 2) std::free(o[i]);

    // Pages are counted by the base page size of the platform: 4 KiB here, or
    // 16 KiB on Apple silicon.
    const long want = kPages * 4096 / sysconf(_SC_PAGESIZE) / 2;
    std::string s;
    long compressed = -1;
    for (int t = 0; t < 40 && compressed < want; ++t) {
        sleep(1);
        s = stats();
        compressed = field(s, "compressed=");
    }
    std::fprintf(stderr, "%s", s.c_str());
    if (compressed < want) {
        std::fprintf(stderr, "FAIL: %ld pages reclaimed, want at least %ld\n", compressed, want);
        return 1;
    }
    char expect[kBytes];
    for (size_t i = 1; i < kObjects; i += 2) {
        std::memset(expect, 0, sizeof expect);
        fill(expect, i);
        for (size_t j = 0; j < kBytes; j += 32)
            if (std::strcmp(o[i] + j, expect + j)) {
                std::fprintf(stderr, "FAIL: object %zu changed\n", i);
                return 1;
            }
    }
    std::fprintf(stderr, "PASSED: %ld pages reclaimed\n", compressed);
    return 0;
}
