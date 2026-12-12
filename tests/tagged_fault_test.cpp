// tagged_fault_test.cpp - read compressed pages through top-byte-tagged pointers.
//
// From upstream #158, where it runs on arm64 macOS only. arm64 has Top Byte
// Ignore: a data access through a pointer whose top byte is set reaches the
// same page as the untagged pointer (Objective-C and other runtimes rely on
// it). macOS reports such a fault with the tagged address in si_addr. smash's
// handler compared that address with its arena as it was, did not recognise
// it and declined the fault: the process died (Firefox Nightly: libobjc
// lookUpImpOrForward faulting at 0x80000003001aba80, arena page 0x3001aba80).
//
// This branch runs it on Linux arm64 too. Linux clears the tag in si_addr
// unless the handler was installed with SA_EXPOSE_TAGBITS (5.11), which
// smash's is not; the test preloads libsmash_testhooks with
// SMASH_TEST_EXPOSE_TAGBITS=1, which installs it so, and the kernel then
// hands the handler what macOS hands it. smash_test_tagged_faults() counts
// the faults that arrived tagged: none means the kernel reported plain
// addresses and the case did not arise (exit 77).
//
// The test fills 16 compressible 1 MiB blocks, waits until smash reports
// compressed pages, reads every block back through tagged pointers and
// checks the data.
#include <smash/smash.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <thread>

int main() {
#if !defined(__aarch64__)
    std::puts("SKIP: needs arm64 (top byte ignore)");
    return 77;
#else
    constexpr int kChunks = 16;
    constexpr size_t kChunk = size_t{1} << 20;  // 1 MiB: compressible in both modes
    unsigned char* chunks[kChunks];
    for (int c = 0; c < kChunks; ++c) {
        chunks[c] = static_cast<unsigned char*>(std::malloc(kChunk));
        if (!chunks[c]) { std::puts("FAIL: malloc"); return 1; }
        for (size_t i = 0; i < kChunk; ++i)
            chunks[c][i] = static_cast<unsigned char>((i / 64 + c) & 0x7f);  // compressible
    }
    // smash is preloaded, not linked: reach its API at run time.
    using StatsFn = int (*)(SmashStats*);
    using CountFn = uint64_t (*)();
    auto get_stats = reinterpret_cast<StatsFn>(dlsym(RTLD_DEFAULT, "smash_get_stats"));
    auto tagged_faults = reinterpret_cast<CountFn>(dlsym(RTLD_DEFAULT, "smash_test_tagged_faults"));
    if (!get_stats || !tagged_faults) {
        std::puts("FAIL: libsmash_testhooks is not loaded");
        return 1;
    }
    // Wait (up to 60 s) for smash to compress part of the data.
    SmashStats st{};
    bool compressed = false;
    for (int t = 0; t < 600 && !compressed; ++t) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        compressed = get_stats(&st) == 0 && st.compressed_pages > 64;
    }
    std::printf("compressed_pages=%llu\n", static_cast<unsigned long long>(st.compressed_pages));
    if (!compressed) { std::puts("FAIL: nothing was compressed in 60 s"); return 1; }

    // Read back through tagged pointers (top byte 0x80): the same addresses
    // to the CPU. A compressed page must come back, not end the process.
    const uint64_t tagged_before = tagged_faults();
    unsigned long long bad = 0;
    for (int c = 0; c < kChunks; ++c) {
        auto* tagged = reinterpret_cast<volatile unsigned char*>(
            reinterpret_cast<uintptr_t>(chunks[c]) | (uintptr_t{0x80} << 56));
        for (size_t i = 0; i < kChunk; i += 512)
            if (tagged[i] != static_cast<unsigned char>((i / 64 + c) & 0x7f)) ++bad;
    }
    SmashStats after{};
    get_stats(&after);
    const uint64_t tagged = tagged_faults() - tagged_before;
    const unsigned long long faults =
        static_cast<unsigned long long>(after.decompress_faults - st.decompress_faults);
    std::printf("decompress_faults=%llu tagged_faults=%llu bad=%llu\n", faults,
                static_cast<unsigned long long>(tagged), bad);
    for (int c = 0; c < kChunks; ++c) std::free(chunks[c]);
    if (bad) { std::puts("FAIL: data mismatch"); return 1; }
    if (faults == 0) { std::puts("FAIL: no compressed page faulted back"); return 1; }
    if (tagged == 0) {
        std::puts("SKIP: the kernel reported no fault address with its tag (SA_EXPOSE_TAGBITS needs Linux 5.11)");
        return 77;
    }
    std::puts("PASS");
    return 0;
#endif
}
