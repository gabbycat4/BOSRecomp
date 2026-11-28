import numpy as np
R=np.fromfile('ram.bin',dtype=np.uint8).reshape(-1,2048).astype(np.int64)
on=np.load('on.npy'); F=R.shape[0]
cam=R[:,0x40]+256*R[:,0x41]
for i in range(13):
    X=R[:,0x3A8+i]+256*R[:,0x3B5+i]; Y=R[:,0x3CF+i]; A=R[:,0x301+i]
    st={'on':[0,0,0],'off':[0,0,0]}
    for f in range(100,F-1):
        if not (on[f] and on[f+1]): continue
        sx=X[f]-cam[f]; k='on' if 0<=sx<256 else 'off'
        st[k][0]+=1
        st[k][1]+= (X[f+1]!=X[f]) or (Y[f+1]!=Y[f])
        st[k][2]+= A[f]!=0
    print("obj %2d  on screen: %5d frames, moving %3.0f%%, sprite id set %3.0f%% | off screen: %5d frames, moving %3.0f%%, sprite id set %3.0f%%"%(i,
      st['on'][0],100*st['on'][1]/max(1,st['on'][0]),100*st['on'][2]/max(1,st['on'][0]),
      st['off'][0],100*st['off'][1]/max(1,st['off'][0]),100*st['off'][2]/max(1,st['off'][0])))
# what does $0301 look like on screen
print("obj0 $0301 values on screen:",np.unique(R[[f for f in range(2000,6000) if on[f] and 0<=R[f,0x3A8]+256*R[f,0x3B5]-cam[f]<256],0x301])[:40])
