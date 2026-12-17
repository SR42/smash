// CompressStore: chunked trim() (it drops the shard lock between chunks)
// against concurrent store / release, checked for data corruption.
//
// Built with SMASH_STORE_TEST_HOOKS: decommitStore() poisons the pages it
// returns (so a wrong decommit destroys whatever is on them on every OS),
// the store remembers which pages were returned and not written since, and
// testCheck() verifies every free-list node and live page against that.
//
// 1. Scenarios, driven by the hook a chunked trim calls each time it is about
//    to take the lock (no store lock held):
//    a. boundary: a free slot spans a page boundary and the page after it is
//       dead. After trim has walked the slot's bin, a store takes exactly the
//       bytes up to the boundary, so the split remainder's free-list header
//       lands on the dead page (pushFree must drop it from the pass's
//       candidates).
//    b. candidate: after the snapshot, a store takes the only free slot on a
//       dead page (clearDead must drop it from the candidates).
//    c. stale cursor: in the middle of a long bin walk, the bin's head nodes,
//       including the walk's saved position, are allocated and overwritten
//       (the walk must notice and restart the bin, bin_gen).
//    Each scenario then checks the moved blob, testCheck(), and a store
//    that consumes the remainder.
// 2. Concurrent: writer threads store and release blobs with per-blob byte
//    patterns in phases of growth and mass release (so whole store pages
//    die) and verify each blob before releasing it; a trimmer thread trims
//    in a loop and runs testCheck() between passes.
//
//   test_trim_stress [seconds=6]
#define SMASH_STORE_TEST_HOOKS 1
#include "compress/compress_store.h"
#include "smash/config.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <random>
#include <thread>
#include <vector>

using namespace smash;

static int failures = 0;
#define CHECK(cond, ...) do { \
    if (!(cond)) { fprintf(stderr, "FAIL: "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); ++failures; } \
} while (0)

