// smash/src/compress/compress_store.h - Storage for compressed page blobs
//
// Backed by its own mmap regions (NOT VmRegion — avoids recursive compression).
// Exact-size bump allocator with 16-byte alignment.  No power-of-2 rounding.
// Freed slots go on per-region segregated free lists (one per 16-byte size,
// see kFreeBins), so reusing one costs O(1) however many slots are free.
// Sharded by page index to reduce lock contention across compressor workers.
//
// Region reclamation: each region tracks live bytes.  When live_bytes drops
// to zero the region's data pages are decommitted (MADV_FREE_REUSABLE on
// macOS, MADV_DONTNEED on Linux), releasing physical memory back to the OS
// while keeping the virtual mapping.  If the region is reused, the OS
// zero-fills on access and the bump allocator is reset.
//
// Partial reclamation: per-page live-blob counts let trim() (once per
// compressor tick) return individual pages whose blobs have all been freed,
// so a mostly-drained region does not keep its freed bytes resident.
//
// trim() works in short chunks and hands the shard lock to waiting threads
// between them (see trim()); SMASH_TRIM_HANDOFF=0 restores the single hold
// per shard.
#pragma once

#include "smash/config.h"
#include "../vm/platform_mem.h"
#include "../util/spinlock.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#ifdef SMASH_STORE_TEST_HOOKS
#include <cstdio>
#endif
#if !defined(_WIN32)
#include <sys/mman.h>
#include <unistd.h>
#include <time.h>
#include <sched.h>
#endif

namespace smash {

class CompressStore {
    // Pin mode for CompressStore regions — prevents the kernel from evicting
    // compressed blobs under cgroup memory pressure.  Without pinning, a
    // cgroup MemoryHigh cap pushes CompressStore pages into swap, and
    // decompression then requires swap-in + decompress (double-fault latency).
    //
    // Modes:
    //   kOff       — no pinning (default when not under cgroup pressure)
    //   kMlock     — mlock() each region; hard pin, immune to reclaim
    //   kWillNeed  — madvise(MADV_WILLNEED) after each store(); soft hint
    enum class PinMode : uint8_t { kOff = 0, kMlock = 1, kWillNeed = 2 };

    PinMode pin_mode_ = PinMode::kOff;

    static PinMode detectPinMode() {
        const char* v = std::getenv("SMASH_MLOCK_STORE");
        if (v) {
            if (v[0] == '0') return PinMode::kOff;
            if (v[0] == '2') return PinMode::kWillNeed;
            return PinMode::kMlock;  // "1" or any truthy value
        }
        return PinMode::kOff;
    }

    // In-band free-slot header.  When a blob is released we overwrite the
    // first 16 bytes with this header and link the slot into its region's
    // free list.  Future allocations check the free list first before
    // bumping the offset, so re-tier (release-then-allocate within the same
    // shard) reuses the freed slot in place instead of growing the region.
    //
    // Without this, LZ4 → zstd-9 upgrades on memcached produced ~80 MB
    // of stranded LZ4 regions that couldn't drain (a few stranger pages
    // per region kept live_bytes > 0).  See TIERED_RECOMPRESSION.md.
    //
    // Sized to fit within the 16-byte minimum alignment of every blob.
    struct FreeNode {
        uint32_t size;          // slot size in bytes (incl. this header)
        uint32_t next_offset;   // offset of next free slot within region, 0 = end
    };
    static_assert(sizeof(FreeNode) <= 16, "FreeNode must fit minimum-alignment slot");

    static constexpr size_t kRegionSize = 16 * 1024 * 1024;  // 16MB per region

    // Free slots are kept in segregated lists by size, one per 16-byte size
    // (16 .. 4096 B) plus one overflow list for larger slots. A single
    // first-fit list walked every free slot of a region on a miss: under
    // recompression churn (Unbound: each heap page compressed ~3 times in a
    // 150 s Zipf phase) a region held tens of thousands of small free slots,
    // and the walk, a chain of cache-missing loads, was 45% of the process's
    // CPU, with fault-path releases waiting on the shard lock meanwhile.
    // Now an allocation takes the head of the smallest non-empty bin that
    // fits (bitmap scan), so its cost does not depend on how many slots are
    // free.
    static constexpr size_t kFreeBinShift = 4;
    static constexpr size_t kFreeExactBins = 4096 >> kFreeBinShift;     // bins 1..256: exact sizes
    static constexpr size_t kFreeBins = kFreeExactBins + 2;             // + bin 0 (unused) + overflow
    static constexpr size_t kFreeOverflowBin = kFreeBins - 1;
    static constexpr size_t kFreeBinWords = (kFreeBins + 63) / 64;
    static size_t binOf(size_t size) {
        const size_t b = size >> kFreeBinShift;
        return b <= kFreeExactBins ? b : kFreeOverflowBin;
    }
    // Per-page bookkeeping is sized for the smallest page size (4 KiB); larger
    // OS pages (16/64 KiB) use a prefix of the arrays.
    static constexpr size_t kMaxRegionPages = kRegionSize / 4096;

