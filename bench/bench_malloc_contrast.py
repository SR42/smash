#!/usr/bin/env python3
"""What does smash gain from replacing malloc, on a server under load?

The same Valkey source, records and requests, with four memory managers:
  glibc     libc-malloc build, no smash
  jemalloc  default build (bundled jemalloc), no smash
  pipeline  bundled jemalloc + libsmash: Valkey's heap stays with jemalloc and
            smash only compresses its pages (external tracking)
  smash     libc-malloc build + libsmash replacing malloc
`pipeline` vs `jemalloc` is what compression alone gives; `smash` vs `glibc` is
the whole system; `smash` vs `pipeline` is what owning malloc adds.

Each run: fill, then optionally delete a random share of the keys, warm up
under load, measure under load, idle. Memory while serving is the MEAN RSS over
the measured window, not the minimum. kv_load verifies every value it reads.
Workloads (WORKLOADS): read-mostly and update-heavy Zipfian (hot keys scattered
over the heap), a hot subset, and half the keys deleted.

    python3 bench/bench_malloc_contrast.py --lib build/libsmash.so \\
        --valkey-libc DIR --valkey-je DIR --kv-load ./kv_load --runs 5 --json out.json
"""
import argparse
import json
import os
import random
import statistics
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from bench_bundled_alloc import rss_mb, wait_port  # noqa: E402

# name: (GET %, key distribution, % of keys deleted after the fill)
WORKLOADS = {
    "zipf-read": (95, "zipf", 0),
    "zipf-update": (50, "zipf", 0),
    "hot-read": (95, "hot", 0),
    "deleted": (95, "hot", 50),
}
CONFIGS = ("glibc", "jemalloc", "pipeline", "smash")


def cpu_s(pid):
    with open(f"/proc/{pid}/stat") as f:
        v = f.read().rsplit(")", 1)[1].split()
    return (int(v[11]) + int(v[12])) / os.sysconf("SC_CLK_TCK")


def window(proc, pid):
    """RSS samples (0.5 s) until proc exits; returns (samples, stdout, rc)."""
    rs = []
    while proc.poll() is None:
        rs.append(rss_mb(pid))
        time.sleep(0.5)
    return rs, proc.stdout.read(), proc.returncode


def parse(line):
    return {k: float(v) for k, v in (x.split("=") for x in line.split())}


