"""Build function database for the whole linked program (DOL + RELs).
usage: build_db.py <dir with main.dol & rels> <decomp config dir> <out.pkl>"""
import sys,os,pickle,struct,time
sys.path.insert(0,os.path.dirname(__file__))
import link,cfg,symbols,align,ppc
class Img:
    def __init__(s,prog):
        s.prog=prog; s.words={}
        for a,w in prog.code_words(): s.words[a]=w
        s.read32=prog.read32
def main(upload,cfgdir,out,dolname):
    t0=time.time(); P=link.build(upload,dolname); img=Img(P)
    W=img.words; print("code words",len(W),"modules",len(P.modules))
    entry=P.dol.entry
    real={entry}
    for a,w in W.items():
        if w>>26==18 and w&3==1:
            t=cfg.classify(a,w)[1]
            if t in W: real.add(t)
    for m in P.modules:
        for a in (m.prolog,m.epilog,m.unres):
            if a in W: real.add(a)
    dp=set()
    for g in P.seg:
        if g['kind']=='data':
            d=g['data']
            for i in range(0,len(d)-3,4):
                v=struct.unpack('>I',d[i:i+4])[0]
                if v in W and v&3==0: dp.add(v)
    # function addresses materialised in code (lis rX,hi ; addi/ori rY,rX,lo), e.g. battle/event callbacks: not in any data table or bl
    lp=set()
    for a,w in W.items():
        if w>>26!=15 or ppc.rA(w)!=0: continue
        rd=ppc.rD(w); hi=(w&0xffff)<<16
        for k in range(1,9):
            wq=W.get(a+4*k)
            if wq is None: break
            op=wq>>26
            if op==14 and ppc.rA(wq)==rd: v=(hi+ppc.simm(wq))&0xffffffff
            elif op==24 and ppc.rD(wq)==rd: v=hi|(wq&0xffff)
            else: continue
            pw=W.get(v-4)
            if v in W and v&3==0 and (W[v]>>16==0x9421 or W[v]==0x7c0802a6) and (pw in (None,0,0x4e800020) or (pw>>26==18 and not pw&1)): lp.add(v)
    print("code-materialised function pointers:",len(lp-dp))
    dp|=lp
    # pass 1: find jump tables with real-only seeds
    F1=cfg.partition(img,real|set(x for x in dp if False))
    jt_targets=set(t for f in F1.values() for tg in f['jt'].values() for t in tg)
    print("pass1 funcs",len(F1),"jt",sum(len(f['jt']) for f in F1.values()),f"{time.time()-t0:.0f}s")
    hard=real|(dp-jt_targets)
    F=cfg.partition(img,hard); F={k:v for k,v in F.items() if v['vis']}
    print("pass2 pieces",len(F),f"{time.time()-t0:.0f}s")
    pieces=sorted(F.values(),key=lambda f:f['start']); starts=[f['start'] for f in pieces]
    for i,f in enumerate(pieces):
        nxt=starts[i+1] if i+1<len(starts) else 1<<32
        v=[a for a in f['vis'] if a<nxt]; f['size']=max(v)+4-f['start']; f['real']=f['start'] in real; f['hard']=f['start'] in hard
    # segment owner (module) of a piece
    def owner(a):
        g=P.find(a); return g['name'].split('.')[1] if g['name'].startswith('rel.') else 'dol'
    groups={}   # owner -> list of piece idx
    for i,f in enumerate(pieces): groups.setdefault(owner(f['start']),[]).append(i)
    names={}   # piece idx -> (name, group id)
    gid=0; G=[]
    used=set()
    def load_jp(owner_):
        path=os.path.join(cfgdir,'symbols.txt' if owner_=='dol' else f"{owner_}/symbols.txt")
        if not os.path.exists(path): return []
        return sorted([x for x in symbols.load(path) if x.get('type')=='function' and x['sec'] in('.text','.init')],key=lambda x:x['addr'])
    stats={}
    for ow,idxs in groups.items():
        jp=load_jp(ow)
        if ow=='dol':   # .init: exception vectors & early init map 1:1 by address; align only .text
            init_jp=[x for x in jp if x['sec']=='.init']; jp=[x for x in jp if x['sec']=='.text']
            init_hi=0x800055e0
            idx_init=[i for i in idxs if pieces[i]['start']<init_hi]; idxs=[i for i in idxs if pieces[i]['start']>=init_hi]
            for i in idx_init:
                jn=[x for x in init_jp if x['addr']==pieces[i]['start']]
                G.append(dict(pieces=[i],name=jn[0]['name'] if jn else None,exact=bool(jn))); used.add(i)
        us=[(pieces[i]['start'],pieces[i]['size']) for i in idxs]; fl=[pieces[i]['real'] for i in idxs]
        if jp and us:
            res,cost=align.align(us,fl,jp,band=max(260,len(jp)//4+40) if len(jp)<400 else 260)
        else: res=[]
        for ui,k,ji,ex in res:
            members=[idxs[ui+q] for q in range(k)]
            G.append(dict(pieces=members,name=jp[ji]['name'],exact=ex)); used.update(members)
        stats[ow]=(len(idxs),len(jp),len(res))
    for i in range(len(pieces)):
        if i not in used: G.append(dict(pieces=[i],name=None,exact=False))
    print("alignment stats (pieces,jp,matched):",{k:v for k,v in stats.items()})
    # finalize groups
    out_g=[]
    for g in G:
        ps=[pieces[i] for i in g['pieces']]
        vis=set();jt={}
        for p in ps: vis|=set(p['vis']); jt.update(p['jt'])
        entries=sorted(set(p['start'] for p in ps if p['hard'] or p['start']==ps[0]['start']))
        out_g.append(dict(name=g['name'],exact=g['exact'],entries=entries,start=ps[0]['start'],vis=sorted(vis),jt=jt,
                          tails=sorted(set().union(*[p['tails'] for p in ps])),calls=sorted(set().union(*[p['calls'] for p in ps]))))
    out_g.sort(key=lambda g:g['start'])
    pickle.dump(dict(groups=out_g,entry=entry),open(out,'wb'))
    named=sum(1 for g in out_g if g['name']); print("groups",len(out_g),"named",named,f"{time.time()-t0:.0f}s")
    return stats
if __name__=='__main__': main(*sys.argv[1:5])
