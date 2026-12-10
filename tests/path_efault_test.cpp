// A path string on a compressed page.
//
// The kernel copies a path itself, and when the string is on a compressed
// page the call fails with EFAULT: no signal is raised, so the fault handler
// never runs. open(), rename(), stat() and the rest of a name kept in a heap
// string that had gone cold returned "Bad address" (found upstream, #127, as
// a failed rename() of a database's dump file). libsmash's wrappers now read
// the string and make the call again (vm::retryPath).
//
// Preloaded, SMASH_LARGE_ONLY=1, cold timeout 1 s, SMASH_PREFETCH_WINDOW=0
// (a restore must not bring back the next case's page). A 4 MiB block holds
// one path every 16 pages; the files, directories and links the calls need
// are made first, through other strings. Once the whole block is COMPRESSED
// (smash_page_info), each call is made once, with its own path, and the
// path's page is checked to be compressed immediately before the call: a
// case whose page is not fails, it does not pass. Three paths start 20 bytes
// before the end of their page: glibc's opendir() reads a name's first byte
// itself, so only a name that goes on into a second page fails there. The
// last two cases are a socket's path, inside the address of bind() and
// connect(): connect() had no wrapper at all.
//
// Before the fix every one of these calls failed with errno 14, except
// statfs, statfs64 and utimensat, whose wrappers read the path already, and
// bind(), which retried for its address.
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

extern "C" int __open_2(const char*, int);
extern "C" int __open64_2(const char*, int);
extern "C" int __openat_2(int, const char*, int);
extern "C" int __openat64_2(int, const char*, int);

namespace {
constexpr size_t kBytes = 8u << 20;
constexpr size_t kStride = 16 * 4096;
constexpr int kSlots = static_cast<int>(kBytes / kStride);
using PageInfoFn = int (*)(const void*, int*, int*, int*);
PageInfoFn page_info;
char* g_block;
std::string g_dir;
int g_failures = 0, g_cases = 0;

std::string nameOf(int i) { return g_dir + "/n" + std::to_string(i); }
// Slots 10 (opendir), 64 and 65 start 20 bytes before a page's end.
bool straddles(int i) { return i == 10 || i == 64 || i == 65; }
char* slot(int i) { return g_block + static_cast<size_t>(i) * kStride + (straddles(i) ? 4096 - 20 : 100); }

int state(const void* p) {
    int st = 0, cold = 0, rc = 0;
    return page_info(p, &st, &cold, &rc) == 0 ? st : -1;
}

// The path of slot i, whose page must still be compressed.
const char* cold(const char* what, int i) {
    if (state(slot(i)) != 2 || (straddles(i) && state(slot(i) + 20) != 2)) {
        fprintf(stderr, "FAIL [%s]: the page of path %d is not compressed before the call (state %d)\n", what, i,
                state(slot(i)));
        ++g_failures;
    }
    return slot(i);
}

void check(const char* what, bool ok) {
    ++g_cases;
    if (!ok) {
        fprintf(stderr, "FAIL [%s]: errno=%d (%s)\n", what, errno, strerror(errno));
        ++g_failures;
    }
}
// A call that may fail for its own reasons (no xattr support), never EFAULT.
void checkNotEfault(const char* what, long r) {
    ++g_cases;
    if (r == -1 && errno == EFAULT) {
        fprintf(stderr, "FAIL [%s]: errno=14 (Bad address)\n", what);
        ++g_failures;
    }
}

void touchFile(const std::string& p) {
    const int fd = open(p.c_str(), O_CREAT | O_WRONLY, 0600);
    if (fd < 0 || write(fd, "0123456789abcdef", 16) != 16) { perror(p.c_str()); exit(1); }
    close(fd);
}
}  // namespace

