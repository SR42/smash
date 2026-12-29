"""Medians of run.py output.  summarize.py runs.jsonl..."""
import collections, json, statistics as st, sys
g = collections.OrderedDict(); err = []
for f in sys.argv[1:]:
    for l in open(f):
        r = json.loads(l)
        if "error" in r: err.append(r); continue
        g.setdefault(r["app"], collections.OrderedDict()).setdefault(r["cfg"], []).append(r)
K = {"clangd": "index_s peak index_mem idle_mem work_mem hover_p50 comp_p50 comp_max work_cpu smash_compressor_cpu_seconds_total smash_compressions_total",
     "notebook": "load_s peak load_mem work_mem idle_mem idle_late cell_p50 cell_max first_max cells_s smash_compressor_cpu_seconds_total smash_compressions_total",
     "redis": "fill_s idle_late serve_mem serve_late get_p50 get_p99 set_p50 set_p99 serve_cpu smash_compressor_cpu_seconds_total smash_tracking_faults_total"}
O = ["glibc", "smash", "5s", "2s", "anypage"]
for a, c in g.items():
    if a.startswith("hole"): continue
    ks = K[a].split(); print(f"\n{a:8s} n " + " ".join(f"{k.replace('smash_','').replace('_seconds_total','')[:11]:>11s}" for k in ks))
    for k in O:
        if k in c: print(f"{k:8s} {len(c[k])} " + " ".join(f"{st.median(r.get(x, 0) for r in c[k]):11.1f}" for x in ks))
    w = {"clangd": "work_mem", "notebook": "work_mem", "redis": "serve_late"}[a]
    print("  range", w, {k: (round(min(r[w] for r in c[k])), round(max(r[w] for r in c[k]))) for k in O if k in c})
print("\nsize hole%   n | idle: glibc smash any | mem: glibc smash any | p99 us: glibc smash any")
for a in sorted((a for a in g if a.startswith("hole")), key=lambda a: (int(a.split()[2]), int(a.split()[1]))):
    c = g[a]; m = lambda k, f: st.median(r[f] for r in c[k]) if k in c else float("nan")
    print(f"{a[5:]:9s} {[len(c[k]) for k in c]} | " + " | ".join(" ".join(f"{m(k, f):7.1f}" for k in ("glibc", "smash", "anypage")) for f in ("idle", "mem", "p99")))
print("errors", len(err), err[:3])