    // Regions for blob storage (own mmap, not from VmRegion or bootstrap)
    //
    // Partial reclamation: a region is decommitted wholesale only when ALL its
    // blobs are gone, but after a mass refault (e.g. a hot set touching most
    // compressed pages) the few surviving blobs pin every region and the freed
    // bytes stay resident on the free lists. page_live[] counts live blobs
    // touching each OS page; when one drops to zero the page is flagged in
    // dead_bits and trim() (compressor tick, never the fault path) unlinks the
    // free-list nodes stored on it and returns it to the OS.
    struct Region {
        char* base;
        size_t capacity;
        std::atomic<size_t> offset;
        std::atomic<size_t> live_bytes;  // bytes currently in use (not freed)
        uint32_t dead_count;             // pages flagged in dead_bits
        Region* next;
        // Segregated free lists (see binOf): head offset per size bin, 0 =
        // empty, and a bitmap of the non-empty bins.
        uint32_t bin_head[kFreeBins];
        uint64_t bin_bits[kFreeBinWords];
        uint16_t page_live[kMaxRegionPages];      // live blobs touching page
        uint64_t dead_bits[kMaxRegionPages / 64]; // page_live hit 0; trim pending
        // Chunked trim (trimShardChunked). cand_bits: the pass's candidate
        // pages, dead when the pass began; a page leaves the set as soon as
        // a slot on it becomes live (clearDead) or a free-list node is
        // written on it (pushFree), and on resetRegion. bin_gen: bumped on
        // every unlink from a bin, so a walk resuming after the lock was
        // dropped knows whether its saved position is still in the list.
        uint64_t cand_bits[kMaxRegionPages / 64];
        uint32_t bin_gen[kFreeBins];
#ifdef SMASH_STORE_TEST_HOOKS
        // Tests: pages trim() or resetRegion() returned to the OS and nothing
        // has written since. No live blob and no free-list node header may
        // lie on one (testCheck).
        uint64_t test_gone[kMaxRegionPages / 64];
#endif
    };

    // Data starts after the header, rounded up to 16-byte alignment.
    static constexpr size_t kDataStart = (sizeof(Region) + 15) & ~15ULL;

    static size_t pageShift() {
        static const size_t s = [] {
            size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
            size_t sh = 12;
            while ((size_t{1} << sh) < ps) ++sh;
            return sh;
        }();
        return s;
    }

    static bool isDead(const Region* r, size_t p) {
        return (r->dead_bits[p >> 6] >> (p & 63)) & 1;
    }
    static void setDead(Region* r, size_t p) {
        if (!isDead(r, p)) { r->dead_bits[p >> 6] |= 1ULL << (p & 63); ++r->dead_count; }
    }
    static void clearDead(Region* r, size_t p) {
        clearCand(r, p);
        if (isDead(r, p)) { r->dead_bits[p >> 6] &= ~(1ULL << (p & 63)); --r->dead_count; }
    }
    static bool isCand(const Region* r, size_t p) {
        return (r->cand_bits[p >> 6] >> (p & 63)) & 1;
    }
    static void clearCand(Region* r, size_t p) {
        r->cand_bits[p >> 6] &= ~(1ULL << (p & 63));
    }
    static bool hasCand(const Region* r) {
        for (uint64_t w : r->cand_bits)
            if (w) return true;
        return false;
    }

    // A slot [off, off+size) became live (delta=+1) or free (delta=-1).
    // Caller holds the shard lock.
    static void accountSlot(Region* r, size_t off, size_t size, int delta) {
        const size_t sh = pageShift();
        const size_t first = off >> sh, last = (off + size - 1) >> sh;
        for (size_t p = first; p <= last; ++p) {
            if (delta > 0) {
                ++r->page_live[p];
                clearDead(r, p);
                testTouched(r, p);
            } else if (--r->page_live[p] == 0) {
                setDead(r, p);
            }
        }
    }

#ifdef SMASH_STORE_TEST_HOOKS
    static void testTouched(Region* r, size_t p) { r->test_gone[p >> 6] &= ~(1ULL << (p & 63)); }
    static void testGone(Region* r, size_t p) { r->test_gone[p >> 6] |= 1ULL << (p & 63); }
    static bool testIsGone(const Region* r, size_t p) { return (r->test_gone[p >> 6] >> (p & 63)) & 1; }
#else
    static void testTouched(Region*, size_t) {}
    static void testGone(Region*, size_t) {}
#endif

    // Return [addr, addr+len) of a region to the OS. Not vm::decommitPages:
    // its bounds check traps on short ranges outside the VmRegion.
    void decommitStore(char* addr, size_t len) {
#ifdef SMASH_STORE_TEST_HOOKS
        // Make a wrong decommit visible on every OS (MADV_FREE_REUSABLE may
        // keep the old bytes): anything still on these pages is destroyed.
        std::memset(addr, 0xA5, len);
#endif
        if (pin_mode_ == PinMode::kMlock) vm::unlockPages(addr, len);
#if defined(__linux__)
        (void)vm::rawMadvise(addr, len, MADV_DONTNEED);
#elif defined(__APPLE__)
        (void)vm::rawMadvise(addr, len, MADV_FREE_REUSABLE);
#else
        vm::decommitPages(addr, len);
#endif
    }

    std::atomic<size_t> trimmed_pages_{0};
    // Pages flagged dead since the last trim(), all shards. Lets the
    // coordinator trim between ticks during a refault burst
    // (deadBytesSinceTrim).
    std::atomic<size_t> dead_since_trim_{0};

    // Per-shard state: independent lock and region chain
    struct Shard {
        Region* current = nullptr;
        Spinlock lock;
        // Tickets of store() / release() calls that found `lock` taken
        // (lockShard): `arrivals` counts them when they start waiting,
        // `served` when they get the lock. trim() waits between chunks until
        // served catches up with the arrivals it saw: the spinlock is not
        // fair, and a trim that re-took the lock right after dropping it
        // could keep a fault waiting for its whole pass. Counting served
        // tickets, not spinning threads, makes the handoff work when the
        // waiter is not on a CPU (it yielded inside Spinlock::lockSlow, or
        // the machine is oversubscribed): trim waits for it to run.
        std::atomic<uint32_t> arrivals{0};
        std::atomic<uint32_t> served{0};
        // Trimmer-only (trim passes are serialized by trimming_): a ticket
        // the handoff gave up on (kTrimHandoffMaxNs). Until it is served the
        // handoff only spins, so one descheduled waiter costs a pass one
        // timeout, not one per chunk.
        uint32_t stuck_ticket = 0;
        bool stuck = false;
    };

    Shard shards_[kCompressStoreShards];
    // One trim pass at a time: a pass's candidate bits must not be rewritten
    // by another pass's snapshot. (trim runs on the compressor thread; this
    // only guards against a second caller.)
    std::atomic<bool> trimming_{false};

