import numpy as np
R=np.fromfile('ram.bin',dtype=np.uint8).reshape(-1,2048).astype(np.int64)
on=np.load('on.npy'); F=R.shape[0]
occx={}; occy={}
for l in open('oam.log'):
    p=l.split(); f=int(p[0])
    if f<3 or f>=F-1 or not on[f]: continue
    ox=np.zeros(256,bool)
    for h in p[1:]:
        y=int(h[0:2],16); x=int(h[6:8],16)
        if y<0xEF: ox[[(x+i)%256 for i in range(8)]]=True
    occx[f]=ox
fs=np.array(sorted(occx)); rng=np.random.default_rng(1); fs=np.sort(rng.choice(fs,2000,replace=False))
O=np.array([occx[f] for f in fs])           # 2000 x 256
base=O.mean()
cols=np.arange(256)
res=[]
for a in range(2048):
    idx=(R[fs,a]-R[fs,0x40])%256          # per frame
    # score for each offset c: mean O[f,(idx+c)%256]
    M=O[np.arange(len(fs))[:,None], (idx[:,None]+cols[None,:])%256]
    s=M.mean(axis=0); res.append((s.max(),a,int(s.argmax())))
res.sort(reverse=True)
print("baseline coverage %.2f"%base)
print([("$%03X"%a,round(r,2),c) for r,a,c in res[:24]])
