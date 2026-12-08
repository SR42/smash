// double_free_test.cpp - opt-in double-free detection.
//
// A double free is undefined behaviour in C and C++, so detecting it is a
// debugging aid, not a conformance requirement: glibc aborts ("free(): double
// free detected in tcache 2"), smash historically absorbed it silently. The
// check is therefore OFF by default — no correct program can trigger it, so no
// correct program should pay for it — and enabled with
// SMASH_DOUBLE_FREE=warn|abort.
//
// Where the detection lives matters. A plain `free(p); free(p);` never reaches
// the slab: both pointers land in the per-thread cache lane, which is why
// ThreadCache::deallocate scans the lane when the policy is enabled. The slab
// bitmap check (Span::deallocate, 1 = free) catches the rarer case that
// survives a lane drain, and a free of an interior pointer that maps onto an
// already-free slot.
//
// Asserted here:
//   1. warn  - every repeated free is reported, with the lane full or with
//              room in it, dropped, and the allocator stays consistent
//              afterwards (dropping rather than applying it is what keeps the
//              lane from holding the same pointer twice);
//   2. unset - silent, i.e. the default really is off;
//   3. abort - the process dies by signal.
//
// The offending free happens in a forked child so the abort policy cannot take
// the test process down, and so stderr can be inspected.
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

constexpr int kProbe = 4096;   // same-size-class allocations after the double free
constexpr int kRoomBlocks = 8; // blocks taken out of the lane first ...
constexpr int kRoomPairs = 4;  // ... and how many of them are freed twice

// One call site whoever calls it: smash routes a small malloc by its return
// address, and returning malloc's result directly would be a tail call, which
// leaves the caller's address there instead.
[[gnu::noinline]] void* allocSmall() {
    void* volatile p = malloc(3);
    return p;
}

int runChild() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    alarm(30);   // a slab left inconsistent can loop: die, so the parent reports it
    char* c = static_cast<char*>(malloc(3));
    if (!c) return 2;
    free(c);
    free(c);                                    // deliberate double free
    std::printf("SURVIVED\n");

    // The same with room in the lane. The pair above is caught even by a free
    // path that scans only when the lane is full: the malloc refilled the
    // lane, so the first free fills it and the second overflows into the full
    // path. The lean free (SmashFastRedirect::free) pushes without a scan, so
    // with a policy set no free may take it, whatever the lane holds: of
    // these four pairs at most one can meet a full lane. A pointer pushed
    // twice is reported once the lane drains to the slab, which is too late:
    // until then the next two allocations of the class get the same block.
    // One call site for all of them, so they share an arena and so a lane.
    // Only with a policy set: with none the repeated frees are applied, and
    // smash promises nothing about what follows (five of them leave a slab
    // whose next refill does not return).
    if (std::getenv("SMASH_DOUBLE_FREE")) {
        void* volatile a[kRoomBlocks];
        for (int i = 0; i < kRoomBlocks; i++) a[i] = allocSmall();
        int shared = 0;
        for (int i = 0; i < kRoomPairs; i++) {
            free(a[i]);
            free(a[i]);
            void* volatile x = allocSmall();
            void* volatile y = allocSmall();
            if (x == y) ++shared; else free(y);
            free(x);
        }
        for (int i = kRoomPairs; i < kRoomBlocks; i++) free(a[i]);
        std::printf("SURVIVED_ROOM shared=%d\n", shared);
    }

    // If the second free was dropped, the lane holds this pointer once and the
    // same address is never handed to two callers. If it was applied (policy
    // off), duplicates are possible — which is why only the warn case asserts
    // consistency.
    static void* v[kProbe];
    for (int i = 0; i < kProbe; i++) {
        v[i] = malloc(3);
        if (!v[i]) { std::printf("ALLOC_NULL\n"); return 3; }
    }
    for (int i = 0; i < kProbe; i++) {
        for (int j = i + 1; j < kProbe && j < i + 64; j++) {
            if (v[i] == v[j]) { std::printf("DUPLICATE\n"); return 4; }
        }
    }
    for (int i = 0; i < kProbe; i++) { std::memset(v[i], 0xab, 3); free(v[i]); }
    std::printf("CONSISTENT\n");
    return 0;
}

