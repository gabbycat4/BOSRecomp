import numpy as np, collections
rom=open('/'.join(__import__('os').path.expanduser('~/mnt/Projects/BOSRecomp/bos.nes').split('/')),'rb').read()
b7=rom[16+7*0x4000:16+8*0x4000]
def t(addr,i): return b7[addr-0xC000+i]
R=np.fromfile('ram.bin',dtype=np.uint8).reshape(-1,2048).astype(np.int64)
on=np.load('on.npy')
def pose(r,x):
    act=r[0x49F+x]; d=r[0x38E+x]; an=r[0x41D+x]
    if act and act<0x0B:
        if act>=9: return t(0xE048,act)
        y4=act*4; Y=(d*4+t(0xE030,y4))&0xFF
        return t(0xDF79,(Y|an)&0xFF)
    Y=((d*8)|an)&0xFF; base=t(0xDF39,Y)
    if act<0x0B: return base
    return (base+(0x0F if act>=0x0C else 0x5F))&0xFF
ok=bad=0; badk=collections.Counter()
for f in range(200,R.shape[0],3):
    if not on[f]: continue
    r=R[f]
    for x in range(13):
        real=r[0x301+x]
        if real==0: continue
        p=pose(r,x)
        if p==real: ok+=1
        else: bad+=1; badk[(x,int(r[0x49F+x]))]+=1
print("pose recomputed = game's: %d of %d (%.1f%%)"%(ok,ok+bad,100*ok/(ok+bad)))
print("mismatches by (object, action):",badk.most_common(10))
ok=bad=0; ex=collections.Counter()
for f in range(200,R.shape[0],3):
    if not on[f]: continue
    r=R[f]
    for x in range(10):
        real=r[0x301+x]
        if real==0: continue
        p=pose(r,x)
        if p==real: ok+=1
        else:
            bad+=1; ex[(int(real),int(p),int(r[0x49F+x]),int(r[0x41D+x]),int(r[0x38E+x]))]+=1
print("skaters 0-9: %.1f%% of %d"%(100*ok/(ok+bad),ok+bad))
print("(real, mine, action, anim, dir):",ex.most_common(12))
