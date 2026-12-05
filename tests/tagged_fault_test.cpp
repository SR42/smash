// tagged_fault_test.cpp - access a compressed page through a top-byte-tagged pointer.
//
// arm64 has Top Byte Ignore: on macOS a data access through a pointer whose
// top byte is set reaches the same page as the untagged pointer (Objective-C
// and other runtimes rely on it). When such an access hits a page smash has
// compressed (PROT_NONE), the kernel reports the fault with the TAGGED
// address in si_addr. smash's handler compared that address with its arena
// range as-is, did not recognize it, and re-raised: the process died with
// SIGBUS (measured in Firefox Nightly: libobjc lookUpImpOrForward faulting at
// 0x80000003001aba80, i.e. smash arena page 0x3001aba80).
//
// Run under DYLD_INSERT_LIBRARIES=libsmash with a short cold timeout. The test
// waits until smash reports compressed pages, then reads every chunk back
// through tagged pointers and checks the data. Skips (77) where TBI is off.
#include <smash/smash.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <thread>

int main() {
#if !(defined(__APPLE__) && defined(__aarch64__))
    std::puts("SKIP: needs arm64 macOS (TBI)");
    return 77;
#else
    constexpr int kChunks = 16;
    constexpr size_t kChunk = size_t{1} << 20;  // >= 1 MiB: compressible in both modes
    unsigned char* chunks[kChunks];
    for (int c = 0; c < kChunks; ++c) {
        chunks[c] = static_cast<unsigned char*>(std::malloc(kChunk));
        if (!chunks[c]) { std::puts("FAIL: malloc"); return 1; }
        for (size_t i = 0; i < kChunk; ++i)
            chunks[c][i] = static_cast<unsigned char>((i / 64 + c) & 0x7f);  // compressible
    }
    // smash is preloaded, not linked: reach its API at run time.
    using StatsFn = int (*)(SmashStats*);
    auto get_stats = reinterpret_cast<StatsFn>(dlsym(RTLD_DEFAULT, "smash_get_stats"));
    if (!get_stats) { std::puts("SKIP: libsmash not loaded"); return 77; }
    // Wait (up to 30 s) for smash to compress part of the data.
    SmashStats st{};
    bool compressed = false;
    for (int t = 0; t < 300 && !compressed; ++t) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        compressed = get_stats(&st) == 0 && st.compressed_pages > 64;
    }
    std::printf("compressed_pages=%llu\n", st.compressed_pages);
    if (!compressed) { std::puts("SKIP: nothing compressed"); return 77; }

    // Read back through tagged pointers (top byte 0x80): TBI makes these the
    // same addresses; compressed pages must fault back in, not crash.
    unsigned long long bad = 0;
    for (int c = 0; c < kChunks; ++c) {
        auto* tagged = reinterpret_cast<volatile unsigned char*>(
            reinterpret_cast<uintptr_t>(chunks[c]) | (uintptr_t{0x80} << 56));
        for (size_t i = 0; i < kChunk; i += 512)
            if (tagged[i] != static_cast<unsigned char>((i / 64 + c) & 0x7f)) ++bad;
    }
    SmashStats after{};
    get_stats(&after);
    std::printf("decompress_faults=%llu bad=%llu\n", after.decompress_faults, bad);
    for (int c = 0; c < kChunks; ++c) std::free(chunks[c]);
    if (bad) { std::puts("FAIL: data mismatch"); return 1; }
    std::puts("PASS");
    return 0;
#endif
}