// Run the child with SMASH_DOUBLE_FREE=policy (nullptr = unset); capture its
// combined stdout+stderr and wait status.
bool runCase(const char* policy, char* out, size_t out_sz, int* status) {
    char tmpl[] = "/tmp/smash_dfree_XXXXXX";
    const int fd = mkstemp(tmpl);
    if (fd < 0) return false;
    const pid_t pid = fork();
    if (pid < 0) { close(fd); unlink(tmpl); return false; }
    if (pid == 0) {
        dup2(fd, 1); dup2(fd, 2); close(fd);
        if (policy) setenv("SMASH_DOUBLE_FREE", policy, 1);
        else        unsetenv("SMASH_DOUBLE_FREE");
        execl("/proc/self/exe", "double_free_test", "child", (char*)nullptr);
        _exit(127);
    }
    waitpid(pid, status, 0);
    lseek(fd, 0, SEEK_SET);
    const ssize_t n = read(fd, out, out_sz - 1);
    out[n > 0 ? n : 0] = '\0';
    close(fd);
    unlink(tmpl);
    return true;
}

bool has(const char* hay, const char* needle) { return std::strstr(hay, needle) != nullptr; }

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc > 1 && std::strcmp(argv[1], "child") == 0) return runChild();
    if (!dlsym(RTLD_DEFAULT, "smash_in_arena")) {
        std::fprintf(stderr, "FAIL: not running under libsmash\n");
        return 1;
    }

    char out[8192];
    int status = 0;

    // ── 1: warn — detected, dropped, allocator still consistent ─────────────
    if (!runCase("warn", out, sizeof out, &status)) {
        std::fprintf(stderr, "FAIL: could not fork child\n"); return 1;
    }
    if (!has(out, "SURVIVED")) {
        // Under libsmash with warn the second free is dropped and the child
        // carries on; glibc would abort, and so does a broken detector.
        std::fprintf(stderr, "FAIL: the child did not survive the double free (status %#x):\n%s\n",
                     status, out);
        return 1;
    }
    if (!has(out, "[smash double-free]")) {
        std::fprintf(stderr,
            "FAIL: SMASH_DOUBLE_FREE=warn did not report the repeated free. The "
            "common free(p);free(p); case is caught by the ThreadCache lane "
            "scan — both pointers stay in the cache and never reach the slab.\n");
        return 1;
    }
    {
        int reports = 0;
        for (const char* p = out; (p = std::strstr(p, "[smash double-free]")) != nullptr; ++p) ++reports;
        if (reports != 1 + kRoomPairs || !has(out, "SURVIVED_ROOM shared=0")) {
            std::fprintf(stderr,
                "FAIL: SMASH_DOUBLE_FREE=warn reported %d of %d repeated frees, "
                "or handed a block freed twice to two allocations (shared=). "
                "A repeated free with room in the thread-cache lane is pushed "
                "by the lean free, which does not scan: with a policy set the "
                "lean entries must be off (leanEntriesAllowed).\n%s\n",
                reports, 1 + kRoomPairs, out);
            return 1;
        }
    }
    if (has(out, "DUPLICATE") || !has(out, "CONSISTENT")) {
        std::fprintf(stderr,
            "FAIL: allocator inconsistent after a dropped double free "
            "(duplicate=%d consistent=%d)\n",
            (int)has(out, "DUPLICATE"), (int)has(out, "CONSISTENT"));
        return 1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        std::fprintf(stderr, "FAIL: warn must not kill the process (status %d)\n", status);
        return 1;
    }

    // ── 2: unset — the default really is off ────────────────────────────────
    if (!runCase(nullptr, out, sizeof out, &status)) {
        std::fprintf(stderr, "FAIL: could not fork child (unset)\n"); return 1;
    }
    if (has(out, "[smash double-free]")) {
        std::fprintf(stderr, "FAIL: detection fired with SMASH_DOUBLE_FREE unset; "
                             "the default must be off\n");
        return 1;
    }
    // Deliberately no consistency assertion here: with the policy off the second
    // free is applied, and a duplicate hand-out is permitted (the program has
    // already invoked UB). Asserting otherwise would be asserting a guarantee
    // smash does not make.

    // ── 3: abort — dies by signal ───────────────────────────────────────────
    if (!runCase("abort", out, sizeof out, &status)) {
        std::fprintf(stderr, "FAIL: could not fork child (abort)\n"); return 1;
    }
    if (!WIFSIGNALED(status)) {
        std::fprintf(stderr, "FAIL: SMASH_DOUBLE_FREE=abort should trap "
                             "(status %d, exited=%d)\n", status, WIFEXITED(status));
        return 1;
    }

    std::printf("PASS: warn reports and drops (allocator consistent), "
                "unset is silent, abort traps (signal %d)\n", WTERMSIG(status));
    return 0;
}
