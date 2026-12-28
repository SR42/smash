import json, os, random, subprocess, sys, threading
S = "/private/tmp/claude-504/s/990992575710/scratchpad"; os.chdir(f"{S}/ph")
L = {"glibc": None, "smash": f"{S}/bld-mac/libsmash.dylib", "anypage": f"{S}/bld-mac/libsmash_anypage.dylib"}
jobs = []
for r in range(3):
    b = [("hole", f"{z} {h}", c, r) for z in (32, 64, 256, 1024, 4096, 8192) for h in (10,) for c in L]
    b += [("hole", f"{z} {h}", c, r) for z in (64, 1024) for h in (3, 30) for c in L] + [("redis", "", c, r) for c in L]
    random.Random(r).shuffle(b); jobs += b
it = iter(jobs); lk = threading.Lock(); out = open("mac_small.jsonl", "w")
def lane(n):
    while True:
        with lk: j = next(it, None)
        if not j: return
        app, a, c, r = j; e = dict(os.environ)
        if app == "redis": cmd = [sys.executable, "redis_new.py", f"{S}/bld-mac/bench/deps/bin/redis-server-libc", L[c] or "-", str(25000 + n)]
        else:
            cmd = ["./coldhole", *a.split()]
            if L[c]: e["DYLD_INSERT_LIBRARIES"] = L[c]
        p = subprocess.run(cmd, env=e, capture_output=True, text=True); l = p.stdout.strip().split("\n")[-1]
        try: res = json.loads(l) if l[:1] == "{" else {k: float(v) for k, v in zip(l.split()[::2], l.split()[1::2])}
        except Exception: res = {}
        if p.returncode or not res: res["error"] = (p.stdout + p.stderr)[-300:]
        with lk: out.write(json.dumps({"app": (app + " " + a).strip(), "cfg": c, "rep": r, **res}) + "\n"); out.flush()
ts = [threading.Thread(target=lane, args=(i,)) for i in range(7)]
[t.start() for t in ts]; [t.join() for t in ts]
subprocess.run([sys.executable, "app_mac.py", "--build", f"{S}/bld-mac", "--alloc-dir", "/x", "--shim=", "--apps", "sqlite,rocksdb,leveldb,memcached,memcached-json,redis,redis-del,valkey",
                "--configs", "glibc,smash", "--runs", "3", "--idle", "60", "--serve", "15", "--lanes", ": :", "--port", "24000", "--json", "mac_apps.json"], stdout=open("mac_apps.log", "w"), stderr=subprocess.STDOUT)
print("done")
