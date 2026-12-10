// slab_table_test.cpp - the slab table costs memory only for the arenas in use.
//
// SmashHeap has room for a Slab per (arena, size class) for every arena the
// build allows (kMaxArenas = 128), in the heap object's static buffer. A
// process uses getTotalArenas() of them, 16 on an 8-CPU host. As a
// `Slab slabs_[]` member the whole table was constructed, and constructing a
// Slab writes it: 1.2 MiB resident in every process at 36 size classes, and
// 1.7 MiB at the 52 of upstream #106. The table is raw storage now and only
// the slabs in use are constructed.
//
//   The test allocates and frees a block of every size class from several
//   threads, forks once (the fork handlers walk the slabs' locks), waits for
//   two compressor ticks (the tick's purge walks the slabs), and then asks
//   the kernel which pages of the table are present (mincore). A page that
//   lies wholly past the last slab in use must not be: not written, and not
//   read either (a read maps the zero page, and a walk that reads the whole
//   table is one step from a walk that locks it).
//
// Exit 77 where the scenario cannot arise: every arena of the build in use
// (then there is no unused part), or transparent huge pages set to `always`
// (one write then makes 2 MiB of the buffer present, whatever was written).
// Run preloaded, full mode.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

namespace {

void* churn(void*) {
    for (int round = 0; round < 4; ++round) {
        void* p[160];
        int n = 0;
        for (size_t s = 16; s <= 16384 && n < 160; s += (s < 1024 ? 48 : s / 8)) {
            p[n] = std::malloc(s);
            if (p[n]) { std::memset(p[n], 0x5a, s); ++n; }
        }
        for (int i = 0; i < n; ++i) std::free(p[i]);
    }
    return nullptr;
}

} // namespace

int main() {
    using info_fn = int (*)(uintptr_t*, uint64_t*, uint64_t*);
    auto info = reinterpret_cast<info_fn>(dlsym(RTLD_DEFAULT, "smash_slab_table_info"));
    if (!info) {
        std::fprintf(stderr, "FAIL: smash_slab_table_info not found (not running under libsmash)\n");
        return 1;
    }
    if (std::FILE* f = std::fopen("/sys/kernel/mm/transparent_hugepage/enabled", "r")) {
        char buf[128] = {0};
        if (std::fgets(buf, sizeof(buf), f) && std::strstr(buf, "[always]")) {
            std::fclose(f);
            std::printf("SKIP: transparent huge pages are `always`: one write makes 2 MiB present\n");
            return 77;
        }
        std::fclose(f);
    }

    pthread_t th[4];
    for (auto& t : th) pthread_create(&t, nullptr, churn, nullptr);
    for (auto& t : th) pthread_join(t, nullptr);
    churn(nullptr);

    pid_t pid = fork();
    if (pid == 0) { churn(nullptr); _exit(0); }
    int st = 0;
    if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        std::fprintf(stderr, "FAIL: fork child did not exit cleanly (status %d)\n", st);
        return 1;
    }
    struct timespec ts = {2, 500 * 1000 * 1000};   // two compressor ticks and more
    nanosleep(&ts, nullptr);

    uintptr_t addr = 0;
    uint64_t bytes = 0, used = 0;
    if (info(&addr, &bytes, &used) != 0 || !addr || !bytes) {
        std::fprintf(stderr, "FAIL: smash_slab_table_info reports no table\n");
        return 1;
    }
    if (used > bytes) {
        std::fprintf(stderr, "FAIL: %llu bytes in use of a table of %llu\n",
                     (unsigned long long)used, (unsigned long long)bytes);
        return 1;
    }
    const uintptr_t page = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
    const uintptr_t used_lo = addr & ~(page - 1);
    const uintptr_t tail_lo = (addr + used + page - 1) & ~(page - 1);
    const uintptr_t tail_hi = (addr + bytes) & ~(page - 1);
    if (tail_hi <= tail_lo) {
        std::printf("SKIP: every arena of the build is in use (%llu of %llu bytes): no unused part\n",
                    (unsigned long long)used, (unsigned long long)bytes);
        return 77;
    }

    auto present = [&](uintptr_t lo, uintptr_t hi, uintptr_t* first) -> long {
        const size_t n = (hi - lo) / page;
        unsigned char* vec = static_cast<unsigned char*>(
            mmap(nullptr, n ? n : 1, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        if (vec == MAP_FAILED) return -1;
        long c = -1;
        if (n == 0 || mincore(reinterpret_cast<void*>(lo), hi - lo, vec) == 0) {
            c = 0;
            for (size_t i = 0; i < n; ++i)
                if (vec[i] & 1) { if (!c && first) *first = lo + i * page; ++c; }
        }
        munmap(vec, n ? n : 1);
        return c;
    };

    uintptr_t first = 0;
    const long used_present = present(used_lo, tail_lo, nullptr);
    const long tail_present = present(tail_lo, tail_hi, &first);
    std::printf("slab table: %llu KiB, %llu KiB for the arenas in use; present pages: %ld of %llu "
                "in the used part, %ld of %llu past it\n",
                (unsigned long long)(bytes >> 10), (unsigned long long)(used >> 10),
                used_present, (unsigned long long)((tail_lo - used_lo) / page),
                tail_present, (unsigned long long)((tail_hi - tail_lo) / page));
    if (used_present < 0 || tail_present < 0) {
        std::fprintf(stderr, "FAIL: mincore failed on the slab table\n");
        return 1;
    }
    // The control: the slabs in use were constructed, so their pages are
    // present. Without it a mincore that reported nothing would pass.
    if (used_present == 0) {
        std::fprintf(stderr, "FAIL: no page of the slabs in use is present: the measurement sees nothing\n");
        return 1;
    }
    if (tail_present != 0) {
        std::fprintf(stderr, "FAIL: %ld pages (%ld KiB) of the slab table past the arenas in use are "
                     "present, the first %llu KiB into the table: something constructs or walks "
                     "slabs of arenas this process does not have\n",
                     tail_present, tail_present * static_cast<long>(page >> 10),
                     (unsigned long long)((first - addr) >> 10));
        return 1;
    }
    std::printf("PASS: test_slab_table_lazy\n");
    return 0;
}
