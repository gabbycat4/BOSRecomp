import numpy as np
R=np.fromfile('ram.bin',dtype=np.uint8).reshape(-1,2048).astype(np.int32)
F=R.shape[0]
sx=np.full(F,-1); on=np.zeros(F,bool)
for l in open('scroll.log'):
    if l.startswith('#'): continue
    p=l.split(); f=int(p[0])
    if f<F and p[1]!='off': sx[f]=int(p[1]); on[f]=True
# unwrapped camera
C=np.zeros(F); pos=0; prev=None
for f in range(F):
    if not on[f]: prev=None; continue
    if prev is not None:
        d=(sx[f]-prev)%512
        if d>256: d-=512
        pos+=d
    C[f]=pos; prev=sx[f]
idx=np.where(on)[0]
np.save('C.npy',C); np.save('on.npy',on)
# 16-bit candidates: lo at a, hi at b; value - C constant across rink frames
best=[]
for a in range(2048):
    lo=R[idx,a]
    for b in list(range(2048)):
        if b==a: continue
        v=lo+256*R[idx,b]
        d=(v-C[idx])
        # constant offset (mod 65536)?
        m=np.bincount(((d)%65536).astype(np.int64)%4096).max()
        if m>0.9*len(idx): best.append((m,a,b))
    # also 8-bit
best.sort(reverse=True); print(best[:8])
