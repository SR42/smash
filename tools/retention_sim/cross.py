#!/usr/bin/env python3
"""Cross-workload table: each policy's change vs master (T10 W10) on every
simulated trace, and which policies dominate master on all of them.

usage: cross.py name=sim.json ... [--grep REGEX]
"""
import argparse, json, re


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("sims", nargs="+")
    ap.add_argument("--grep", default=".")
    a = ap.parse_args()
    data = {}
    for s in a.sims:
        n, p = s.split("=", 1)
        R = json.load(open(p))
        runs = {r["label"]: r for r in R["runs"] if ":keep-" not in r["label"]}
        data[n] = (runs, runs["master:T10:W10"])
    names = list(data)
    labels = [l for l in data[names[0]][0] if re.search(a.grep, l) and all(l in data[n][0] for n in names)]
    hdr = "| policy | " + " | ".join(names) + " | dominates on |"
    print(hdr)
    print("|---|" + "---|" * (len(names) + 1))
    rows = []
    for l in labels:
        cells = []; dom = 0
        for n in names:
            r = data[n][0][l]; m = data[n][1]
            dc = (r["cpu_s"] / m["cpu_s"] - 1) * 100 if m["cpu_s"] else 0.0
            dr = m["saved_mib"] - r["saved_mib"]   # + = more RSS than master
            if r["cpu_s"] <= m["cpu_s"] * 1.0001 and r["saved_mib"] >= m["saved_mib"] - 1e-6:
                dom += 1
            c = "%+.1f%% / %+.0f" % (dc, dr)
            cells.append(c)
        rows.append((dom, l, cells))
    rows.sort(key=lambda x: (-x[0], x[1]))
    for dom, l, cells in rows:
        print("| %s | %s | %d/%d |" % (l, " | ".join(cells), dom, len(names)))
    print("\ncells: CPU change / RSS change in MiB (positive = more resident than master)")


main()
