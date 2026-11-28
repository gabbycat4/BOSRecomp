import numpy as np
R=np.fromfile('ram.bin',dtype=np.uint8).reshape(-1,2048).astype(np.int64)
C=np.load('C.npy'); on=np.load('on.npy'); idx=np.where(on)[0]
Ci=C[idx].astype(np.int64)
los=[]
for a in range(2048):
    d=(R[idx,a]-Ci)%256
    m=np.bincount(d,minlength=256); k=m.argmax()
    if m[k]>0.9*len(idx): los.append((a,int(k),m[k]/len(idx)))
print("low-byte matches:",[("%03X"%a,k,round(r,3)) for a,k,r in los][:20])
for a,k,_ in los[:6]:
    for b in range(2048):
        if b==a: continue
        d=(R[idx,a]+256*R[idx,b]-Ci)%65536
        m=np.bincount(d%8192).max()
        if m>0.9*len(idx): print("16-bit camera: lo $%03X hi $%03X"%(a,b), round(m/len(idx),3))
