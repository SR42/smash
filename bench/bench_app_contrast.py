#!/usr/bin/env python3
"""The paper's applications, with and without replacing malloc.

Configurations, all unmodified programs under LD_PRELOAD:
  glibc, jemalloc, mimalloc         no smash
  jemalloc+smash, mimalloc+smash    the allocator is preloaded AHEAD of
        libsmash: it serves malloc, and smash only compresses the pages it maps
        (external tracking)
  smash-noopt                       smash's allocator, one arena, no zeroing
  smash                             smash replaces malloc
  smash@VAR=VALUE[@...]             smash with environment variables set (ablations)
  smash-nozero                      smash built with -DSMASH_ABLATION_NO_ZERO_DEFERRED
  smash-anypage                     ... with -DSMASH_ABLATION_PLACE_ANY_PAGE=ON
  smash-large16k                    ... with -DSMASH_LARGE_ALLOC_VM_THRESHOLD=16384
smash runs with its default settings and so do the servers (the older harness
lowered the cold timeout and Redis's hz).

Every run: fill, idle (--idle s), serve a hot 5% (--serve s), then touch cold
data (in-process: the oldest 10% once; Redis/Valkey: uniform GETs). Memory is
sampled once a second from /proc/<pid>/smaps_rollup; each phase reports its
time average. A shuffled block holds every (app, config) pair once, and each
lane takes the next job, so configurations are interleaved.

macOS works too (libraries are .dylib, memory is phys_footprint, no pinning:
pass --lanes ": :", one ":" per lane; fewer client threads, and memcached is
driven from Python instead of memtier). phys_footprint leaves out file-backed
pages, so LevelDB's mapped tables are not counted there.

MongoDB (--apps mongodb, needs pymongo and --mongod) must be built with
--allocator=system: the released mongod defines malloc and mmap itself, so no
preloaded library can replace either. --apps mongodb-stock runs that binary.

    python3 bench/bench_app_contrast.py --build build --alloc-dir ~/alloc/lib \\
        --memtier ~/memtier/memtier_benchmark --lanes "0-3:4-7 8-11:12-15" --json out.json
"""
import argparse
import csv
import json
import multiprocessing
import os
import random
import re
import socket
import statistics
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import proc_mem as pm  # noqa: E402

EXT = "dylib" if pm.MAC else "so"

APPS = ("sqlite", "rocksdb", "leveldb", "memcached", "memcached-json", "redis", "redis-del", "valkey")
CONFIGS = ("glibc", "jemalloc", "mimalloc", "jemalloc+smash", "mimalloc+smash", "smash-noopt", "smash")


def preload(a, cfg):
    libs = {"jemalloc": f"{a.alloc_dir}/libjemalloc.{EXT}", "mimalloc": f"{a.alloc_dir}/libmimalloc.{EXT}",
            "smash": f"{a.build}/libsmash.{EXT}",
            **{f"smash-{x}": f"{a.build}/libsmash_{x}.{EXT}" for x in ("noopt", "nozero", "large16k", "anypage")}}
    cfg = cfg.split("@")[0]
    if cfg == "glibc":
        return []
    ls = [os.path.realpath(libs[x]) for x in cfg.split("+")]
    # strdup_shim.c: only for a libsmash without src/linux_foreign_malloc.cpp.
    return [os.path.realpath(a.shim), *ls] if a.shim and "+" in cfg else ls


cpu_s = pm.cpu


