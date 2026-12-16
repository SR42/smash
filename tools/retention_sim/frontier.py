#!/usr/bin/env python3
"""Tables from retention_sim.py --json outputs: the RSS-vs-CPU Pareto frontier
per workload, each policy's distance from master, and J(lambda) / J_oracle.
usage: frontier.py NAME=RESULT.json ... [--md]"""
import json, sys

GIB = float(1 << 30)


def J(st, lam, M):
    return st["cpu_s"] + lam * (M - st["saved"]) / GIB


def pareto(rows):
    """rows: (cpu, saved, label). Non-dominated: no other row has cpu <= and saved >= (one strict)."""
    out = []
    for c, s, l in rows:
        dom = any((c2 <= c and s2 >= s) and (c2 < c or s2 > s) for c2, s2, _ in rows)
        if not dom:
            out.append((c, s, l))
    return sorted(out)


def main():
    md = "--md" in sys.argv
    args = [x for x in sys.argv[1:] if x != "--md"]
    for arg in args:
        name, path = arg.split("=", 1)
        R = json.load(open(path))
        runs = [r for r in R["runs"] if ":keep-" not in r["label"]]
        m = next(r for r in runs if r["label"] == "master:T10:W10")
        print("\n## %s  (window %.0f-%.0f s; master: %d compressions, %d faults, %.2f CPU s, %.1f MiB saved)\n" % (
            name, R["info"]["window"][0], R["info"]["window"][1], m["comp"], m["fault"], m["cpu_s"], m["saved_mib"]))
        rows = [(r["cpu_s"], r["saved_mib"], r["label"]) for r in runs]
        fr = pareto(rows)
        print("Pareto frontier (CPU s, saved MiB) and change vs master:\n")
        print("| policy | compressions | faults | CPU s | saved MiB | dCPU | dRSS MiB |")
        print("|---|---|---|---|---|---|---|")
        lab = {r["label"]: r for r in runs}
        for c, s, l in fr:
            r = lab[l]
            print("| %s | %d | %d | %.2f | %.1f | %+.1f%% | %+.1f |" % (
                l, r["comp"], r["fault"], c, s, 100 * (c / m["cpu_s"] - 1), m["saved_mib"] - s))
        dom = [r for r in runs if r["cpu_s"] <= m["cpu_s"] and r["saved_mib"] >= m["saved_mib"] and r is not m]
        print("\nPolicies that Pareto-dominate master: %s" % (", ".join(
            "%s (CPU %+.1f%%, RSS %+.1f MiB)" % (r["label"], 100 * (r["cpu_s"] / m["cpu_s"] - 1), m["saved_mib"] - r["saved_mib"])
            for r in dom) or "none"))
        print("\nJ(lambda) / J_oracle (lambda in CPU-s per GiB-s; oracle knows every access):\n")
        lams = sorted({float(k.split(":")[0]) for k in R["oracle"]})
        fams = ["master:T10:W10"]
        best = {}
        for lam in lams:
            o = R["oracle"]["%g:0" % lam]
            M = o["M_all"]
            jo = J(o, lam, M)
            od = R["oracle"]["%g:2" % lam]
            for r in runs:
                fam = r["label"].split(":")[0]
                v = J(r, lam, M) / jo
                if fam not in best or lam not in best[fam] or v < best[fam][lam][0]:
                    best.setdefault(fam, {})[lam] = (v, r["label"])
            best.setdefault("oracle+2s", {})[lam] = (J(od, lam, M) / jo, "oracle delay 2 s")
            best.setdefault("_master", {})[lam] = (J(m, lam, M) / jo, "master")
        fam_order = ["_master", "master", "fixed", "bewin", "ski", "skibo", "aimd", "quant", "pi", "pay", "two", "grid", "oracle+2s"]
        print("| family (best member) | " + " | ".join("%g" % l for l in lams) + " |")
        print("|---|" + "---|" * len(lams))
        for f in fam_order:
            if f not in best:
                continue
            print("| %s | " % ("master (T10 W10)" if f == "_master" else f) + " | ".join(
                "%.3f" % best[f][l][0] for l in lams) + " |")
        def bestm(l):
            c = [(best[f][l][0], best[f][l][1]) for f in best if not f.startswith(("_", "oracle"))]
            return min(c)[1]
        print("\nbest member per lambda: " + "; ".join("%g: %s" % (l, bestm(l)) for l in lams))
        keeps = [r for r in R["runs"] if ":keep-" in r["label"]]
        if keeps:
            print("\nKept blobs on master (T10 W10):\n")
            print("| controller | reuse hits / tries | compressor CPU saved s | kept MiB (mean) | net at its lambda (CPU s) |")
            print("|---|---|---|---|---|")
            for r in keeps:
                lam = float(r["label"].split(":lam")[-1])
                net = r["keep_cpu_saved"] - lam * r["keep_held"] / GIB
                print("| %s | %d / %d | %.3f | %.1f | %+.3f |" % (
                    r["label"].split(":keep-")[1], r["keep_hits"], r["keep_tries"], r["keep_cpu_saved"],
                    r["keep_held_mib"], net))


main()
