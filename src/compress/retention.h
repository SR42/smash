// smash/src/compress/retention.h - break-even retention window (opt-in).
//
// SMASH_RETENTION=breakeven replaces the fixed thrash window (by default
// the cold floor, SMASH_THRASH_WINDOW_TICKS) with a per-bucket break-even
// window derived from a price: how many CPU-seconds one GiB held
// uncompressed for one second is worth (SMASH_RETENTION_PRICE, lambda).
//
// A compression pays for itself when the page stays compressed long enough:
// it saves m bytes (page size minus blob) for g seconds, worth lambda*m*g
// CPU-seconds, and costs c = compress + refault CPU when the page comes back.
// The break-even gap is
//
//     g* = c / (lambda * m)
//
// A refault sooner than g* means the compression lost money; that is
// exactly the event the thrash classifier feeds into the per-page back-off
// (recompress_count_) and the bucket bias. Replacing "came back within the
// cold floor" by "came back within g*" makes the back-off a ski-rental rule:
// a page keeps getting compressed while its compressions pay, and waits
// longer once they do not. c and m are measured live per (arena, bucket):
// m from the bucket's recent blob sizes, c from its codec time plus a fixed
// per-compression overhead and the process's mean fault service time.
//
// Only the classification threshold changes; no page state, lock or fault
// path step does (docs/ADAPTIVE_RETENTION.md, "Correctness").
//
// The helpers here are pure so tests/test_retention.cpp can check them.

#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace smash {
namespace retention {

struct Config {
    bool on = false;
    // lambda, CPU-seconds per GiB-second held uncompressed.
    double price = 0.5;
    // Window clamp in ticks. wmin 0 = the cold floor (the default window).
    uint32_t wmin_ticks = 0;
    uint32_t wmax_ticks = 120;
    // CPU per compression outside the codec (snapshot, protect, store,
    // bookkeeping), microseconds. Measured marginal compressor CPU per
    // compression on Unbound exceeds the codec time by about this much.
    double fixed_us = 12.0;
    // Fault service time used until the process has measured its own.
    double fault_us_default = 14.0;

    static Config fromEnv() {
        Config c;
        const char* m = std::getenv("SMASH_RETENTION");
        c.on = m && std::strcmp(m, "breakeven") == 0;
        if (const char* p = std::getenv("SMASH_RETENTION_PRICE")) {
            double v = std::atof(p);
            if (v > 0) c.price = v;
        }
        if (const char* p = std::getenv("SMASH_RETENTION_WMIN_SEC")) {
            int v = std::atoi(p);
            c.wmin_ticks = static_cast<uint32_t>(v < 0 ? 0 : v > 250 ? 250 : v);
        }
        if (const char* p = std::getenv("SMASH_RETENTION_WMAX_SEC")) {
            int v = std::atoi(p);
            c.wmax_ticks = static_cast<uint32_t>(v < 1 ? 1 : v > 250 ? 250 : v);
        }
        if (const char* p = std::getenv("SMASH_RETENTION_FIXED_US")) {
            double v = std::atof(p);
            if (v >= 0) c.fixed_us = v;
        }
        return c;
    }
};

// Break-even gap in ticks for a compression that costs cost_us microseconds
// (compress + refault) and saves saved_bytes, at price lambda (CPU-s per
// GiB-s), rounded up and clamped to [wmin, wmax]. No measured saving (an
// incompressible bucket) gives wmax: such a compression never pays.
inline uint32_t breakEvenTicks(double cost_us, double saved_bytes, double lambda,
                               double tick_sec, uint32_t wmin, uint32_t wmax) {
    if (wmin < 1) wmin = 1;
    if (wmax < wmin) wmax = wmin;
    if (!(saved_bytes > 0) || !(lambda > 0) || !(tick_sec > 0)) return wmax;
    const double gib = 1073741824.0;
    const double g_sec = cost_us * 1e-6 * gib / (lambda * saved_bytes);
    const double ticks = g_sec / tick_sec;
    if (!(ticks < static_cast<double>(wmax))) return wmax;   // also NaN
    uint32_t t = static_cast<uint32_t>(ticks);
    if (static_cast<double>(t) < ticks) ++t;                 // ceil
    return t < wmin ? wmin : t;
}

}  // namespace retention
}  // namespace smash
