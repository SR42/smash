"""A notebook session: load four data frames, then small cells with think time.
notebook.py LIB|- THINK_S [VAR=VALUE...]   Work moves to another frame every 5 cells
and comes back to the first ones.  Needs jupyter_client, ipykernel, pandas."""
import json, os, sys, tempfile, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import proc_mem as pm
from jupyter_client import KernelManager
lib, think = sys.argv[1], float(sys.argv[2])
extra = dict(x.split("=", 1) for x in sys.argv[3:]); d = tempfile.mkdtemp()
km = KernelManager(kernel_name="python3")
km.start_kernel(env=pm.env_for([] if lib == "-" else [lib], {**extra, "OMP_NUM_THREADS": "2", "OPENBLAS_NUM_THREADS": "2", "PYTHONMALLOC": "malloc"}, f"{d}/m" if lib != "-" else None))
kc = km.client(); kc.start_channels(); kc.wait_for_ready(timeout=120)
def run(code):
    t = time.time(); r = kc.execute_interactive(code, timeout=300, output_hook=lambda m: None, silent=False)
    if r["content"]["status"] != "ok": sys.exit(json.dumps(r["content"])[:600])
    return time.time() - t
out = []
def hook(m):
    if m["msg_type"] == "stream": out.append(m["content"]["text"])
kc.execute_interactive("import os; print(os.getpid())", output_hook=hook); pid = int(out[0])
run("import numpy as np, pandas as pd")
sm = pm.Sampler(pid, "load"); load = []
for k in range(4):
    load.append(run(f"""g=np.random.default_rng({k}); n=1200000
d{k}=pd.DataFrame({{'id':np.arange(n),'cust':g.integers(0,5000,n),'amt':np.round(g.gamma(2,50,n),2),'qty':g.integers(1,9,n),
 'day':pd.Timestamp('2026-01-01')+pd.to_timedelta(g.integers(0,365,n),'D'),
 'region':np.array(['north','south','east','west'],dtype=object)[g.integers(0,4,n)],
 'note':np.array(['order %d shipped'%i for i in g.integers(0,10**7,n)],dtype=object)}})"""))
    time.sleep(1)
CELLS = ["d{k}.head(20).to_html()", "d{k}['amt'].describe()", "d{k}.groupby('region')['amt'].sum()",
         "d{k}[d{k}['cust']==77].sort_values('amt').tail()", "d{k}.groupby(d{k}['day'].dt.month)['qty'].mean()"]
sm.mark("work"); lat = []; first = []
for step, k in enumerate((3, 2, 3, 0)):
    for j, c in enumerate(CELLS):
        time.sleep(think); (lat if j else first).append(run(c.format(k=k)))
sm.mark("idle"); time.sleep(25); sm.mark("x"); r = sm.out()
r.update(load_s=sum(load), cell_p50=1e3 * pm.pct(lat, .5), cell_max=1e3 * max(lat), cells_s=sum(lat) + sum(first), first_max=1e3 * max(first))
run("import sys; assert all(int(x['id'].iloc[-1])==1199999 and x['note'].str.startswith('order').all() for x in (d0,d1,d2,d3))")
r.update(pm.metrics(f"{d}/m")); kc.stop_channels(); km.shutdown_kernel(now=True)
print(json.dumps(r))