int main() {
    page_info = reinterpret_cast<PageInfoFn>(dlsym(RTLD_DEFAULT, "smash_page_info"));
    if (!page_info) {
        fprintf(stderr, "FAIL: libsmash is not preloaded (no smash_page_info)\n");
        return 1;
    }
    std::thread([] { free(malloc(64)); }).join();
    char tmpl[] = "/tmp/smash_path_efault.XXXXXX";
    if (!mkdtemp(tmpl)) { perror("mkdtemp"); return 1; }
    g_dir = tmpl;

    // What exists before the calls: F a file, D a directory, L a symlink,
    // '-' nothing (the call creates it, or the string is only a link target).
    static const char kKind[kSlots + 1] =
        "FFFFFF-FFFD--FFFFFFFFFF-F-----F-"   // 0..31
        "F-F-FFFFLLFFFFFFDD--------------"   // 32..63
        "FF------------------------------"   // 64..95
        "--------------------------------";   // 96..127
    for (int i = 0; i < kSlots; ++i) {
        if (kKind[i] == 'F') touchFile(nameOf(i));
        else if (kKind[i] == 'D') { if (mkdir(nameOf(i).c_str(), 0700) != 0) { perror("mkdir"); return 1; } }
        else if (kKind[i] == 'L') { if (symlink("target", nameOf(i).c_str()) != 0) { perror("symlink"); return 1; } }
    }
    const std::string warm_file = g_dir + "/warm";
    touchFile(warm_file);

    g_block = static_cast<char*>(malloc(kBytes));
    if (!g_block) { fprintf(stderr, "FAIL: malloc\n"); return 1; }
    for (size_t off = 0; off < kBytes; off += 64) memcpy(g_block + off, &off, sizeof(off));
    for (int i = 0; i < kSlots; ++i) snprintf(slot(i), 256, "%s", nameOf(i).c_str());
    snprintf(slot(62), 256, "user.smash_test");
    // A socket's path is in the address the kernel copies: two copies of one
    // sockaddr_un, for bind() and for connect().
    struct sockaddr_un sun {};
    sun.sun_family = AF_UNIX;
    snprintf(sun.sun_path, sizeof(sun.sun_path), "%s/sock", g_dir.c_str());
    memcpy(slot(71), &sun, sizeof(sun));
    memcpy(slot(72), &sun, sizeof(sun));

    bool compressed = false;
    for (int t = 0; t < 400 && !compressed; ++t) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        compressed = true;
        for (size_t off = 0; off < kBytes; off += 4096)
            if (state(g_block + off) != 2) { compressed = false; break; }
    }
    if (!compressed) {
        fprintf(stderr, "FAIL: the block was not compressed in 20 s\n");
        return 1;
    }

    int fd;
    char buf[256];
    struct stat st;
    struct stat64 st64;
    struct statx stx;
    struct statfs sfs;
    struct statvfs svfs;
