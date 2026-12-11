// smash/src/compress/compress_store.h - Storage for compressed page blobs
//
// Backed by its own mmap regions (NOT VmRegion — avoids recursive compression).
// Exact-size bump allocator with 16-byte alignment.  No power-of-2 rounding.
// Sharded by page index to reduce lock contention across compressor workers.
//
// Region reclamation: each region tracks live bytes.  When live_bytes drops
// to zero the region's data pages are decommitted (MADV_FREE_REUSABLE on
// macOS, MADV_DONTNEED on Linux), releasing physical memory back to the OS
// while keeping the virtual mapping.  If the region is reused, the OS
// zero-fills on access and the bump allocator is reset.
//
// Blobs are only ever bumped; a freed blob's bytes are never reused in place.
// Compaction gets them back instead: markDraining() marks each region whose
// live bytes have fallen under a share of its used bytes; nothing new is
// stored in a draining region, and the compressor moves its live blobs out
// (storeMoved(): copy into this store, repoint the page under its page lock,
// release the old one) until the region is empty and decommitted.
//
// A page that has lost every blob needs no copy to give back: each region
// counts the live blobs on each of its pages, and trim(), once per tick,
// returns the pages below the bump pointer whose count is zero (upstream
// #100's idea, without its free list). Compaction is for the bytes of freed
// blobs that share a page with live ones.
//
// Until 2026-10 freed blobs went on a per-region free list that every store
// searched first-fit under the shard lock: on a churn workload that was ~500
// slots searched and 14 us held per store (longer than an LZ4 compression),
// with the fault path's release waiting up to 18 ms behind it; bump-only, the
// lock is held 1.4 us. A free list also kept regions a few live blobs among
// holes (1.6 GiB live holding 15.7 GiB on a 128-core application).
//
// Moved blobs go to a region of their own per shard (`survivor`), apart from
// new ones: a blob that survived its region draining is likely long-lived,
// and back among new blobs it was moved again each time their region
// drained.
#pragma once