    // Acquire a shard lock for store() / release(), taking a ticket
    // (Shard::arrivals / served) if it has to wait.
    static void lockShard(Shard& shard) SMASH_ACQUIRE(shard.lock) SMASH_NO_TS_ANALYSIS {
        if (shard.lock.tryLock()) return;
        shard.arrivals.fetch_add(1, std::memory_order_seq_cst);
        shard.lock.lock();
        shard.served.fetch_add(1, std::memory_order_release);
    }
    class SMASH_SCOPED_CAPABILITY ShardGuard {
        Shard& shard_;
    public:
        explicit ShardGuard(Shard& shard) SMASH_ACQUIRE(shard.lock) : shard_(shard) { lockShard(shard_); }
        ~ShardGuard() SMASH_RELEASE() { shard_.lock.unlock(); }
        ShardGuard(const ShardGuard&) = delete;
        ShardGuard& operator=(const ShardGuard&) = delete;
    };

    // Allocate a kRegionSize-aligned region so regionOf() can derive
    // the Region* from any interior pointer via address masking.
    Region* newRegion() {
        // Over-allocate to guarantee alignment: request 2x and trim.
        void* raw = vm::mapPages(kRegionSize * 2);
        if (!raw) return nullptr;
        auto raw_addr = reinterpret_cast<uintptr_t>(raw);
        auto aligned_addr = (raw_addr + kRegionSize - 1) & ~(kRegionSize - 1);

        // Unmap the prefix and suffix outside the aligned region.
        size_t prefix = aligned_addr - raw_addr;
        if (prefix > 0)
            vm::unmapPages(raw, prefix);
        size_t suffix = (raw_addr + kRegionSize * 2) - (aligned_addr + kRegionSize);
        if (suffix > 0)
            vm::unmapPages(reinterpret_cast<void*>(aligned_addr + kRegionSize), suffix);

        auto* r = reinterpret_cast<Region*>(aligned_addr);
        r->base = reinterpret_cast<char*>(aligned_addr);
        r->capacity = kRegionSize;
        r->offset.store(kDataStart, std::memory_order_relaxed);
        r->live_bytes.store(0, std::memory_order_relaxed);
        clearBins(r);
        r->dead_count = 0;
        r->next = nullptr;

        if (pin_mode_ == PinMode::kMlock) {
            if (!vm::lockPages(r->base, kRegionSize)) {
                // mlock failed (RLIMIT_MEMLOCK too low) — degrade to willneed
                pin_mode_ = PinMode::kWillNeed;
            }
        }
        return r;
    }

    // Find which region a pointer belongs to.
    // Works because regions are kRegionSize-aligned.
    static Region* regionOf(void* ptr) {
        auto addr = reinterpret_cast<uintptr_t>(ptr);
        return reinterpret_cast<Region*>(addr & ~(kRegionSize - 1));
    }

    // Reset a fully-empty region: unlock and decommit data pages.
    // Caller must hold the shard lock.
    void resetRegion(Region* r) {
        size_t page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
        size_t decommit_start = (kDataStart + page_size - 1) & ~(page_size - 1);
        if (decommit_start < r->capacity) {
            if (pin_mode_ == PinMode::kMlock)
                vm::unlockPages(r->base + decommit_start,
                                r->capacity - decommit_start);
            vm::decommitPages(r->base + decommit_start,
                              r->capacity - decommit_start);
        }
        r->offset.store(kDataStart, std::memory_order_relaxed);
        clearBins(r);
        // Every bin lost its nodes: a chunked trim resuming in this region
        // must restart its bin walk.
        for (size_t b = 0; b < kFreeBins; ++b) ++r->bin_gen[b];
        // live_bytes and every page_live[] are already 0; the whole data
        // range was just decommitted, so no trim is pending.
        std::memset(r->dead_bits, 0, sizeof(r->dead_bits));
        std::memset(r->cand_bits, 0, sizeof(r->cand_bits));
        r->dead_count = 0;
#ifdef SMASH_STORE_TEST_HOOKS
        for (size_t p = decommit_start >> pageShift(); p < (r->capacity >> pageShift()); ++p) testGone(r, p);
#endif
    }

    // Try to satisfy an allocation from a region's free list (LIFO,
    // first-fit; splits the slot when the remainder is large enough to
    // hold its own free-list header — recovers the unused tail when a
    // smaller blob (e.g. zstd-9, 0.7 KB) is allocated into a slot freed
    // by a larger blob (e.g. LZ4, 1.3 KB).  Caller (bumpAlloc) holds the
    // shard lock.  Returns nullptr if no fitting free slot exists; on
    // success writes the actual returned-slot size into *out_alloc_size.
    static void clearBins(Region* r) {
        std::memset(r->bin_head, 0, sizeof(r->bin_head));
        std::memset(r->bin_bits, 0, sizeof(r->bin_bits));
    }
    static bool hasFree(const Region* r) {
        for (size_t w = 0; w < kFreeBinWords; ++w)
            if (r->bin_bits[w]) return true;
        return false;
    }
    // Link the free slot [off, off+size) into its bin. Caller holds the lock.
    static void pushFree(Region* r, uint32_t off, uint32_t size) {
        const size_t b = binOf(size);
        // The node header is written on this page: a chunked trim that has
        // already walked this bin would not see the node, so the page must
        // not be decommitted by the current pass.
        clearCand(r, off >> pageShift());
        testTouched(r, off >> pageShift());
        auto* node = reinterpret_cast<FreeNode*>(r->base + off);
        node->size = size;
        node->next_offset = r->bin_head[b];
        r->bin_head[b] = off;
        r->bin_bits[b >> 6] |= 1ULL << (b & 63);
    }
    // First non-empty bin >= b, or kFreeBins if none.
    static size_t nextBin(const Region* r, size_t b) {
        for (size_t w = b >> 6; w < kFreeBinWords; ++w) {
            uint64_t m = r->bin_bits[w];
            if (w == (b >> 6)) m &= ~0ULL << (b & 63);
            if (m) return (w << 6) + static_cast<size_t>(__builtin_ctzll(m));
        }
        return kFreeBins;
    }
    // Free-list nodes visited by allocations (statistics; tests bound it).
    std::atomic<uint64_t> free_probes_{0};

