// Test size class mapping correctness
#include "core/size_classes.h"
#include "smash/config.h"

#include <cstdio>
#include <cstdlib>

using namespace smash;

static int failures = 0;

#define CHECK(cond, msg, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: " msg "\n", ##__VA_ARGS__); \
        ++failures; \
    } \
} while (0)

static void testSizeToClass() {
    // Every size 1..kMaxSmallSize should map to a class whose size >= requested
    for (size_t size = 1; size <= kMaxSmallSize; ++size) {
        uint8_t sc = sizeToClass(size);
        CHECK(sc < kNumClasses, "size %zu mapped to invalid class %d", size, sc);
        CHECK(classSize(sc) >= size, "size %zu mapped to class %d (size %u) which is too small",
              size, sc, classSize(sc));

        // Verify it's the tightest fit: previous class should be too small
        if (sc > 0) {
            CHECK(classSize(sc - 1) < size,
                  "size %zu mapped to class %d but class %d (size %u) would also fit",
                  size, sc, sc - 1, classSize(sc - 1));
        }
    }

    // Size 0 should map to class 0 (minimum allocation)
    CHECK(sizeToClass(0) == 0, "size 0 should map to class 0");

    // Sizes > kMaxSmallSize should return kNumClasses
    CHECK(sizeToClass(kMaxSmallSize + 1) == kNumClasses,
          "size %zu should be large", kMaxSmallSize + 1);
}

static void testClassSizes() {
    // All class sizes should be multiples of kMinAlignment
    for (int i = 0; i < kNumClasses; ++i) {
        CHECK(classSize(i) % kMinAlignment == 0,
              "class %d size %u not aligned to %zu", i, classSize(i), kMinAlignment);
    }

    // Classes should be in strictly increasing order
    for (int i = 1; i < kNumClasses; ++i) {
        CHECK(classSize(i) > classSize(i - 1),
              "class %d size %u <= class %d size %u", i, classSize(i), i - 1, classSize(i - 1));
    }

    // First class should be kMinAlignment (16)
    CHECK(classSize(0) == 16, "first class should be 16, got %u", classSize(0));

    // Last class should be kMaxSmallSize (16384)
    CHECK(classSize(kNumClasses - 1) == kMaxSmallSize,
          "last class should be %zu, got %u", kMaxSmallSize, classSize(kNumClasses - 1));
}

static void testSpanInfo() {
    // Every class should have at least 1 page and at least 1 object per span
    for (int i = 0; i < kNumClasses; ++i) {
        const auto& info = kSizeClasses[i];
        CHECK(info.pages >= 1, "class %d has 0 pages", i);
        CHECK(info.objects >= 1, "class %d has 0 objects", i);
        CHECK(info.pages <= kLongestSpanPages,
              "class %d has %u pages > max %u", i, info.pages, kLongestSpanPages);
        CHECK(info.objects == (info.pages * kPageSize) / info.size,
              "class %d object count mismatch", i);
    }
}

// Above 1 KiB a block is rounded up by less than an eighth of its size
// (8 classes per doubling, upstream #106; it was a quarter at 4), and
// SQLite's in-memory page takes the 4608 class.
static void testRoundingAboveOneKiB() {
    size_t worst = 0, worst_size = 0;
    for (size_t size = 1025; size <= kMaxSmallSize; ++size) {
        const size_t cls = classSize(sizeToClass(size));
        if ((cls - size) * 8 >= size && worst == 0) { worst = cls - size; worst_size = size; }
    }
    CHECK(worst == 0, "size %zu is rounded up by %zu bytes, an eighth of it or more",
          worst_size, worst);
    CHECK(classSize(sizeToClass(4400)) == 4608, "4400 B takes the %u class, not 4608",
          classSize(sizeToClass(4400)));
}

