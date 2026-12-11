// smash/src/util/log_sink.h - one convention for every smash output file
//
// smash writes two kinds of files, and several processes can share one
// configuration: a fork child (Redis BGSAVE) inherits the parent's memory and
// fds, and a helper that inherits LD_PRELOAD (sh, redis-cli, an exec'd copy
// of the program) reads the same environment. Neither kind may let one
// process overwrite another's data:
//
//   * Append sinks (SMASH_PRESSURE_LOG, SMASH_REPORT=path): opened with
//     O_APPEND, never O_TRUNC; every record is ONE write(2) and carries
//     pid=. Any number of processes (and both of these sinks) can share a
//     path: the kernel positions each write at the end of the file, so
//     records interleave whole and are never overwritten.
//
//   * Snapshot sinks (SMASH_METRICS_FILE, SMASH_OBSERVE_REPORT): the whole
//     file is replaced (temp + rename) on every write, so a second writer
//     would silently replace the first one's data. A path without "%p"
//     belongs to the first process that writes it (an flock on
//     "<path>.lock", held for the process's lifetime and not inherited
//     across exec); every other process -- fork children included --
//     writes "<path>.<pid>" instead. A path with "%p" is per-process anyway.
//
// In every path "%p" expands to the pid. A snapshot or cache file
// (SMASH_METRICS_FILE, SMASH_OBSERVE_REPORT, SMASH_CALIBRATION_FILE,
// SMASH_PROFILE_FILE) configured to the same path as another sink is
// refused with a warning: its rename would destroy the other sink's
// records. Paths are compared textually after "%p" expansion.
//
// Allocation-free: stack buffers, getenv, raw open/flock/write.
#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include "safe_printf.h"

namespace smash::logsink {

// Expand "%p" to the pid. Returns false if the result does not fit.
inline bool expandPid(const char* in, char* out, size_t cap) {
    size_t o = 0;
    for (const char* c = in; *c; ++c) {
        if (c[0] == '%' && c[1] == 'p') {
            int n = smash::safe_snprintf(out + o, cap - o, "%d", static_cast<int>(getpid()));
            if (n < 0 || o + static_cast<size_t>(n) >= cap) return false;
            o += static_cast<size_t>(n);
            ++c;
        } else {
            if (o + 1 >= cap) return false;
            out[o++] = *c;
        }
    }
    if (o >= cap) return false;
    out[o] = 0;
    return true;
}

// Values that name a stream (or "off") rather than a file.
inline bool notAFile(const char* v) {
    return !v || !*v || std::strcmp(v, "stderr") == 0 || std::strcmp(v, "1") == 0 ||
           std::strcmp(v, "0") == 0;
}

inline constexpr const char* kSinkVars[] = {
    "SMASH_PRESSURE_LOG", "SMASH_REPORT",           "SMASH_METRICS_FILE",
    "SMASH_OBSERVE_REPORT", "SMASH_CALIBRATION_FILE", "SMASH_PROFILE_FILE",
};

// The other sink variable configured to the same file as `path` (the value
// of `self_var`), or nullptr. Reads the environment: call at init.
inline const char* sharedWith(const char* self_var, const char* path) {
    if (notAFile(path)) return nullptr;
    char a[1024], b[1024];
    if (!expandPid(path, a, sizeof(a))) return nullptr;
    for (const char* var : kSinkVars) {
        if (std::strcmp(var, self_var) == 0) continue;
        const char* o = std::getenv(var);
        if (notAFile(o) || !expandPid(o, b, sizeof(b))) continue;
        if (std::strcmp(a, b) == 0) return var;
    }
    return nullptr;
}

// For a snapshot/cache sink: true (after a one-line warning) if it shares
// its path with another sink and must therefore stay off.
inline bool refuseShared(const char* self_var, const char* path) {
    const char* other = sharedWith(self_var, path);
    if (!other) return false;
    char m[256];
    int n = smash::safe_snprintf(m, sizeof(m),
        "[smash] %s: same path as %s; %s disabled (it replaces the whole file and "
        "would destroy %s's records)\n", self_var, other, self_var, other);
    if (n > 0) (void)!write(2, m, static_cast<size_t>(n) < sizeof(m) ? static_cast<size_t>(n) : sizeof(m) - 1);
    return true;
}

// Ownership of a snapshot sink path (see the header comment).
struct SnapshotClaim {
    int lock_fd = -1;
    int pid = 0;        // process the claim was decided in (0 = not yet)
    bool owner = false;
};

// The file this process writes a snapshot of `tmpl` to: the expanded path
// if it contains "%p" or this process owns it, else "<path>.<pid>".
inline bool snapshotPath(const char* tmpl, SnapshotClaim& c, char* out, size_t cap) {
    if (!expandPid(tmpl, out, cap)) return false;
    if (std::strstr(tmpl, "%p")) return true;
    const int me = static_cast<int>(getpid());
    if (c.pid != me) {
        // First snapshot in this process. A fork child arrives here holding
        // the parent's lock fd; closing our copy leaves the parent's lock in
        // place (flock locks belong to the shared open file description).
        if (c.lock_fd >= 0) close(c.lock_fd);
        c.lock_fd = -1;
        c.pid = me;
        c.owner = true;  // no lock possible (path too long, open fails): legacy behaviour
        char lp[1100];
        int n = smash::safe_snprintf(lp, sizeof(lp), "%s.lock", out);
        if (n > 0 && static_cast<size_t>(n) < sizeof(lp)) {
            int fd = open(lp, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
            if (fd >= 0) {
                if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
                    c.lock_fd = fd;
                } else {
                    if (errno == EWOULDBLOCK) c.owner = false;
                    close(fd);
                }
            }
        }
    }
    if (c.owner) return true;
    const size_t len = std::strlen(out);
    int n = smash::safe_snprintf(out + len, cap - len, ".%d", me);
    return n > 0 && len + static_cast<size_t>(n) < cap;
}

}  // namespace smash::logsink
