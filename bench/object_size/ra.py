"""rust-analyzer on its own source: index, idle, then hover in one file.  ra.py CONFIG REP CPUS IDLE
Expects a rust-analyzer checkout in ~/ra, rustup, and the libraries named in L."""
import glob, json, os, queue, re, subprocess, sys, threading, time
H=os.path.expanduser('~'); sm=f'{H}/build/libsmash.so'; je=f'{H}/alloc/lib/libjemalloc.so'
L={'glibc':'','jemalloc':je,'jemalloc+smash':f'{je}:{sm}','smash-noopt':f'{H}/build/libsmash_noopt.so','smash':sm,'sites-smash':f'{H}/obj/libsitecheck.so:{H}/bdiag/libsmash.so','sites-jemalloc':f'{H}/obj/libsitecheck.so:{je}','hist':f'{H}/obj/libsizehist.so'}
cfg,rep,cpus,idle=sys.argv[1],int(sys.argv[2]),sys.argv[3],int(sys.argv[4])
exe=subprocess.run([f'{H}/.cargo/bin/rustup','which','rust-analyzer'],capture_output=True,text=True).stdout.strip()
env=dict(os.environ,PATH=f'{H}/.cargo/bin:'+os.environ['PATH'])
if L[cfg]: env['LD_PRELOAD']=L[cfg]
if cfg.startswith('sites-'): env.update(SIZEHIST_OUT=f'{H}/sites/ra.{cfg[6:]}.jsonl',SIZEHIST_EXE='rust-analyzer')
if cfg=='hist': env.update(SIZEHIST_OUT=f'{H}/hist/ra.jsonl',SIZEHIST_EXE='rust-analyzer')
p=subprocess.Popen(['taskset','-c',cpus,exe],env=env,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=open(f'/tmp/ra.{cfg}.{rep}','w'),cwd=f'{H}/ra')
q=queue.Queue(); lk=threading.Lock()
def send(m):
    b=json.dumps({'jsonrpc':'2.0',**m}).encode()
    with lk: p.stdin.write(b'Content-Length: %d\r\n\r\n'%len(b)+b); p.stdin.flush()
def rd():
    while True:
        n=0
        while (l:=p.stdout.readline()).strip():
            if l.lower().startswith(b'content-length'): n=int(l.split(b':')[1])
        if not n: q.put(None); return
        m=json.loads(p.stdout.read(n))
        if 'id' in m and 'method' in m: send({'id':m['id'],'result':[{}] if m['method']=='workspace/configuration' else None})
        else: q.put(m)
threading.Thread(target=rd,daemon=True).start()
def rss():
    return int(re.search(r'^Rss: +(\d+)',open(f'/proc/{p.pid}/smaps_rollup').read(),re.M)[1])/1024
u=f'file://{H}/ra'; f=f'{H}/ra/crates/hir/src/lib.rs'; src=open(f).read()
# no build scripts or proc macros: the memory is the analysis database
opt={'cargo':{'buildScripts':{'enable':False}},'procMacro':{'enable':False},'checkOnSave':False,'cachePriming':{'enable':True,'numThreads':4}}
t=time.time()
send({'id':1,'method':'initialize','params':{'processId':None,'rootUri':u,'workspaceFolders':[{'uri':u,'name':'ra'}],'initializationOptions':opt,'capabilities':{'experimental':{'serverStatusNotification':True},'window':{'workDoneProgress':True}}}})
while (m:=q.get(timeout=120)).get('id')!=1: pass
send({'method':'initialized','params':{}})
send({'method':'textDocument/didOpen','params':{'textDocument':{'uri':'file://'+f,'languageId':'rust','version':1,'text':src}}})
primed=False
while True:
    m=q.get(timeout=300)
    if m is None: sys.exit('died')
    v=m.get('params') or {}
    if m.get('method')=='$/progress' and 'riming' in str(v.get('token')) and v['value']['kind']=='end': primed=True
    if primed and m.get('method')=='experimental/serverStatus' and v.get('quiescent'): break
    if primed and q.empty(): time.sleep(2); 
    if primed and q.empty(): break
r={'config':cfg,'rep':rep,'index_s':time.time()-t}
def avg(s,fn=lambda:time.sleep(1)):
    x=[];e=time.time()+s
    while time.time()<e: fn(); x.append(rss())
    return sum(x)/len(x)
time.sleep(max(0,idle-10)); r['idle_rss']=avg(10)
lines=src.split('\n'); pos=[(i,m.start(1)) for i,l in enumerate(lines) for m in [re.search(r'fn (\w+)',l)] if m][:200]
lat=[]; k=[100]; good=[0]
def hov():
    for _ in range(20):
        k[0]+=1; i,c=pos[k[0]%len(pos)]; a=time.time()
        send({'id':k[0],'method':'textDocument/hover','params':{'textDocument':{'uri':'file://'+f},'position':{'line':i,'character':c}}})
        while (m:=q.get(timeout=60)).get('id')!=k[0]: pass
        lat.append(time.time()-a); good[0]+=bool(m.get('result'))
    time.sleep(.5)
r['serve_rss']=avg(15,hov); lat.sort(); r.update(n=len(lat),good=good[0],p50_ms=1e3*lat[len(lat)//2],p99_ms=1e3*lat[len(lat)*99//100],peak=int(re.search(r'VmHWM:\s+(\d+)',open(f'/proc/{p.pid}/status').read())[1])/1024)
p.kill(); print(json.dumps(r),flush=True)
