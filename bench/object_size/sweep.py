"""objmix over sizes and configurations.  sweep.py PARALLEL_JOBS -> sweep.json
Expects ~/obj/objmix, ~/build/libsmash{,_noopt}.so, ~/alloc/lib/libjemalloc.so."""
import json, os, random, subprocess, sys, threading
H=os.path.expanduser('~'); sm=f'{H}/build/libsmash.so'
L={'glibc':'','jemalloc+smash':f'{H}/alloc/lib/libjemalloc.so:{sm}','smash-noopt':f'{H}/build/libsmash_noopt.so','smash':sm}
jobs=[(s,z,c,r) for r in range(3) for s in ('plain','hot','mix','free') for z in (32,128,512,2048,8192) for c in L]
res=[]
random.Random(1).shuffle(jobs); it=iter(jobs); lk=threading.Lock(); print(len(jobs),flush=True)
def w():
    while True:
        with lk: j=next(it,None)
        if not j: return
        e=dict(os.environ); 
        if L[j[2]]: e['LD_PRELOAD']=L[j[2]]
        p=subprocess.run([f'{H}/obj/objmix',j[0],str(j[1])],env=e,capture_output=True,text=True)
        with lk:
            res.append((*j,float(p.stdout) if p.returncode==0 else None,p.returncode,p.stderr[-200:])); json.dump(res,open('sweep.json','w'))
ts=[threading.Thread(target=w) for _ in range(int(sys.argv[1]))]
[t.start() for t in ts]; [t.join() for t in ts]
