import numpy as np, collections, os
rom=open(os.path.expanduser('~/mnt/Projects/BOSRecomp/bos.nes'),'rb').read()
b0=rom[16:16+0x4000]
def rb(a): return b0[a-0x8000]
def pieces(sid, flags, sy, sx):
    """bank 0 $81B2: the game's metasprite builder. Returns OAM (y, tile, attr, x) entries."""
    p=rb(0x8316+sid*2)|rb(0x8317+sid*2)<<8
    if p<0x8000 or p>=0xC000: return None
    n=rb(p); out=[]; i=p+1
    if n==0: return []
    b0b=flags&0x60; hflip=(flags&0x40)!=0
    for _ in range(n):
        y=(rb(i)+sy)&0xFF; tile=rb(i+1); a=rb(i+2); dx=rb(i+3); i+=4
        if a&0x80:
            attr=((a&0x7F)^b0b) if (a&0x04) else (a^flags)   # BIT $06 ($06=4)
        else: attr=a^flags
        attr&=0xFF
        if hflip: dx=((~dx)+0xF8+1)&0xFF
        if dx&0x80:
            x=sx+dx-256
            if x<0: continue
        else:
            x=sx+dx
            if x>255: continue
        out.append((y,tile,attr,x))
    return out
R=np.fromfile('ram.bin',dtype=np.uint8).reshape(-1,2048).astype(np.int64)
on=np.load('on.npy')
oam={}
for l in open('oam.log'):
    p=l.split(); f=int(p[0])
    oam[f]=set((int(h[0:2],16),int(h[2:4],16),int(h[4:6],16),int(h[6:8],16)) for h in p[1:])
res=collections.Counter()
for f in range(300,R.shape[0]-1,5):
    if not on[f]: continue
    r=R[f]
    for x in range(13):
        sid=r[0x301+x]
        if not sid: continue
        pcs=pieces(int(sid),int(r[0x337+x]),int(r[0x313+x]),int(r[0x325+x]))
        if pcs is None: res['bad pointer']+=1; continue
        for lag in (0,1):
            have=oam.get(f+lag,set())
            hit=sum(1 for q in pcs if q in have or (q[0],q[1],q[2]^0x03,q[3]) in have)
            res[('lag',lag,'all' if hit==len(pcs) else 'part' if hit else 'none')]+=1
for k,v in sorted(res.items(),key=str): print(k,v)