def one(a, cfg, wl, seed, port, lane):
    pin_server, pin_client = (["taskset", "-c", c] if c else [] for c in lane)
    get, dist, dele = WORKLOADS[wl]
    vdir = a.valkey_je if cfg in ("jemalloc", "pipeline") else a.valkey_libc
    env = {k: v for k, v in os.environ.items() if not k.startswith("SMASH_") and k != "LD_PRELOAD"}
    with tempfile.TemporaryDirectory() as d:
        metrics = os.path.join(d, "metrics")
        if cfg in ("pipeline", "smash"):
            env.update(LD_PRELOAD=os.path.abspath(a.lib), SMASH_METRICS_FILE=metrics)
        log = open(os.path.join(d, "log"), "w+")
        srv = subprocess.Popen(
            [*pin_server, os.path.join(vdir, "valkey-server"), "--port", str(port), "--save", "",
             "--appendonly", "no", "--dir", d], env=env, stdout=log, stderr=log)
        load = [*pin_client, a.kv_load, str(port)]
        pid = srv.pid
        try:
            if not wait_port(port):
                raise RuntimeError("server did not start")
            r = {"config": cfg, "workload": wl, "seed": seed}
            f = subprocess.Popen([*load, "fill", str(a.keys), str(a.conns)], stdout=subprocess.PIPE, text=True)
            rs, out, rc = window(f, pid)
            if rc:
                raise RuntimeError("fill failed")
            r["fill_ops_s"] = parse(out)["ops_s"]
            peak = rs
            if dele:
                rng = random.Random(seed)
                ks = rng.sample(range(a.keys), a.keys * dele // 100)
                cli = subprocess.run([os.path.join(vdir, "valkey-cli"), "-p", str(port), "--pipe"],
                                     input="".join(f"DEL rec:{k}\r\n" for k in ks), text=True, capture_output=True)
                if "errors: 0" not in cli.stdout:
                    raise RuntimeError("delete failed: " + cli.stdout + cli.stderr)
            for phase, secs in (("warm", a.warm), ("serve", a.serve)):
                c0 = cpu_s(pid)
                p = subprocess.Popen([*load, "serve", str(a.keys), str(a.conns), str(secs), str(get), dist,
                                      str(seed * 2 + (phase == "serve"))], stdout=subprocess.PIPE, text=True)
                rs, out, rc = window(p, pid)
                if rc:
                    raise RuntimeError(f"{phase} rc={rc}: {out}")
                peak += rs
            r.update(parse(out), serve_mb=statistics.mean(rs), cpu_us_op=1e6 * (cpu_s(pid) - c0) / parse(out)["ops"])
            time.sleep(a.idle)
            r.update(idle_mb=rss_mb(pid), peak_mb=max(peak))
            if os.path.exists(metrics):
                with open(metrics) as f:
                    r["metrics"] = f.read()
            # The library must be loaded exactly where it should be.
            with open(f"/proc/{pid}/maps") as f:
                if ("libsmash" in f.read()) != (cfg in ("pipeline", "smash")):
                    raise RuntimeError("libsmash presence does not match the config")
            mem = subprocess.run([os.path.join(vdir, "valkey-cli"), "-p", str(port), "INFO", "memory"],
                                 capture_output=True, text=True).stdout
            r["mem_allocator"] = next(x.split(":")[1] for x in mem.splitlines() if x.startswith("mem_allocator"))
            if ("jemalloc" in r["mem_allocator"]) != (cfg in ("jemalloc", "pipeline")):
                raise RuntimeError("wrong Valkey build: " + r["mem_allocator"])
            return r
        except Exception as e:
            log.seek(0)
            return {"config": cfg, "workload": wl, "seed": seed, "error": f"{e} | {log.read()[-500:]}"}
        finally:
            srv.kill()
            srv.wait()
            log.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--lib", required=True)
    ap.add_argument("--valkey-libc", required=True, help="dir with valkey-server built MALLOC=libc")
    ap.add_argument("--valkey-je", required=True, help="dir with valkey-server built MALLOC=jemalloc")
    ap.add_argument("--kv-load", required=True)
    ap.add_argument("--configs", default=",".join(CONFIGS))
    ap.add_argument("--workloads", default=",".join(WORKLOADS))
    ap.add_argument("--keys", type=int, default=1_200_000)
    ap.add_argument("--conns", type=int, default=16)
    ap.add_argument("--warm", type=int, default=60)
    ap.add_argument("--serve", type=int, default=60)
    ap.add_argument("--idle", type=int, default=30)
    ap.add_argument("--runs", type=int, default=5)
    ap.add_argument("--port", type=int, default=16601)
    ap.add_argument("--lanes", default=":", help='runs at a time, as serverCPUs:clientCPUs, e.g. "0-3:4-7 8-11:12-15"')
    ap.add_argument("--json", required=True)
    a = ap.parse_args()
    # Every repetition is a shuffled block; a free lane takes the next job, so
    # no configuration is tied to a lane or to a neighbor.
    jobs = []
    for seed in range(1, a.runs + 1):
        block = [(c, w, seed) for c in a.configs.split(",") for w in a.workloads.split(",")]
        random.Random(seed).shuffle(block)
        jobs += block
    res, todo, lock = [], iter(jobs), threading.Lock()

    def worker(n, lane):
        while True:
            with lock:
                job = next(todo, None)
            if job is None:
                return
            r = {**one(a, *job, a.port + n, lane), "lane": n}
            with lock:
                res.append(r)
                print({k: round(v, 1) if isinstance(v, float) else v for k, v in r.items() if k != "metrics"},
                      flush=True)
                with open(a.json, "w") as f:
                    json.dump({"args": vars(a), "results": res}, f, indent=1)

    ts = [threading.Thread(target=worker, args=(n, tuple(x.split(":")))) for n, x in enumerate(a.lanes.split())]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    cols = ("serve_mb", "idle_mb", "peak_mb", "ops_s", "p50_us", "p99_us", "p999_us", "cpu_us_op")
    print("\nmedians\n" + f"{'workload':12s} {'config':9s} n " + " ".join(f"{c:>9s}" for c in cols))
    for w in a.workloads.split(","):
        for c in a.configs.split(","):
            rs = [r for r in res if r["workload"] == w and r["config"] == c and "error" not in r]
            if rs:
                print(f"{w:12s} {c:9s} {len(rs)} " +
                      " ".join(f"{statistics.median(r[k] for r in rs):9.1f}" for k in cols))
    return 1 if any("error" in r for r in res) else 0


if __name__ == "__main__":
    sys.exit(main())
