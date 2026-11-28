import numpy as np
R=np.fromfile('ram.bin',dtype=np.uint8).reshape(-1,2048).astype(np.int64)
C=np.load('C.npy'); on=np.load('on.npy')
F=len(C)
for lag in (-2,-1,0,1,2):
    idx=np.array([f for f in range(2,F-2) if on[f] and on[f+lag]])
    Ci=C[idx+lag].astype(np.int64)
    res=[]
    for a in range(2048):
        d=(R[idx,a]-Ci)%256
        m=np.bincount(d,minlength=256).max()/len(idx)
        res.append((m,a))
    res.sort(reverse=True)
    print("lag",lag,[("$%03X"%a,round(m,2)) for m,a in res[:5]])
