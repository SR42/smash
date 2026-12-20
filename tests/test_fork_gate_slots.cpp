// test_fork_gate_slots.cpp - the fork gate's bounded slot table (util/fork_gate.h)
//
// A thread inside a gated section that enters again (pinWaitPage ->
// pinWaitIndex's tryEnter; a fault inside a section) used to need a second
// free slot, and claim() waited for one. With every slot held by such a
// thread, none could proceed and none left: Renaissance akka-uct on HotSpot
// (classic reclaim) spun with 128 threads in nested pin entries and ~300 more
// at enter(). Each case below runs under alarm(): a regression spins in
// sched_yield and dies of SIGALRM instead of hanging.
//
//   nested    one thread holds every slot, then enters and tryEnters again
//   threads   kSlots threads each hold a slot, then all nest at once
//   outsider  full table: a non-nested tryEnter gives up (-1), an exempt
//             enter goes in, a plain enter waits until a slot frees
//   close     close() still waits for a thread whose nested entry is slotless
#include "../src/util/fork_gate.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <unistd.h>
#include <vector>

using smash::ForkGate;

namespace {
std::atomic<int> fails{0};
#define CHECK(c, ...) do { if (!(c)) { ++fails; fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); } } while (0)

constexpr int kN = ForkGate::kSlots;

int caseNested() {
    static ForkGate g;
    std::vector<int> held;
    for (int i = 0; i < kN; ++i) held.push_back(g.enter());  // nested entries take free slots
    const int a = g.enter();     // full table, already inside
    CHECK(a >= 0, "nested enter on a full table returned %d", a);
    const int b = g.tryEnter();
    CHECK(b >= 0, "nested tryEnter on a full table returned %d", b);
    g.leave(b);
    g.leave(a);
    for (int s : held) g.leave(s);
    const int c = g.tryEnter();  // the table is free again
    CHECK(c >= 0, "tryEnter after leaving everything returned %d", c);
    g.leave(c);
    return fails.load();
}

ForkGate g_threads;
std::atomic<int> g_in{0}, g_done{0};
void* threadBody(void*) {
    const int outer = g_threads.enter();
    g_in.fetch_add(1);
    while (g_in.load() < kN) sched_yield();  // every slot held
    const int t = g_threads.tryEnter();      // pinWaitIndex inside pinWaitPage
    if (t < 0) ++fails;
    const int e = g_threads.enter();         // a fault inside the section
    g_threads.leave(e);
    g_threads.leave(t);
    g_threads.leave(outer);
    g_done.fetch_add(1);
    return nullptr;
}
int caseThreads() {
    std::vector<pthread_t> th(kN);
    for (auto& t : th) pthread_create(&t, nullptr, threadBody, nullptr);
    for (auto& t : th) pthread_join(t, nullptr);
    CHECK(g_done.load() == kN, "%d of %d threads finished", g_done.load(), kN);
    return fails.load();
}

// Holders for the outsider / close cases.
struct Holders {
    ForkGate* g;
    int n;
    std::atomic<int> in{0};
    std::atomic<int> release{0};  // holders with index < release leave
    std::vector<pthread_t> th;
    struct Arg { Holders* h; int i; };
    std::vector<Arg> args;
    static void* body(void* p) {
        auto* a = static_cast<Arg*>(p);
        const int s = a->h->g->enter();
        a->h->in.fetch_add(1);
        while (a->h->release.load() <= a->i) usleep(100);
        a->h->g->leave(s);
        return nullptr;
    }
    void start() {
        th.resize(n);
        args.resize(n);
        for (int i = 0; i < n; ++i) {
            args[i] = {this, i};
            pthread_create(&th[i], nullptr, body, &args[i]);
        }
        while (in.load() < n) usleep(100);
    }
    void join() {
        release.store(n);
        for (auto& t : th) pthread_join(t, nullptr);
    }
};

int caseOutsider() {
    static ForkGate g;
    Holders h{&g, kN};
    h.start();
    const int t = g.tryEnter();
    CHECK(t == -1, "tryEnter by an outsider on a full table returned %d (want -1)", t);
    if (t >= 0) g.leave(t);
    const int x = g.enter([] { return true; });  // exempt (a compressor thread)
    CHECK(x >= 0, "exempt enter on a full table returned %d", x);
    g.leave(x);
    // A plain enter waits for a slot, and gets one once a holder leaves.
    std::atomic<int> got{-2};
    pthread_t w;
    pthread_create(&w, nullptr, [](void* p) -> void* {
        auto* a = static_cast<std::pair<ForkGate*, std::atomic<int>*>*>(p);
        const int s = a->first->enter();
        a->second->store(s);
        a->first->leave(s);
        return nullptr;
    }, new std::pair<ForkGate*, std::atomic<int>*>(&g, &got));
    usleep(100 * 1000);
    CHECK(got.load() == -2, "plain enter on a full table did not wait (got %d)", got.load());
    h.release.store(1);  // one holder leaves
    pthread_join(w, nullptr);
    CHECK(got.load() >= 0 && got.load() < kN, "plain enter got %d after a slot freed", got.load());
    h.join();
    return fails.load();
}

// close() must wait for a holder whose nested entry went in slotless.
std::atomic<int> g_close_stage{0};
int caseClose() {
    static ForkGate g;
    Holders h{&g, kN - 1};
    h.start();
    pthread_t inner;
    pthread_create(&inner, nullptr, [](void*) -> void* {
        const int outer = g.enter();   // the last free slot
        const int nested = g.enter();  // full: slotless
        g_close_stage.store(1);
        while (g_close_stage.load() < 2) usleep(100);
        g.leave(nested);
        usleep(200 * 1000);            // still inside the outer section
        g_close_stage.store(3);
        g.leave(outer);
        return nullptr;
    }, nullptr);
    while (g_close_stage.load() < 1) usleep(100);
    h.join();  // only the inner thread is inside now
    g_close_stage.store(2);
    g.close();
    CHECK(g_close_stage.load() == 3, "close() returned while a thread was inside its outer section");
    g.open();
    pthread_join(inner, nullptr);
    return fails.load();
}
}  // namespace

int main(int argc, char** argv) {
    const char* which = argc > 1 ? argv[1] : "all";
    alarm(20);  // the bug spins forever: die of SIGALRM, not hang
    auto want = [&](const char* n) { return !strcmp(which, "all") || !strcmp(which, n); };
    if (want("nested")) caseNested();
    if (want("threads")) caseThreads();
    if (want("outsider")) caseOutsider();
    if (want("close")) caseClose();
    if (fails) { fprintf(stderr, "test_fork_gate_slots %s: %d failure(s)\n", which, fails.load()); return 1; }
    printf("test_fork_gate_slots %s: ok\n", which);
    return 0;
}
