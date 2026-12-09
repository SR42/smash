// vma_run_charge_test.cpp - the per-tick VMA budget charges a run of pages
// once, not each page (from upstream #100; src/compress/compressor_thread.h
// phase2Range, charge_run_end).
//
// Compressing a watched page changes its protection, and Phase 2 charged 2
// VMAs for each against the tick's budget (vm.max_map_count less the margin
// less the mappings there are). Pages compressed in address order merge into
// one VMA, so a contiguous cold wave spent the budget on accounting: at the
// default cap of 65530, 28 K pages a tick however few VMAs it made.
//
// The test runs itself again with SMASH_VMA_MARGIN set so that the budget is
// about 12000 whatever the host's cap, under the PROT_READ tracker
// (SMASH_SOFTDIRTY=0: every page is watched). One 64 MiB block (16384 pages)
// goes cold. Charged per page it needs 32768; charged per run it needs a few
// per worker slice. smash_vma_budget_info must report nothing skipped.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <unistd.h>

int main(int argc, char** argv) {
#if !defined(__linux__)
    std::printf("SKIP: Linux only\n");
    return 77;
#else
    if (argc < 2) {
        long cap = 0;
        if (FILE* f = std::fopen("/proc/sys/vm/max_map_count", "r")) {
            if (std::fscanf(f, "%ld", &cap) != 1) cap = 0;
            std::fclose(f);
        }
        if (cap < 20000) { std::printf("SKIP: vm.max_map_count is %ld, under 20000\n", cap); return 77; }
        char margin[32];
        std::snprintf(margin, sizeof(margin), "%ld", cap - 12000);
        setenv("SMASH_VMA_MARGIN", margin, 1);
        char run[] = "run";
        char* args[] = {argv[0], run, nullptr};
        execv("/proc/self/exe", args);
        std::perror("execv");
        return 1;
    }
    using info_fn = int (*)(const void*, int*, int*, int*);
    using skips_fn = int (*)(uint64_t*);
    using tracker_fn = const char* (*)();
    auto page_info = reinterpret_cast<info_fn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    auto budget_info = reinterpret_cast<skips_fn>(dlsym(RTLD_DEFAULT, "smash_vma_budget_info"));
    auto tracker = reinterpret_cast<tracker_fn>(dlsym(RTLD_DEFAULT, "smash_write_tracker"));
    if (!page_info || !budget_info || !tracker) { std::fprintf(stderr, "FAIL: diagnostic exports missing\n"); return 1; }
    const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const size_t bytes = size_t{64} << 20;
    const size_t pages = bytes / ps;
    int failures = 0;

    auto* p = static_cast<unsigned char*>(std::malloc(bytes));
    if (!p) return 1;
    auto val = [](size_t off) { return static_cast<unsigned char>((off >> 12) * 5 + (off >> 6)); };
    for (size_t off = 0; off < bytes; off += 64) p[off] = val(off);

    size_t compressed = 0;
    int waited = 0;
    for (; waited < 60000 && compressed < pages * 95 / 100; waited += 200) {
        usleep(200000);
        compressed = 0;
        for (size_t off = 0; off < bytes; off += ps) {
            int st = 0, c = 0, r = 0;
            if (page_info(p + off, &st, &c, &r) == 0 && st == 2) ++compressed;
        }
    }
    uint64_t skips = ~0ull;
    budget_info(&skips);
    std::printf("vma_run_charge: tracker %s, margin %s; %zu of %zu pages compressed after %d ms; %llu protection changes skipped for the budget\n",
                tracker(), std::getenv("SMASH_VMA_MARGIN"), compressed, pages, waited,
                static_cast<unsigned long long>(skips));
    if (std::strcmp(tracker(), "protread") != 0) {
        std::fprintf(stderr, "FAIL: the tracker is not protread (SMASH_SOFTDIRTY=0 must be set)\n");
        ++failures;
    }
    if (compressed < pages * 95 / 100) { std::fprintf(stderr, "FAIL: the block did not compress in 60 s\n"); ++failures; }
    if (skips != 0) {
        std::fprintf(stderr, "FAIL: a contiguous block of %zu pages ran into a VMA budget of about 12000\n", pages);
        ++failures;
    }
    size_t bad = 0;
    for (size_t off = 0; off < bytes; off += 64) bad += p[off] != val(off);
    if (bad) { std::fprintf(stderr, "FAIL: %zu bytes wrong\n", bad); ++failures; }
    std::free(p);
    if (failures) { std::fprintf(stderr, "vma_run_charge: %d failure(s)\n", failures); return 1; }
    std::printf("vma_run_charge: all tests passed\n");
    return 0;
#endif
}
