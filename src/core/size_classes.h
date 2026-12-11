// smash/src/core/size_classes.h - Size class table and fast mapping
//
// 52 size classes with sub-linear spacing:
//   step 16:   16 .. 128     (8 classes)
//   step 32:   160 .. 256    (4 classes)
//   step 64:   320 .. 512    (4 classes)
//   step 128:  640 .. 1024   (4 classes)
//   step 128:  1152 .. 2048  (8 classes)
//   step 256:  2304 .. 4096  (8 classes)
//   step 512:  4608 .. 8192  (8 classes)
//   step 1024: 9216 .. 16384 (8 classes)
// Above 1 KiB the classes are 8 per doubling (from upstream #106; worst-case
// rounding 12.5 %, 25 % at the 4 per doubling they were). The coarse spacing
// cost SQLite a quarter: its in-memory pages are about 4.37 KB, which
// rounded to 5120 and packed 6 to a 32 KiB span (5461 B each); they take the
// 4608 class now, 7 to a span.
//
// SMASH_FINE_1K_CLASSES (CMake option, default off; from upstream #135): 60
// classes, with 1088 .. 2048 in steps of 64 (16 classes). Redis's 1 KiB
// values are 1030 B strings: 1152 B each (+12 %) by default, 1088 B (+6 %)
// with the option; glibc's chunks are 1040 B. See agents/containers.md.
#pragma once

#include "smash/config.h"
#include "../util/bitops.h"
#include <cstddef>
#include <cstdint>

