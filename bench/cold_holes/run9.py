"""run9.py PLAN: run jobs in CPU-pinned lanes, shuffled within each repetition."""
import glob, json, os, random, subprocess, sys, threading
H = os.path.expanduser("~"); S, A = f"{H}/lib/libsmash.so", f"{H}/liba/libsmash.so"
CFG = {"glibc": ("-", []), "smash": (S, []), "5s": (S, ["SMASH_COLD_TIMEOUT_SEC=5"]), "2s": (S, ["SMASH_COLD_TIMEOUT_SEC=2"]), "anypage": (A, [])}
R = sorted(glob.glob(f"{H}/build/bench/deps/bin/redis-server-libc") or glob.glob(f"{H}/build/bench/deps/bin/redis-server"))[0]
plan = sys.argv[1]; jobs = []
if plan in ("clangd", "smoke"):
    reps, width, ntu = (3, 8, 150) if plan == "clangd" else (1, 8, 12)
    jobs = [("clangd", c, r) for r in range(reps) for c in (CFG if plan == "clangd" else ("glibc", "smash", "2s"))]
else:
    width = 2
    for r in range(4):
        b = [("nb", c, r) for c in CFG] + [("redis", c, r) for c in ("glibc", "smash", "anypage")]
        if r < 3:
            b += [(f"hole {z} 10", c, r) for z in (32, 64, 256, 1024, 4096, 8192) for c in ("glibc", "smash", "anypage")]
            b += [(f"hole {z} {h}", c, r) for z in (64, 1024) for h in (3, 30) for c in ("glibc", "smash", "anypage")]
        random.Random(r).shuffle(b); jobs += b
it = iter(jobs); lk = threading.Lock(); out = open(f"{plan}.jsonl", "w")
def lane(n):
    pin = f"{n * width}-{n * width + width - 1}"
    while True:
        with lk: j = next(it, None)
        if not j: return
        app, c, r = j; lib, ex = CFG[c]; e = dict(os.environ, PIN=pin)
        if app == "clangd": cmd = [sys.executable, "cd.py", "clangd", lib, "8", str(ntu), "2", *ex]
        elif app == "nb": cmd = ["taskset", "-c", pin, sys.executable, "nb.py", lib, "3", *ex]
        elif app == "redis": cmd = [sys.executable, "redis_new.py", R, lib, str(22000 + n), *ex]; e["PIN"] = str(n * width)
        else:
            cmd = ["taskset", "-c", pin, "./coldhole", *app.split()[1:]]
            if lib != "-": e["LD_PRELOAD"] = lib
        p = subprocess.run(cmd, env=e, capture_output=True, text=True)
        try:
            l = p.stdout.strip().split("\n")[-1]
            res = json.loads(l) if l[:1] == "{" else {k: float(v) for k, v in zip(l.split()[::2], l.split()[1::2])}
        except Exception: res = {}
        if p.returncode or not res: res["error"] = (p.stdout + p.stderr)[-500:]
        with lk: out.write(json.dumps({"app": app, "cfg": c, "rep": r, **res}) + "\n"); out.flush()
n = os.cpu_count() // width - (1 if width == 2 else 0)
ts = [threading.Thread(target=lane, args=(i,)) for i in range(n)]
[t.start() for t in ts]; [t.join() for t in ts]
open(f"{plan}.done", "w")