class Sampler(threading.Thread):
    """1 Hz memory samples, labelled with the current phase."""

    def __init__(self, pid):
        super().__init__(daemon=True)
        self.pid, self.phase, self.rows, self.cpu, self.t = pid, "fill", [], {}, {}
        self.stop = threading.Event()
        self.mark("fill")
        self.start()

    def mark(self, phase):
        now, cpu = time.time(), cpu_s(self.pid)
        if self.phase in self.t:
            self.t[self.phase] = now - self.t[self.phase]
            self.cpu[self.phase] = cpu - self.cpu[self.phase]
        self.phase, self.t[phase], self.cpu[phase] = phase, now, cpu

    def run(self):
        while not self.stop.is_set():
            try:
                if pm.MAC:
                    m = pm.mem(self.pid)
                    self.rows.append((time.time(), self.phase, m, m, m))
                    time.sleep(1)
                    continue
                with open(f"/proc/{self.pid}/smaps_rollup") as f:
                    m = dict(re.findall(r"^(Rss|Anonymous|Private_Dirty): +(\d+)", f.read(), re.M))
                if m:
                    self.rows.append((time.time(), self.phase, *(int(m[k]) / 1024 for k in
                                                                 ("Rss", "Anonymous", "Private_Dirty"))))
            except OSError:
                return
            self.stop.wait(1)

    def summary(self):
        if pm.MAC:
            r = {"peak_mb": max(x[2] for x in self.rows)}
        else:
            with open(f"/proc/{self.pid}/status") as f:
                r = {"peak_mb": int(re.search(r"VmHWM:\s+(\d+)", f.read()).group(1)) / 1024}
        for p in dict.fromkeys(x[1] for x in self.rows):
            xs = [x for x in self.rows if x[1] == p]
            if p == "done":
                continue
            r[f"{p}_rss"], r[f"{p}_dirty"] = (statistics.mean(x[i] for x in xs) for i in (2, 4))
            r[f"{p}_cpu_s"], r[f"{p}_s"] = self.cpu[p], self.t[p]
            if p == "idle":
                r["idle_end_rss"] = xs[-1][2]
        r["timeline"] = [(round(x[0] - self.rows[0][0], 1), x[1], round(x[2], 1), round(x[4], 1)) for x in self.rows]
        return r


def check_libs(pid, libs):
    if pm.MAC:
        return  # /proc only
    with open(f"/proc/{pid}/maps") as f:
        m = f.read()
    for x in ("libjemalloc", "libmimalloc", "libsmash"):
        if (x in m) != any(x in lib for lib in libs):
            raise RuntimeError(f"{x} loaded does not match the configuration")


def inprocess(a, app, pin, env, libs, d):
    exe = {"rocksdb": "bench_rocksdb_builtin"}.get(app, f"bench_{app}")
    cmd = [*pin, f"{a.build}/bench/{exe}", "--cool", str(a.idle), "--serve", str(a.serve)]
    if app != "sqlite":
        cmd += ["--db", f"{d}/db"]
    p = subprocess.Popen(cmd, env=env, stdout=open(f"{d}/out", "w"), stderr=subprocess.PIPE, text=True)
    s, r, err = None, None, []
    marks = (("Cooling", "idle"), ("Serve phase", "serve"), ("Serving hot", "serve"), ("Cold re-access", "cold"))
    for line in p.stderr:
        err.append(line)
        if s is None:  # the first line comes from the exec'ed program
            s = Sampler(p.pid)
            check_libs(p.pid, libs)
        for m, ph in marks:
            if line.startswith(m):
                s.mark(ph)
        if line.startswith(("Cold access", "Cold query p50")):
            s.mark("done")
            r = s.summary()
    if p.wait() or r is None:
        raise RuntimeError(f"exit {p.returncode}: {''.join(err)[-300:]}")
    with open(f"{d}/out") as f:
        m = dict(re.findall(r"^METRIC (\w+) ([\d.]+)", f.read(), re.M))
    r.update(ops_s=float(m["ops_per_sec"]), p50_us=float(m["hot_p50_us"]), p99_us=float(m["hot_p99_us"]),
             cold_p50_us=float(m["cold_p50_us"]), cold_p99_us=float(m["cold_p99_us"]))
    return r


WORDS = ("error pending shipped customer invoice retry region address delivered account "
         "warehouse priority returned active").split()


def record(rng, i):
    v = f'{{"id":{i},"uuid":"{rng.getrandbits(128):032x}","ts":{1700000000 + rng.randrange(90000000)},"log":['
    want = 150 + int(1100 * rng.random() ** 2)  # mean about 500 bytes
    while len(v) < want:
        v += f'{{"st":"{rng.choice(WORDS)}","who":"{rng.choice(WORDS)}","amt":{rng.randrange(10**8) / 100}}},'
    return v + "null]}"


