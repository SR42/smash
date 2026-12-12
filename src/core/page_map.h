// smash/src/core/page_map.h - Two-level radix tree: virtual address → Span*
//
// Provides O(1) lookup from any address to the Span that manages it.
// L1 table allocated eagerly from bootstrap; L2 tables allocated lazily.
//
// Optionally mirrors writes into a VmRegion's flat page-index → Span* table
// when the address is inside the VmRegion. The flat table gives the fast
// path a single-load lookup; the radix tree remains the authoritative source
// for addresses that escape the VmRegion (large allocs that bypass it).
#pragma once

#include "smash/config.h"
#include "bootstrap_alloc.h"
#include "span.h"
#include "../vm/vm_region.h"
#include "../util/spinlock.h"
#include "../util/fork_locks.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace smash {

class PageMap {
    using L2Entry = std::atomic<Span*>;
    using L2Table = L2Entry*;

    std::atomic<L2Table>* level1_;   // kPageMapL1Size entries, from bootstrap
    Spinlock l2_lock_;
    // Optional VmRegion. Where it has a flat page→Span table, that table
    // alone holds the spans of the contiguous arena (flatOnly); the radix
    // tree holds everything else and mirrors external pages into it.
    // Set via attachVmRegion(); nullptr falls back to radix-only behavior.
    VmRegion* vm_region_ = nullptr;

    L2Table ensureL2(size_t l1_idx) {
        L2Table tbl = level1_[l1_idx].load(std::memory_order_acquire);
        if (tbl) [[likely]] return tbl;
        LockGuard guard(l2_lock_);
        tbl = level1_[l1_idx].load(std::memory_order_relaxed);
        if (tbl) return tbl;
        tbl = static_cast<L2Table>(
            BootstrapAlloc::instance().allocateZeroed(
                kPageMapL2Size * sizeof(L2Entry), alignof(L2Entry), "page_map_l2"));
        // Null when the metadata arena is exhausted; callers must check
        // rather than store through it (that was a null dereference).
        if (tbl) level1_[l1_idx].store(tbl, std::memory_order_release);
        return tbl;
    }

    // VmRegion page tag for a span: small-object spans carry their arena and
    // size class so free() can pick the thread-cache lane without loading
    // the Span; large spans, mid-size spans (SMASH_MID_BINS: their blocks go
    // back to MidAlloc, never to a thread cache) and "no span" are 0 (full
    // free path).
    static_assert(kNumClasses <= 64, "page tag holds the size class in 6 bits");
    static_assert(kTotalArenas <= 256, "the lean free() reads the tag's arena as a uint8_t");
    static uint16_t pageTag(const Span* span) {
        if (!span || span->is_large || span->is_mid) return 0;
        return static_cast<uint16_t>(VmRegion::kPageTagSmall |
                                     (static_cast<uint16_t>(span->arena_id) << 6) |
                                     span->size_class);
    }

    // A write the radix tree has taken, for an address outside the arena
    // that has a page index in the attached VmRegion all the same (a tracked
    // external page): the flat table gets it too, at that index. Asked for
    // only where such an index can exist (tracksOutsideArena), and out of
    // line: the lookup is a hash probe, which every set() of a direct-mapped
    // block made for nothing, and behind flatOnly()'s test the compiler made
    // it two calls, contains() and pageIndex(): 64 KiB churn 34.4 -> 37.5 ns.
    // With the test in front and set() inline, 33.3. (An arena page without
    // a flat table gets nothing here: there is no table to write.)
    [[gnu::always_inline]]
    void mirrorFlat(uintptr_t addr, Span* span) {
        if (!vm_region_ || !vm_region_->tracksOutsideArena()) [[likely]] return;
        mirrorTracked(addr, span);
    }
    [[gnu::noinline]]
    void mirrorTracked(uintptr_t addr, Span* span) {
        if (!vm_region_->contains(addr)) return;
        // pageIndex() returns 0 for "not present in tracking mode"; in full
        // mode index 0 is a legitimate contig-arena page, but contains()
        // gates entry.
        vm_region_->setSpan(vm_region_->pageIndex(addr), span, pageTag(span));
    }

    // Addresses whose Span only the VmRegion's flat table holds: the
    // contiguous arena, when the table exists (from upstream #153). The
    // radix tree had every one of them too, 8 bytes a page beside the flat
    // table's 8: 700 KiB of L2 tables under Redis with a million values.
    [[gnu::always_inline]]
    bool flatOnly(uintptr_t addr) const {
        return vm_region_ && vm_region_->hasSpanTable() && vm_region_->inContigArena(addr);
    }

public:
    // fork() (util/fork_locks.h): ensureL2() takes l2_lock_ on the
    // allocation path, so a child that inherited it held spun on its first
    // new L2 table.
    void forkLocks(ForkLockSet& s) { s.add(l2_lock_); }

public:
    void init() {
        level1_ = static_cast<std::atomic<L2Table>*>(
            BootstrapAlloc::instance().allocateZeroed(
                kPageMapL1Size * sizeof(std::atomic<L2Table>),
                alignof(std::atomic<L2Table>)));
    }

    // Attach a VmRegion: from then on set/setRange/clearRange/get use its
    // flat page→Span table for the contiguous arena. Must be called before
    // any span of that arena is set: one set before it is in the radix tree,
    // where get() no longer looks for an arena address.
    void attachVmRegion(VmRegion* vr) { vm_region_ = vr; }

    // Whether the radix tree has a table for this address (tests).
    bool radixTableForTest(uintptr_t addr) const {
        return level1_[(addr >> kPageShift) >> kPageMapL2Bits].load(std::memory_order_acquire) != nullptr;
    }

