import itertools, json, os, random, statistics as st, subprocess, sys, threading
H=os.path.expanduser('~'); sm=f'{H}/build/libsmash.so'
L={'glibc':'','jemalloc+smash':f'{H}/alloc/lib/libjemalloc.so:{sm}','smash-noopt':f'{H}/build/libsmash_noopt.so','smash':sm}
jobs=[(s,z,c,r) for r in range(3) for s in ('plain','hot','mix','free') for z in (32,128,512,2048,8192) for c in L]
# one-site scenarios measured before the site functions were made distinct are valid
res=[tuple(x) for x in json.load(open('sweep.INVALID.json')) if x[0] in ('plain','free') and x[4]]
have={tuple(x[:4]) for x in res}; jobs=[j for j in jobs if j not in have]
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