def fill_memcached(port, n, rich):
    s = socket.create_connection(("127.0.0.1", port), timeout=60)
    rng = random.Random(7)
    for lo in range(0, n, 200):
        out = []
        for i in range(lo, min(n, lo + 200)):
            v = record(rng, i) if rich else (f"entry_{i:07d}_" + "abcdefghij" * 50)[:500]
            out.append(f"set key:{i} 0 0 {len(v)}\r\n{v}\r\n")
        s.sendall("".join(out).encode())
        got = b""
        while got.count(b"\r\n") < len(out):
            got += s.recv(65536)
        if got != b"STORED\r\n" * len(out):
            raise RuntimeError(f"memcached fill: {got[:80]}")
    s.close()


def fill_redis(port, n, size, rich):
    """redis-benchmark's key names, in key order, a different value for each key:
    JSON records of about size bytes, or its random characters."""
    s = socket.create_connection(("127.0.0.1", port), timeout=60)
    rng = random.Random(7)
    tr = bytes(48 + (i & 63) for i in range(256))
    for lo in range(0, n, 500):
        out = []
        for i in range(lo, min(n, lo + 500)):
            if not rich:
                v = rng.randbytes(size).translate(tr)
            elif size >= 500:
                v = record(rng, i).encode()
            else:
                v = (f'{{"id":{i},"st":"{rng.choice(WORDS)}","who":"{rng.choice(WORDS)}","ts":{1700000000 + rng.randrange(90000000)},'
                     f'"amt":{rng.randrange(10**8) / 100}}}').encode()
            out.append(b"*3\r\n$3\r\nSET\r\n$16\r\nkey:%012d\r\n$%d\r\n%s\r\n" % (i, len(v), v))
        s.sendall(b"".join(out))
        got = 0
        while got < 5 * len(out):
            got += len(s.recv(65536))
    s.close()


def mc_stats(port):
    with socket.create_connection(("127.0.0.1", port), timeout=10) as s:
        s.sendall(b"stats\r\n")
        b = b""
        while not b.endswith(b"END\r\n"):
            b += s.recv(65536)
    return {x.split()[1].decode(): x.split()[2].decode() for x in b.splitlines() if x.startswith(b"STAT")}


def mc_part(port, lo, hi, secs, w, q):
    s = socket.create_connection(("127.0.0.1", port), timeout=60)
    f, rng, lat, end = s.makefile("rb"), random.Random(w), [], time.time() + secs
    while time.time() < end:
        t = time.perf_counter()
        s.sendall(b"get key:%d\r\n" % rng.randrange(lo, hi))
        n = int(f.readline().split()[3])
        f.read(n + 2)
        f.readline()
        lat.append(time.perf_counter() - t)
    q.put(lat)


