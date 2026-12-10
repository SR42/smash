// The compressor's tick comes once a second even when every wake of the
// coordinator is late (from upstream #126, whose test is macOS's background
// QoS: tick_cadence_test.cmake; this one is Linux's form of it).
//
// The coordinator sleeps 10 ms at a time so that a shutdown is answered at
// once. Counting a hundred such sleeps made a tick as late as all of them
// together. With SMASH_COMPRESSOR_IDLE=1 (what SMASH_PROFILE=latency sets)
// the compressor runs at SCHED_IDLE, and on a host with no idle CPU each
// wake waits for one: measured with 8 spinning threads on 8 CPUs, 5 ticks
// took 6.6-6.8 s, against 5.05-5.2 s with the interval bounded by the clock.
//
// How late a wake is depends on the host, so the test measures it: a thread
// of its own at SCHED_IDLE counts a hundred 10 ms sleeps, five times, while
// the main thread times five ticks (smash_tick_cost_info). The ticks may be
// late by half of what the counted sleeps are late by; the old loop was late
// by twice as much as they are (355-365 ms a tick against 95-190 ms: the
// coordinator does a little work at each wake, and at SCHED_IDLE that waits
// too), the new one by 2-3 ms. Where the counted sleeps are less than 30 ms
// late per hundred the host is not delaying wakes and the test exits 77.
#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

namespace {

double now() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

std::atomic<bool> g_stop{false};
std::atomic<int> g_rounds{0};
double g_counted_sec = 0;       // mean time of a hundred 10 ms sleeps at SCHED_IDLE
bool g_idle_ok = false;

void* countedSleeps(void*) {
    sched_param sp{};
    g_idle_ok = pthread_setschedparam(pthread_self(), SCHED_IDLE, &sp) == 0;
    double total = 0;
    int rounds = 0;
    while (rounds < 5 && !g_stop.load(std::memory_order_relaxed)) {
        const double t0 = now();
        for (int i = 0; i < 100; ++i) usleep(10 * 1000);
        total += now() - t0;
        ++rounds;
        g_rounds.store(rounds, std::memory_order_relaxed);
    }
    g_counted_sec = rounds ? total / rounds : 0;
    return nullptr;
}

}  // namespace

int main() {
    using TickFn = int (*)(uint64_t*, uint64_t*, uint64_t*);
    const auto tick_info = reinterpret_cast<TickFn>(dlsym(RTLD_DEFAULT, "smash_tick_cost_info"));
    if (!tick_info) {
        fprintf(stderr, "FAIL: libsmash is not preloaded (no smash_tick_cost_info)\n");
        return 1;
    }
    auto ticks = [&] {
        uint64_t a = 0, b = 0, t = 0;
        tick_info(&a, &b, &t);
        return t;
    };

    // Every CPU busy at normal priority.
    const unsigned ncpu = std::thread::hardware_concurrency() ? std::thread::hardware_concurrency() : 1;
    std::vector<std::thread> spinners;
    for (unsigned i = 0; i < ncpu; ++i)
        spinners.emplace_back([] { while (!g_stop.load(std::memory_order_relaxed)) {} });

    pthread_t ref;
    if (pthread_create(&ref, nullptr, countedSleeps, nullptr) != 0) return 1;

    // The time of a tick is the time its count was first seen to change.
    auto waitTick = [&](uint64_t from, double deadline) {
        while (ticks() == from && now() < deadline) usleep(1000);
        return ticks() != from;
    };
    const double give_up = now() + 60;
    uint64_t t = ticks();
    bool ok = waitTick(t, give_up);        // a whole interval starts here
    const double t0 = now();
    const uint64_t first = ticks();
    t = first;
    while (ok && t < first + 5) {
        ok = waitTick(t, give_up);
        t = ticks();
    }
    const double per_tick = (now() - t0) / static_cast<double>(t - first ? t - first : 1);
    while (g_rounds.load(std::memory_order_relaxed) < 5 && now() < give_up) usleep(10 * 1000);
    g_stop.store(true, std::memory_order_relaxed);
    pthread_join(ref, nullptr);
    for (auto& s : spinners) s.join();

    if (!ok || t < first + 5) {
        fprintf(stderr, "FAIL: %llu ticks in 60 s with every CPU busy\n", (unsigned long long)(t - first));
        return 1;
    }
    const double counted_late = g_counted_sec - 1.0;
    const double tick_late = per_tick - 1.0;
    fprintf(stderr, "tick_cadence_test: %u CPUs busy; a hundred 10 ms sleeps at SCHED_IDLE take %.3f s, "
                    "a tick comes every %.3f s\n", ncpu, g_counted_sec, per_tick);
    if (!g_idle_ok) {
        fprintf(stderr, "SKIP: SCHED_IDLE is not available to this process\n");
        return 77;
    }
    if (counted_late < 0.030) {
        fprintf(stderr, "SKIP: this host does not delay the wakes (%.0f ms per hundred)\n", counted_late * 1e3);
        return 77;
    }
    if (tick_late > counted_late / 2) {
        fprintf(stderr, "FAIL: a tick is %.0f ms late where a hundred counted sleeps are %.0f ms late: "
                        "the interval is counted in sleeps, not bounded by the clock\n",
                tick_late * 1e3, counted_late * 1e3);
        return 1;
    }
    fprintf(stderr, "tick_cadence_test: PASS\n");
    return 0;
}