    [[gnu::always_inline]]
    void set(uintptr_t addr, Span* span) {
        if (flatOnly(addr)) {
            vm_region_->setSpan(vm_region_->contigPageIndex(addr), span, pageTag(span));
            return;
        }
        const auto page_idx = addr >> kPageShift;
        const auto l1 = page_idx >> kPageMapL2Bits;
        const auto l2 = page_idx & (kPageMapL2Size - 1);
        L2Table tbl = ensureL2(l1);
        if (!tbl) return;   // metadata arena exhausted (reported there)
        tbl[l2].store(span, std::memory_order_release);
        mirrorFlat(addr, span);
    }

    // Same resolution free() uses on its fast path: one load from the flat
    // per-page table when the address is inside the contiguous arena, and the
    // two-level radix walk only for everything else, without get()'s bound.
    // The drain path resolves a whole lane of pointers at a time.
    [[gnu::always_inline]]
    inline Span* getFast(uintptr_t addr) const {
        if (vm_region_ && vm_region_->inContigArena(addr) &&
            vm_region_->hasSpanTable()) [[likely]]
            return vm_region_->getSpan(vm_region_->contigPageIndex(addr));
        return getNoBound(addr);
    }

    // The lookup without get()'s bound, for a pointer smash handed out (the
    // thread cache's drain, through getFast), where the bound cannot fail.
    // A body of its own, not one get() calls. Not for the three
    // instructions, which measure as nothing: see agents/performance.md,
    // "The page map's bound and larson", for what was measured and why the
    // drain keeps the instructions it had.
    Span* getNoBound(uintptr_t addr) const {
        const auto page_idx = addr >> kPageShift;
        const auto l1 = page_idx >> kPageMapL2Bits;
        const auto l2 = page_idx & (kPageMapL2Size - 1);
        L2Table tbl = level1_[l1].load(std::memory_order_acquire);
        if (!tbl) [[unlikely]] return nullptr;
        return tbl[l2].load(std::memory_order_acquire);
    }

    // Safe on ANY address (from upstream #155): ownership and size queries
    // (xxowns, malloc_size, free of a foreign pointer, the exported
    // smash_arena_for) pass pointers smash never returned, including ones at
    // or above 2^kAddressBits -- CoreFoundation/ObjC tagged pointers, whose
    // top bit is set on arm64. Without the bound, l1 indexes far past
    // level1_ and the load faults (SIGBUS in Firefox's parent at startup,
    // CFBinaryPlist -> malloc_size). smash never maps memory there, so such
    // an address has no Span.
    Span* get(uintptr_t addr) const {
        if (addr >> kAddressBits) [[unlikely]] return nullptr;
        if (flatOnly(addr)) return vm_region_->getSpan(vm_region_->contigPageIndex(addr));
        const auto page_idx = addr >> kPageShift;
        const auto l1 = page_idx >> kPageMapL2Bits;
        const auto l2 = page_idx & (kPageMapL2Size - 1);
        L2Table tbl = level1_[l1].load(std::memory_order_acquire);
        if (!tbl) [[unlikely]] return nullptr;
        return tbl[l2].load(std::memory_order_acquire);
    }

    // Set all pages in a range to the same span. Called per span create/teardown
    // with all pages contiguous and mapping to one Span*. The naive form
    // (num_pages × set()) redundantly re-derives the L2 table and re-runs the
    // VmRegion dispatch for every page; here we resolve the radix L2 table(s)
    // once and mirror the whole run into the flat table in a single batched
    // store loop (an arena run: the flat table alone). Correctness is
    // identical to looping set().
    void setRange(uintptr_t addr, size_t num_pages, Span* span) {
        if (num_pages == 0) return;
        if (flatOnly(addr)) {   // a span never reaches past the arena's end
            vm_region_->setSpanRange(vm_region_->contigPageIndex(addr), num_pages, span, pageTag(span));
            return;
        }
        const auto first_page = addr >> kPageShift;
        const auto last_page  = first_page + num_pages - 1;

        // Radix tree: the L2 index is page_idx & (kPageMapL2Size-1); a run
        // crosses an L2 table only if it straddles a kPageMapL2Size boundary
        // (262144 pages = 1 GiB). Spans are at most kLongestSpanPages, so this is
        // effectively always the single-L2 fast path; the multi-L2 case is
        // handled correctly by walking table by table.
        size_t page = first_page;
        while (page <= last_page) {
            const auto l1 = page >> kPageMapL2Bits;
            const auto l2 = page & (kPageMapL2Size - 1);
            L2Table tbl = ensureL2(l1);
            if (!tbl) return;   // metadata arena exhausted (reported there)
            // Fill to the end of this L2 table or the end of the run.
            const size_t l2_end = (l2 + (last_page - page) < kPageMapL2Size - 1)
                ? l2 + (last_page - page)
                : kPageMapL2Size - 1;
            for (size_t s = l2; s <= l2_end; ++s)
                tbl[s].store(span, std::memory_order_release);
            page += (l2_end - l2) + 1;
        }

        // Flat table mirror: one bounds-checked batched store run.
        if (vm_region_ && vm_region_->tracksOutsideArena() && vm_region_->contains(addr)) {
            vm_region_->setSpanRange(vm_region_->pageIndex(addr), num_pages, span, pageTag(span));
        }
    }

    // Clear all pages in a range
    void clearRange(uintptr_t addr, size_t num_pages) {
        setRange(addr, num_pages, nullptr);
    }
};

} // namespace smash
