#!/usr/bin/env python3
"""Run the cold-page workloads, shuffled within each repetition, one job per lane.

  run.py --build BUILD [--anypage LIB] [--out runs.jsonl]
         [--workloads hole,redis,notebook,clangd] [--configs glibc,smash,anypage]
         [--runs 3] [--lanes 2] [--cpus 2] [--files 150]

glibc is the system allocator.  smash is BUILD/libsmash.  anypage is a libsmash
built with -DSMASH_ABLATION_PLACE_ANY_PAGE=ON (--anypage).  2s and 5s are smash
with that cold timeout.  Linux pins each lane to --cpus CPUs, macOS does not.
clangd wants --cpus 8.  Compiles cold_hole.c itself; redis needs
BUILD/bench/deps/bin.  Read the output with summarize.py."""
import argparse, json, os, random, subprocess, sys, tempfile, threading
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import proc_mem as pm

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("--build", required=True); ap.add_argument("--anypage", default=""); ap.add_argument("--out", default="runs.jsonl")
ap.add_argument("--workloads", default="hole,redis"); ap.add_argument("--configs", default="glibc,smash")
ap.add_argument("--runs", type=int, default=3); ap.add_argument("--lanes", type=int, default=2); ap.add_argument("--cpus", type=int, default=2)
ap.add_argument("--files", type=int, default=150); ap.add_argument("--port", type=int, default=22000)
ap.add_argument("--sizes", default="32,64,256,1024,4096,8192")
a = ap.parse_args()
B = os.path.abspath(a.build); lib = f"{B}/libsmash.{'dylib' if pm.MAC else 'so'}"
CFG = {"glibc": ("-", []), "smash": (lib, []), "anypage": (a.anypage and os.path.abspath(a.anypage), []),
       "2s": (lib, ["SMASH_COLD_TIMEOUT_SEC=2"]), "5s": (lib, ["SMASH_COLD_TIMEOUT_SEC=5"])}
names = a.configs.split(","); work = a.workloads.split(",")
if bad := set(names) - set(CFG) or set(work) - {"hole", "redis", "notebook", "clangd"}: ap.error(f"unknown {bad}")
for c in names:
    if c != "glibc" and not os.path.isfile(CFG[c][0]): ap.error(f"{c}: no library at '{CFG[c][0]}'")
if not pm.MAC and a.lanes * a.cpus > os.cpu_count(): ap.error("more lanes than CPUs")
hole = os.path.join(tempfile.mkdtemp(), "cold_hole")
if "hole" in work: subprocess.run(["cc", "-O2", "-o", hole, f"{HERE}/cold_hole.c"], check=True)

jobs = []
for r in range(a.runs):
    apps = [w for w in work if w != "hole"]
    if "hole" in work:
        sizes = [int(z) for z in a.sizes.split(",")]
        apps += [f"hole {z} 10" for z in sizes] + [f"hole {z} {h}" for z in (64, 1024) if z in sizes for h in (3, 30)]
    b = [(w, c, r) for w in apps for c in names]
    random.Random(r).shuffle(b); jobs += b
it = iter(jobs); lk = threading.Lock(); out = open(a.out, "w"); failed = 0

def lane(n):
    global failed
    pin = "" if pm.MAC else f"{n * a.cpus}-{(n + 1) * a.cpus - 1}"
    ts = ["taskset", "-c", pin] if pin else []
    while True:
        with lk: j = next(it, None)
        if not j: return
        app, c, r = j; so, ex = CFG[c]; e = {**os.environ, "PIN": pin}; py = [sys.executable]
        if app == "clangd": cmd = [*py, f"{HERE}/clangd_edit.py", "clangd", so, "8", str(a.files), "2", *ex]
        elif app == "notebook": cmd = [*ts, *py, f"{HERE}/notebook.py", so, "3", *ex]
        elif app == "redis":  # the server gets one CPU, the client floats
            cmd = [*py, f"{HERE}/redis_small.py", f"{B}/bench/deps/bin/redis-server-libc", so, str(a.port + n), *ex]
            e["PIN"] = pin.split("-")[0]
        else: cmd = [*ts, hole, *app.split()[1:]]; e = pm.env_for([] if so == "-" else [so], dict(x.split("=") for x in ex))
        p = subprocess.run(cmd, env=e, capture_output=True, text=True)
        try:
            l = p.stdout.strip().split("\n")[-1]
            res = json.loads(l) if l[:1] == "{" else {k: float(v) for k, v in zip(l.split()[::2], l.split()[1::2])}
        except ValueError: res = {}
        if p.returncode or not res: res["error"] = (p.stdout + p.stderr)[-500:]
        with lk:
            failed += "error" in res
            out.write(json.dumps({"app": app, "cfg": c, "rep": r, **res}) + "\n"); out.flush()
ts = [threading.Thread(target=lane, args=(i,)) for i in range(a.lanes)]
[t.start() for t in ts]; [t.join() for t in ts]
sys.exit(f"{failed} of {len(jobs)} runs failed: see {a.out}" if failed else 0)