namespace smash {

struct SizeClassInfo {
    uint32_t size;       // allocation size for this class
    uint32_t pages;      // pages per span
    uint32_t objects;    // objects per span
};

// Span lengths of the capped classes (those whose objects are too large for
// kMaxSpanPages pages to hold kTargetObjectsPerSpan of them: above 512 B at
// 4 KiB pages). Such a span was always kMaxSpanPages long. That leaves up to
// one object's size unused behind the last object (5120 B: 6 objects and
// 2 KiB, 6 %; resident, since the page is shared with the last object), and
// it gives the large classes very few objects per span (3 of 10240 B), where
// every few allocations take a span from the slab's lists and give it back.
//
// A span may therefore be up to kLongestSpanPages long, when kMaxSpanPages
// pages hold fewer than kLongSpanMinObjects objects or leave more than
// 1/kLongSpanWasteDiv of the span unused. At 4 KiB pages every class then
// ends on a page boundary but 4096 B and below with under 4 % left over
// (640-2304 B, 3584 B), which keep their 8 pages.
//
// Upstream #106 chooses between kMaxSpanPages/2 and kMaxSpanPages instead:
// shorter spans, fewer objects in each. Measured here on the 52 classes
// (4 threads, medians of 10; SQLite peak RSS; RSS of a 200 MiB fill over
// the bytes asked for):
//
//                           8 pages   upstream 4-8   8-15, this rule   8-15, all
//   threadtest, M ops/s       114        111             144             145
//   larson, M ops/s           129        111             133             124
//   SQLite peak, MB           198        198             195             195
//   2500 B blocks            +10.2 %    +3.5 %          +3.2 %          +3.2 %
//   15000 B blocks           +10.2 %   +10.2 %          +3.1 %          +3.1 %
//
// (threadtest 98, larson 133 and SQLite 230 MB at the 36 classes before.)
// Lengthening the spans of the classes that do not need it cost larson 8 %
// and bought nothing, which is why the rule has its two conditions.
inline constexpr uint32_t kLongestSpanPages = 2 * kMaxSpanPages - 1;
inline constexpr uint32_t kLongSpanMinObjects = 8;
inline constexpr uint32_t kLongSpanWasteDiv = 25;

namespace detail {

constexpr uint32_t kClassSizes[kNumClasses] = {
    16,    32,    48,    64,    80,    96,    112,   128,    // step 16
    160,   192,   224,   256,                                // step 32
    320,   384,   448,   512,                                // step 64
    640,   768,   896,   1024,                               // step 128
#if SMASH_FINE_1K_CLASSES
    1088,  1152,  1216,  1280,  1344,  1408,  1472,  1536,   // step 64
    1600,  1664,  1728,  1792,  1856,  1920,  1984,  2048,   // step 64
#else
    1152,  1280,  1408,  1536,  1664,  1792,  1920,  2048,   // step 128
#endif
    2304,  2560,  2816,  3072,  3328,  3584,  3840,  4096,   // step 256
    4608,  5120,  5632,  6144,  6656,  7168,  7680,  8192,   // step 512
    9216,  10240, 11264, 12288, 13312, 14336, 15360, 16384,  // step 1024
};

constexpr SizeClassInfo computeClassInfo(uint32_t size) {
    uint32_t target_bytes = kTargetObjectsPerSpan * size;
    uint32_t pages = (target_bytes + kPageSize - 1) / kPageSize;
    if (pages < 1) pages = 1;
    if (pages > static_cast<uint32_t>(kMaxSpanPages)) {
        // A capped class: kMaxSpanPages pages do not hold the target number
        // of objects. Its span is kMaxSpanPages long, or up to
        // kLongestSpanPages where that pays (see the note above the
        // constant): the length with the smallest share left over behind the
        // last object, the shortest on a tie.
        uint32_t best = kMaxSpanPages;
        uint32_t best_waste = (best * static_cast<uint32_t>(kPageSize)) % size;
        const uint32_t short_bytes = best * static_cast<uint32_t>(kPageSize);
        const bool lengthen = short_bytes / size < kLongSpanMinObjects ||
            static_cast<uint64_t>(best_waste) * kLongSpanWasteDiv > short_bytes;
        for (uint32_t p = kMaxSpanPages + 1; lengthen && p <= kLongestSpanPages; ++p) {
            const uint32_t bytes = p * static_cast<uint32_t>(kPageSize);
            const uint32_t waste = bytes % size;
            // waste / bytes < best_waste / (best pages)
            if (static_cast<uint64_t>(waste) * best * kPageSize <
                static_cast<uint64_t>(best_waste) * bytes) {
                best = p; best_waste = waste;
            }
        }
        pages = best;
    }
    uint32_t objects = (pages * kPageSize) / size;
    return {size, pages, objects};
}

constexpr auto buildClassTable() {
    struct Table { SizeClassInfo entries[kNumClasses]; };
    Table t{};
    for (int i = 0; i < kNumClasses; ++i)
        t.entries[i] = computeClassInfo(kClassSizes[i]);
    return t;
}

constexpr auto kClassTableStorage = buildClassTable();

// Lookup table for sizes 0..1024, indexed by (size + 15) >> 4
// Maps to size class index.
constexpr auto buildSmallLookup() {
    struct Table { uint8_t entries[65]; };
    Table t{};
    // For each 16-byte-aligned bucket, find the smallest class that fits
    for (int idx = 0; idx <= 64; ++idx) {
        uint32_t maxSize = idx * 16;  // max size this bucket covers
        if (maxSize == 0) maxSize = 1;
        // Find first class with size >= maxSize
        for (int c = 0; c < kNumClasses; ++c) {
            if (kClassSizes[c] >= maxSize) {
                t.entries[idx] = static_cast<uint8_t>(c);
                break;
            }
        }
    }
    return t;
}

constexpr auto kSmallLookupStorage = buildSmallLookup();

} // namespace detail

inline constexpr const SizeClassInfo* kSizeClasses = detail::kClassTableStorage.entries;
inline constexpr const uint8_t* kSmallLookup = detail::kSmallLookupStorage.entries;

// Fast size → class index. Returns kNumClasses if size > kMaxSmallSize.
inline uint8_t sizeToClass(size_t size) {
    if (size == 0) size = 1;
    if (size <= 1024) [[likely]] {
        return kSmallLookup[(size + 15) >> 4];
    }
    if (size <= kMaxSmallSize) {
#if SMASH_FINE_1K_CLASSES
        if (size <= 2048) return static_cast<uint8_t>(20 + ((size - 1025) >> 6));
#endif
        // Log2-based computation for sizes 1025..16384
        int bits = 63 - __builtin_clzll(size - 1);   // floor(log2(size-1))
        int group = bits - 10;                         // 0..3
        size_t groupBase = 1ULL << bits;               // 1024, 2048, 4096, 8192
        // step = groupBase / 8 (128, 256, 512, 1024): a shift, not a div.
        int sub = static_cast<int>((size - groupBase - 1) >> (bits - 3));
        return static_cast<uint8_t>(20 + group * 8 + sub + (SMASH_FINE_1K_CLASSES ? 8 : 0));
    }
    return kNumClasses;
}

// Class size for a given class index
inline uint32_t classSize(uint8_t sc) {
    return kSizeClasses[sc].size;
}

// Smallest class that holds `size` AND whose objects are all `alignment`-
// aligned; kNumClasses if there is none.
//
// No special "aligned slab" is needed for this. An object's address is
// span->base + slot * object_size, and a span's base is always page-aligned
// (it comes from VmRegion::allocatePages or vm::mapPages). So for a power-of-
// two alignment no larger than a page, alignment divides the base, and every
// object in the span is aligned exactly when alignment divides the class size.
// Picking such a class is the whole mechanism: the object is an ordinary
// object of an ordinary class, so free(), getSize() and the thread cache need
// no knowledge of it.
//
// Most alignments are nearly free here, because the table is built from
// 16-byte steps: for alignment 64 only 16/32/48/80/96/112/160/224 are not
// multiples, so a request rounds up at most to the next class rather than to
// a whole page.
inline uint8_t alignedSizeClass(size_t size, size_t alignment) {
    if (size == 0) size = 1;
    if (size > kMaxSmallSize || alignment == 0 || alignment > kPageSize)
        return static_cast<uint8_t>(kNumClasses);
    if (alignment & (alignment - 1)) return static_cast<uint8_t>(kNumClasses);
    for (uint8_t c = sizeToClass(size); c < kNumClasses; ++c)
        if ((kSizeClasses[c].size & (alignment - 1)) == 0) return c;
    return static_cast<uint8_t>(kNumClasses);
}

} // namespace smash
