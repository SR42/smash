// smash/src/util/retention_trace.h - per-page lifecycle trace for offline
// retention-policy simulation (tools/retention_sim/).
//
// Measurement only. Compiled in only with -DSMASH_RETENTION_TRACE=ON (CMake),
// and then active only when SMASH_RETENTION_TRACE_OUT=<path> is set (%p is
// replaced by the pid). Never enable it in production: every event costs one
// clock_gettime and a 24-byte store, and a compression also hashes the page.
//
// Events go into one MAP_NORESERVE array (claimed with a relaxed fetch_add,
// so the fault handler can append: async-signal-safe, no locks, no malloc)
// and the coordinator appends what was recorded since its last dump to the
// output file once a tick, and once more in stop().
//
// Record layout (little-endian, 24 bytes):
//   u32 t_ms     ms since the trace started (CLOCK_MONOTONIC)
//   u32 page     page index in the VmRegion
//   u8  type     see Type
//   u8  idle     kCompress: cold_count_ at compression (ticks since the last
//                access the compressor saw); kWrite: cold_count_ before the
//                reset (ticks since the previous access it saw)
//   u16 bucket   kCompress: arena * 128 + bucket (0xffff = no span)
//   u32 blob     kCompress: blob bytes charged by the store (0 = zero page)
//   u32 hash     kCompress: 32-bit hash of the snapshot (free slots zeroed)
//   u32 aux      kCompress: codec time in us; kRefault*: ticks spent COMPRESSED
#pragma once

#ifdef SMASH_RETENTION_TRACE
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#include "raw_syscall.h"
#endif

