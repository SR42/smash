#!/usr/bin/env python3
"""Summary of a SMASH_RETENTION_TRACE file: events by type per time bin, and
the distribution of time-compressed before a refault.
usage: trace_stats.py TRACE [--bin 20]"""
import argparse
import numpy as np

EV = np.dtype([("t", "<u4"), ("page", "<u4"), ("type", "u1"), ("idle", "u1"),
               ("bucket", "<u2"), ("blob", "<u4"), ("hash", "<u4"), ("aux", "<u4")])
NAMES = {1: "comp", 2: "rf_read", 3: "rf_write", 4: "prefetch", 5: "shadow_disc", 6: "restored",
         7: "freed_c", 8: "write", 9: "freed_r"}
ap = argparse.ArgumentParser()
ap.add_argument("trace")
ap.add_argument("--bin", type=float, default=20.0)
a = ap.parse_args()
ev = np.fromfile(a.trace, dtype=EV)
t = ev["t"] / 1000.0
print("events %d, t_end %.1f s, pages %d" % (len(ev), t.max(), len(np.unique(ev["page"]))))
bins = np.arange(0, t.max() + a.bin, a.bin)
print("t_bin " + " ".join("%11s" % NAMES[k] for k in sorted(NAMES)))
for lo in bins[:-1]:
    sel = (t >= lo) & (t < lo + a.bin)
    print("%5.0f " % lo + " ".join("%11d" % int((ev["type"][sel] == k).sum()) for k in sorted(NAMES)))
c = ev[ev["type"] == 1]
print("codec us: mean %.2f p50 %.0f p99 %.0f; blob bytes mean %.0f (zero pages %.1f%%)" % (
    c["aux"].mean(), np.percentile(c["aux"], 50), np.percentile(c["aux"], 99), c["blob"].mean(),
    100.0 * (c["blob"] == 0).mean()))
r = ev[(ev["type"] == 2) | (ev["type"] == 3)]
print("refaults: %d, read share %.1f%%" % (len(r), 100.0 * (r["type"] == 2).mean()))