    // Try to satisfy an allocation from a region's free lists: the head of
    // the smallest non-empty bin that fits (best fit by size class). Splits
    // the slot when the remainder can hold its own header, recovering the
    // tail when a smaller blob (e.g. zstd-9, 0.7 KB) takes a slot freed by a
    // larger one (e.g. LZ4, 1.3 KB). Caller (bumpAlloc) holds the shard
    // lock. Returns nullptr if no fitting free slot exists; on success
    // writes the actual returned-slot size into *out_alloc_size.
    void* tryFreeList(Region* r, size_t requested, size_t* out_alloc_size) {
        size_t b = binOf(requested);
        uint32_t cur_off = 0, prev_off = 0, slot_size = 0;
        uint64_t probes = 0;
        for (b = nextBin(r, b); b < kFreeBins; b = nextBin(r, b + 1)) {
            if (b != kFreeOverflowBin) {
                // Every slot in an exact bin is b*16 bytes >= requested.
                cur_off = r->bin_head[b];
                prev_off = 0;
                slot_size = reinterpret_cast<FreeNode*>(r->base + cur_off)->size;
                ++probes;
                break;
            }
            // Overflow bin (slots > 4 KiB; blobs that large fail the ratio
            // gate, so it is normally empty): first fit.
            prev_off = 0;
            for (uint32_t o = r->bin_head[b]; o != 0;) {
                auto* n = reinterpret_cast<FreeNode*>(r->base + o);
                ++probes;
                if (n->size >= requested) { cur_off = o; slot_size = n->size; break; }
                prev_off = o;
                o = n->next_offset;
            }
            break;
        }
        if (probes) free_probes_.fetch_add(probes, std::memory_order_relaxed);
        if (cur_off == 0) return nullptr;
        // Unlink cur_off from bin b.
        const uint32_t next_off = reinterpret_cast<FreeNode*>(r->base + cur_off)->next_offset;
        if (prev_off == 0) r->bin_head[b] = next_off;
        else reinterpret_cast<FreeNode*>(r->base + prev_off)->next_offset = next_off;
        if (r->bin_head[b] == 0) r->bin_bits[b >> 6] &= ~(1ULL << (b & 63));
        ++r->bin_gen[b];

        size_t remainder = slot_size - requested;
        if (remainder >= sizeof(FreeNode)) {
            // Split: requested bytes go to the caller; the remainder (16-byte
            // aligned: requested and slot_size both are) goes to its bin.
            const uint32_t rem_off = cur_off + static_cast<uint32_t>(requested);
            pushFree(r, rem_off, static_cast<uint32_t>(remainder));
            *out_alloc_size = static_cast<uint32_t>(requested);
            r->live_bytes.fetch_add(requested, std::memory_order_relaxed);
            accountSlot(r, cur_off, requested, +1);
            // The remainder's header may sit on a page with no live blob
            // (possibly one trim() already returned and this write just
            // faulted back in): flag it so trim() drops the node and returns
            // the page again.
            if (r->page_live[rem_off >> pageShift()] == 0)
                setDead(r, rem_off >> pageShift());
            return r->base + cur_off;
        }
        // No split: hand the whole slot to the caller.
        *out_alloc_size = slot_size;
        r->live_bytes.fetch_add(slot_size, std::memory_order_relaxed);
        accountSlot(r, cur_off, slot_size, +1);
        return r->base + cur_off;
    }

    void* bumpAlloc(Shard& shard, size_t size, size_t* out_alloc_size)
            SMASH_REQUIRES(shard.lock) {
        // Try current region's free list first.  In re-tier scenarios
        // (release X's old blob, then immediately allocate X's new blob)
        // this returns the just-freed slot, preventing the bump pointer
        // from growing past kRegionSize.
        Region* r = shard.current;
        while (r) {
            if (void* p = tryFreeList(r, size, out_alloc_size)) return p;
            size_t off = r->offset.load(std::memory_order_relaxed);
            size_t aligned = (off + 15) & ~15ULL;  // 16-byte alignment
            if (aligned + size <= r->capacity) {
                if (r->offset.compare_exchange_weak(off, aligned + size,
                        std::memory_order_relaxed)) {
                    r->live_bytes.fetch_add(size, std::memory_order_relaxed);
                    accountSlot(r, aligned, size, +1);
                    *out_alloc_size = size;
                    return r->base + aligned;
                }
                continue;  // retry
            }
            // Region full.  Check older regions for one that was reset OR
            // has free-list slots we can reuse.
            Region* scan = r->next;
            while (scan) {
                if (hasFree(scan)) {
                    if (void* p = tryFreeList(scan, size, out_alloc_size))
                        return p;
                }
                if (scan->live_bytes.load(std::memory_order_relaxed) == 0 &&
                    scan->offset.load(std::memory_order_relaxed) == kDataStart) {
                    off = scan->offset.load(std::memory_order_relaxed);
                    aligned = (off + 15) & ~15ULL;
                    if (aligned + size <= scan->capacity) {
                        if (scan->offset.compare_exchange_weak(off, aligned + size,
                                std::memory_order_relaxed)) {
                            scan->live_bytes.fetch_add(size, std::memory_order_relaxed);
                            accountSlot(scan, aligned, size, +1);
                            *out_alloc_size = size;
                            return scan->base + aligned;
                        }
                    }
                }
                scan = scan->next;
            }
            break;
        }
        // Need new region
        Region* nr = newRegion();
        if (!nr) return nullptr;
        nr->next = shard.current;
        shard.current = nr;
        size_t off = nr->offset.load(std::memory_order_relaxed);
        size_t aligned = (off + 15) & ~15ULL;
        nr->offset.store(aligned + size, std::memory_order_relaxed);
        nr->live_bytes.store(size, std::memory_order_relaxed);
        accountSlot(nr, aligned, size, +1);
        *out_alloc_size = size;
        return nr->base + aligned;
    }

public:
    void init() {
        pin_mode_ = detectPinMode();
        for (int s = 0; s < kCompressStoreShards; ++s)
            shards_[s].current = newRegion();
    }

