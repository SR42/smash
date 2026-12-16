// Break-even window helper (src/compress/retention.h): g* = c / (lambda * m),
// in ticks, rounded up and clamped; and the SMASH_RETENTION_* env parsing.
#include "compress/retention.h"

#include <cstdio>
#include <cstdlib>

using namespace smash;

static int failures = 0;
#define CHECK(cond, msg, ...) do { \
    if (!(cond)) { fprintf(stderr, "FAIL: " msg "\n", ##__VA_ARGS__); ++failures; } \
} while (0)

int main() {
    using retention::breakEvenTicks;
    // 30 us per compress+refault, 3.4 KB saved, lambda 0.5 CPU-s per GiB-s:
    // g* = 30e-6 * 2^30 / (0.5 * 3400) = 18.95 s -> 19 ticks.
    CHECK(breakEvenTicks(30, 3400, 0.5, 1.0, 1, 120) == 19, "g* 30us/3400B/0.5 = %u",
          breakEvenTicks(30, 3400, 0.5, 1.0, 1, 120));
    // Doubling the price halves the gap (ceil(9.47) = 10).
    CHECK(breakEvenTicks(30, 3400, 1.0, 1.0, 1, 120) == 10, "g* at lambda 1 = %u",
          breakEvenTicks(30, 3400, 1.0, 1.0, 1, 120));
    // Clamps.
    CHECK(breakEvenTicks(30, 3400, 100.0, 1.0, 10, 120) == 10, "wmin clamp");
    CHECK(breakEvenTicks(30, 3400, 0.0001, 1.0, 10, 120) == 120, "wmax clamp");
    // A bucket that saves nothing never pays: wmax.
    CHECK(breakEvenTicks(30, 0, 0.5, 1.0, 10, 120) == 120, "no saving -> wmax");
    // Degenerate arguments.
    CHECK(breakEvenTicks(30, 3400, 0.5, 1.0, 0, 0) == 1, "wmin/wmax floor 1");
    CHECK(breakEvenTicks(30, 3400, 0.0, 1.0, 5, 50) == 50, "lambda 0 -> wmax");
    // Half-second ticks double the count.
    CHECK(breakEvenTicks(30, 3400, 0.5, 0.5, 1, 120) == 38, "0.5 s ticks = %u",
          breakEvenTicks(30, 3400, 0.5, 0.5, 1, 120));

    // Env parsing.
    unsetenv("SMASH_RETENTION");
    CHECK(!retention::Config::fromEnv().on, "off by default");
    setenv("SMASH_RETENTION", "breakeven", 1);
    setenv("SMASH_RETENTION_PRICE", "0.25", 1);
    setenv("SMASH_RETENTION_WMAX_SEC", "999", 1);
    setenv("SMASH_RETENTION_WMIN_SEC", "7", 1);
    retention::Config c = retention::Config::fromEnv();
    CHECK(c.on && c.price == 0.25 && c.wmax_ticks == 250 && c.wmin_ticks == 7,
          "parse on=%d price=%g wmax=%u wmin=%u", c.on, c.price, c.wmax_ticks, c.wmin_ticks);
    setenv("SMASH_RETENTION", "fixed", 1);
    setenv("SMASH_RETENTION_PRICE", "-3", 1);
    c = retention::Config::fromEnv();
    CHECK(!c.on && c.price == 0.5, "unknown mode off, bad price ignored");

    if (failures) return 1;
    fprintf(stderr, "test_retention: OK\n");
    return 0;
}
