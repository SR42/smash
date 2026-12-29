"""Redis with small JSON records: fill, delete a scattered 10%, idle, then add new
records and read them.  redis_small.py SERVER LIB[:LIB]|- PORT [VAR=VALUE...]
Every value read back at the end is checked."""
import json, os, random, socket, subprocess, sys, tempfile, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import proc_mem as pm
N, NEW = 1200000, 60000
W = "error pending shipped customer invoice retry region address".split()
def val(i):
    r = random.Random(i)
    return (f'{{"id":{i},"st":"{r.choice(W)}","who":"{r.choice(W)}","ts":{1700000000 + r.randrange(90000000)},'
            f'"amt":{r.randrange(10**8) / 100}}}').encode()
srv, lib, port = sys.argv[1], sys.argv[2], int(sys.argv[3])
extra = dict(x.split("=", 1) for x in sys.argv[4:])
d = tempfile.mkdtemp()
pin = os.environ.get("PIN"); pre = ["taskset", "-c", pin] if pin else []
p = subprocess.Popen([*pre, srv, "--port", str(port), "--save", "", "--appendonly", "no", "--dir", d],
                     env=pm.env_for([] if lib == "-" else lib.split(":"), extra, f"{d}/m" if "smash" in lib else None),
                     stdout=subprocess.DEVNULL)
for _ in range(100):
    try: s = socket.create_connection(("127.0.0.1", port), timeout=60); break
    except OSError: time.sleep(.1)
f = s.makefile("rb")
def cmd(*a): return b"*%d\r\n" % len(a) + b"".join(b"$%d\r\n%s\r\n" % (len(x), x) for x in a)
def key(i): return b"key:%012d" % i
def reply():
    l = f.readline()
    if l[:1] == b"$":
        n = int(l[1:])
        return None if n < 0 else f.read(n + 2)[:-2]
    if l[:1] == b"-": sys.exit(l)
    return l
def pipe(cmds):
    s.sendall(b"".join(cmds)); return [reply() for _ in cmds]
t = time.time()
for lo in range(0, N, 500): pipe([cmd(b"SET", key(i), val(i)) for i in range(lo, lo + 500)])
gone = [i for i in range(N) if random.Random(i ^ 0x5bd1).random() < .1]
for lo in range(0, len(gone), 500): pipe([cmd(b"DEL", key(i)) for i in gone[lo:lo + 500]])
r = {"fill_s": time.time() - t}
sm = pm.Sampler(p.pid, "idle"); time.sleep(25)
sm.mark("serve"); lat = []; ins = []; made = 0; t0 = time.time(); g = random.Random(5)
while (t := time.time() - t0) < 30:
    want = min(NEW, int(NEW * t / 8))
    for i in range(made, want):
        a = time.perf_counter(); s.sendall(cmd(b"SET", key(N + i), val(N + i))); reply(); ins.append(time.perf_counter() - a)
    made = max(made, want)
    if made:
        for _ in range(200):
            i = N + g.randrange(made); a = time.perf_counter(); s.sendall(cmd(b"GET", key(i))); v = reply(); lat.append(time.perf_counter() - a)
            if v is None: sys.exit("missing")
    time.sleep(.01)
sm.mark("check"); r.update(sm.out())
bad = 0; dead = set(gone)
for lo in range(0, N + made, 5000):
    ids = list(range(lo, min(N + made, lo + 5000)))[::7]
    for i, v in zip(ids, pipe([cmd(b"GET", key(i)) for i in ids])):
        bad += v != (None if i in dead else val(i))
if bad: sys.exit(f"{bad} wrong values")
r.update(get_p50=1e6 * pm.pct(lat, .5), get_p99=1e6 * pm.pct(lat, .99), set_p50=1e6 * pm.pct(ins, .5), set_p99=1e6 * pm.pct(ins, .99), n=len(lat))
r.update(pm.metrics(f"{d}/m")); p.terminate(); p.wait()
print(json.dumps(r))