    // fork() quiesce (SmashHeap::lock/unlock via xxmalloc_lock). The fault
    // path takes a shard lock (releaseBlob) and so does a compressor worker
    // storing a blob; a fork landing inside either left the child with the
    // shard locked forever, so the child's first fault on a compressed page
    // in that shard spun (issue #61). Shard locks are leaves (they guard only
    // the store's own mmap'd regions), so they nest inside every other lock.
    void lockForFork() SMASH_NO_TS_ANALYSIS {
        for (int s = 0; s < kCompressStoreShards; ++s) shards_[s].lock.lock();
    }
    void unlockForFork() SMASH_NO_TS_ANALYSIS {
        for (int s = kCompressStoreShards; s-- > 0;) shards_[s].lock.unlock();
    }

    // Push a fresh region to the head of each shard's chain.
    // Call before a bulk upgrade to ensure new blobs go into fresh regions
    // while old blob releases drain the old regions (enabling decommit).
    void pushFreshRegions() {
        for (int s = 0; s < kCompressStoreShards; ++s) {
            LockGuard guard(shards_[s].lock);
            Region* nr = newRegion();
            if (nr) {
                nr->next = shards_[s].current;
                shards_[s].current = nr;
            }
        }
    }

    // Store a compressed blob. page_idx selects the shard.
    // Returns pointer to stored data and the actual allocation size — the
    // latter may be larger than the requested size if the allocator
    // returned a free-list slot from a previous release.  Caller MUST pass
    // the exact `alloc_size` back to release() so live_bytes accounting
    // stays balanced.
    void* store(const void* data, size_t size, size_t* alloc_size,
                size_t page_idx = 0) {
        size_t aligned_size = (size + 15) & ~15ULL;
        // Free-list nodes need 8 bytes at the head, and bumped allocations
        // are 16-byte aligned, so any slot we hand out is at least 16
        // bytes.  Enforce here so future free-list pushes always fit.
        if (aligned_size < sizeof(FreeNode)) aligned_size = sizeof(FreeNode);

        int shard_idx = static_cast<int>(page_idx % kCompressStoreShards);
        Shard& shard = shards_[shard_idx];

        ShardGuard guard(shard);
        size_t actual_size = 0;
        void* ptr = bumpAlloc(shard, aligned_size, &actual_size);
        if (ptr) {
            __builtin_memcpy(ptr, data, size);
            *alloc_size = actual_size;
            if (pin_mode_ == PinMode::kWillNeed)
                vm::willNeedPages(ptr, actual_size);
        } else {
            *alloc_size = 0;
        }
        return ptr;
    }

    // Release a previously stored blob.  `alloc_size` MUST be the value
    // returned by the matching store() — the free-list reuses the slot
    // verbatim, so the size must match the slot, not the original
    // requested size.
    void release(void* ptr, size_t alloc_size, size_t page_idx = 0) {
        if (!ptr) return;

        int shard_idx = static_cast<int>(page_idx % kCompressStoreShards);
        Shard& shard = shards_[shard_idx];

        ShardGuard guard(shard);

        Region* r = regionOf(ptr);
        size_t prev = r->live_bytes.fetch_sub(alloc_size, std::memory_order_relaxed);
        const uint32_t dead_before = r->dead_count;
        accountSlot(r, static_cast<size_t>(static_cast<char*>(ptr) - r->base),
                    alloc_size, -1);
        if (r->dead_count > dead_before)
            dead_since_trim_.fetch_add(r->dead_count - dead_before,
                                       std::memory_order_relaxed);

        if (prev <= alloc_size) {
            // Region is now empty — decommit its data pages.  This also
            // clears the bins, dropping any free-list nodes (their backing
            // memory is about to be decommitted).
            resetRegion(r);
        } else {
            // Region still has live blobs.  Push this slot onto the
            // region's free list so a future allocation can reuse it
            // without bumping the offset.
            uint32_t off = static_cast<uint32_t>(
                static_cast<char*>(ptr) - r->base);
            pushFree(r, off, static_cast<uint32_t>(alloc_size));
        }
    }

    // Return pages whose blobs have all been released (page_live == 0) to the
    // OS. Call periodically from the compressor thread — never from the fault
    // handler (it walks free lists and makes syscalls). Free-list nodes whose
    // header lies on such a page are unlinked first, so no node ever lives on
    // a decommitted page; a free slot that merely extends onto one is kept
    // (reusing it faults the page back in as zeros, and accountSlot marks it
    // live again). Returns the number of pages decommitted.
    //
    // The walk over a shard's free lists is a chain of cache-missing loads:
    // on Unbound (2M names, ~160 MB of blobs) one shard took 3-5 ms. Held as
    // one critical section, that stalled every fault whose blob release
    // needed the shard (60-75% of the time of faults over 1 ms, and the DNS
    // p99 with them). So by default the pass works in chunks of at most
    // kTrimChunkNodes nodes or kTrimChunkRuns decommit runs, drops the lock
    // between chunks, and before re-taking it waits until every store /
    // release that was waiting for the lock has had it (Shard::arrivals /
    // served; spin, then yield and sleep, at most kTrimHandoffMaxNs).
    // Correctness across
    // the drops (model/SmashTrimHandoff.tla, .lean):
    //   * candidates: a pass decommits only pages in cand_bits, its snapshot
    //     of the dead pages; clearDead and pushFree remove a page the moment
    //     a live slot or a node header lands on it, so a page still in the
    //     set at decommit time has neither;
    //   * resumption: a bin walk resumes after its last kept node only if
    //     the bin's bin_gen is unchanged (no node was unlinked meanwhile, so
    //     that node is still in the list); otherwise it restarts the bin,
    //     and after kTrimMaxRestarts it gives the region up for this pass
    //     (clears its candidates; its pages stay dead for the next pass).
    // SMASH_TRIM_HANDOFF=0: one hold per shard, as before.
    size_t trim() {
        static const bool handoff = [] {
            const char* e = std::getenv("SMASH_TRIM_HANDOFF");
            return !(e && e[0] == '0');
        }();
        bool idle = false;
        if (!trimming_.compare_exchange_strong(idle, true, std::memory_order_acquire)) return 0;
        dead_since_trim_.store(0, std::memory_order_relaxed);
        size_t total = 0;
        for (int s = 0; s < kCompressStoreShards; ++s)
            total += handoff ? trimShardChunked(shards_[s]) : trimShardSingleHold(shards_[s]);
        trimmed_pages_.fetch_add(total, std::memory_order_relaxed);
        trimming_.store(false, std::memory_order_release);
        return total;
    }