namespace {
struct Blob { void* p; size_t size; size_t alloc; size_t page; uint8_t tag; };
void fill(unsigned char* b, size_t n, uint8_t tag) {
    for (size_t i = 0; i < n; ++i) b[i] = static_cast<uint8_t>(tag + i * 31);
}
bool intact(const Blob& x) {
    const auto* b = static_cast<const unsigned char*>(x.p);
    for (size_t i = 0; i < x.size; ++i)
        if (b[i] != static_cast<uint8_t>(x.tag + i * 31)) return false;
    return true;
}
size_t pageSize() { return static_cast<size_t>(sysconf(_SC_PAGESIZE)); }
uintptr_t pageOf(const void* p) { return reinterpret_cast<uintptr_t>(p) / pageSize(); }

// Hook plumbing: run `act` once, at the n-th lock acquisition of phase `where`.
struct HookPlan {
    int where = 0;
    int skip = 0;
    std::function<void()> act;
    bool fired = false;
};
HookPlan* g_plan = nullptr;
void hook(void*, int where) {
    HookPlan* p = g_plan;
    if (!p || p->fired || where != p->where) return;
    if (p->skip-- > 0) return;
    p->fired = true;
    p->act();
}

Blob put(CompressStore& s, size_t size, size_t page, uint8_t tag) {
    std::vector<unsigned char> buf(size);
    Blob x{nullptr, size, 0, page, tag};
    fill(buf.data(), size, tag);
    x.p = s.store(buf.data(), size, &x.alloc, page);
    return x;
}

// Store 16-byte filler blobs (kept live) until the next blob starts on a
// page boundary of shard 0's current region.
void alignToPage(CompressStore& st, std::vector<Blob>& keep) {
    for (size_t i = 0; i < pageSize() / 16 + 1; ++i) {
        Blob x = put(st, 16, 0, static_cast<uint8_t>(i));
        keep.push_back(x);
        if ((reinterpret_cast<uintptr_t>(x.p) + 16) % pageSize() == 0) return;
    }
    CHECK(false, "alignToPage: no boundary reached");
}

Blob putZero(CompressStore& s, size_t size, size_t page) {
    std::vector<unsigned char> buf(size, 0);
    Blob x{nullptr, size, 0, page, 0};
    x.p = s.store(buf.data(), size, &x.alloc, page);
    return x;
}
bool zero(const Blob& x) {
    const auto* b = static_cast<const unsigned char*>(x.p);
    for (size_t i = 0; i < x.size; ++i)
        if (b[i]) return false;
    return true;
}

void runTrimWithHook(CompressStore& st, HookPlan& plan) {
    g_plan = &plan;
    CompressStore::test_drop_hook_ = hook;
    st.trim();
    g_plan = nullptr;
    CompressStore::test_drop_hook_ = nullptr;
}

// a. Split remainder header exactly on a dead page.
void scenarioBoundary(int variant) {
    static CompressStore s[4];
    CompressStore& st = s[variant];
    st.init();
    const size_t ps = pageSize();
    std::vector<Blob> keep;
    alignToPage(st, keep);
    // Page P0: a live filler, then A, which runs to the end of the page after
    // P0 (page Q): A = [P0 + F, Q + ps). B starts on the page after Q.
    const size_t f = 512 + 256 * static_cast<size_t>(variant);
    keep.push_back(put(st, f, 0, 0x10));
    const size_t before = ps - f;
    Blob a = put(st, before + ps, 0, 0x11);
    CHECK(a.p && (reinterpret_cast<uintptr_t>(a.p) + before) % ps == 0, "boundary: A placement");
    Blob b = put(st, 256, 0, 0x22);
    // Free A: one node (overflow bin, A > 4 KiB) whose header is on P0 (live),
    // and Q dead.
    st.release(a.p, a.alloc, a.page);
    Blob moved{};
    HookPlan plan;
    plan.where = 3;  // first decommit chunk: the free-list walk is over
    plan.act = [&] { moved = put(st, before, 0, 0x33); };  // up to the boundary exactly
    runTrimWithHook(st, plan);
    CHECK(plan.fired, "boundary: hook did not fire");
    CHECK(moved.p == a.p, "boundary: the store did not reuse A's slot (%p vs %p)", moved.p, a.p);
    CHECK(moved.p && intact(moved), "boundary: moved blob corrupted");
    CHECK(st.testCheck() == 0, "boundary(%d): store structure broken after trim (split remainder's node on a decommitted page)",
          variant);
    // Consume the remainder: it must be a sane free slot.
    Blob rest = put(st, ps, 0, 0x44);
    CHECK(rest.p && intact(rest), "boundary: remainder store");
    CHECK(intact(b), "boundary: neighbour corrupted");
    for (const Blob& k : keep) CHECK(intact(k), "boundary: kept blob corrupted");
    st.trim();
    CHECK(st.testCheck() == 0, "boundary(%d): store structure broken after second trim", variant);
}

// b. A store lands on a candidate page after the snapshot.
void scenarioCandidate() {
    static CompressStore st;
    st.init();
    std::vector<Blob> keep;
    alignToPage(st, keep);
    // Page Q = C (1024 B, bin 64) + S (the rest of the page), then a live blob on
    // the next page. Free both: Q is dead, with C's node the only one in bin 64.
    Blob c = put(st, 1024, 0, 0x55);
    Blob s = put(st, pageSize() - 1024, 0, 0x56);
    keep.push_back(put(st, 256, 0, 0x57));
    CHECK(pageOf(c.p) == pageOf(s.p) && pageOf(keep.back().p) == pageOf(c.p) + 1, "candidate: placement");
    st.release(s.p, s.alloc, s.page);
    st.release(c.p, c.alloc, c.page);
    Blob d{};
    HookPlan plan;
    plan.where = 1;  // first walk chunk: candidates snapshotted, nothing walked yet
    plan.act = [&] { d = put(st, 1024, 0, 0x77); };
    runTrimWithHook(st, plan);
    CHECK(plan.fired, "candidate: hook did not fire");
    CHECK(d.p == c.p, "candidate: the store did not take C's slot on the dead page");
    CHECK(d.p && intact(d), "candidate: blob stored on a candidate page was destroyed by the trim");
    CHECK(st.testCheck() == 0, "candidate: store structure broken after trim");
    for (const Blob& k : keep) CHECK(intact(k), "candidate: kept blob corrupted");
}

// c. The walk's saved position is allocated while the lock is dropped.
void scenarioStaleCursor() {
    static CompressStore st;
    st.init();
    std::vector<Blob> keep;
    alignToPage(st, keep);
    const size_t ps = pageSize();
    // Page D: 48-byte blobs only (released first: their nodes end up at the
    // tail of bin 3). Then 4 * kTrimChunkNodes free 48-byte slots on live
    // pages (every other blob of the rest), released last: the head of bin 3.
    std::vector<Blob> dpage;
    while (true) {
        Blob x = put(st, 48, 0, 0x60);
        if (!dpage.empty() && pageOf(x.p) != pageOf(dpage[0].p)) { keep.push_back(x); break; }
        dpage.push_back(x);
    }
    // The page's last 48-byte blob may straddle into the next page; that page
    // then has a live blob (x above or later ones), so D is dead once all its
    // blobs are freed only if none straddles out of it: check.
    const unsigned n = 4 * CompressStore::kTrimChunkNodes;
    std::vector<Blob> rest;
    for (unsigned i = 0; i < 2 * n; ++i) rest.push_back(put(st, 48, 0, static_cast<uint8_t>(i)));
    for (Blob& x : dpage) st.release(x.p, x.alloc, x.page);
    for (size_t i = 0; i < rest.size(); ++i) {
        if (i % 2) st.release(rest[i].p, rest[i].alloc, rest[i].page);
        else keep.push_back(rest[i]);
    }
    (void)ps;
    std::vector<Blob> grabbed;
    HookPlan plan;
    plan.where = 1;
    // Lock acquisitions of the walk: bins 1 and 2 (empty, one each), then bin
    // 3 chunk by chunk. Fire before bin 3's third chunk: two chunks walked.
    plan.skip = 4;
    plan.act = [&] {
        // Allocate the head of bin 3, more than the two walked chunks: the
        // walk's saved position becomes a live blob whose first bytes are 0.
        for (unsigned i = 0; i < 2 * CompressStore::kTrimChunkNodes + 8; ++i)
            grabbed.push_back(putZero(st, 48, 0));
    };
    runTrimWithHook(st, plan);
    CHECK(plan.fired, "stale cursor: hook did not fire");
    for (const Blob& g : grabbed) CHECK(g.p && zero(g), "stale cursor: grabbed blob corrupted");
    for (const Blob& k : keep) CHECK(intact(k), "stale cursor: live blob corrupted");
    CHECK(st.testCheck() == 0, "stale cursor: store structure broken after trim (nodes left on a decommitted page)");
}
std::atomic<long> g_bad{0}, g_ops{0};
std::atomic<bool> g_stop{false};

void concurrent(int secs) {
    static CompressStore store;
    store.init();
    const int nthreads = 4;
    std::vector<std::thread> th;
    for (int t = 0; t < nthreads; ++t) {
        th.emplace_back([t] {
            std::mt19937_64 rng(1000 + t);
            unsigned char buf[4096];
            std::vector<Blob> live;
            while (!g_stop.load(std::memory_order_relaxed)) {
                const size_t target = (rng() % 2) ? 20000 : 300;
                while (!g_stop.load(std::memory_order_relaxed) && live.size() != target) {
                    if (live.size() < target) {
                        size_t size = (rng() % 4 == 0) ? 16 + rng() % 3056 : 16 + rng() % 600;
                        Blob x{nullptr, size, 0, static_cast<size_t>((rng() % 100000) * nthreads + t),
                               static_cast<uint8_t>(rng())};
                        fill(buf, size, x.tag);
                        x.p = store.store(buf, size, &x.alloc, x.page);
                        if (!x.p) { ++g_bad; return; }
                        live.push_back(x);
                    } else {
                        size_t k = rng() % live.size();
                        if (!intact(live[k])) ++g_bad;
                        store.release(live[k].p, live[k].alloc, live[k].page);
                        live[k] = live.back();
                        live.pop_back();
                    }
                    g_ops.fetch_add(1, std::memory_order_relaxed);
                }
            }
            for (const Blob& x : live) if (!intact(x)) ++g_bad;
            for (const Blob& x : live) store.release(x.p, x.alloc, x.page);
        });
    }
    long trims = 0, checks = 0;
    size_t struct_bad = 0;
    std::thread trimmer([&] {
        while (!g_stop.load(std::memory_order_relaxed)) {
            store.trim();
            if (++trims % 50 == 0) { struct_bad += store.testCheck(); ++checks; }
        }
    });
    std::this_thread::sleep_for(std::chrono::seconds(secs));
    g_stop = true;
    for (auto& x : th) x.join();
    trimmer.join();
    struct_bad += store.testCheck();
    printf("concurrent: %ld ops, %ld trims, %zu pages trimmed, %ld checks, %ld corrupted blobs, %zu structure problems\n",
           g_ops.load(), trims, store.trimmedPages(), checks, g_bad.load(), struct_bad);
    CHECK(g_bad.load() == 0, "concurrent: corrupted blobs");
    CHECK(struct_bad == 0, "concurrent: store structure problems");
    CHECK(store.trimmedPages() > 0, "concurrent: nothing was trimmed");
}
}  // namespace

int main(int argc, char** argv) {
    const char* e = std::getenv("SMASH_TRIM_HANDOFF");
    if (e && e[0] == '0') {
        printf("SMASH_TRIM_HANDOFF=0: the scenarios need the chunked trim; concurrent part only\n");
    } else {
        for (int v = 0; v < 4; ++v) scenarioBoundary(v);
        printf("boundary: %s\n", failures ? "FAILED" : "ok");
        const int f0 = failures;
        scenarioCandidate();
        printf("candidate: %s\n", failures > f0 ? "FAILED" : "ok");
        const int f1 = failures;
        scenarioStaleCursor();
        printf("stale cursor: %s\n", failures > f1 ? "FAILED" : "ok");
    }
    concurrent(argc > 1 ? std::atoi(argv[1]) : 6);
    if (failures) { fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    printf("PASS\n");
    return 0;
}