def mc_serve(port, lo, hi, secs):
    q = multiprocessing.Queue()
    ps = [multiprocessing.Process(target=mc_part, args=(port, lo, hi, secs, w, q)) for w in range(3)]
    for p in ps:
        p.start()
    lat = sorted(x for _ in ps for x in q.get(timeout=600))
    for p in ps:
        p.join()
    return len(lat) / secs, 1e6 * lat[len(lat) // 2], 1e6 * lat[len(lat) * 99 // 100]


def mongo_doc(i):
    v = json.dumps({"id": i, "name": f"user_{i}", "email": f"user{i}@example.com",
                    "address": f"123 Main St, City {i % 100}, State {i % 50}", "phone": f"+1-555-{i % 10000:04d}",
                    "notes": f"This is a note for user {i}. It contains some repetitive text that should "
                             "compress well. "})
    return v[:512].ljust(512)


def mongo_part(port, op, lo, hi, secs, w, q):
    import pymongo
    c = pymongo.MongoClient("127.0.0.1", port).bench.data
    if op == "fill":
        for i in range(lo, hi, 5000):
            c.insert_many([{"_id": k, "value": mongo_doc(k)} for k in range(i, min(hi, i + 5000))], ordered=False)
        return q.put([])
    rng, lat, end = random.Random(w), [], time.time() + secs
    keys = iter(range(lo, hi)) if op == "scan" else iter(lambda: rng.randrange(lo, hi), None)
    for k in keys:
        if op == "hot" and time.time() > end:
            break
        t = time.perf_counter()
        x = c.find_one({"_id": k})
        lat.append(time.perf_counter() - t)
        if x["value"] != mongo_doc(k):
            sys.exit("wrong document")
    q.put(lat)


def mongo_client(port, op, lo, hi, secs):
    """Four client processes; prints operations/s, p50 and p99 (us)."""
    q, n, t = multiprocessing.Queue(), 4, time.time()
    cut = [lo + (hi - lo) * i // n for i in range(n + 1)]
    ps = [multiprocessing.Process(target=mongo_part, args=(
        port, op, *((lo, hi) if op == "hot" else cut[w:w + 2]), secs, w, q)) for w in range(n)]
    for p in ps:
        p.start()
    lat = sorted(x for _ in ps for x in q.get(timeout=600))
    for p in ps:
        p.join()
        if p.exitcode:
            sys.exit(1)
    if lat:
        print(len(lat) / (time.time() - t), 1e6 * lat[len(lat) // 2], 1e6 * lat[len(lat) * 99 // 100])


def server(a, app, pins, port, env, libs, d):
    pin_s, pin_c = pins
    num = re.findall(r"redis-(\d+)", app)
    VAL = int(num[0]) if num else 2000
    if num := re.findall(r"json(\d+)", app):
        VAL = int(num[0])
    KEYS = 200000 if VAL == 2000 else 500000 if VAL == 500 else 2000000
    bins, kind = f"{a.build}/bench/deps/bin", app.split("-")[0]
    if kind == "memcached":
        cmd = [f"{bins}/memcached", "-p", str(port), "-m", "1024", "-l", "127.0.0.1"]
    elif kind == "mongodb":
        cmd = [a.mongod_stock if app == "mongodb-stock" else a.mongod, "--port", str(port), "--dbpath", d,
               "--wiredTigerCacheSizeGB", "0.5"]
    else:
        cmd = [f"{bins}/{kind}-server-libc", "--port", str(port), "--save", "", "--appendonly", "no", "--dir", d]
    p = subprocess.Popen([*pin_s, *cmd], env=env, stdout=open(f"{d}/out", "w"), stderr=subprocess.STDOUT)
    try:
        for _ in range(100):
            try:
                socket.create_connection(("127.0.0.1", port), timeout=1).close()
                break
            except OSError:
                time.sleep(0.1)
        else:
            raise RuntimeError("did not start: " + open(f"{d}/out").read()[-300:])
        check_libs(p.pid, libs)
        s, r = Sampler(p.pid), {}

        def cli(*x):
            return subprocess.run([f"{bins}/{kind}-cli", "-p", str(port), *x], capture_output=True, text=True,
                                  check=True).stdout.strip()

        def rbench(test, n, keys):
            """(requests/s, p50 us, p99 us) from the server's own benchmark tool."""
            o = subprocess.run([*pin_c, f"{bins}/{kind}-benchmark", "-p", str(port), "-c", "50", "--threads", "2" if pm.MAC else "4",
                                "-n", str(n), "-d", str(VAL), "-r", str(keys), "-t", test, "--csv"],
                               capture_output=True, text=True, check=True).stdout
            row = list(csv.DictReader(o[o.index('"test"'):].splitlines()))[0]
            return float(row["rps"]), 1000 * float(row["p50_latency_ms"]), 1000 * float(row["p99_latency_ms"])

        def gets(secs, keys):
            end, xs = time.time() + secs, []
            while time.time() < end:
                # The tool rounds the elapsed time to its 250 ms tick: long enough
                # (about 20 s) that this is about 1 % of the rate.
                xs.append(rbench("get", 1500000 if pm.MAC else 4000000, keys))
            return [statistics.median(x[i] for x in xs) for i in range(3)]

        def mongo(op, lo, hi, secs=0):
            o = subprocess.run([*pin_c, sys.executable, __file__, "_mongo", str(port), op, str(lo), str(hi),
                                str(secs)], capture_output=True, text=True, timeout=600)
            if o.returncode:
                raise RuntimeError(f"mongo {op}: {o.stderr[-300:]}")
            return [float(x) for x in o.stdout.split()]

        if kind == "mongodb":
            n = 500000
            mongo("fill", 0, n)
        elif kind == "memcached":
            n = 500000
            fill_memcached(port, n, app == "memcached-json")
        else:
            if "json" in app or "distinct" in app:
                fill_redis(port, KEYS, VAL, "json" in app)
            else:
                r["set_ops_s"] = rbench("set", KEYS, KEYS)[0]
            if app.endswith("-del"):
                n = int(cli("DBSIZE"))
                for _ in range(100):
                    cli("EVAL", f"for i=1,{n // 200} do redis.call('DEL', redis.call('RANDOMKEY')) end", "0")
        s.mark("idle")
        time.sleep(a.idle)
        s.mark("serve")
        if kind == "mongodb":
            r["ops_s"], r["p50_us"], r["p99_us"] = mongo("hot", n - n // 20, n, a.serve)
            s.mark("cold")
            r["cold_ops_s"], r["cold_p50_us"], r["cold_p99_us"] = mongo("scan", 0, n // 10)
            s.mark("done")
        elif kind == "memcached":
            if pm.MAC:
                r["ops_s"], r["p50_us"], r["p99_us"] = mc_serve(port, n - n // 20, n, a.serve)
            else:
                o = subprocess.run([*pin_c, a.memtier, "-s", "127.0.0.1", "-p", str(port), "--protocol", "memcache_text",
                                    "--threads", "4", "--clients", "10", "--test-time", str(a.serve), "--ratio", "0:1",
                                    "--key-prefix", "key:", "--key-minimum", str(n - n // 20), "--key-maximum",
                                    str(n - 1), "--hide-histogram"], capture_output=True, text=True, check=True).stdout
                lines = [re.split(r"\s{2,}", x.strip()) for x in o.splitlines() if x.startswith(("Type", "Totals"))]
                v = dict(zip(*lines))
                r.update(ops_s=float(v["Ops/sec"]), p50_us=1000 * float(v["p50 Latency"]),
                         p99_us=1000 * float(v["p99 Latency"]))
            s.mark("done")
            st = mc_stats(port)
            if int(st["get_misses"]) or int(st["evictions"]) or int(st["curr_items"]) != n:
                raise RuntimeError(f"misses {st['get_misses']} evictions {st['evictions']} items {st['curr_items']}")
        else:
            r["ops_s"], r["p50_us"], r["p99_us"] = gets(a.serve, KEYS // 20)
            s.mark("cold")
            r["cold_ops_s"], r["cold_p50_us"], r["cold_p99_us"] = gets(a.serve, KEYS)
            s.mark("done")
            r["keys"] = int(cli("DBSIZE"))
        if p.poll() is not None:
            raise RuntimeError("server died")
        s.stop.set()
        return {**r, **s.summary()}
    finally:
        p.kill()
        p.wait()


def one(a, app, cfg, rep, lane, pins):
    libs = preload(a, cfg)
    env = {k: v for k, v in os.environ.items() if not k.startswith("SMASH_") and k != pm.PRELOAD}
    with tempfile.TemporaryDirectory(dir=a.tmp) as d:
        if libs:
            env[pm.PRELOAD] = ":".join(libs)
        env.update(x.split("=", 1) for x in cfg.split("@")[1:])
        if "smash" in cfg:
            env["SMASH_METRICS_FILE"] = f"{d}/metrics"
        r = {"app": app, "config": cfg, "rep": rep, "lane": lane}
        t = time.time()
        try:
            if app in ("sqlite", "rocksdb", "leveldb"):
                r.update(inprocess(a, app, pins[0], env, libs, d))
            else:
                r.update(server(a, app, pins, a.port + lane, env, libs, d))
            if os.path.exists(f"{d}/metrics"):
                with open(f"{d}/metrics") as f:
                    r["metrics"] = {k: float(v) for k, v in re.findall(r"^(smash_\w+) ([\d.e+-]+)$", f.read(), re.M)}
        except Exception as e:  # recorded, reported at the end
            r["error"] = f"{type(e).__name__}: {e}"
        r["wall_s"] = time.time() - t
        return r


def table(a, res):
    cols = ("idle_rss", "idle_end_rss", "serve_rss", "cold_rss", "peak_mb", "fill_s", "ops_s", "p50_us", "p99_us",
            "cold_p99_us")
    print(f"\n{'app':15s}{'config':16s}n" + "".join(f"{c:>13s}" for c in cols))
    for app in a.apps.split(","):
        for c in a.configs.split(","):
            rs = [r for r in res if r["app"] == app and r["config"] == c and "error" not in r]
            if rs:
                print(f"{app:15s}{c:16s}{len(rs)}" + "".join(
                    f"{statistics.median(r[k] for r in rs if k in r):13.1f}" if any(k in r for r in rs)
                    else f"{'-':>13s}" for k in cols))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--build", default="build")
    ap.add_argument("--alloc-dir", required=True, help="has libjemalloc and libmimalloc")
    ap.add_argument("--shim", default=f"strdup_shim.{EXT}", help="built from bench/strdup_shim.c")
    ap.add_argument("--memtier", default="memtier_benchmark")
    ap.add_argument("--mongod", help="mongod built with --allocator=system")
    ap.add_argument("--mongod-stock", help="released mongod")
    ap.add_argument("--apps", default=",".join(APPS))
    ap.add_argument("--configs", default=",".join(CONFIGS))
    ap.add_argument("--runs", type=int, default=5)
    ap.add_argument("--first-rep", type=int, default=1, help="to split repetitions between identical hosts")
    ap.add_argument("--idle", type=int, default=60)
    ap.add_argument("--serve", type=int, default=20)
    ap.add_argument("--lanes", default=":", help='runs at a time, as serverCPUs:clientCPUs, e.g. "0-3:4-7 8-11:12-15"')
    ap.add_argument("--port", type=int, default=17000, help="first lane's port; distinct for concurrent runs")
    ap.add_argument("--tmp", default=None)
    ap.add_argument("--json", required=True)
    a = ap.parse_args()
    a.build = os.path.abspath(a.build)
    jobs = []
    for rep in range(a.first_rep, a.first_rep + a.runs):
        block = [(x, c, rep) for x in a.apps.split(",") for c in a.configs.split(",")]
        random.Random(rep).shuffle(block)
        jobs += block
    res, todo, lock = [], iter(jobs), threading.Lock()

    def worker(n, lane):
        pins = [["taskset", "-c", c] if c and not pm.MAC else [] for c in lane.split(":")]
        while True:
            with lock:
                job = next(todo, None)
            if job is None:
                return
            r = one(a, *job, n, pins)
            with lock:
                res.append(r)
                print({k: round(v, 1) if isinstance(v, float) else v for k, v in r.items()
                       if k not in ("metrics", "timeline")}, flush=True)
                with open(a.json, "w") as f:
                    json.dump({"args": vars(a), "results": res}, f)

    ts = [threading.Thread(target=worker, args=x) for x in enumerate(a.lanes.split())]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    table(a, res)
    bad = [r for r in res if "error" in r]
    for r in bad:
        print("ERROR", r["app"], r["config"], r["rep"], r["error"])
    return 1 if bad else 0


if __name__ == "__main__":
    if sys.argv[1:2] == ["_mongo"]:
        sys.exit(mongo_client(int(sys.argv[2]), sys.argv[3], *map(int, sys.argv[4:7])))
    sys.exit(main())
