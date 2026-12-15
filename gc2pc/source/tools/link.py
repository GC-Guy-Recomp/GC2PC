"""Statically link all RELs at fixed guest addresses and apply relocations.
Produces a flat Program: segments {addr: bytearray}, modules table."""
import struct,glob,os,sys
import os as _os; sys.path.insert(0,_os.path.dirname(_os.path.abspath(__file__)))
import rel as relmod, dol as dolmod
REL_BASE=0x81800000
class Module:
    pass
class Program:
    def __init__(s): s.seg=[]; s.modules=[]; s.dol=None
    def add(s,addr,data,kind,name): s.seg.append(dict(addr=addr,data=data,kind=kind,name=name))
    def find(s,a):
        for g in s.seg:
            if g['addr']<=a<g['addr']+len(g['data']): return g
    def read32(s,a):
        g=s.find(a)
        if not g: return None
        o=a-g['addr']
        if o+4>len(g['data']): return None   # a jump-table scan that runs off the end of a segment (Mario Party 4 module data)
        return struct.unpack('>I',g['data'][o:o+4])[0]
    def code_words(s):
        for g in s.seg:
            if g['kind']=='text':
                d=g['data']
                for i in range(0,len(d),4): yield g['addr']+i,struct.unpack('>I',d[i:i+4])[0]
def apply(typ,data,off,S,A,P):
    """patch big-endian data at off; S+A target, P place address"""
    T=(S+A)&0xffffffff
    if typ==1: data[off:off+4]=struct.pack('>I',T)
    elif typ==2: w=struct.unpack('>I',data[off:off+4])[0]; data[off:off+4]=struct.pack('>I',(w&0xfc000003)|(T&0x3fffffc))
    elif typ==3: data[off:off+2]=struct.pack('>H',T&0xffff)
    elif typ==4: data[off:off+2]=struct.pack('>H',T&0xffff)
    elif typ==5: data[off:off+2]=struct.pack('>H',(T>>16)&0xffff)
    elif typ==6: data[off:off+2]=struct.pack('>H',((T+0x8000)>>16)&0xffff)
    elif typ==10:
        w=struct.unpack('>I',data[off:off+4])[0]; d=(T-P)&0x3fffffc
        data[off:off+4]=struct.pack('>I',(w&0xfc000003)|d)
    elif typ==11:
        w=struct.unpack('>I',data[off:off+4])[0]; d=(T-P)&0xfffc
        data[off:off+4]=struct.pack('>I',(w&0xffff0003)|d)
    elif typ in(7,8,9):
        w=struct.unpack('>I',data[off:off+4])[0]; data[off:off+4]=struct.pack('>I',(w&0xffff0003)|(T&0xfffc))
    else: raise ValueError(f"unsupported reloc type {typ}")
def overlay_code(d):
    import struct as _st
    secs=[(d.addr[i],d.size[i]) for i in range(18) if d.size[i]]+[(d.bss,d.bsssz)]
    inside=lambda t:any(a<=t<a+n for a,n in secs)
    tg=set()
    for i in range(7):
        if not d.size[i]: continue
        b=d.d[d.off[i]:d.off[i]+d.size[i]]
        for k in range(0,len(b)-3,4):
            w=_st.unpack_from('>I',b,k)[0]
            if w>>26!=18 or not w&1: continue
            t=w&0x3fffffc; t=t-0x4000000 if t&0x2000000 else t
            t=(t if w&2 else d.addr[i]+k+t)&0xffffffff
            if not inside(t): tg.add(t)
    if len(tg)<3: return []
    out=[]
    for k in range(7,18):
        if not d.size[k] or d.size[k]<0x40: continue
        b=d.d[d.off[k]:d.off[k]+d.size[k]]
        ispro=lambda o:0<=o<=len(b)-4 and (_st.unpack_from('>I',b,o)[0]>>16==0x9421 or _st.unpack_from('>I',b,o)[0]==0x7c0802a6)
        pro=[o for o in range(0,len(b)-3,4) if ispro(o)]
        if len(pro)<3: continue
        best=None
        for base in {t-o for t in sorted(tg)[:4] for o in pro}:
            if base&0x1f or inside(base) or inside(base+len(b)-1): continue
            hits=sum(1 for t in tg if ispro(t-base))
            if best is None or hits>best[0]: best=(hits,base)
        if best and best[0]>=3 and best[0]>=0.8*sum(1 for t in tg if best[1]<=t<best[1]+len(b)):
            print(f"note: data section {k-7} ({d.addr[k]:08x}, {len(b)} bytes) is code linked at {best[1]:08x} ({best[0]} calls into it): translated there")
            out.append((best[1],k)); tg-={t for t in tg if best[1]<=t<best[1]+len(b)}
    return out