#include "smash/config.h"
#include "../vm/platform_mem.h"
#include "../util/spinlock.h"
#include "../util/fork_locks.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#if !defined(_WIN32)
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace smash {

// Bytes below the bump pointer of every region of every store: what the blob
// stores keep resident. SMASH_BLOB_MAX_MIB caps it (0, the default: no cap);
// a store that would cross the cap refuses the blob, and the page stays as it
// was. Before the cap a store grew without bound, and before the failure path
// in compressPage backed off, a refused page was re-selected every tick.
inline std::atomic<size_t> g_blob_held_bytes{0};
inline size_t blobMaxBytes() {
    static const size_t cap = [] {
        const char* v = std::getenv("SMASH_BLOB_MAX_MIB");
        const long long mib = v ? std::atoll(v) : 0;
        return mib > 0 ? static_cast<size_t>(mib) << 20 : size_t{0};
    }();
    return cap;
}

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
    int node_ = -1;  // NUMA node every region is bound to, or -1 for none
    unsigned drain_pct_ = 50;  // SMASH_STORE_DRAIN_PCT

    static PinMode detectPinMode() {
        const char* v = std::getenv("SMASH_MLOCK_STORE");
        if (v) {
            if (v[0] == '0') return PinMode::kOff;
            if (v[0] == '2') return PinMode::kWillNeed;
            return PinMode::kMlock;  // "1" or any truthy value
        }
        return PinMode::kOff;
    }

    static constexpr size_t kRegionSize = 16 * 1024 * 1024;  // 16MB per region
    // The per-page arrays are sized for 4 KiB pages; a host with larger
    // pages uses a prefix of them.
    static constexpr size_t kMaxRegionPages = kRegionSize / 4096;

    // Regions for blob storage (own mmap, not from VmRegion or bootstrap)
    struct Region {
        char* base;
        size_t capacity;
        std::atomic<size_t> offset;
        std::atomic<size_t> live_bytes;  // bytes currently in use (not freed)
        Region* next;
        CompressStore* owner;            // the store that mapped this region
        uint32_t shard;                  // the shard whose chain holds it
        // Set by markDraining() under the shard lock, cleared when the region
        // empties; read without it by draining() (a hint, rechecked by the
        // caller under the page lock).
        std::atomic<bool> draining;
        // A blob was released since trim() last looked at this region.
        std::atomic<bool> released;
        // OS pages trim() has returned since the region was last reset (shard
        // lock), and which ones.
        uint32_t trimmed_pages;
        uint64_t trimmed_bits[kMaxRegionPages / 64];
        // Live blobs with a byte on each OS page: raised by the bump (shard
        // lock), lowered by release() without it.
        std::atomic<uint16_t> page_live[kMaxRegionPages];
    };

    // Data starts after the header, rounded up to 16-byte alignment.
    static constexpr size_t kDataStart = (sizeof(Region) + 15) & ~15ULL;

    static size_t pageShift() {
        static const size_t s = [] {
            const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
            size_t sh = 12;
            while ((size_t{1} << sh) < ps) ++sh;
            return sh;
        }();
        return s;
    }

    // The slot [off, off + size) of r became live (delta +1) or was released
    // (delta -1).
    static void accountSlot(Region* r, size_t off, size_t size, int delta) {
        const size_t sh = pageShift();
        const size_t last = (off + size - 1) >> sh;
        for (size_t p = off >> sh; p <= last; ++p) {
            if (delta > 0) r->page_live[p].fetch_add(1, std::memory_order_relaxed);
            else r->page_live[p].fetch_sub(1, std::memory_order_relaxed);
        }
    }

    // Returns part of a region to the OS. Not vm::decommitPages: its bounds
    // check traps on a short range outside the VmRegion.
    void decommitStore(char* addr, size_t len) {
        if (pin_mode_ == PinMode::kMlock) vm::unlockPages(addr, len);
#if defined(__linux__)
        (void)vm::rawMadvise(addr, len, MADV_DONTNEED);
#elif defined(__APPLE__)
        (void)vm::rawMadvise(addr, len, MADV_FREE_REUSABLE);
#else
        vm::decommitPages(addr, len);
#endif
    }

    bool trim_ = true;  // SMASH_STORE_TRIM
    std::atomic<size_t> trimmed_total_{0};

    // Per-shard state: independent lock and region chain
    // `current` heads the chain of every region the shard has mapped (only
    // ever prepended to, so usage() can walk it without the lock); `bump` is
    // the region new blobs are bumped into and `survivor` the one moved blobs
    // are, each nullptr when the next store must pick one: a region that
    // emptied, else a new one. The lock guards both, every region's offset,
    // and resetting a region.
    struct Shard {
        Region* current = nullptr;
        Region* bump = nullptr;
        Region* survivor = nullptr;
        Spinlock lock;
    };

    // A region drains once it has used at least this much and its live bytes
    // are under drain_pct_ of what it has used.
    static constexpr size_t kDrainMinUsed = 1u << 20;

    Shard shards_[kCompressStoreShards];

    // Makes r the head of shard's chain, release-ordered after r's fields and
    // r->next are written: usage() walks the chain without the lock.
    static void publish(Shard& shard, Region* r) {
        if (r) __atomic_store_n(&shard.current, r, __ATOMIC_RELEASE);
    }

    // Allocate a kRegionSize-aligned region so regionOf() can derive
    // the Region* from any interior pointer via address masking.
    Region* newRegion(uint32_t shard) {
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

#if defined(__linux__)
        // Bind before the header below is written, so every page of a node
        // store lands on its node whichever thread touches it first.
        if (node_ >= 0 &&
            !vm::bindPagesToNode(reinterpret_cast<void*>(aligned_addr), kRegionSize,
                                 static_cast<uint32_t>(node_))) {
            vm::unmapPages(reinterpret_cast<void*>(aligned_addr), kRegionSize);
            return nullptr;
        }
#endif
        auto* r = reinterpret_cast<Region*>(aligned_addr);
        r->base = reinterpret_cast<char*>(aligned_addr);
        r->capacity = kRegionSize;
        r->offset.store(kDataStart, std::memory_order_relaxed);
        r->live_bytes.store(0, std::memory_order_relaxed);
        r->next = nullptr;
        r->owner = this;
        r->shard = shard;
        r->draining.store(false, std::memory_order_relaxed);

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
        g_blob_held_bytes.fetch_sub(r->offset.load(std::memory_order_relaxed) - kDataStart -
                                        (static_cast<size_t>(r->trimmed_pages) << pageShift()),
                                    std::memory_order_relaxed);
        r->offset.store(kDataStart, std::memory_order_relaxed);
        r->draining.store(false, std::memory_order_relaxed);
        // live_bytes and every page_live[] are already 0, and the whole data
        // range has just been decommitted: nothing is left for trim().
        if (r->trimmed_pages) {
            std::memset(r->trimmed_bits, 0, sizeof(r->trimmed_bits));
            r->trimmed_pages = 0;
        }
        r->released.store(false, std::memory_order_relaxed);
    }

    static bool isEmpty(const Region* r) {
        return r->live_bytes.load(std::memory_order_relaxed) == 0 &&
               r->offset.load(std::memory_order_relaxed) == kDataStart;
    }

    static void* bumpInto(Region* r, size_t size, size_t* out_alloc_size) {
        const size_t off = r->offset.load(std::memory_order_relaxed);
        const size_t aligned = (off + 15) & ~15ULL;  // 16-byte alignment
        if (aligned + size > r->capacity) return nullptr;
        r->offset.store(aligned + size, std::memory_order_relaxed);
        r->live_bytes.fetch_add(size, std::memory_order_relaxed);
        accountSlot(r, aligned, size, +1);
        *out_alloc_size = size;
        return r->base + aligned;
    }

    // A region for one of the shard's two bump slots: an emptied region the
    // other slot is not using (a draining region is never empty: reset clears
    // the mark), else a new one.
    Region* takeRegion(Shard& shard, uint32_t idx) SMASH_REQUIRES(shard.lock) {
        for (Region* scan = shard.current; scan; scan = scan->next)
            if (scan != shard.bump && scan != shard.survivor && isEmpty(scan)) return scan;
        Region* nr = newRegion(idx);
        if (!nr) return nullptr;
        nr->next = shard.current;
        publish(shard, nr);
        return nr;
    }

    // Bump into `slot` (the shard's bump or survivor region); when it is full
    // or unset, into the region takeRegion() gives it.
    void* bumpAlloc(Shard& shard, Region*& slot, size_t size, size_t* out_alloc_size)
            SMASH_REQUIRES(shard.lock) {
        if (slot)
            if (void* p = bumpInto(slot, size, out_alloc_size)) return p;
        Region* r = takeRegion(shard, static_cast<uint32_t>(&shard - shards_));
        if (!r) return nullptr;
        slot = r;
        return bumpInto(r, size, out_alloc_size);
    }

    void* storeInto(bool moved, const void* data, size_t size, size_t* alloc_size,
                    size_t page_idx) {
        const size_t aligned_size = (size + 15) & ~15ULL;
        // The cap: a new blob that would take the stores past it is refused
        // (a moved one is compaction, not growth, and is never refused).
        if (!moved) {
            const size_t cap = blobMaxBytes();
            if (cap && g_blob_held_bytes.load(std::memory_order_relaxed) + aligned_size > cap) {
                *alloc_size = 0;
                return nullptr;
            }
        }
        Shard& shard = shards_[page_idx % kCompressStoreShards];
        LockGuard guard(shard.lock);
        size_t actual_size = 0;
        void* ptr = bumpAlloc(shard, moved ? shard.survivor : shard.bump, aligned_size,
                              &actual_size);
        if (ptr) {
            g_blob_held_bytes.fetch_add(actual_size, std::memory_order_relaxed);
            __builtin_memcpy(ptr, data, size);
            *alloc_size = actual_size;
            if (pin_mode_ == PinMode::kWillNeed)
                vm::willNeedPages(ptr, actual_size);
        } else {
            *alloc_size = 0;
        }
        return ptr;
    }

public:
    void forkLocks(ForkLockSet& s) { for (Shard& sh : shards_) s.add(sh.lock); }
    // node >= 0 binds every region of this store to that NUMA node (Linux).
    void init(int node = -1) {
        node_ = node;
        pin_mode_ = detectPinMode();
        if (const char* v = std::getenv("SMASH_STORE_DRAIN_PCT")) {
            const int x = std::atoi(v);
            drain_pct_ = x < 0 ? 0u : (x > 100 ? 100u : static_cast<unsigned>(x));
        }
        if (const char* v = std::getenv("SMASH_STORE_TRIM")) trim_ = v[0] != '0';
        for (int s = 0; s < kCompressStoreShards; ++s) {
            Region* r = newRegion(static_cast<uint32_t>(s));
            shards_[s].bump = r;
            publish(shards_[s], r);
        }
    }

    // Memory held by this store's blobs, for the SIGUSR2 stats line. Takes no
    // lock, so it is async-signal-safe: a region is only ever prepended to its
    // shard's chain (publish(), after it is fully initialised) and never
    // unlinked or unmapped, so a walk from an acquire load of the head sees
    // initialised regions only. `live` is the bytes of the blobs stored now;
    // `held` is the bytes below each region's bump pointer, which is what the
    // region keeps resident: live plus the holes freed blobs left (a reset
    // region, decommitted, holds only its header). The counts are racy by the blobs
    // stored or released during the walk, which is fine for a dump.
    void usage(size_t* live, size_t* held, size_t* regions, size_t* draining = nullptr) const {
        for (const Shard& shard : shards_) {
            for (const Region* r = __atomic_load_n(&shard.current, __ATOMIC_ACQUIRE); r;
                 r = r->next) {
                *live += r->live_bytes.load(std::memory_order_relaxed);
                *held += r->offset.load(std::memory_order_relaxed) -
                         (static_cast<size_t>(__atomic_load_n(&r->trimmed_pages, __ATOMIC_RELAXED))
                          << pageShift());
                ++*regions;
                if (draining && r->draining.load(std::memory_order_relaxed)) ++*draining;
            }
        }
    }

    // Marks every region that has used at least kDrainMinUsed and holds less
    // than `pct` percent of it live (SMASH_STORE_DRAIN_PCT, default 50; 0 =
    // never). A draining bump or survivor region stops being one. Returns
    // the number of regions draining now. The caller then moves their blobs
    // out: for each page whose blob is in one (draining()), under the page
    // lock, storeMoved() a copy, repoint the page, release the old blob.
    size_t markDraining(unsigned pct) {
        size_t n = 0;
        for (Shard& shard : shards_) {
            LockGuard guard(shard.lock);
            for (Region* r = shard.current; r; r = r->next) {
                if (r->draining.load(std::memory_order_relaxed)) { ++n; continue; }
                const size_t used = r->offset.load(std::memory_order_relaxed) - kDataStart;
                const size_t live = r->live_bytes.load(std::memory_order_relaxed);
                if (pct == 0 || live == 0 || used < kDrainMinUsed || live * 100 >= used * pct)
                    continue;
                r->draining.store(true, std::memory_order_relaxed);
                if (shard.bump == r) shard.bump = nullptr;
                if (shard.survivor == r) shard.survivor = nullptr;
                ++n;
            }
        }
        return n;
    }
    size_t markDraining() { return markDraining(drain_pct_); }

    // Whether the region holding `blob` (a pointer this store type returned)
    // is draining. Lock-free; a hint until rechecked under the page lock.
    static bool draining(const void* blob) {
        return regionOf(const_cast<void*>(blob))->draining.load(std::memory_order_relaxed);
    }
    // The store that mapped the region holding `blob`.
    static CompressStore* ownerOf(const void* blob) {
        return regionOf(const_cast<void*>(blob))->owner;
    }

    // Store a compressed blob. page_idx selects the shard. Returns pointer
    // to stored data and the allocation size (the 16-byte-aligned size), which
    // the caller MUST pass back to release() so live_bytes stays balanced.
    void* store(const void* data, size_t size, size_t* alloc_size,
                size_t page_idx = 0) {
        return storeInto(false, data, size, alloc_size, page_idx);
    }

    // store() for a blob moved out of a draining region: it goes to the
    // shard's survivor region, never among new blobs.
    void* storeMoved(const void* data, size_t size, size_t* alloc_size,
                     size_t page_idx = 0) {
        return storeInto(true, data, size, alloc_size, page_idx);
    }

    // Release a previously stored blob.  `alloc_size` MUST be the value
    // returned by the matching store(). Takes no lock unless the region
    // empties: the fault path releases a blob for every page it restores.
    void release(void* ptr, size_t alloc_size, size_t /*page_idx*/ = 0) {
        if (!ptr) return;

        // Route by the region itself, never by the caller's idea of which store
        // holds the blob. With a store per NUMA node, a page compressed by one
        // node's worker can be released through another store's lookup;
        // resetting a region under the wrong store's shard lock would race
        // that store's bumps into it. The region knows its owner and shard,
        // so a stale lookup costs one extra call and nothing else.
        Region* r = regionOf(ptr);
        if (r->owner && r->owner != this)
            return r->owner->release(ptr, alloc_size);

        accountSlot(r, static_cast<size_t>(static_cast<char*>(ptr) - r->base), alloc_size, -1);
        r->released.store(true, std::memory_order_relaxed);
        if (r->live_bytes.fetch_sub(alloc_size, std::memory_order_acq_rel) > alloc_size)
            return;
        // The region looked empty. Under the lock, which every bump into it
        // holds, check again: a blob stored since keeps it, and of two
        // releases that both saw it empty only the first resets it.
        Shard& shard = shards_[r->shard];
        LockGuard guard(shard.lock);
        if (r->live_bytes.load(std::memory_order_relaxed) == 0 &&
            r->offset.load(std::memory_order_relaxed) != kDataStart)
            resetRegion(r);
    }

    // Returns to the OS the pages below a region's bump pointer that no live
    // blob has a byte on (from upstream #100, for this store: there is no
    // free list here, a freed blob's bytes are never handed out again, so
    // such a page stays dead until its region is reset). Called once per
    // compressor tick, never from the fault path. Compaction waits until a
    // region is under SMASH_STORE_DRAIN_PCT live and then copies blobs; this
    // gives back what needs no copy, in any region, at the next tick.
    //
    // The shard lock is held across the madvise calls: a region reset and
    // refilled between choosing a page and dropping it would lose a live
    // blob. One hold is at most kTrimRunsPerHold calls in one region; a
    // region nothing was released from since the last look is not read.
    static constexpr int kTrimRunsPerHold = 32;
    size_t trim() {
        if (!trim_) return 0;
        const size_t sh = pageShift();
        const size_t ps = size_t{1} << sh;
        const size_t first = (kDataStart + ps - 1) >> sh;  // the header's pages stay
        size_t total = 0;
        for (Shard& shard : shards_) {
            for (Region* r = __atomic_load_n(&shard.current, __ATOMIC_ACQUIRE); r; r = r->next) {
                if (!r->released.exchange(false, std::memory_order_relaxed)) continue;
                // One hold per kTrimRunsPerHold runs. Between holds the
                // region may be reset and refilled: every hold reads the
                // bump pointer and the bits again, and `p` only moves up.
                size_t p = first;
                for (bool more = true; more;) {
                    more = false;
                    LockGuard guard(shard.lock);
                    // Pages wholly below the bump pointer: nothing is stored
                    // there again before a reset.
                    const size_t end = r->offset.load(std::memory_order_relaxed) >> sh;
                    int runs = 0;
                    while (p < end) {
                        if (r->page_live[p].load(std::memory_order_relaxed) != 0 ||
                            ((r->trimmed_bits[p >> 6] >> (p & 63)) & 1)) {
                            ++p;
                            continue;
                        }
                        if (runs == kTrimRunsPerHold) { more = true; break; }
                        size_t q = p;
                        while (q < end && r->page_live[q].load(std::memory_order_relaxed) == 0 &&
                               !((r->trimmed_bits[q >> 6] >> (q & 63)) & 1)) {
                            r->trimmed_bits[q >> 6] |= 1ULL << (q & 63);
                            ++q;
                        }
                        const size_t len = (q - p) << sh;
                        decommitStore(r->base + (p << sh), len);
                        __atomic_store_n(&r->trimmed_pages,
                                         r->trimmed_pages + static_cast<uint32_t>(q - p),
                                         __ATOMIC_RELAXED);
                        g_blob_held_bytes.fetch_sub(len, std::memory_order_relaxed);
                        total += q - p;
                        ++runs;
                        p = q;
                    }
                }
            }
        }
        if (total) trimmed_total_.fetch_add(total, std::memory_order_relaxed);
        return total;
    }
    size_t trimmedPages() const { return trimmed_total_.load(std::memory_order_relaxed); }

    // Keep the store's resident pages young in the kernel's LRU (SMASH_CGROUP,
    // near a container's memory limit; from upstream #121): one byte of every
    // resident page that holds a live blob is read, so its accessed bit is
    // set and reclaim takes other pages first. A blob page is the worst page
    // to evict: zswap cannot compress it again and it goes to the swap
    // device, and it holds the data of several heap pages, each of which then
    // costs a disk read and a decompression to reach. A hint only: unlike
    // mlock, the kernel can still take the page.
    //
    // A page that is not resident (mincore) is never read, so this swaps
    // nothing in. swapin_budget > 0: such pages, where they hold live blobs,
    // are asked back instead (MADV_WILLNEED, which only starts the read), up
    // to that many; the caller takes the budget from the cgroup's spare
    // room. *swapin_issued: how many were asked for. Returns the pages read.
    //
    // No lock: the chain is walked as trim() and usage() walk it, a region's
    // mapping is never returned, and a page_live count read late costs one
    // read of a page that has just been trimmed (the kernel's zero page).
    size_t keepWarm(size_t swapin_budget = 0, size_t* swapin_issued = nullptr) {
        if (swapin_issued) *swapin_issued = 0;
        size_t touched = 0;
#if defined(__linux__) || defined(__APPLE__)
        const size_t sh = pageShift();
        const size_t ps = size_t{1} << sh;
        // From the page the data starts on: it holds the end of the header
        // too, and the first blobs (trim() starts one page later, since that
        // page is never returned).
        const size_t first = kDataStart >> sh;
        for (Shard& shard : shards_) {
            for (Region* r = __atomic_load_n(&shard.current, __ATOMIC_ACQUIRE); r; r = r->next) {
                if (r->live_bytes.load(std::memory_order_relaxed) == 0) continue;
                const size_t npages = (r->offset.load(std::memory_order_relaxed) + ps - 1) >> sh;
                if (npages <= first || npages > kMaxRegionPages) continue;
                unsigned char vec[kMaxRegionPages];
#if defined(__APPLE__)
                char* mvec = reinterpret_cast<char*>(vec);
#else
                unsigned char* mvec = vec;
#endif
                if (mincore(r->base + (first << sh), (npages - first) << sh, mvec) != 0) continue;
                for (size_t p = first; p < npages; ++p) {
                    if (r->page_live[p].load(std::memory_order_relaxed) == 0) continue;
                    if (vec[p - first] & 1) {
                        (void)*reinterpret_cast<volatile const char*>(r->base + (p << sh));
                        ++touched;
                        continue;
                    }
                    if (swapin_budget == 0) continue;
                    size_t q = p;
                    while (q < npages && q - p < swapin_budget && !(vec[q - first] & 1) &&
                           r->page_live[q].load(std::memory_order_relaxed) != 0)
                        ++q;
#if defined(__linux__)
                    (void)vm::rawMadvise(r->base + (p << sh), (q - p) << sh, MADV_WILLNEED);
#endif
                    swapin_budget -= q - p;
                    if (swapin_issued) *swapin_issued += q - p;
                    p = q - 1;
                }
            }
        }
#else
        (void)swapin_budget;
#endif
        return touched;
    }

    // Resident bytes of the store's mappings: the pages of the region
    // headers, and the data pages. Data less the live blob bytes is the
    // store's fragmentation, freed slots and partly used pages that still
    // hold a frame (from upstream #134; diagnostics). The whole of each
    // region is read: a region that was reset starts filling at kDataStart
    // again while pages past that may still be resident. No lock: the chain
    // is walked as keepWarm() walks it.
    struct Resident { size_t header = 0, data = 0, live = 0, regions = 0; };
    Resident resident() const {
        Resident out;
        vm::ResidentScan rs;
        const size_t ps = rs.pageSize();
        const size_t first = (kDataStart + ps - 1) / ps;
        for (const Shard& shard : shards_) {
            for (Region* r = __atomic_load_n(&shard.current, __ATOMIC_ACQUIRE); r; r = r->next) {
                out.live += r->live_bytes.load(std::memory_order_relaxed);
                ++out.regions;
                rs.scan(r->base, r->capacity / ps, [&](size_t p) { (p < first ? out.header : out.data) += ps; });
            }
        }
        return out;
    }
};

} // namespace smash
