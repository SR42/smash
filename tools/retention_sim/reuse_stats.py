#!/usr/bin/env python3
"""How often does a page come back to the compressor unchanged? For every pair
of consecutive compressions of a page: same snapshot hash or not, and what
ended the first one (read refault, write refault, shadow discard).
usage: reuse_stats.py TRACE"""
import sys
import numpy as np

EV = np.dtype([("t", "<u4"), ("page", "<u4"), ("type", "u1"), ("idle", "u1"),
               ("bucket", "<u2"), ("blob", "<u4"), ("hash", "<u4"), ("aux", "<u4")])
ev = np.fromfile(sys.argv[1], dtype=EV)
ev = ev[np.lexsort((ev["t"], ev["page"]))]
pg, ty, hs = ev["page"], ev["type"], ev["hash"]
c_idx = np.flatnonzero(ty == 1)
same_page = pg[c_idx[1:]] == pg[c_idx[:-1]]
same_hash = hs[c_idx[1:]] == hs[c_idx[:-1]]
# what ended the first compression: the event right after it
nxt = ty[np.minimum(c_idx[:-1] + 1, len(ev) - 1)]
names = {2: "read refault", 3: "write refault", 5: "shadow discard", 8: "write", 7: "freed", 9: "freed"}
print("pairs of consecutive compressions of a page: %d, same snapshot: %.1f%%" % (
    same_page.sum(), 100.0 * (same_page & same_hash).sum() / max(1, same_page.sum())))
for k, n in names.items():
    sel = same_page & (nxt == k)
    if sel.sum():
        print("  ended by %-15s %9d pairs, same snapshot %.1f%%" % (n, sel.sum(), 100.0 * (sel & same_hash).sum() / sel.sum()))