// The span of a capped class (see the note above kLongestSpanPages): it is
// longer than kMaxSpanPages only where that many pages hold fewer than
// kLongSpanMinObjects objects or leave more than 1/kLongSpanWasteDiv unused;
// where it may be longer, no length up to kLongestSpanPages leaves a smaller
// share unused; and it never holds fewer objects than kMaxSpanPages pages do.
static void testCappedSpanLengths() {
    int lengthened = 0;
    for (int i = 0; i < kNumClasses; ++i) {
        const auto& info = kSizeClasses[i];
        const uint64_t short_bytes = static_cast<uint64_t>(kMaxSpanPages) * kPageSize;
        if (static_cast<uint64_t>(kTargetObjectsPerSpan) * info.size <= short_bytes) {
            CHECK(info.pages <= static_cast<uint32_t>(kMaxSpanPages),
                  "class %d (%u B) is not capped and has %u pages", i, info.size, info.pages);
            continue;
        }
        const uint64_t short_objects = short_bytes / info.size;
        const uint64_t short_waste = short_bytes % info.size;
        const bool may = short_objects < kLongSpanMinObjects ||
                         short_waste * kLongSpanWasteDiv > short_bytes;
        const uint64_t bytes = static_cast<uint64_t>(info.pages) * kPageSize;
        const uint64_t waste = bytes % info.size;
        CHECK(info.pages >= static_cast<uint32_t>(kMaxSpanPages),
              "class %d (%u B): a capped span of %u pages, shorter than %d",
              i, info.size, info.pages, kMaxSpanPages);
        CHECK(info.objects >= short_objects, "class %d (%u B): %u objects in %u pages, %llu in %d",
              i, info.size, info.objects, info.pages, (unsigned long long)short_objects, kMaxSpanPages);
        if (!may) {
            CHECK(info.pages == static_cast<uint32_t>(kMaxSpanPages),
                  "class %d (%u B): %u pages, though %d hold %llu objects and leave %llu B",
                  i, info.size, info.pages, kMaxSpanPages,
                  (unsigned long long)short_objects, (unsigned long long)short_waste);
            continue;
        }
        if (info.pages > static_cast<uint32_t>(kMaxSpanPages)) ++lengthened;
        for (uint32_t p = kMaxSpanPages; p <= kLongestSpanPages; ++p) {
            const uint64_t b = static_cast<uint64_t>(p) * kPageSize;
            const uint64_t w = b % info.size;
            CHECK(w * bytes >= waste * b,
                  "class %d (%u B): %u pages leave %llu B, but %u pages would leave %llu B",
                  i, info.size, info.pages, (unsigned long long)waste, p, (unsigned long long)w);
        }
    }
    if (kPageSize == 4096) {
        // With SMASH_FINE_1K_CLASSES one of the eight added classes is
        // lengthened too: 1728 B leaves 1664 B of 8 pages (5 %), 128 B of 11.
        const int want = SMASH_FINE_1K_CLASSES ? 20 : 19;
        CHECK(lengthened == want, "%d classes have a span longer than %d pages (want %d)", lengthened, kMaxSpanPages, want);
#if SMASH_FINE_1K_CLASSES
        CHECK(kSizeClasses[sizeToClass(1728)].size == 1728 && kSizeClasses[sizeToClass(1728)].pages == 11,
              "1728 B: class of %u B, %u pages (want 1728, 11)",
              kSizeClasses[sizeToClass(1728)].size, kSizeClasses[sizeToClass(1728)].pages);
#endif
        auto span = [](size_t size) -> const SizeClassInfo& { return kSizeClasses[sizeToClass(size)]; };
        CHECK(span(4608).pages == 9 && span(4608).objects == 8, "4608 B: %u pages, %u objects (want 9, 8)",
              span(4608).pages, span(4608).objects);
        CHECK(span(5120).pages == 10 && span(5120).objects == 8, "5120 B: %u pages, %u objects (want 10, 8)",
              span(5120).pages, span(5120).objects);
        CHECK(span(15360).pages == 15 && span(15360).objects == 4, "15360 B: %u pages, %u objects (want 15, 4)",
              span(15360).pages, span(15360).objects);
        CHECK(span(640).pages == 8 && span(2048).pages == 8 && span(16384).pages == 8,
              "640, 2048 and 16384 B keep 8 pages: %u, %u, %u",
              span(640).pages, span(2048).pages, span(16384).pages);
    }
}

// A 1 KiB payload with a short header (Redis's 1030 B strings): 1152 B with
// 8 classes per doubling, 1088 B with SMASH_FINE_1K_CLASSES (from upstream
// #135).
static void testOneKibPlusHeader() {
    const uint32_t want = SMASH_FINE_1K_CLASSES ? 1088 : 1152;
    CHECK(classSize(sizeToClass(1030)) == want, "1030 B -> %u, want %u",
          classSize(sizeToClass(1030)), want);
    CHECK(classSize(sizeToClass(2049)) == 2304, "2049 B -> %u", classSize(sizeToClass(2049)));
}

// Minimal test runner
int main() {
    testSizeToClass();
    testClassSizes();
    testSpanInfo();
    testRoundingAboveOneKiB();
    testCappedSpanLengths();
    testOneKibPlusHeader();

    if (failures == 0) {
        fprintf(stderr, "size_classes: all tests passed\n");
        return 0;
    } else {
        fprintf(stderr, "size_classes: %d failures\n", failures);
        return 1;
    }
}