    static constexpr unsigned kTrimChunkNodes = 128;    // free-list nodes per hold
    static constexpr unsigned kTrimChunkRuns = 16;      // madvise runs per hold
    static constexpr unsigned kTrimMaxRestarts = 8;     // per bin, then skip the region
    static constexpr unsigned kTrimHandoffSpins = 1024;       // then yield
    static constexpr unsigned kTrimHandoffYields = 64;        // then sleep
    static constexpr long kTrimHandoffSleepNs = 20000;        // per sleep
    static constexpr uint64_t kTrimHandoffMaxNs = 20000000;   // give up a ticket after 20 ms

private:
    static size_t firstDataPage() {
        const size_t ps = size_t{1} << pageShift();
        return (kDataStart + ps - 1) >> pageShift();  // header pages stay
    }

    size_t trimShardSingleHold(Shard& shard) {
        const size_t sh = pageShift();
        const size_t npages = kRegionSize >> sh;
        size_t total = 0;
        LockGuard guard(shard.lock);
        for (Region* r = shard.current; r; r = r->next) {
            if (r->dead_count == 0) continue;
            // 1. Unlink free nodes stored on dead pages.
            for (size_t b = nextBin(r, 0); b < kFreeBins; b = nextBin(r, b + 1)) {
                uint32_t prev_off = 0, cur = r->bin_head[b];
                while (cur != 0) {
                    auto* node = reinterpret_cast<FreeNode*>(r->base + cur);
                    uint32_t next = node->next_offset;
                    if (isDead(r, cur >> sh)) {
                        if (prev_off == 0) r->bin_head[b] = next;
                        else reinterpret_cast<FreeNode*>(r->base + prev_off)->next_offset = next;
                        ++r->bin_gen[b];
                    } else {
                        prev_off = cur;
                    }
                    cur = next;
                }
                if (r->bin_head[b] == 0) r->bin_bits[b >> 6] &= ~(1ULL << (b & 63));
            }
            // 2. Decommit dead pages in contiguous runs.
            size_t p = firstDataPage();
            while (p < npages) {
                if (!isDead(r, p)) { ++p; continue; }
                size_t q = p;
                while (q < npages && isDead(r, q)) ++q;
                decommitStore(r->base + (p << sh), (q - p) << sh);
                for (size_t x = p; x < q; ++x) testGone(r, x);
                total += q - p;
                p = q;
            }
            std::memset(r->dead_bits, 0, sizeof(r->dead_bits));
            r->dead_count = 0;
        }
        return total;
    }

    enum TrimDrop { kDropWalk = 1, kDropAbandon = 2, kDropDecommit = 3 };

    static bool ticketServed(const Shard& shard, uint32_t ticket) {
        return static_cast<int32_t>(shard.served.load(std::memory_order_acquire) - ticket) >= 0;
    }
    static uint64_t monoNs() {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
    }

    // Before each chunk (lock not held): let every store / release that is
    // waiting for the lock have it first. A waiter that is not on a CPU
    // (it yielded in Spinlock::lockSlow, or was preempted) needs the CPU
    // more than the trimmer does, so after a short spin the trimmer yields,
    // then sleeps. Bounded: after kTrimHandoffMaxNs the trimmer takes the
    // lock anyway and, until that ticket is served, only spins.
    static void trimHandOff(Shard& shard, TrimDrop where) {
#ifdef SMASH_STORE_TEST_HOOKS
        if (test_drop_hook_) test_drop_hook_(test_drop_ctx_, static_cast<int>(where));
#else
        (void)where;
#endif
        const uint32_t target = shard.arrivals.load(std::memory_order_seq_cst);
        if (ticketServed(shard, target)) return;
        for (unsigned i = 0; i < kTrimHandoffSpins; ++i) {
            spinRelax();
            if (ticketServed(shard, target)) return;
        }
        if (shard.stuck) {
            if (!ticketServed(shard, shard.stuck_ticket)) return;
            shard.stuck = false;
        }
        const uint64_t t0 = monoNs();
        for (unsigned n = 0; !ticketServed(shard, target); ++n) {
            if (n < kTrimHandoffYields) {
                sched_yield();
            } else {
                struct timespec ts = {0, kTrimHandoffSleepNs};
                nanosleep(&ts, nullptr);
            }
            if ((n & 7) == 7 && monoNs() - t0 > kTrimHandoffMaxNs) {
#ifdef SMASH_STORE_TEST_HOOKS
                test_handoff_timeouts_.fetch_add(1, std::memory_order_relaxed);
#endif
                shard.stuck = true;
                shard.stuck_ticket = target;
                return;
            }
        }
    }

public:
#ifdef SMASH_STORE_TEST_HOOKS
    // Tests: called by a chunked trim each time it is about to take a shard
    // lock (between chunks, with no store lock held), where = TrimDrop.
    static inline std::atomic<unsigned long> test_handoff_timeouts_{0};
    static inline void (*test_drop_hook_)(void*, int) = nullptr;
    static inline void* test_drop_ctx_ = nullptr;