def a2m_modules(P,upload_dir):
    """T99m: code modules the game links itself from its own packages (tools/a2m.py; translate.py stages them as *.a2m).  Each
    distinct module is linked at a build address of its own above everything else and translated like a .rel module.  The game
    loads the package anywhere in its heap, so every relocated place in the code is read from the copy in memory when the
    translated code runs (recomp/lift.py A2M_SITES, runtime/rt.c rt_a2m_base); the runtime finds the copy by the signatures
    of its functions.  GC2PC_NO_A2M=1 (at convert time): as before (run-time dumps only)."""
    import a2m
    P.a2m=[]
    if os.environ.get('GC2PC_NO_A2M'): return
    seen=set(); B=((max(getattr(P,'rel_end',REL_BASE),REL_BASE))+0xffff)&~0xffff
    for pth in sorted(glob.glob(os.path.join(upload_dir,'*.a2m'))):
        d=open(pth,'rb').read()
        for m in a2m.modules(d):
            k=a2m.key(d,m)
            if k in seen: continue
            seen.add(k)
            img,sites=a2m.link_at(d,m,B)
            P.add(B,img,'text',f"a2m.{m['name']}"); P.seg[-1]['noimage']=True
            ents=set()
            for t,a in a2m.targets(m,B):
                o=a-B
                if o+4>len(img): continue
                w=int.from_bytes(img[o:o+4],'big'); pw=int.from_bytes(img[o-4:o],'big') if o>=4 else 0
                # a function the module points at: it opens a stack frame, or follows a return / padding (a leaf function)
                if (w>>16)==0x9421 or w==0x7c0802a6 or ((pw==0x4e800020 or pw==0 or (pw>>26==18 and not pw&1)) and w!=0 and ppc_ok(w)): ents.add(a)
            for o in range(0,len(img)-4,4):   # every stack-frame prologue is a function too
                w=int.from_bytes(img[o:o+4],'big')
                pw=int.from_bytes(img[o-4:o],'big') if o>=4 else 0
                if (w>>16)==0x9421 and (w&0x8000) and pw!=0x7c0802a6: ents.add(B+o)
                elif w==0x7c0802a6 and (int.from_bytes(img[o+4:o+8],'big')>>16)!=0x9421 and (pw>>16)!=0x9421: ents.add(B+o)
            P.overlay_entries=getattr(P,'overlay_entries',set())|ents
            # probes: runs of the module's own bytes with no relocated place, to recognise a run-time dump of the same package
            off=set(); [off.update((a-B)&~3 for a in sites)]
            probes=[]; poff=[]
            for o in range((len(img)//3)&~3,len(img)-64,0x400):
                if not any(x in off for x in range(o,o+64,4)) and len(set(d[m['img']+o:m['img']+o+64]))>8: probes.append(bytes(d[m['img']+o:m['img']+o+64])); poff.append(o)
                if len(probes)>=3: break
            P.a2m.append(dict(name=m['name'],k=len(P.a2m),b=B,size=len(img),sites=sites,imports=set(m['imports']),probes=probes,probe_off=poff))
            print(f"note: code module '{m['name']}' in {os.path.basename(pth)} ({len(img)} bytes, {len(m['relocs'])} relocations, {len(ents)} function starts) translated at {B:08x}")
            B=(B+len(img)+0xffff)&~0xffff
    if P.a2m: P.rel_end=B
def loader_modules(P,upload_dir):
    """T99n: code the game loaded into its heap and prepared with its own routine, recorded by an earlier run (runtime/rt.c loader
    trace; translate.py stages the record, the game's final bytes and the disc bytes as overlays/ld_*.txt/.bin/.src).  The
    game's recorded calls are run again on the disc bytes at two addresses (tools/loaderreplay.py, convert time only) and every
    word that depends on where the file is is found that way; the code is then translated like a module from an A2M package.
    A file whose code an A2M package reader already translated is checked against it instead.  GC2PC_NO_LDREPLAY=1: not used."""
    import loaderreplay as LR, hashlib
    if os.environ.get('GC2PC_NO_LDREPLAY'): return
    recs=LR.records(upload_dir)
    if not recs: return
    dol=open(os.path.join(upload_dir,'main.dol'),'rb').read()
    seen=set(); B0=((max(getattr(P,'rel_end',REL_BASE),REL_BASE))+0xffff)&~0xffff
    done_src=set()
    for st,rec,src,fin in recs:
        if 'a' not in rec: continue
        sk=(tuple((n_,o_,p_) for _d,n_,o_,p_ in rec['sources']),rec['n'])
        if sk in done_src: continue   # the same file loaded again (another run, another address): one record is enough
        done_src.add(sk)
        X=rec['a']; V=B0+(X&0xffff)
        src=src[:rec['n']]; fin=fin[:rec['n']]
        cov=None
        for x in getattr(P,'a2m',[]):
            for pb,po in zip(x['probes'],x.get('probe_off',[])):
                q=fin.find(pb)
                if q>=0: cov=(x,q-po); break
            if cov: break
        res,why=LR.replay(dol,rec,src,fin,V)
        if not res: print(f"note: loader record {st}: {why}: not used"); continue
        if cov:   # the same code read by its format: the two must agree on every instruction the game patches
            x,io=cov
            a={(p_-x['b'],t_) for p_,(t_,s_) in x['sites'].items() if (t_ in (2,3) and p_&3==2) or (t_==4 and s_ in x['imports'])}
            b={(p_-V-io,t_) for p_,(t_,s_) in res['sites'].items() if t_ in (2,3,4) and 0<=p_-V-io<x['size']}
            print(f"note: loader record {st}: the game's own routine, run again, patches the same {len(a&b)} of {len(a)} instructions in code module '{x['name']}' as the A2M reader"
                  +("" if a==b else f" (DIFFERENT: {len(a-b)} only in the reader, {len(b-a)} only in the run)"))
            continue
        if not res['ninsn']: print(f"note: loader record {st}: the game's routine patches no instructions (only data): the run-time dumps are used as before"); continue
        img=bytearray(res['img'])
        for p_,(t_,s_) in res['sites'].items():
            o=(p_-V)&~3; img[o:o+4]=b'\0\0\0\0'
        k=hashlib.sha1(bytes(img)).hexdigest()
        if k in seen: continue
        seen.add(k)
        P.add(V,res['img'],'text',f"ld.{st}"); P.seg[-1]['noimage']=True
        ents=LR.entries(res)
        P.overlay_entries=getattr(P,'overlay_entries',set())|ents
        offs={(p_-V)&~3 for p_ in res['sites']}; probes=[]; poff=[]
        for o in sorted(res['pages']):
            if o+64<=len(fin) and not any(z in offs for z in range(o,o+64,4)) and len(set(fin[o:o+64]))>8: probes.append(bytes(fin[o:o+64])); poff.append(o)
            if len(probes)>=3: break
        P.a2m=getattr(P,'a2m',[]); P.a2m.append(dict(name=st,k=len(P.a2m),b=V,size=len(res['img']),sites=res['sites'],imports={'x'},probes=probes,probe_off=poff))
        print(f"note: code in {rec['sources'][0][3] if rec['sources'] else '?'} (loaded at {X:08x} by the game's own routine, {res['steps']} instructions run again here) translated at {V:08x}: "
              f"{res['ninsn']} patched instructions, {len(ents)} function starts")
        B0=(V+len(res['img'])+0xffff)&~0xffff
    P.rel_end=max(getattr(P,'rel_end',REL_BASE),B0)
def ppc_ok(w):
    import ppc as _p
    return _p.decode(w) is not None
def overlay_dumps(P,upload_dir):
    """Code that a game loads from disc (or unpacks) at run time and calls: the runtime saves the memory it finds when a call
    lands on untranslated code (<disc>/gc2pc_overlays/ovl_<address>_<size>_<crc>.bin plus entries.txt, copied by translate.py into
    <stage>/overlays/).  Each dump becomes a text segment at its address (not preloaded into the memory image: the game loads
    it itself), and the call targets seen become function entries (P.overlay_entries).  A dump that overlaps the program or an
    earlier dump with different bytes is skipped (the same address used by several overlays is not supported yet)."""
    import re,zlib
    P.overlay_entries=set(getattr(P,'overlay_entries',set())); P.overlays=[]; P.overlay_alias=[]; P.overlay_slot=[]
    d=os.path.join(upload_dir,'overlays')
    if not os.path.isdir(d): return
    dumps=[]
    for fn in sorted(os.listdir(d)):
        m=re.fullmatch(r'ovl_([0-9a-f]{8})_([0-9a-f]+)_([0-9a-f]{8})\.bin',fn)
        if not m: continue
        data=bytearray(open(os.path.join(d,fn),'rb').read())
        if len(data)<16 or len(data)&3: continue
        cov=[x['name'] for x in getattr(P,'a2m',[]) if any(p in data for p in x['probes'])]
        if cov: print(f"note: run-time dump {fn} holds code module {', '.join(cov)}, which is translated from the disc: dump not used"); continue
        dumps.append((int(m.group(1),16),fn,data))
    taken=[(g['addr'],g['addr']+len(g['data']),g['name']) for g in P.seg]
    selfdumps=[]   # T60: dumps of the program's own memory (a call landed on code the converter took for data)
    for addr,fn,data in sorted(dumps,key=lambda x:(x[0],-len(x[2]))):
        lo,hi=addr,addr+len(data)
        # the same code image loaded at another base (Madden NFL 08's game.qkl lands at a different address per run): identical
        # but for the data pointers into itself.  It is not translated twice; the runtime maps calls into it onto the first copy
        # (rt.c rt_ovl_map) and the entries recorded in it move to the first copy's addresses.
        al=None
        for pa,pn,pfn in P.overlays:
            if pn==len(data) and pa!=addr:
                pd=[g for g in P.seg if g['addr']==pa][0]['data']
                same=sum(1 for i in range(0,len(data),4) if data[i:i+4]==pd[i:i+4])
                if same>=0.97*(len(data)//4): al=(pa,pn); break
        if al:
            P.overlay_alias.append((addr,al[0],al[1],data)); print(f"note: overlay code {fn} is the code image at {al[0]:08x} loaded at {addr:08x}: mapped to it at run time"); continue
        hit=[n for l,h,n in taken if lo<h and l<hi]
        if hit and all(n.startswith('overlay.') for n in hit) and not os.environ.get('GC2PC_NO_OVLSLOT'):
            # T65c: several code images through one slot.  Mario Power Tennis loads two different modules at 80828420 (a quarter
            # of their words agree), Mario Golf several at 80400000; only the first was translated, so every crash in another
            # one was saved and then skipped here, run after run.  A dump that mostly matches what is already linked there is
            # the same module (its data differs from run to run) and stays skipped; a different one is translated at a build
            # address above the REL modules, with its calls out of the module re-aimed from there, and the runtime picks the
            # image that is actually in memory by the signatures of its functions (rt.c rt_ovl_slot_ok / rt_ovl_map).
            same=True
            for g in P.seg:
                if g['name'] not in hit: continue
                a0=max(lo,g['addr']); a1=min(hi,g['addr']+len(g['data'])); nw=(a1-a0)//4
                if nw<=0: continue
                eq=sum(1 for k in range(nw) if data[a0-lo+4*k:a0-lo+4*k+4]==g['data'][a0-g['addr']+4*k:a0-g['addr']+4*k+4])
                if eq<0.97*nw: same=False
            for sl,sh,sv in ([] if same else P.overlay_slot):   # the same as a second image already linked for this slot
                og=[g for g in P.seg if g['addr']==sv and g.get('orig')]
                if not og: continue
                a0=max(lo,sl); a1=min(hi,sh); nw=(a1-a0)//4
                if nw>0 and sum(1 for k in range(nw) if data[a0-lo+4*k:a0-lo+4*k+4]==og[0]['orig'][a0-sl+4*k:a0-sl+4*k+4])>=0.97*nw and hi-lo<=sh-sl: same=True
            if not same and len(P.overlay_slot)<16:
                V=getattr(P,'ovl_slot_next',None) or ((max(P.rel_end,0x81800000)+0xffff)&~0xffff)
                pd=bytearray(data); bad=0; moved=0
                for o in range(0,len(pd)-3,4):
                    w=int.from_bytes(pd[o:o+4],'big'); op=w>>26
                    if op==18 and not w&2:
                        t=w&0x3fffffc; t=t-0x4000000 if t&0x2000000 else t; tg=(lo+o+t)&0xffffffff
                        if lo<=tg<hi: continue
                        nd=tg-(V+o)
                        if -0x2000000<=nd<0x2000000: pd[o:o+4]=((w&0xfc000003)|(nd&0x3fffffc)).to_bytes(4,'big'); moved+=1
                        else: bad+=1
                    elif op==16 and not w&2:
                        t=w&0xfffc; t=t-0x10000 if t&0x8000 else t; tg=(lo+o+t)&0xffffffff
                        if lo<=tg<hi: continue
                        nd=tg-(V+o)
                        if -0x8000<=nd<0x8000: pd[o:o+4]=((w&0xffff0003)|(nd&0xfffc)).to_bytes(4,'big'); moved+=1
                        else: bad+=1
                if bad: print(f"note: overlay dump {fn}: {bad} words that decode as branches out of the module cannot be re-aimed from {V:08x} (data, or a branch that will go wrong)")
                P.add(V,pd,'text',f"overlay.{V:08x}"); P.seg[-1]['noimage']=True; P.seg[-1]['orig']=bytes(data)
                taken.append((V,V+len(pd),f"overlay.{V:08x}")); P.overlays.append((V,len(pd),fn)); P.overlay_slot.append((lo,hi,V))
                P.ovl_slot_next=(V+len(pd)+0xfff)&~0xfff
                print(f"note: overlay code {fn} is another module in the slot at {addr:08x}: translated at {V:08x}-{V+len(pd):08x} ({moved} branches out of it re-aimed)")
                continue
        if hit:
            kind='another overlay loaded at the same address (the game swaps several code images through one slot: only the first is translated)' if all(n.startswith('overlay.') for n in hit) else 'the game program itself'
            if kind=='the game program itself': selfdumps.append((addr,data))
            print(f"WARNING: overlay dump {fn} overlaps {kind}: skipped"); continue
        P.add(addr,data,'text',f"overlay.{addr:08x}"); P.seg[-1]['noimage']=True; taken.append((lo,hi,f"overlay.{addr:08x}")); P.overlays.append((addr,len(data),fn))
        print(f"note: overlay code {fn} linked at {addr:08x}-{hi:08x}")
        # T99z15 gc2pc_ovlptr: a code image the game keeps in its heap holds pointers to its own functions (vtables, callback
        # tables).  Calls through them were found one per run (Mario Power Tennis' gameplay module: 809a525c, then 8099a728 ...).
        # Every word in the dump that points into the dump at a function start (a prologue 'stwu r1' / 'mflr r0', or right after a
        # 'blr') becomes an entry.  GC2PC_NO_OVLPTR=1: off.
        if not os.environ.get('GC2PC_NO_OVLPTR'):
            def _w(o): return int.from_bytes(data[o:o+4],'big')
            nptr=0
            for o in range(0,len(data)-3,4):
                v=_w(o)
                if not (lo<=v<hi) or v&3: continue
                vo=v-lo; x=_w(vo) if vo+4<=len(data) else 0
                if x>>16==0x9421 or x==0x7c0802a6 or (vo>=4 and _w(vo-4)==0x4e800020 and x!=0):
                    if v not in P.overlay_entries: P.overlay_entries.add(v); nptr+=1
            if nptr: print(f"note: T99z15: {nptr} pointer(s) inside {fn} to its own functions are entries")
    # T99z6 gc2pc_slotcall: the program enters a shared slot with direct branches (Mario Golf's DOL: 'bl 0x80400008', a one-instruction
    # stub that is only reached that way, so no run ever saved it as an entry).  Each such target is a function entry in every image
    # translated for the slot (at its build address), so the run-time image check (lift.slot_dispatch -> rt_call) finds a function there.
    if P.overlay_slot and not os.environ.get('GC2PC_NO_SLOTCALL'):
        nadd=0
        for g in P.seg:
            if g['kind']!='text' or g.get('noimage'): continue
            ga,gd=g['addr'],g['data']
            for o in range(0,len(gd)-3,4):
                w=int.from_bytes(gd[o:o+4],'big')
                if w>>26!=18 or w&2: continue
                t=w&0x3fffffc; t=(ga+o+(t-0x4000000 if t&0x2000000 else t))&0xffffffff
                for sl,sh,sv in P.overlay_slot:
                    if sl<=t<sh and t-sl+sv not in P.overlay_entries: P.overlay_entries.add(t-sl+sv); P.overlay_entries.add(t); nadd+=1
        if nadd: print(f"note: T99z6: {nadd} direct branch target(s) from the program into shared code slots are entries of every image translated for them")
    ef=os.path.join(d,'entries.txt')
    if os.path.exists(ef):
        _pre=set(P.overlay_entries); _seen_e=set()
        for ln in open(ef):
            ln=ln.strip()
            if not re.fullmatch(r'[0-9a-fA-F]{8}',ln): continue
            e=int(ln,16); ambiguous=False; _seen_e.add(e)
            for ab,pa,pn,_d in P.overlay_alias:
                if ab<=e<ab+pn: P.overlay_entries.add(e-ab+pa); ambiguous=True
            for sl,sh,sv in P.overlay_slot:   # T65c: a call target in a shared slot may belong to any image there
                if sl<=e<sh: P.overlay_entries.add(e-sl+sv); ambiguous=True
            if ambiguous:   # also inside the first copy's own range: kept there only if it starts like a function
                seg=[g for g in P.seg if g.get('noimage') and g['addr']<=e<g['addr']+len(g['data'])]
                if seg and e&3==0:
                    o=e-seg[0]['addr']; w=int.from_bytes(seg[0]['data'][o:o+4],'big')
                    if w>>16==0x9421 or w==0x7c0802a6: P.overlay_entries.add(e)
            else: P.overlay_entries.add(e)
            # T60: the call landed inside one of the program's own *data* sections (Spider-Man 2 keeps a small routine next to
            # its constructor table; Tony Hawk's Underground).  The dump of the program was skipped above, so the entry was
            # never translated however often the game was converted.  When the bytes there are still the ones on the disc
            # (not code the game wrote at run time), that stretch of the data section is also translated as code.
            # GC2PC_NO_DATACODE=1 turns this off.
            if not os.environ.get('GC2PC_NO_DATACODE') and e&3==0:
                sg=[g for g in P.seg if g['kind']=='data' and g['addr']<=e<g['addr']+len(g['data'])]
                dm=[(a,dd) for a,dd in selfdumps if a<=e<a+len(dd)]
                if sg and dm and not any(g['kind']=='text' and g['addr']<=e<g['addr']+len(g['data']) for g in P.seg):
                    g=sg[0]; o=e-g['addr']; gd=g['data']; n=0; lastret=None
                    while o+n+4<=len(gd) and n<0x8000:
                        w=int.from_bytes(gd[o+n:o+n+4],'big')
                        if w==0 and lastret is not None and lastret==n-4: break   # padding after a return: end of the routine(s)
                        if w==0x4e800020 or (w>>26==18 and not w&1): lastret=n
                        n+=4
                    if lastret is not None:
                        n=lastret+4; a0,dd=dm[0]
                        if all(dd[e-a0:e-a0+n]==gd[o:o+n] for a0,dd in dm):
                            P.add(e,bytearray(gd[o:o+n]),'text',f"dol.datacode@{e:08x}"); P.seg[-1]['noimage']=True; P.overlay_entries.add(e)
                            print(f"note: {n} bytes of code inside data section {g['name']} at {e:08x} (reached at run time) are translated too")
                        else: print(f"note: the code called at {e:08x} is not what the disc has there (written at run time): not translated")
        P.overlay_saved=(P.overlay_entries-_pre)|_seen_e   # T99z39: entries the game was seen to call (kept by gc2pc_dumpstrict)
    # every function that opens with a stack frame (stwu r1,-N(r1) / mflr r0) in a linked overlay is an entry too: the game
    # reaches them one crash at a time otherwise (Ed, Edd n Eddy needed a re-convert per new entry point).  GC2PC_OVL_NOSCAN=1 turns this off.
    if not os.environ.get('GC2PC_OVL_NOSCAN'):
        n=0
        for g in P.seg:
            if not (g.get('noimage') and g['name'].startswith('overlay.')): continue
            dd=g['data']
            for o in range(0,len(dd)-4,4):
                w=int.from_bytes(dd[o:o+4],'big')
                if (w>>16)==0x9421 and (w&0x8000) or w==0x7c0802a6:
                    a=g['addr']+o
                    pw=int.from_bytes(dd[o-4:o],'big') if o>=4 else 0
                    if w==0x7c0802a6 and (pw>>16)==0x9421: continue
                    if (w>>16)==0x9421 and pw==0x7c0802a6: continue
                    P.overlay_entries.add(a); n+=1
        if n: print(f"note: {n} overlay function starts found by their stack-frame prologue")
        # T60: functions without a stack frame (leaf functions, empty "blr" stubs) that are only reached through a pointer:
        # the word after a return that no branch of the code before it jumps to starts a new function, when it decodes as
        # code up to its own return.  Super Monkey Ball 2 needed one run + one convert per such function.
        # GC2PC_OVL_NOLEAF=1 turns this off.
        if not os.environ.get('GC2PC_OVL_NOLEAF'):
            import ppc as _ppc
            n=0
            for g in P.seg:
                if not (g.get('noimage') and g['name'].startswith('overlay.')): continue
                dd=g['data']; base=g['addr']; nw=len(dd)//4
                ws=struct.unpack('>%dI'%nw,dd[:nw*4])
                local=set()   # targets of branches without link: labels inside functions
                for i,w in enumerate(ws):
                    op=w>>26
                    if op==18 and not w&1:
                        t=w&0x3fffffc; t=t-0x4000000 if t&0x2000000 else t; local.add((t if w&2 else base+4*i+t)&0xffffffff)
                    elif op==16 and not w&1:
                        t=w&0xfffc; t=t-0x10000 if t&0x8000 else t; local.add((t if w&2 else base+4*i+t)&0xffffffff)
                for i in range(1,nw):
                    pw=ws[i-1]; w=ws[i]; a=base+4*i
                    if not (pw==0x4e800020 or (pw>>26==18 and not pw&1)): continue
                    if w==0 or a in local or a in P.overlay_entries: continue
                    ok=False
                    for k in range(i,min(nw,i+2048)):
                        x=ws[k]
                        if x==0 or _ppc.decode(x) is None: break
                        if x==0x4e800020 or (x>>26==18 and not x&1) or x==0x4e800420: ok=True; break
                    if ok: P.overlay_entries.add(a); n+=1
            if n: print(f"note: {n} more overlay function starts found after returns (functions without a stack frame)")

def build(upload_dir,dolname='main.dol'):
    P=Program(); P.dol=dolmod.Dol(os.path.join(upload_dir,dolname) if not os.path.isabs(dolname) else dolname)
    d=P.dol
    cl=set(d.code_like())   # 'data' sections that hold code right after .text (see Dol.code_like)
    for i in range(18):
        if d.size[i]:
            tx=i<7 or i in cl
            P.add(d.addr[i],bytearray(d.d[d.off[i]:d.off[i]+d.size[i]]),'text' if tx else 'data',f"dol.{'text' if tx else 'data'}{i if i<7 else i-7}")
    P.add(d.bss,bytearray(d.bsssz),'bss','dol.bss')
    # Code linked to run somewhere else: a data section holding functions that the game copies to another address at
    # boot and calls there (Tony Hawk's American Wasteland keeps 9 KB of code in a data section linked at 0x7FC00000,
    # inside the virtual memory range it maps itself, and calls it from the main code with plain bl).  Found from the
    # calls that land outside every section: the base that puts most of them on a function prologue in one data
    # section.  The section is then also translated (and loaded) at that address.
    for base, k in overlay_code(d): P.add(base, bytearray(d.d[d.off[k]:d.off[k] + d.size[k]]), 'text', f"dol.data{k - 7}@{base:08x}")
    cur=REL_BASE
    rels=[]
    for pth in sorted(glob.glob(os.path.join(upload_dir,'*.rel'))):
        r=relmod.Rel(pth); r.name=os.path.basename(pth).split('-')[-1][:-4]; rels.append(r)
    rels.sort(key=lambda r:r.id)
    # pass 1: lay out every module (modules may reference each other, e.g. F-Zero GX's fze.* modules)
    mods=[]
    for r in rels:
        m=Module(); m.rel=r; m.name=r.name; m.id=r.id; m.secaddr={}; m.secdata={}; m.secsize={}; m.base=cur; m.bss_secs=set()
        for i,(o,l,x) in enumerate(r.secs):
            if l==0: continue
            al=32; cur=(cur+al-1)&~(al-1)
            m.secaddr[i]=cur; m.secsize[i]=l
            m.secdata[i]=bytearray(r.d[o:o+l]) if o else bytearray(l)   # o==0 -> bss
            if o==0: m.bss_secs.add(i)
            cur+=l
        cur=(cur+31)&~31; m.end=cur
        mods.append(m)
    byid={m.id:m for m in mods}
    # T99z3: two modules on one disc can carry the same REL id (Capcom vs. SNK 2: game.rel and snk2.rel are both id 1, demo.rel and
    # test.rel both id 2).  On the console OSLink resolves an import against the module with that id that is loaded at the time, and
    # the game never has both loaded.  Here the last module with the id was taken for every import: menu.rel's 355 calls into
    # game.rel's code were linked into snk2.rel (whose section 2 is 4 bytes long), so the menu called into snk2's data and the game
    # stopped on "no function at 0x81afe458" when a match was started.  Now each module's imports of such an id go to the candidate
    # whose sections hold every place referred to (offset inside the section, branches into code); a tie keeps the old choice.
    # GC2PC_NO_RELPICK=1 = old.
    byids={}
    for m in mods: byids.setdefault(m.id,[]).append(m)
    relpick={}; picknote={}
    if not os.environ.get('GC2PC_NO_RELPICK'):
        def _fit(tm,refs):
            n=0
            for (tsec,add,typ) in refs:
                if tsec in tm.secaddr and add<=tm.secsize[tsec] and (typ not in (10,11) or tm.rel.secs[tsec][2]): n+=1
            return n
        for m in mods:
            refs={}
            for (mod,sec,off,typ,tsec,add) in m.rel.relocs():
                if mod and mod!=m.rel.id and len(byids.get(mod,()))>1: refs.setdefault(mod,[]).append((tsec,add,typ))
            for mod,rl in refs.items():
                cands=byids[mod]; sc=[(_fit(c,rl),i) for i,c in enumerate(cands)]
                best=max(sc)   # ties: the later module (the old choice)
                tm=cands[best[1]]
                if tm is not byid[mod]: picknote.setdefault((mod,tm.name,', '.join(c.name for c in cands)),[]).append(f"{m.name} {best[0]}/{len(rl)}")
                relpick[(id(m),mod)]=tm
        for (mod,tn,cn),who in sorted(picknote.items()):
            print(f"note: T99z3: module id {mod} is used by several modules on the disc ({cn}); the imports of {len(who)} module(s) fit '{tn}' and are linked to it"
                  f" (references that fit: {', '.join(who[:6])}{', ...' if len(who)>6 else ''})")
    skipped={}; empty={}   # T59: tolerated relocations, reported below
    # pass 2: relocations against the DOL (module 0), the module itself, or any other linked module
    for m in mods:
        r=m.rel
        for (mod,sec,off,typ,tsec,add) in r.relocs():
            if sec not in m.secdata: raise ValueError(f"{r.name}: reloc into missing sec {sec}")
            if mod==0: S=add;A=0
            else:
                tm=m if mod==r.id else relpick.get((id(m),mod)) or byid.get(mod)   # a module's relocations against itself (Mario Party 4: every overlay has REL id 1, so byid would find the last one)
                if tm is None:
                    # T59: a reference to a module that is not on the disc (RE4: modules 16 and 94 exist on neither disc).
                    # OSLink only patches references to modules that are loaded, so these stay as they are in the file.
                    # GC2PC_LINK_STRICT=1 restores the old stop-with-error behaviour.
                    if os.environ.get("GC2PC_LINK_STRICT"): raise ValueError(f"{r.name}: reloc to module {mod}, which is not on the disc")
                    skipped[(r.name,mod)]=skipped.get((r.name,mod),0)+1
                    continue
                if tsec not in tm.secaddr:
                    # T59: a reference into an empty section (file offset 0, size 0; Crash Nitro Kart, Capcom vs. SNK 2).
                    # OSLink leaves such a section's address at 0, so the patched value is just the addend.
                    o_,l_,_x=tm.rel.secs[tsec] if tsec<len(tm.rel.secs) else (1,1,False)
                    if o_==0 and l_==0 and not os.environ.get("GC2PC_LINK_STRICT"):
                        S=0;A=add;empty[(r.name,tm.name,tsec)]=empty.get((r.name,tm.name,tsec),0)+1
                    else: raise ValueError(f"{r.name}: reloc to missing section {tsec} of module {tm.name}")
                else: S=tm.secaddr[tsec];A=add
            apply(typ,m.secdata[sec],off,S,A,m.secaddr[sec]+off)
        for i,dta in m.secdata.items():
            kind='bss' if i in m.bss_secs else ('text' if r.secs[i][2] else 'data')
            P.add(m.secaddr[i],dta,kind,f"rel.{r.name}.sec{i}")
        m.prolog=m.secaddr[r.prolog_sec]+r.prolog if r.prolog_sec else 0
        m.epilog=m.secaddr[r.epilog_sec]+r.epilog if r.epilog_sec else 0
        m.unres=m.secaddr[r.unres_sec]+r.unres if r.unres_sec else 0
        P.modules.append(m)
    for (n,mod),c in sorted(skipped.items()): print(f"note: {n}: {c} reference(s) to module {mod}, which is not on the disc, left unpatched (as on the console)")
    for (n,tn,sec),c in sorted(empty.items()): print(f"note: {n}: {c} reference(s) into empty section {sec} of module {tn} resolved to address 0 (as on the console)")
    P.rel_end=cur
    a2m_modules(P,upload_dir)
    loader_modules(P,upload_dir)   # T99n
    overlay_dumps(P,upload_dir)
    return P
if __name__=='__main__':
    P=build(sys.argv[1],'1371ca85-main.dol')
    print("RELs linked:",len(P.modules),f"REL region {REL_BASE:#x}-{P.rel_end:#x} ({(P.rel_end-REL_BASE)/1e6:.1f} MB)")
    for m in P.modules[:4]: print(m.name,m.id,{k:hex(v) for k,v in m.secaddr.items()},"prolog",hex(m.prolog))