namespace smash::rtrace {

// Raw system calls on Linux: libsmash interposes mmap / madvise / write
// (external-mapping tracking, the syscall guard), and the trace buffer must
// be neither tracked nor compressed.
inline void* rawMap(size_t len) {
#ifdef __linux__
    return reinterpret_cast<void*>(mapSyscall(SYS_mmap, nullptr, len, PROT_READ | PROT_WRITE,
                                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
#else
    return mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
#endif
}
inline void rawDiscard(void* p, size_t len) {
#ifdef __linux__
    mapSyscall(SYS_madvise, p, len, MADV_DONTNEED);
#else
    madvise(p, len, MADV_DONTNEED);
#endif
}
inline ssize_t rawWrite(int fd, const void* p, size_t len) {
#ifdef __linux__
    return syscall(SYS_write, fd, p, len);
#else
    return ::write(fd, p, len);
#endif
}

enum Type : uint8_t {
    kCompress = 1,      // page entered COMPRESSED / COMPRESSED_SHADOW
    kRefaultRead = 2,   // decompress fault, read access
    kRefaultWrite = 3,  // decompress fault, write access
    kPrefetch = 4,      // restored as a fault's neighbour (no access)
    kShadowDiscard = 5, // shadow blob dropped (page written before reclaim)
    kRestored = 6,      // left the compressed state through another path
    kFreed = 7,         // page released (EMPTY) while compressed
    kWrite = 8,         // Phase 1 saw an access on a resident traced page
    kFreedResident = 9, // traced resident page released (EMPTY)
};

struct Event {
    uint32_t t_ms;
    uint32_t page;
    uint8_t type;
    uint8_t idle;
    uint16_t bucket;
    uint32_t blob;
    uint32_t hash;
    uint32_t aux;
};
static_assert(sizeof(Event) == 24, "trace record is 24 bytes");

struct State {
    Event* ev = nullptr;
    size_t cap = 0;
    std::atomic<size_t> n{0};
    size_t dumped = 0;
    uint64_t t0_ns = 0;
    int fd = -1;
    uint8_t* traced = nullptr;  // per page: 1 once it has been compressed
    size_t npages = 0;
    bool on = false;
};
inline State g;

inline uint64_t nowNs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

inline void init(size_t npages) {
    if (g.on) return;
    const char* out = std::getenv("SMASH_RETENTION_TRACE_OUT");
    if (!out || !*out) return;
    char path[512];
    size_t k = 0;
    for (const char* c = out; *c && k + 12 < sizeof(path); ++c) {
        if (c[0] == '%' && c[1] == 'p') {
            char num[16];
            int m = 0;
            int pid = static_cast<int>(getpid());
            do { num[m++] = static_cast<char>('0' + pid % 10); pid /= 10; } while (pid);
            while (m) path[k++] = num[--m];
            ++c;
        } else {
            path[k++] = *c;
        }
    }
    path[k] = 0;
    g.fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (g.fd < 0) return;
    g.cap = size_t{1} << 27;  // 128 M events, 3 GiB of reserved address space
    void* p = rawMap(g.cap * sizeof(Event));
    void* q = rawMap(npages);
    if (p == MAP_FAILED || q == MAP_FAILED) return;
    g.ev = static_cast<Event*>(p);
    g.traced = static_cast<uint8_t*>(q);
    g.npages = npages;
    g.t0_ns = nowNs();
    g.on = true;
}

inline bool on() { return g.on; }

inline void rec(Type type, size_t page, uint8_t idle, uint16_t bucket, uint32_t blob,
                uint32_t hash, uint32_t aux) {
    const size_t i = g.n.fetch_add(1, std::memory_order_relaxed);
    if (i >= g.cap) return;
    g.ev[i] = Event{static_cast<uint32_t>((nowNs() - g.t0_ns) / 1000000ull),
                    static_cast<uint32_t>(page), type, idle, bucket, blob, hash, aux};
}

inline uint32_t hashPage(const void* p, size_t len) {
    const uint64_t* w = static_cast<const uint64_t*>(p);
    uint64_t h = 0x9e3779b97f4a7c15ull;
    for (size_t i = 0; i < len / 8; ++i) {
        h ^= w[i] + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    return static_cast<uint32_t>(h);
}

inline void onCompress(size_t page, uint8_t idle, uint16_t bucket, uint32_t blob,
                       const void* snapshot, size_t len, uint32_t codec_us) {
    if (!g.on || page >= g.npages) return;
    g.traced[page] = 1;
    rec(kCompress, page, idle, bucket, blob, hashPage(snapshot, len), codec_us);
}

// kind: pstats::Exit value (kRefaultRead=0, kRefaultWrite, kShadowDiscard,
// kPrefetch, kRestored, kFreed).
inline void onExit(size_t page, int kind, uint32_t comp_ticks) {
    if (!g.on || page >= g.npages) return;
    static constexpr Type kMap[6] = {kRefaultRead, kRefaultWrite, kShadowDiscard,
                                     kPrefetch, kRestored, kFreed};
    if (kind < 0 || kind >= 6) return;
    if (kMap[kind] == kFreed) g.traced[page] = 0;
    rec(kMap[kind], page, 0, 0xffff, 0, 0, comp_ticks);
}

// Phase 1 saw an access on a resident page: recorded only for pages that
// have been compressed at least once (never-compressed pages are hot under
// every policy the simulator replays) and only at the start of an access
// run (idle > 0), so a page written every tick costs nothing.
inline void onAccess(size_t page, uint8_t idle_before) {
    if (!g.on || page >= g.npages || !g.traced[page] || idle_before == 0) return;
    rec(kWrite, page, idle_before, 0xffff, 0, 0, 0);
}

inline void onFreeResident(size_t page) {
    if (!g.on || page >= g.npages || !g.traced[page]) return;
    g.traced[page] = 0;
    rec(kFreedResident, page, 0, 0xffff, 0, 0, 0);
}

inline void writeAll(const char* p, size_t len) {
    while (len) {
        ssize_t w = rawWrite(g.fd, p, len);
        if (w <= 0) return;
        p += w;
        len -= static_cast<size_t>(w);
    }
}

// Coordinator, once a tick. A slot is claimed before it is filled, so the
// newest 256 records stay for the next dump.
inline void dump(bool final_dump) {
    if (!g.on) return;
    size_t n = g.n.load(std::memory_order_acquire);
    if (n > g.cap) n = g.cap;
    if (!final_dump) {
        if (n < g.dumped + 256) return;
        n -= 256;
    }
    if (n <= g.dumped) return;
    writeAll(reinterpret_cast<const char*>(g.ev + g.dumped), (n - g.dumped) * sizeof(Event));
    // Give the written records' pages back so the trace does not inflate RSS.
    const uintptr_t lo = (reinterpret_cast<uintptr_t>(g.ev + g.dumped) + 4095) & ~uintptr_t{4095};
    const uintptr_t hi = reinterpret_cast<uintptr_t>(g.ev + n) & ~uintptr_t{4095};
    if (hi > lo) rawDiscard(reinterpret_cast<void*>(lo), hi - lo);
    g.dumped = n;
}

}  // namespace smash::rtrace
#endif  // SMASH_RETENTION_TRACE
