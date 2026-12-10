// A report that cannot be written whole does not replace the last good one.
//
// Run under SMASH_MODE=observe with SMASH_OBSERVE_REPORT and
// SMASH_METRICS_FILE, both rewritten every second through a temp file and a
// rename (upstream #123 for the observe report). The test waits for a
// complete copy of each, then limits the size of any file the process writes
// to 64 bytes (RLIMIT_FSIZE, SIGXFSZ ignored): from then on every rewrite
// comes up short. After three more seconds both files must still be whole,
// and no temp file may be left behind. Renamed whatever the write did, each
// was replaced by its first 64 bytes.
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>

static std::string slurp(const char* path) {
    std::string s;
    FILE* f = fopen(path, "r");
    if (!f) return s;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) s.append(buf, n);
    fclose(f);
    return s;
}

// The observe report is one JSON object; the metrics file ends with the
// fault histogram's count line.
static bool wholeJson(const std::string& s) {
    size_t e = s.find_last_not_of(" \n\r\t");
    return s.size() > 200 && e != std::string::npos && s[e] == '}' && s[0] == '{';
}
static bool wholeMetrics(const std::string& s) {
    return s.size() > 200 && s.back() == '\n' &&
           s.find("smash_fault_service_seconds_count") != std::string::npos;
}

int main() {
    const char* obs = getenv("SMASH_OBSERVE_REPORT");
    const char* met = getenv("SMASH_METRICS_FILE");
    if (!obs || !met) { fprintf(stderr, "FAIL: SMASH_OBSERVE_REPORT / SMASH_METRICS_FILE not set\n"); return 1; }
    unlink(obs);
    unlink(met);

    const size_t kBytes = 8u << 20;
    unsigned char* p = static_cast<unsigned char*>(malloc(kBytes));
    for (size_t i = 0; i < kBytes; ++i) p[i] = static_cast<unsigned char>(i >> 8);

    bool both = false;
    for (int t = 0; t < 200 && !both; ++t) {
        usleep(100 * 1000);
        both = wholeJson(slurp(obs)) && wholeMetrics(slurp(met));
    }
    if (!both) {
        fprintf(stderr, "FAIL: no complete report within 20 s (observe %zu bytes, metrics %zu bytes)\n",
                slurp(obs).size(), slurp(met).size());
        return 1;
    }

    signal(SIGXFSZ, SIG_IGN);
    struct rlimit rl = {64, 64};
    if (setrlimit(RLIMIT_FSIZE, &rl) != 0) { perror("setrlimit"); return 77; }
    usleep(3500 * 1000);

    const std::string o = slurp(obs), m = slurp(met);
    int bad = 0;
    if (!wholeJson(o)) {
        fprintf(stderr, "FAIL: the observe report was replaced by a short write (%zu bytes)\n", o.size());
        ++bad;
    }
    if (!wholeMetrics(m)) {
        fprintf(stderr, "FAIL: the metrics file was replaced by a short write (%zu bytes)\n", m.size());
        ++bad;
    }
    for (const char* path : {obs, met}) {
        char tmp[1200];
        snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, static_cast<int>(getpid()));
        struct stat st;
        if (stat(tmp, &st) == 0) {
            fprintf(stderr, "FAIL: temp file left behind: %s\n", tmp);
            ++bad;
        }
    }
    if (bad) return 1;
    fprintf(stderr, "report_short_write_test: PASS (observe %zu bytes, metrics %zu bytes kept)\n",
            o.size(), m.size());
    // The reports at exit come up short too, and must leave these alone.
    volatile unsigned char sink = p[kBytes / 2];
    (void)sink;
    free(p);
    return 0;
}