#define OPENED(what, expr) do { const char* w = (what); fd = (expr); check(w, fd >= 0); if (fd >= 0) close(fd); } while (0)
    OPENED("open", open(cold("open", 0), O_RDONLY));
    OPENED("open64", open64(cold("open64", 1), O_RDONLY));
    OPENED("openat", openat(AT_FDCWD, cold("openat", 2), O_RDONLY));
    OPENED("openat64", openat64(AT_FDCWD, cold("openat64", 3), O_RDONLY));
    OPENED("__open_2", __open_2(cold("__open_2", 4), O_RDONLY));
    OPENED("__openat_2", __openat_2(AT_FDCWD, cold("__openat_2", 5), O_RDONLY));
    OPENED("creat", creat(cold("creat", 6), 0600));
    {
        FILE* f = fopen(cold("fopen", 7), "r");
        check("fopen", f != nullptr);
        if (f) fclose(f);
        f = fopen64(cold("fopen64", 8), "r");
        check("fopen64", f != nullptr);
        if (f) fclose(f);
        f = fopen(warm_file.c_str(), "r");
        FILE* g = f ? freopen(cold("freopen", 9), "r", f) : nullptr;
        check("freopen", g != nullptr);
        if (g) fclose(g);
        DIR* d = opendir(cold("opendir", 10));
        check("opendir", d != nullptr);
        if (d) closedir(d);
    }
    check("mkdir", mkdir(cold("mkdir", 11), 0700) == 0);
    check("mkdirat", mkdirat(AT_FDCWD, cold("mkdirat", 12), 0700) == 0);
    check("access", access(cold("access", 13), R_OK) == 0);
    check("faccessat", faccessat(AT_FDCWD, cold("faccessat", 14), R_OK, 0) == 0);
    check("chmod", chmod(cold("chmod", 15), 0600) == 0);
    check("fchmodat", fchmodat(AT_FDCWD, cold("fchmodat", 16), 0600, 0) == 0);
    check("chown", chown(cold("chown", 17), static_cast<uid_t>(-1), static_cast<gid_t>(-1)) == 0);
    check("lchown", lchown(cold("lchown", 18), static_cast<uid_t>(-1), static_cast<gid_t>(-1)) == 0);
    check("fchownat", fchownat(AT_FDCWD, cold("fchownat", 19), static_cast<uid_t>(-1), static_cast<gid_t>(-1), 0) == 0);
    check("truncate", truncate(cold("truncate", 20), 8) == 0);
    check("truncate64", truncate64(cold("truncate64", 21), 8) == 0);
    check("link", link(cold("link", 22), cold("link", 23)) == 0);
    check("linkat", linkat(AT_FDCWD, cold("linkat", 24), AT_FDCWD, cold("linkat", 25), 0) == 0);
    check("symlink", symlink(cold("symlink", 26), cold("symlink", 27)) == 0);
    check("symlinkat", symlinkat(cold("symlinkat", 28), AT_FDCWD, cold("symlinkat", 29)) == 0);
    check("rename", rename(cold("rename", 30), cold("rename", 31)) == 0);
    check("renameat", renameat(AT_FDCWD, cold("renameat", 32), AT_FDCWD, cold("renameat", 33)) == 0);
    check("renameat2", renameat2(AT_FDCWD, cold("renameat2", 34), AT_FDCWD, cold("renameat2", 35), 0) == 0);
    check("stat", stat(cold("stat", 36), &st) == 0);
    check("lstat", lstat(cold("lstat", 37), &st) == 0);
    check("fstatat", fstatat(AT_FDCWD, cold("fstatat", 38), &st, 0) == 0);
    check("statx", statx(AT_FDCWD, cold("statx", 39), 0, STATX_SIZE, &stx) == 0);
    check("readlink", readlink(cold("readlink", 40), buf, sizeof(buf)) > 0);
    check("readlinkat", readlinkat(AT_FDCWD, cold("readlinkat", 41), buf, sizeof(buf)) > 0);
    check("statfs", statfs(cold("statfs", 42), &sfs) == 0);
    check("statvfs", statvfs(cold("statvfs", 43), &svfs) == 0);
    check("utimensat", utimensat(AT_FDCWD, cold("utimensat", 44), nullptr, 0) == 0);
    checkNotEfault("getxattr", getxattr(cold("getxattr", 45), "user.smash_test", buf, sizeof(buf)));
    checkNotEfault("listxattr", listxattr(cold("listxattr", 46), buf, sizeof(buf)));
    check("unlink", unlink(cold("unlink", 47)) == 0);
    check("rmdir", rmdir(cold("rmdir", 48)) == 0);
    check("unlinkat", unlinkat(AT_FDCWD, cold("unlinkat", 49), AT_REMOVEDIR) == 0);
    // Two more ways into the same wrappers' aliases, on paths made above.
    check("stat64", stat64(cold("stat64", 50), &st64) == -1 && errno == ENOENT);
    check("lstat64", lstat64(cold("lstat64", 51), &st64) == -1 && errno == ENOENT);
    check("fstatat64", fstatat64(AT_FDCWD, cold("fstatat64", 52), &st64, 0) == -1 && errno == ENOENT);
    check("__open64_2", __open64_2(cold("__open64_2", 53), O_RDONLY) == -1 && errno == ENOENT);
    check("__openat64_2", __openat64_2(AT_FDCWD, cold("__openat64_2", 54), O_RDONLY) == -1 && errno == ENOENT);
    check("creat64", (fd = creat64(cold("creat64", 55), 0600)) >= 0);
    if (fd >= 0) close(fd);
    check("remove", remove(cold("remove", 56)) == -1 && errno == ENOENT);
    check("llistxattr", llistxattr(cold("llistxattr", 57), buf, sizeof(buf)) == -1 && errno == ENOENT);
    check("lgetxattr", lgetxattr(cold("lgetxattr", 58), "user.smash_test", buf, sizeof(buf)) == -1 && errno == ENOENT);
    check("statfs64", statfs64(cold("statfs64", 59), reinterpret_cast<struct statfs64*>(&sfs)) == -1 && errno == ENOENT);
    check("chdir", chdir(cold("chdir", 60)) == -1 && errno == ENOENT);
    // An attribute's name, with the path in memory.
    checkNotEfault("getxattr name", getxattr(warm_file.c_str(), cold("getxattr name", 62), buf, sizeof(buf)));
    // Paths that go on into a second page.
    OPENED("open, two pages", open(cold("open, two pages", 64), O_RDONLY));
    check("rename, two pages", rename(cold("rename, two pages", 65), cold("rename, two pages", 66)) == 0);
    // The mode of a created file reaches the kernel through the wrapper.
    {
        const mode_t um = umask(0);
        struct Case { const char* what; int idx; mode_t mode; int which; } cases[] = {
            {"open O_CREAT", 67, 0640, 0}, {"open64 O_CREAT", 68, 0604, 1},
            {"openat O_CREAT", 69, 0660, 2}, {"openat64 O_CREAT", 70, 0606, 3}};
        for (const Case& c : cases) {
            const char* p = cold(c.what, c.idx);
            const int fl = O_CREAT | O_WRONLY | O_EXCL;
            fd = c.which == 0 ? open(p, fl, c.mode) : c.which == 1 ? open64(p, fl, c.mode)
               : c.which == 2 ? openat(AT_FDCWD, p, fl, c.mode) : openat64(AT_FDCWD, p, fl, c.mode);
            const bool ok = fd >= 0 && fstat(fd, &st) == 0 && (st.st_mode & 07777) == c.mode;
            if (fd >= 0 && !ok) fprintf(stderr, "  [%s]: mode %o, expected %o\n", c.what, st.st_mode & 07777, c.mode);
            check(c.what, ok);
            if (fd >= 0) close(fd);
        }
        umask(um);
    }

    {
        const int ls = socket(AF_UNIX, SOCK_STREAM, 0), cs = socket(AF_UNIX, SOCK_STREAM, 0);
        check("bind", bind(ls, reinterpret_cast<const struct sockaddr*>(cold("bind", 71)), sizeof(sun)) == 0);
        const bool listening = listen(ls, 1) == 0;
        check("connect", listening &&
              connect(cs, reinterpret_cast<const struct sockaddr*>(cold("connect", 72)), sizeof(sun)) == 0);
        close(ls);
        close(cs);
    }

    const std::string rm = "rm -rf '" + g_dir + "'";
    if (system(rm.c_str()) != 0) fprintf(stderr, "note: could not remove %s\n", g_dir.c_str());
    fprintf(stderr, "path_efault_test: %d calls with a path on a compressed page, %d failed\n", g_cases, g_failures);
    if (g_failures) return 1;
    fprintf(stderr, "path_efault_test: PASS\n");
    return 0;
}
