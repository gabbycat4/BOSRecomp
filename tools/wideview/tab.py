import numpy as np
R=np.fromfile('ram.bin',dtype=np.uint8).reshape(-1,2048).astype(np.int64)
on=np.load('on.npy'); F=R.shape[0]
cam=R[:,0x40]+256*R[:,0x41]
oam={}
for l in open('oam.log'):
    p=l.split(); f=int(p[0]); s=[]
    for h in p[1:]:
        y=int(h[0:2],16); t=int(h[2:4],16); x=int(h[6:8],16)
        if y<0xEF: s.append((x,y,t))
    oam[f]=s
# for each object, screen x = X - cam (lag test), distance to nearest sprite x
for lag in (0,1):
  print("lag",lag)
  for i in range(13):
    X=R[:,0x3A8+i]+256*R[:,0x3B5+i]
    vis=0;near=0;offs=[]
    for f in range(100,F-2,7):
        if not on[f]: continue
        sx=X[f-lag]-cam[f-lag]
        if 0<=sx<256:
            vis+=1
            if oam.get(f):
                d=min(oam[f],key=lambda s:abs(s[0]+4-sx))
                if abs(d[0]+4-sx)<=12: near+=1
    print(" obj %2d: on screen %4d samples, sprite within 12px %3.0f%%  X range %d..%d"%(i,vis,100*near/max(vis,1),X[on].min(),X[on].max()))
