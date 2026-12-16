// early_stdio_lib.cpp - a library the test program links, whose constructor
// reads a file through stdio (stdio_blocked_read_test.cpp,
// -DSMASH_TEST_EARLY_STDIO). The loader initializes it before a preloaded
// library, so the stream's buffer is allocated before any constructor of
// libsmash's has run. The file is the program itself: a regular file, whose
// stream buffer is the size a pipe's is (st_blksize, 4096 on the usual file
// systems), so the two are one size class.
#include <cstdio>

extern "C" {
__attribute__((visibility("default"))) int g_early_stdio = 0;
}

namespace {
__attribute__((constructor)) void readEarly() {
    FILE* f = fopen("/proc/self/exe", "r");
    if (!f) return;
    char b[64];
    g_early_stdio = fread(b, 1, sizeof b, f) == sizeof b;
    fclose(f);
}
}  // namespace
