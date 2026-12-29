"""clangd on part of LLVM: index, idle, then edit-like requests with think time.
clangd_edit.py CLANGD LIB|- THREADS NTU THINK_S [VAR=VALUE...]
LLVM_BUILD (default ~/llvm/b) is an LLVM build directory with
compile_commands.json and the generated headers."""
import json, os, queue, re, subprocess, sys, tempfile, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import proc_mem as pm
B = os.path.expanduser(os.environ.get("LLVM_BUILD", "~/llvm/b")); exe, lib, th, ntu, think = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4]), float(sys.argv[5])
extra = dict(x.split("=", 1) for x in sys.argv[6:]); d = tempfile.mkdtemp()
cc = json.load(open(f"{B}/compile_commands.json"))
want = [e for x in ("IR", "Analysis", "Transforms/Utils", "Transforms/Scalar") for e in cc if f"/lib/{x}/" in e["file"]][:ntu]
json.dump(want, open(f"{d}/compile_commands.json", "w"))
pin = os.environ.get("PIN"); pre = ["taskset", "-c", pin] if pin else []
p = subprocess.Popen([*pre, exe, f"--compile-commands-dir={d}", f"-j={th}", "--background-index", "--background-index-priority=normal", "--log=error"],
                     env=pm.env_for([] if lib == "-" else [lib], extra, f"{d}/m" if lib != "-" else None),
                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=open(f"{d}/err", "w"), cwd=d)
q = queue.Queue(); lk = threading.Lock(); idx = {"begun": False, "done": False}
def send(m):
    b = json.dumps({"jsonrpc": "2.0", **m}).encode()
    with lk: p.stdin.write(b"Content-Length: %d\r\n\r\n" % len(b) + b); p.stdin.flush()
def rd():
    while True:
        n = 0
        while (l := p.stdout.readline()).strip():
            if l.lower().startswith(b"content-length"): n = int(l.split(b":")[1])
        if not n: q.put(None); return
        m = json.loads(p.stdout.read(n))
        if "id" in m and "method" in m: send({"id": m["id"], "result": None})
        elif m.get("method") == "$/progress":
            k = m["params"]["value"]["kind"]
            idx["begun"] |= k == "begin"; idx["done"] = k == "end"
        elif "id" in m: q.put(m)
threading.Thread(target=rd, daemon=True).start()
nid = [0]
def req(method, params):
    nid[0] += 1; t = time.time(); send({"id": nid[0], "method": method, "params": params})
    while (m := q.get(timeout=300)) and m.get("id") != nid[0]: pass
    if not m: sys.exit("clangd died: " + open(f"{d}/err").read()[-500:])
    return time.time() - t, m.get("result")
req("initialize", {"processId": None, "rootUri": f"file://{d}", "capabilities": {"window": {"workDoneProgress": True}}})
send({"method": "initialized", "params": {}})
F = [want[i]["file"] for i in range(0, len(want), max(1, len(want) // 6))][:6]; src = {f: open(f).read() for f in F}
sm = pm.Sampler(p.pid, "index"); t = time.time()
for f in F: send({"method": "textDocument/didOpen", "params": {"textDocument": {"uri": "file://" + f, "languageId": "cpp", "version": 1, "text": src[f]}}})
while not idx["done"]:
    time.sleep(.5)
    if p.poll() is not None or time.time() - t > 900: sys.exit("index: " + open(f"{d}/err").read()[-500:])
r = {"index_s": time.time() - t}; sm.mark("idle"); time.sleep(30); sm.mark("work"); hov, comp = [], []; good = 0
for step in range(24):
    f = F[(step // 4) % 3 if step < 16 else 3 + step % 3]; L = src[f].split("\n"); u = {"uri": "file://" + f}
    pos = [(i, m.start(2)) for i, l in enumerate(L) for m in [re.search(r"(->|\.)(\w+)\(", l)] if m]; i, c = pos[(step * 37) % len(pos)]
    time.sleep(think)
    a, x = req("textDocument/hover", {"textDocument": u, "position": {"line": i, "character": c}}); hov.append(a); good += bool(x)
    a, x = req("textDocument/completion", {"textDocument": u, "position": {"line": i, "character": c}}); comp.append(a); good += bool(x and x.get("items"))
sm.mark("x"); r.update(sm.out())
r.update(good=good, hover_p50=1e3 * pm.pct(hov, .5), hover_max=1e3 * max(hov), comp_p50=1e3 * pm.pct(comp, .5), comp_max=1e3 * max(comp))
r.update(pm.metrics(f"{d}/m")); p.kill(); print(json.dumps(r))
