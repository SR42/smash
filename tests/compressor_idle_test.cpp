// compressor_idle_test.cpp - SMASH_COMPRESSOR_IDLE=1 (from upstream #100,
// Linux): every compressor thread runs at SCHED_IDLE, and nothing else does
// (src/compress/compressor_thread.h maybeIdleSched).
//
// Run with SMASH_MAX_WORKERS=4: the compressor is the coordinator, three
// helpers and, on a host with two or more memory nodes, each node group's
// threads (smash_numa_compressor_info names them). The process's threads at
// SCHED_IDLE must be exactly those; the main thread and smash's other
// threads (decommit queues) stay SCHED_OTHER.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <sched.h>
#include <unistd.h>

#ifndef SCHED_IDLE
#define SCHED_IDLE 5
#endif

struct SmashNumaCompressorInfo {
    uint32_t size;
    uint32_t workers;
    int32_t  tids[8];
    uint64_t pages_compressed;
    uint64_t off_node_compressions;
    void*    memory[8][4];
    uint64_t helped_compressions;
};

int main() {
    using numa_fn = int (*)(uint32_t, SmashNumaCompressorInfo*);
    auto numa_info = reinterpret_cast<numa_fn>(dlsym(RTLD_DEFAULT, "smash_numa_compressor_info"));
    if (!numa_info) { std::fprintf(stderr, "FAIL: smash_numa_compressor_info missing (libsmash not loaded)\n"); return 1; }
    // Either the variable itself, or the profile that supplies it
    // (test_profile_latency_idle).
    const char* on = std::getenv("SMASH_COMPRESSOR_IDLE");
    const char* prof = std::getenv("SMASH_PROFILE");
    const char* mw = std::getenv("SMASH_MAX_WORKERS");
    const bool asked = (on && on[0] == '1') || (!on && prof && std::strcmp(prof, "latency") == 0);
    if (!asked || !mw || std::atoi(mw) != 4) {
        std::fprintf(stderr, "FAIL: needs SMASH_COMPRESSOR_IDLE=1 (or SMASH_PROFILE=latency) and SMASH_MAX_WORKERS=4\n");
        return 1;
    }
    void* p = std::malloc(4u << 20);
    if (!p) return 1;
    usleep(1500000);  // every thread has entered and set its policy

    int failures = 0;
    int node_threads = 0;
    for (uint32_t node = 0; node < 64; ++node) {
        SmashNumaCompressorInfo in{};
        in.size = sizeof(in);
        if (numa_info(node, &in) != 0) continue;
        for (uint32_t w = 0; w < in.workers && w < 8; ++w) {
            ++node_threads;
            const int pol = sched_getscheduler(in.tids[w]);
            if (pol != SCHED_IDLE) {
                std::fprintf(stderr, "FAIL: node %u's compressor thread %d has policy %d, not SCHED_IDLE\n",
                             node, in.tids[w], pol);
                ++failures;
            }
        }
    }
    int idle = 0, threads = 0;
    if (DIR* d = opendir("/proc/self/task")) {
        while (dirent* e = readdir(d)) {
            const int tid = std::atoi(e->d_name);
            if (tid <= 0) continue;
            ++threads;
            if (sched_getscheduler(tid) == SCHED_IDLE) ++idle;
        }
        closedir(d);
    }
    const int main_pol = sched_getscheduler(0);
    std::printf("compressor_idle: %d threads, %d at SCHED_IDLE (%d of them node group threads); main thread policy %d\n",
                threads, idle, node_threads, main_pol);
    if (main_pol != SCHED_OTHER) { std::fprintf(stderr, "FAIL: the main thread is not SCHED_OTHER\n"); ++failures; }
    if (idle != 4 + node_threads) {
        std::fprintf(stderr, "FAIL: %d threads at SCHED_IDLE, expected the coordinator, 3 helpers and %d node group threads\n",
                     idle, node_threads);
        ++failures;
    }
    if (threads <= idle + 1)
        std::printf("note: no other smash thread exists to show it stays SCHED_OTHER\n");
    std::free(p);
    if (failures) { std::fprintf(stderr, "compressor_idle: %d failure(s)\n", failures); return 1; }
    std::printf("compressor_idle: all tests passed\n");
    return 0;
}
