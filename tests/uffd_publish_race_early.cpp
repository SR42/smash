// uffd_publish_race_early.cpp — libuffd_publish_race_early.so, linked into
// uffd_publish_race_test. Its constructor runs app code before libsmash's
// constructor starts the compressor (ld.so initializes the executable's
// DT_NEEDED libraries before an LD_PRELOADed one), on a thread of its own,
// the way OpenBLAS starts its thread pool. That thread mmaps an anonymous
// region (smash tracks it: SMASH_TRACK_EXTERNAL is on by default where smash
// reclaims through userfaultfd), writes it, and MADV_FREEs it, all before
// CompressorThread::uffdInit has published the uffd. The madvise wrapper
// used to keep MADV_FREE then (the uffd was not on yet); the compressor
// later registers the region with its uffd while its pages are lazily freed.
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#define UFFD_RACE_EXPORT __attribute__((visibility("default")))
extern "C" {
UFFD_RACE_EXPORT std::atomic<int> uffd_race_ready{0};  // 1: the thread is done
UFFD_RACE_EXPORT void* uffd_race_block = nullptr;
UFFD_RACE_EXPORT size_t uffd_race_len = 0;
}

namespace {
void* earlyThread(void*) {
    void* warm = std::malloc(64);  // the heap (and external tracking) is up
    std::free(warm);
    const size_t len = 16 * 4096;
    void* p = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED) {
        std::memset(p, 0x5A, len);
        madvise(p, len, MADV_FREE);
        uffd_race_len = len;
        uffd_race_block = p;
    }
    uffd_race_ready.store(1);
    return nullptr;
}
}  // namespace

__attribute__((constructor)) static void uffdRaceEarlyCtor() {
    pthread_t t;
    if (pthread_create(&t, nullptr, earlyThread, nullptr) != 0) return;
    pthread_join(t, nullptr);
}
