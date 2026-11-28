import numpy as np
R=np.fromfile('ram.bin',dtype=np.uint8).reshape(-1,2048).astype(np.int64)
C=np.load('C.npy'); on=np.load('on.npy'); F=len(C)
idx=np.array([f for f in range(2,F-2) if on[f] and on[f+1]])
Ci=C[idx+1].astype(np.int64)
out=[]
for b in range(2048):
    v=R[idx,0x40]+256*R[idx,b]
    d=(v-Ci)%65536
    m=np.bincount(d).max()/len(idx); out.append((m,b,int(np.bincount(d).argmax())))
out.sort(reverse=True); print([("$%03X"%b,round(m,3),"offset %d"%k) for m,b,k in out[:5]])
b=out[0][1]; cam=R[:,0x40]+256*R[:,b]
print("camera range in RAM units:",cam[idx].min(),cam[idx].max())
np.save('camram.npy',cam)
