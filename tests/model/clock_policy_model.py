# Python port of the Review7 clock-policy decision logic (clock_math.h) and of SimulateGame (tests/clock_test.cpp).
# Used to sanity-check the design and the C++ test expectations in an environment without a C++ compiler.
# It is a MODEL: it proves nothing about the compiled DLL. Run: python3 clock_policy_model.py
# Python port of the C++ clock-policy logic + SimulateGame from clock_test.cpp, to check test expectations
import random
U32=2**32-1; WAITS=2; SPIN=4096; SPIN_START=256
def mdfloor(a,b,c): return (a*b)//c
def FT(n,f,num,den): return mdfloor(n, f*den, num)
class S:
    def __init__(s): s.base=0;s.step=0;s.anchor=0;s.released=False;s.releaseAt=0;s.br=False;s.brAt=0
def ev(s,real):
    if s.released: return s.base+s.step+max(0,real-s.releaseAt)
    if s.br: return s.base+s.step
    return s.base
class O:
    def __init__(o): o.step=-1;o.reads=0;o.waits=0;o.ws=0
def obsread(o,step,real):
    if o.step!=step: o.__init__(); o.step=step
    o.reads+=1
    if o.reads==SPIN_START and o.ws==0: o.ws=real
def obswait(o,step,real):
    if o.step!=step or o.reads==0: return
    o.waits+=1
    if o.ws==0: o.ws=real
def evid(o,step): return o.step==step and (o.waits>=WAITS or o.reads>=SPIN)
def should(pol,hold,s,step,real,busy,o):
    if pol!='auto': return False
    if s.released or s.br or busy: return False
    if hold<=0 or real<s.anchor or real-s.anchor<hold: return False
    return evid(o,step)
class T:
    def __init__(t,mn,mx,ini): t.s=[];t.mn=mn;t.mx=mx;t.ini=ini;t.cnt=0;t.nxt=0;t.buf=[0]*31
    def add(t,w):
        w=max(0,w); t.buf[t.nxt]=w; t.nxt=(t.nxt+1)%31; t.cnt=min(31,t.cnt+1)
    def hold(t):
        if t.cnt<4: return t.ini
        v=sorted(t.buf[:t.cnt]); h=v[t.cnt//2]*3
        return min(max(h,t.mn),t.mx)
def sim(pol,frames,f,num,den,lim,cap,rng,maxWork,maxSave,spike,bg_on):
    rel=0; times=[]; susp=[0]; tun=T(f//50,f,f//10); real=123456789; rb=987654321
    s=S(); step=0
    def setstep(n):
        nonlocal s; s=S(); s.base=rb+FT(n,f,num,den); s.step=FT(n+1,f,num,den)-FT(n,f,num,den); s.anchor=real
    setstep(0); lws=0; total=frames+1
    for i in range(total):
        game=O(); bg=O()
        def read(o):
            nonlocal rel,lws
            obsread(o,step,real)
            if should(pol,tun.hold(),s,step,real,False,o):
                s.br=True; s.brAt=real; rel+=1; lws=o.ws if o.ws else real
            return ev(s,real)
        fs=read(game)
        work=rng.randint(0,maxWork)
        if spike>0 and i%spike==spike-1: work+=f//2
        t=0
        while t<work:
            real+=min(f//200,work-t)
            if bg_on: read(bg); obswait(bg,step,real)
            t+=f//200
        if lim:
            target=fs+cap; guard=0
            while read(game)<target:
                if lim==1: real+=f//1000; obswait(game,step,real)
                else: real+=50
                guard+=1
                if guard>5000000: return dict(stalled=True,rel=rel,times=times)
        if s.br:
            lat=real-s.brAt
            clean = lat <= max(f//500,(s.brAt-s.anchor)//10)
            wt=(lws-s.anchor) if clean else (real-s.anchor)
            if not clean: susp[0]+=1
        else: wt=real-s.anchor
        tun.add(wt)
        if i>0: times.append(fs)
        real+=rng.randint(0,maxSave)
        if i+1<total: step+=1; setstep(step)
    return dict(stalled=False,rel=rel,times=times,susp=susp[0])
def exact(r,frames,f,num,den):
    if r['stalled'] or len(r['times'])!=frames: return False
    t=r['times']; return all(t[k]-t[0]==FT(k+1,f,num,den)-FT(1,f,num,den) for k in range(frames))
f=10_000_000; rng=random.Random(7)
a=sim('auto',600,f,60,1,0,0,rng,f//10,f//5,37,False); print('a exact',exact(a,600,f,60,1),'rel',a['rel'])
a2=sim('auto',600,f,60,1,0,0,rng,f//10,f//5,37,True); print('a2 exact',exact(a2,600,f,60,1),'rel',a2['rel'],'susp',a2['susp'])
a3=sim('strict',600,f,60,1,0,0,rng,f//10,f//5,37,True); print('a3 exact',exact(a3,600,f,60,1),'rel',a3['rel'])
b=sim('auto',300,f,30,1,1,f//60,rng,f//200,f//100,0,True); print('b exact',exact(b,300,f,30,1),'rel',b['rel'],'susp',b['susp'])
c=sim('auto',300,f,60000,1001,2,166833,rng,f//500,f//100,0,False); print('c exact',exact(c,300,f,60000,1001),'rel',c['rel'],'susp',c['susp'])
d=sim('strict',10,f,30,1,1,f//60,rng,f//200,f//100,0,False); print('d stalled',d['stalled'],'rel',d['rel'])
e=sim('auto',10,f,60,1,1,f//30,rng,f//200,f//100,0,False); print('e stalled',e['stalled'])
