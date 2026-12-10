// smash/smash.h - Public API for Smash compression-aware allocator
//
// Smash works as a transparent malloc replacement via alloc8 interposition.
// This header provides optional application-level hints for advanced usage.
#pragma once

#ifdef __cplusplus
#include <cstddef>
#include <cstdint>
#else
#include <stddef.h>
#include <stdint.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Allocate `size` bytes whose physical pages are bound to NUMA node `numa`.
// The result is an ordinary heap block: free() it, realloc() it, and query it
// with malloc_usable_size() as usual.
//
// Policy: MPOL_BIND | MPOL_F_STATIC_NODES (strict). Pages come only from
// `numa`. If that node runs out of memory the kernel reclaims or OOM-kills
// instead of spilling onto another node. Pages are placed lazily on first
// touch, so node exhaustion shows up then, not as a NULL return.
//
// Blocks are rounded up to whole pages (size 0 gives one page, as malloc(0)
// gives a block), so use this for buffers, not small objects. They come from
// a per-node arena inside smash's heap region, and
// smash compresses their cold pages. On a host with two or more memory nodes,
// each node's pages are compressed by threads pinned to that node's CPUs,
// using working memory on the node, and the compressed copies are stored on
// the node (SMASH_NUMA_COMPRESSOR=0 turns this off). A page read or written
// again is decompressed on the accessing thread and placed back on `numa`.
// If the region is exhausted, the block is a separate bound mapping that is
// not compressed. realloc() returns an unbound block; to grow while staying
// on the node, use malloc_numa + memcpy + free.
//
// Returns NULL with errno set:
//   EINVAL  `numa` is not an online node with memory in this process's cpuset
//   ENOMEM  the mapping failed, or `size` (in pages) is too large to map
//   EPERM / ENOSYS  the kernel or a seccomp filter refused mbind
//   ENOTSUP under SMASH_PASSTHROUGH=1 or SMASH_MODE=compress_only
// Without NUMA (macOS), node 0 is a plain malloc and any other node is EINVAL.
void* malloc_numa(uint32_t numa, size_t size);

// malloc_numa() with an alignment guarantee: the returned address is a
// multiple of `aligned`, which must be a power of two. Everything else — the
// binding policy, page rounding, compression, free()/realloc() semantics and
// the error codes — is exactly as for malloc_numa, plus:
//
//   EINVAL  `aligned` is zero or not a power of two
//
// An alignment below the page size is raised to one page, since node blocks
// are page-granular either way, so the smallest alignment this can return is
// the page size and never less than what malloc_numa already gives.
//
// Inside the node arena the block is aligned by over-allocating and returning
// the unused head and tail to that node's own free runs, so the excess stays
// available to the same node and no binding leaks into ordinary allocations.
// Cost: up to `aligned` minus one page of arena space held transiently, and
// fragmentation of the node's arena in the usual way. When the arena cannot
// serve it, the block is a separate bound mapping trimmed to alignment — and,
// as with malloc_numa, that fallback is never compressed.
void* malloc_numa_aligned(uint32_t numa, size_t size, size_t aligned);

// Hint that a region has gone cold: the caller is done with it for now.
// Every page lying wholly inside [ptr, ptr+size) skips the rest of its cold
// wait, so it is compressed about two compressor ticks (seconds) later
// instead of after the cold timeout. Give the hint after the last write: an
// access before the hint, even one the compressor has not seen yet, does
// not undo it; an access after it does, as for any page. What decides
// whether a cold page is compressed still decides (the read check, the
// ratio and cost gates, the back-off of a page that keeps coming back and
// the refault budget's floor), so this is no guarantee. Pages outside
// smash's arena are ignored, and so is the call while compression is
// switched off (smash_disable).
void smash_hint_cold(void* ptr, size_t size);

// Hint that a region is about to be used. Every page overlapping
// [ptr, ptr+size) starts its cold wait again, and the compressed ones are
// decompressed now, on the calling thread, instead of at first access: the
// call costs what those faults would have cost. They are not faults,
// though: none is counted (statistics, SMASH_MAX_FAULT_RATE, the watchdog)
// and no page backs off, so a region can be hinted cold and hot in turn. A
// pending cold hint for the range is dropped.
void smash_hint_hot(void* ptr, size_t size);

// Process-wide compression statistics, as of the call. Returns 0, or -1 if
// smash has no compressor in this process (not preloaded, or switched off
// at startup). The call walks the pages in use (a bitmap and a byte per
// live page): about a quarter of a millisecond per GiB of heap.
struct SmashStats {
    unsigned long long managed_bytes;      // memory in pages smash manages now
    unsigned long long compressed_pages;   // pages compressed, their memory released, now
    unsigned long long compressed_bytes;   // their uncompressed size
    unsigned long long stored_bytes;       // bytes the compressed copies take, those of
                                           // pages still awaiting release included
    unsigned long long compressions;       // pages compressed and kept, since start
    unsigned long long decompress_faults;  // accesses that decompressed a page, since start
};

int smash_get_stats(struct SmashStats* stats);

// ── Fail-open kill switch ────────────────────────────────────────────────────
// smash_disable(): stop compressing and return the process to an inert state.
// Every compressed page is decompressed back in place, every protection smash
// applied (PROT_READ monitoring, PROT_NONE, uffd write-protect) is removed,
// and Phase 1/2/3 stop. The allocator itself keeps serving malloc/free (it
// owns the live objects); it just never induces a fault again. Blocks until
// the drain completes (up to 30 s). Returns 0 = inert, 1 = still draining at
// the timeout (the drain continues in the background), -1 = no compressor.
// Same effect as SMASH_DISABLE_SIGNAL / a SMASH_CONTROL_FILE "disable", and
// what the watchdog does when it trips.
int smash_disable(void);

// smash_enable(): resume compression (cold streaks restart from zero).
// Returns 0 = enabled, 1 = timeout, -1 = no compressor.
int smash_enable(void);

struct SmashSafetyStatus {
    int disabled;                       // kill switch engaged
    int inert;                          // ... and the drain has finished
    unsigned long long compressed_pages;    // COMPRESSED + shadow pages now
    unsigned long long reclaimed_pages;     // of which reclaimed (COMPRESSED: memory dropped)
    unsigned long long faults;              // smash faults served since start
    unsigned long long decompress_faults;   // of which decompressed a page
    unsigned long long decompress_failures; // short decompressions (data loss)
    unsigned long long watchdog_trips;
    unsigned cold_floor_ticks;          // effective cold threshold now
    unsigned slo_multiplier_x256;       // SMASH_MAX_FAULT_RATE scale (256 = 1x)
    unsigned long long fault_rate;      // decompress faults/s, last tick
    unsigned long long fault_p99_us;    // fault-service p99, last tick (needs SMASH_WATCHDOG_P99_US)
    char reason[128];                   // why it was last disabled
};

// Fill *st. Returns 0, or -1 if smash has no compressor in this process.
int smash_safety_status(struct SmashSafetyStatus* st);

#ifdef __cplusplus
}
#endif