    // Tests: check the store's structure. Every free-list node must have a
    // sane header, sit in the bin its size maps to, and lie on a page that
    // was not returned to the OS since it was last written; every page with
    // a live blob must not be such a page; bin bits must match the heads.
    // Returns the number of problems (the first few are printed).
    size_t testCheck() {
        size_t bad = 0;
        const size_t sh = pageShift();
        auto fail = [&](const char* what, const Region* r, size_t a, size_t b) {
            if (bad++ < 8) fprintf(stderr, "testCheck: %s (region %p, %zu, %zu)\n", what,
                                   static_cast<const void*>(r), a, b);
        };
        for (int s = 0; s < kCompressStoreShards; ++s) {
            LockGuard guard(shards_[s].lock);
            for (Region* r = shards_[s].current; r; r = r->next) {
                const size_t end = r->offset.load(std::memory_order_relaxed);
                for (size_t b = 0; b < kFreeBins; ++b) {
                    const bool bit = (r->bin_bits[b >> 6] >> (b & 63)) & 1;
                    if (bit != (r->bin_head[b] != 0)) fail("bin bit mismatch", r, b, r->bin_head[b]);
                    size_t steps = 0;
                    for (uint32_t o = r->bin_head[b]; o != 0; ++steps) {
                        if (steps > kRegionSize / 16) { fail("bin cycle", r, b, o); break; }
                        if (o < kDataStart || o % 16 != 0 || o >= end) { fail("node offset", r, b, o); break; }
                        if (testIsGone(r, o >> sh)) fail("node on a decommitted page", r, b, o);
                        const auto* n = reinterpret_cast<const FreeNode*>(r->base + o);
                        if (n->size < 16 || n->size % 16 != 0 || o + n->size > end ||
                            binOf(n->size) != b) {
                            fail("node header", r, o, n->size);
                            break;
                        }
                        o = n->next_offset;
                    }
                }
                for (size_t p = 0; p < (kRegionSize >> sh); ++p)
                    if (r->page_live[p] && testIsGone(r, p)) fail("live blob on a decommitted page", r, p, 0);
            }
        }
        return bad;
    }
#endif

private:

    // One bin of the chunked walk: unlink the nodes on candidate pages,
    // kTrimChunkNodes per hold. Returns false if the bin kept changing
    // under the walk (kTrimMaxRestarts restarts): the caller then gives up
    // the region for this pass.
    bool trimBinChunked(Shard& shard, Region* r, size_t b) {
        const size_t sh = pageShift();
        uint32_t prev_off = 0;   // last kept node; 0 = none yet (resume at the head)
        uint32_t gen = 0;
        bool started = false;
        unsigned restarts = 0;
        for (;;) {
            trimHandOff(shard, kDropWalk);
            LockGuard guard(shard.lock);
            if (started && r->bin_gen[b] != gen) {
                // A node was unlinked while the lock was dropped (maybe the
                // one at prev_off, now a live blob): the position is stale.
                if (++restarts > kTrimMaxRestarts) return false;
                prev_off = 0;
            }
            started = true;
            uint32_t cur = prev_off ? reinterpret_cast<FreeNode*>(r->base + prev_off)->next_offset
                                    : r->bin_head[b];
            for (unsigned n = 0; cur != 0 && n < kTrimChunkNodes; ++n) {
                auto* node = reinterpret_cast<FreeNode*>(r->base + cur);
                const uint32_t next = node->next_offset;
                if (isCand(r, cur >> sh)) {
                    if (prev_off == 0) r->bin_head[b] = next;
                    else reinterpret_cast<FreeNode*>(r->base + prev_off)->next_offset = next;
                    ++r->bin_gen[b];
                } else {
                    prev_off = cur;
                }
                cur = next;
            }
            if (r->bin_head[b] == 0) r->bin_bits[b >> 6] &= ~(1ULL << (b & 63));
            if (cur == 0) return true;
            gen = r->bin_gen[b];
        }
    }

    size_t trimShardChunked(Shard& shard) {
        const size_t sh = pageShift();
        const size_t npages = kRegionSize >> sh;
        // 1. Snapshot the dead pages as this pass's candidates. Regions are
        //    only ever prepended to the chain and never unlinked or unmapped,
        //    and a region's `next` is set before it is published, so the
        //    chain from this head can be followed without the lock.
        Region* head;
        bool any = false;
        {
            LockGuard guard(shard.lock);
            head = shard.current;
            for (Region* r = head; r; r = r->next) {
                if (r->dead_count == 0) {
                    std::memset(r->cand_bits, 0, sizeof(r->cand_bits));
                } else {
                    std::memcpy(r->cand_bits, r->dead_bits, sizeof(r->cand_bits));
                    any = true;
                }
            }
        }
        if (!any) return 0;
        // 2. Unlink the free-list nodes stored on candidate pages. (A region
        //    with no candidate now has none for the rest of the pass: the set
        //    only shrinks.)
        for (Region* r = head; r; r = r->next) {
            {
                LockGuard guard(shard.lock);
                if (!hasCand(r)) continue;
            }
            for (size_t b = 1; b < kFreeBins; ++b) {
                if (trimBinChunked(shard, r, b)) continue;
                trimHandOff(shard, kDropAbandon);
                LockGuard guard(shard.lock);
                std::memset(r->cand_bits, 0, sizeof(r->cand_bits));
                break;
            }
        }
        // 3. Decommit the pages still in the candidate set, in contiguous runs.
        size_t total = 0;
        for (Region* r = head; r; r = r->next) {
            size_t p = firstDataPage();
            while (p < npages) {
                trimHandOff(shard, kDropDecommit);
                LockGuard guard(shard.lock);
                for (unsigned runs = 0; p < npages && runs < kTrimChunkRuns;) {
                    if (!isCand(r, p)) { ++p; continue; }
                    size_t q = p;
                    while (q < npages && isCand(r, q)) ++q;
                    // Candidate => still dead: no live slot touched it since the
                    // snapshot (clearDead) and no node header was written on it
                    // (pushFree), and the walk unlinked the nodes there before.
                    decommitStore(r->base + (p << sh), (q - p) << sh);
                    for (size_t x = p; x < q; ++x) {
                        clearCand(r, x);
                        r->dead_bits[x >> 6] &= ~(1ULL << (x & 63));
                        --r->dead_count;
                        testGone(r, x);
                    }
                    total += q - p;
                    p = q;
                    ++runs;
                }
            }
        }
        return total;
    }

public:

    size_t trimmedPages() const { return trimmed_pages_.load(std::memory_order_relaxed); }
    // Free-list nodes visited by store() since start (tests: must stay O(1) per store).
    uint64_t freeProbes() const { return free_probes_.load(std::memory_order_relaxed); }

    // Keep resident blob pages young in the kernel's LRU (SMASH_CGROUP,
    // pressure only): read one byte of every resident, live store page so
    // its accessed bit is set and reclaim prefers other pages. Rationale: a
    // blob page is already compressed, so zswap cannot shrink it (measured:
    // the kernel's reject_compress_fail count tracks smash's disk swap-outs)
    // and it goes to the disk swap device; one blob page also holds the data
    // of several heap pages, so evicting it makes several cold accesses each
    // pay a disk read plus a decompress. A raw cold page evicted instead lands
    // in zswap and comes back with one in-RAM decompress. Unlike mlock this is
    // only a hint: under real need the kernel can still evict these pages.
    //
    // Non-resident pages are skipped (mincore), so this never swaps anything
    // in. Region bounds are snapshotted under each shard lock and the pages
    // touched outside it, so the fault path's release() is never held up by
    // the walk. Returns the number of pages touched.
    //
    // swapin_budget > 0: also ask the kernel to read back (MADV_WILLNEED,
    // asynchronous swap-in readahead) up to that many live store pages that
    // were already swapped out, so the next cold access to their blobs hits
    // RAM instead of the swap device. The caller sizes the budget from the
    // cgroup's spare headroom. *swapin_issued receives the count requested.
    size_t keepWarm(size_t swapin_budget = 0, size_t* swapin_issued = nullptr) {
        if (swapin_issued) *swapin_issued = 0;
#if defined(__linux__) || defined(__APPLE__)
        const size_t sh = pageShift();
        const size_t ps = size_t{1} << sh;
        struct Span { char* base; size_t end; Region* r; };
        constexpr int kMaxSpans = 64;
        size_t touched = 0;
        for (int s = 0; s < kCompressStoreShards; ++s) {
            Span spans[kMaxSpans];
            int n = 0;
            {
                LockGuard guard(shards_[s].lock);
                for (Region* r = shards_[s].current; r && n < kMaxSpans; r = r->next) {
                    if (r->live_bytes.load(std::memory_order_relaxed) == 0) continue;
                    spans[n++] = {r->base, r->offset.load(std::memory_order_relaxed), r};
                }
            }
            for (int k = 0; k < n; ++k) {
                const size_t first = (kDataStart + ps - 1) >> sh;
                const size_t npages = (spans[k].end + ps - 1) >> sh;
                if (npages <= first) continue;
                unsigned char vec[kMaxRegionPages];
                char* start = spans[k].base + (first << sh);
#if defined(__APPLE__)
                char* mvec = reinterpret_cast<char*>(vec);
#else
                unsigned char* mvec = vec;
#endif
                if (mincore(start, (npages - first) << sh, mvec) != 0) continue;
                for (size_t p = first; p < npages; ++p) {
                    if (spans[k].r->page_live[p] == 0) continue;   // racy read: hint only
                    if (!(vec[p - first] & 1)) {
                        // Swapped out (or never faulted). Read back a run of
                        // swapped live pages if the budget allows.
                        if (swapin_budget == 0) continue;
                        size_t q = p;
                        while (q < npages && q - p < swapin_budget && !(vec[q - first] & 1) &&
                               spans[k].r->page_live[q] != 0)
                            ++q;
#if defined(__linux__)
                        (void)madvise(spans[k].base + (p << sh), (q - p) << sh, MADV_WILLNEED);
#endif
                        swapin_budget -= q - p;
                        if (swapin_issued) *swapin_issued += q - p;
                        p = q - 1;
                        continue;
                    }
                    (void)*reinterpret_cast<volatile const char*>(spans[k].base + (p << sh));
                    ++touched;
                }
            }
        }
        return touched;
#else
        return 0;
#endif
    }

    // Resident bytes of the store's mappings, split into region header
    // pages (Region struct) and data pages. Data minus the live blob bytes is
    // the store's fragmentation: freed slots and partly used pages that still
    // hold a frame. Diagnostics only (metrics / observe report); region
    // bases are snapshotted under each shard lock and scanned outside it, as
    // in keepWarm(). Regions are never unmapped, so that is safe.
    struct Resident { size_t header = 0, data = 0, live = 0, regions = 0; };
    Resident resident() const {
        Resident out;
        vm::ResidentScan rs;
        const size_t ps = rs.pageSize();
        const size_t first = (kDataStart + ps - 1) / ps;
        constexpr int kMaxSpans = 256;
        for (int s = 0; s < kCompressStoreShards; ++s) {
            char* spans[kMaxSpans];
            int n = 0;
            {
                LockGuard guard(const_cast<Spinlock&>(shards_[s].lock));
                for (Region* r = shards_[s].current; r && n < kMaxSpans; r = r->next) {
                    out.live += r->live_bytes.load(std::memory_order_relaxed);
                    spans[n++] = r->base;
                }
            }
            out.regions += static_cast<size_t>(n);
            // Whole region: a reset region's bump offset restarts at
            // kDataStart while pages past it may still be resident.
            for (int k = 0; k < n; ++k)
                rs.scan(spans[k], kRegionSize / ps, [&](size_t p) { (p < first ? out.header : out.data) += ps; });
        }
        return out;
    }

    // Bytes of store pages whose blobs have all been released since the last
    // trim() (approximate: a page reused before the trim still counts).
    size_t deadBytesSinceTrim() const {
        return dead_since_trim_.load(std::memory_order_relaxed) << pageShift();
    }
};

} // namespace smash
