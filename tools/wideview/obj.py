import numpy as np
R=np.fromfile('ram.bin',dtype=np.uint8).reshape(-1,2048).astype(np.int64)
on=np.load('on.npy'); F=R.shape[0]
fr=[];xs=[];ys=[]
for l in open('oam.log'):
    p=l.split(); f=int(p[0])
    if f<3 or f>=F-1 or not on[f]: continue
    for h in p[1:]:
        y=int(h[0:2],16); x=int(h[6:8],16)
        if y<0xEF: fr.append(f); xs.append(x); ys.append(y)
fr=np.array(fr); xs=np.array(xs); ys=np.array(ys)
nf=len(set(fr.tolist()))
print("sprites",len(fr),"frames",nf)
for lag in (0,-1):
    res=[]
    for a in range(2048):
        d=(R[fr+lag,a]-R[fr+lag,0x40]-xs)%256
        h=np.bincount(d,minlength=256)
        h8=np.convolve(np.concatenate([h,h[:15]]),np.ones(16),'valid')[:256]
        res.append((h8.max()/len(fr),a,int(h8.argmax())))
    res.sort(reverse=True)
    print("X lag",lag,[("$%03X"%a,round(r,3)) for r,a,k in res[:16]])
