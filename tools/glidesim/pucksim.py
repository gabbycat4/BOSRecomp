import collections
exec(open('tools/glidesim/glidesim.py').read().split('# per frame, per player')[0].replace('H=8','H=16'))
PT=0x02
stat=collections.Counter(); diff=collections.Counter(); seq=[]
for f in sorted(oam):
    if f not in cam or f-1 not in oam or f-1 not in cam: seq.append(None); continue
    dx=cam[f]; cur=oam[f]; prev=oam[f-1]
    pk=[i for i,o in enumerate(cur) if o[1]==PT and (o[2]&0xC3)==0]
    if len(pk)!=1: stat['puck count %d'%len(pk)]+=1; seq.append(None); continue
    i=pk[0]; o=cur[i]
    pp=[p for p in prev if p[1]==PT and (p[2]&0xC3)==0]
    if len(pp)!=1: seq.append(None); continue
    p=pp[0]; m=(o[3]-p[3]+dx, o[0]-p[0])
    g=groups(cur); n=sum(1 for r in g if r==g[i])
    stat['alone' if n==1 else 'with a player']+=1
    if n>1:
        # the group's agreed movement (tile matching, as the C code)
        mv=[]
        for j,q in enumerate(cur):
            if g[j]!=g[i] or j==i: continue
            best=None
            for pq in prev:
                if pq[1]!=q[1] or ((pq[2]^q[2])&0xC0): continue
                e1=q[3]-pq[3]+dx;e2=q[0]-pq[0]
                if abs(e1)>10 or abs(e2)>10: continue
                d=abs(e1)+abs(e2)
                if best is None or d<best[0]: best=(d,e1,e2)
            if best: mv.append(best[1:])
        if mv:
            gm=collections.Counter(mv).most_common(1)[0][0]
            diff[abs(m[0]-gm[0])+abs(m[1]-gm[1])]+=1
    seq.append(m)
print(stat)
print("puck step minus its player's step (px), when merged:",sorted(diff.items()))
# speed profile of puck: how abruptly speed changes
ch=collections.Counter()
for a,b in zip(seq,seq[1:]):
    if a and b: ch[min(abs(b[0]-a[0])+abs(b[1]-a[1]),9)]+=1
print("puck speed change frame to frame (px/frame):",sorted(ch.items()))
big=sum(1 for m in seq if m and max(abs(m[0]),abs(m[1]))>10); print("frames moving >10 px (beyond glide reach):",big)

exec(open(__import__('os').path.expanduser('~/glide_an.py')).read().split('def sim2')[1].join(['def sim2','']) if False else '')
def run(steps,N,L,a,raw=False):
    R=S=v=0.0;h=[];sp=[];lag=[]
    for st in steps:
        R+=st
        if raw: Sn=R
        else:
            h.insert(0,st);h=h[:N];avg=sum(h)/len(h);v=v+a*(avg-v);Sn=S+v
            lo,hi=(R-L,R) if avg>=0 else (R,R+L);c=min(max(Sn,min(lo,hi)),max(lo,hi))
            if c!=Sn: v=c-S
            Sn=c
        sp.append(Sn-S);lag.append(abs(R-Sn));S=Sn
    return sp,lag
runs=[];cur=[]
for m in seq:
    if m is None or max(abs(m[0]),abs(m[1]))>40:
        if len(cur)>=10: runs.append(cur)
        cur=[]
    else: cur.append(m)
print("puck runs",len(runs),"frames",sum(map(len,runs)))
for name,kw in [("raw (old glide)",dict(N=1,L=0,a=1,raw=True)),("even N4 L2 (players)",dict(N=4,L=2,a=.5)),("even N2 L2",dict(N=2,L=2,a=.7)),("even N2 L3",dict(N=2,L=3,a=.7)),("even N3 L3",dict(N=3,L=3,a=.5))]:
    j=n=0;lags=[];big=0
    for r in runs:
        for ax in (0,1):
            sp,lag=run([m[ax] for m in r],**kw)
            for i in range(1,len(sp)):
                if sp[i] or sp[i-1]:
                    n+=1;d=abs(sp[i]-sp[i-1]);j+=d>0.25;big+=d>2
            lags+=lag
    lags.sort()
    print("%-22s speed changes %5.1f%%  big (>2px/frame) %4d  lag 99%% %.1f max %.1f"%(name,100*j/n,big,lags[int(len(lags)*.99)],lags[-1]))
