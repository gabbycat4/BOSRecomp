import collections
# camera dx per frame
cam={}
for l in open('scroll.log'):
    if l.startswith('#'): continue
    p=l.split()
    if p[1]=='off': continue
    cam[int(p[0])]=int(p[2])
oam={}
for l in open('oam.log'):
    p=l.split(); f=int(p[0]); spr=[]
    for h in p[1:]:
        y,t,a,x=int(h[0:2],16),int(h[2:4],16),int(h[4:6],16),int(h[6:8],16)
        if y<0xEF: spr.append((y,t,a,x))
    oam[f]=spr
H=8
def touching(a,b): return a[3]<=b[3]+9 and b[3]<=a[3]+9 and a[0]<=b[0]+H+1 and b[0]<=a[0]+H+1
def groups(s):
    par=list(range(len(s)))
    def fd(i):
        while par[i]!=i: par[i]=par[par[i]]; i=par[i]
        return i
    for i in range(len(s)):
        for j in range(i+1,len(s)):
            if touching(s[i],s[j]): par[fd(i)]=fd(j)
    return [fd(i) for i in range(len(s))]
# per frame, per player: movement (mode of matched), and a centroid in rink coords
rinkx=0
tracks=[]   # list of dict: last centroid, moves list
active=[]
seqs=[]
for f in sorted(oam):
    if f not in cam or f-1 not in oam or f-1 not in cam:
        active=[]; continue
    dx=cam[f]; rinkx+=dx
    cur=oam[f]; prev=oam[f-1]
    mv=[]
    for o in cur:
        best=None
        for p in prev:
            if p[1]!=o[1] or ((p[2]^o[2])&0xC0): continue
            ex=o[3]-p[3]+dx; ey=o[0]-p[0]
            if abs(ex)>10 or abs(ey)>10: continue
            d=abs(ex)+abs(ey)
            if best is None or d<best[0]: best=(d,ex,ey)
        mv.append(best)
    g=groups(cur)
    players=collections.defaultdict(list)
    for i,r in enumerate(g): players[r].append(i)
    newactive=[]
    for r,idx in players.items():
        m=[mv[i][1:] for i in idx if mv[i]]
        if not m: continue
        c=collections.Counter(m).most_common(1)[0]
        if c[1]*100<len(m)*70: continue
        cx=sum(cur[i][3] for i in idx)/len(idx)+rinkx; cy=sum(cur[i][0] for i in idx)/len(idx)
        # link to previous track by predicted position
        best=None
        for t in active:
            d=abs(t['cx']+c[0][0]-cx)+abs(t['cy']+c[0][1]-cy)
            if d<6 and (best is None or d<best[0]): best=(d,t)
        if best: t=best[1]; active.remove(t)
        else: t={'moves':[]}; seqs.append(t)
        t['cx']=cx; t['cy']=cy; t['moves'].append(c[0])
        newactive.append(t)
    active=newactive
# analyse sequences of moves (horizontal and vertical separately)
long=[t['moves'] for t in seqs if len(t['moves'])>=30]
print("tracks >=30 frames:",len(long),"frames covered:",sum(map(len,long)))
jumps=collections.Counter(); pat=collections.Counter(); zeros_mid=0; moving=0
for m in long:
    for i in range(1,len(m)):
        for ax in (0,1):
            a,b=m[i-1][ax],m[i][ax]
            if a or b: moving+=1; jumps[abs(b-a)]+=1
    # 4-frame patterns of horizontal speed
    for i in range(3,len(m)):
        w=tuple(abs(m[j][0]) for j in range(i-3,i+1))
        if any(w): pat[w]+=1
print("frame-to-frame speed change (px/frame) while moving:",sorted(jumps.items())[:8], "of",moving)
print("most common 4-frame |dx| patterns:",pat.most_common(12))

import math
def sim(m, kind, N=4, L=1.5):
    # one axis; R = real (current frame), S = shown at frame end. returns speeds, lags
    R=0.0; S=0.0; hist=[]; sp=[]; lag=[]
    for step in m:
        R+=step; hist.insert(0,step); hist=hist[:N]
        if kind=='raw': Sn=R
        elif kind=='ma':                      # moving average of positions
            pos=[R]; acc=R
            for s in hist[:-1]: acc-=s; pos.append(acc)
            Sn=sum(pos)/len(pos)
        elif kind=='vel':                     # average speed, kept within L behind R, never ahead
            v=sum(hist)/len(hist); Sn=S+v
            lo,hi=(R-L,R) if v>=0 else (R,R+L)
            Sn=min(max(Sn,min(lo,hi)),max(lo,hi))
        sp.append(Sn-S); lag.append(R-Sn); S=Sn
    return sp,lag
def score(kind,**kw):
    jol=0;n=0;lagmax=0;lags=[];zero_stops=0
    for tr in long:
        for ax in (0,1):
            m=[mv[ax] for mv in tr]
            sp,lag=sim(m,kind,**kw)
            for i in range(1,len(sp)):
                if sp[i] or sp[i-1]:
                    n+=1; jol+= abs(sp[i]-sp[i-1])>0.25
            lags+= [abs(x) for x in lag]
    lags.sort()
    return "%-14s jolts %5.1f%%  lag behind the game: median %.2f  99%% %.2f  max %.1f px"%(kind+str(kw if kw else ''),100*jol/n,lags[len(lags)//2],lags[int(len(lags)*.99)],lags[-1])
print(score('raw'))
for N in (2,3,4): print(score('ma',N=N))
for N in (3,4,6):
    for L in (1.0,1.5,2.0): print(score('vel',N=N,L=L))

def sim2(m, N=4, L=2.0, a=0.5):
    R=0.0;S=0.0;v=0.0;hist=[];sp=[];lag=[]
    for step in m:
        R+=step; hist.insert(0,step); hist=hist[:N]
        avg=sum(hist)/len(hist)
        v=v+a*(avg-v)
        Sn=S+v
        lo,hi=(R-L,R) if avg>=0 else (R,R+L)
        c=min(max(Sn,min(lo,hi)),max(lo,hi))
        if c!=Sn: v=c-S
        Sn=c; sp.append(Sn-S); lag.append(R-Sn); S=Sn
    return sp,lag
def score2(**kw):
    jol=0;n=0;lags=[]
    for tr in long:
        for ax in (0,1):
            sp,lag=sim2([mv[ax] for mv in tr],**kw)
            for i in range(1,len(sp)):
                if sp[i] or sp[i-1]: n+=1; jol+=abs(sp[i]-sp[i-1])>0.25
            lags+=[abs(x) for x in lag]
    lags.sort()
    return "eased %-28s jolts %5.1f%%  lag 99%% %.2f max %.1f"%(kw,100*jol/n,lags[int(len(lags)*.99)],lags[-1])
for a in (0.5,0.35):
    for L in (2.0,2.5): print(score2(N=4,L=L,a=a))
