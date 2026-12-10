// SMASH_PROFILE resolution (from upstream #117). ctest runs this binary
// several times with different environments (tests/CMakeLists.txt) and passes
// the expected effective values on the command line:
//   test_profile <cold_floor_ticks> <roi_threshold>
//                <compressor_idle or -> <empty_resident_mb or ->
// Checks that a profile supplies its values, that a variable set in the
// environment beats the profile, and that balanced / unset changes nothing.
// The cold floor and the empty-span cap are read where the allocator reads
// them (ROIConfig, Slab); that the compressor's threads really run at
// SCHED_IDLE under the latency profile is test_profile_latency_idle.
#include "smash/config.h"
#include "compress/compression_roi.h"
#include "core/slab.h"
#include <cstdio>
#include <cstring>

using namespace smash;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static bool sameOpt(const char* got, const char* want) {
    if (std::strcmp(want, "-") == 0) return got == nullptr;
    return got && std::strcmp(got, want) == 0;
}

int main(int argc, char** argv) {
    if (argc != 5) { std::fprintf(stderr, "usage: see source\n"); return 2; }

    // Table invariants (independent of the environment).
    CHECK(profileDefault(SmashProfile::Balanced, "SMASH_COLD_TIMEOUT_SEC") == nullptr);
    CHECK(profileDefault(SmashProfile::Balanced, "SMASH_EMPTY_RESIDENT_MB") == nullptr);
    CHECK(profileDefault(SmashProfile::Balanced, "SMASH_COMPRESSOR_IDLE") == nullptr);
    // The ROI threshold is deliberately not profile-covered (agents/env-vars.md).
    CHECK(profileDefault(SmashProfile::Memory, "SMASH_ROI_THRESHOLD") == nullptr);
    CHECK(profileDefault(SmashProfile::Latency, "SMASH_NOT_A_KNOB") == nullptr);
    CHECK(parseSmashProfile("latency") == SmashProfile::Latency);
    CHECK(parseSmashProfile("memory") == SmashProfile::Memory);
    CHECK(parseSmashProfile("balanced") == SmashProfile::Balanced);
    CHECK(parseSmashProfile("bogus") == SmashProfile::Balanced);
    CHECK(parseSmashProfile(nullptr) == SmashProfile::Balanced);

    // Effective values for this process's environment.
    auto& cfg = ROIConfig::instance();
    cfg.init(nullptr);
    const unsigned want_floor = static_cast<unsigned>(std::atoi(argv[1]));
    const unsigned want_roi = static_cast<unsigned>(std::atoi(argv[2]));
    const size_t cap = Slab::residentEmptyCapBytes();
    std::printf("profile=%s floor=%u roi=%u idle=%s cold_ticks=%d empty_cap=%zu MiB\n",
                smashProfileName(getSmashProfile()), cfg.cold_ticks_floor, cfg.roi_threshold,
                envOrProfile("SMASH_COMPRESSOR_IDLE") ? envOrProfile("SMASH_COMPRESSOR_IDLE") : "-",
                getColdTicks(), cap >> 20);
    CHECK(cfg.cold_ticks_floor == want_floor);
    CHECK(cfg.roi_threshold == want_roi);
    CHECK(sameOpt(envOrProfile("SMASH_COMPRESSOR_IDLE"), argv[3]));
    CHECK(sameOpt(envOrProfile("SMASH_EMPTY_RESIDENT_MB"), argv[4]));
    // What the slab holds its empty spans under: the given number, or the
    // built-in RAM/32 clamped to 64 MiB..1 GiB.
    if (std::strcmp(argv[4], "-") != 0)
        CHECK(cap == static_cast<size_t>(std::atol(argv[4])) << 20);
    else
        CHECK(cap >= (size_t{64} << 20) && cap <= (size_t{1} << 30));
    // getColdTicks (cooling-close, telemetry) and the ROI floor are one setting.
    CHECK(getColdTicks() == static_cast<int>(want_floor));
    // Set from the environment, or supplied by a profile like a default.
    const bool env_set = std::getenv("SMASH_COLD_TIMEOUT_SEC") || std::getenv("SMASH_COLD_TICKS");
    CHECK(coldTicksSetting().overridden == env_set);

    if (failures) return 1;
    std::printf("PASS\n");
    return 0;
}
