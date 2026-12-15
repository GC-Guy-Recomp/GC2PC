"""CFG tracing: function extents, jump tables."""
import struct,sys
import os as _os; sys.path.insert(0,_os.path.dirname(_os.path.abspath(__file__)))
import ppc
M32=0xffffffff
def classify(a,w):
    """-> (kind, target) kinds: call, jmp, cond, ret, bctr, bctrl, blrl, seq, rfi"""
    op=w>>26
    if op==18:
        t=(w&0x3fffffc); t=t-0x4000000 if t&0x2000000 else t
        t=t&M32 if w&2 else ppc.far(a,(a+t)&M32)
        return ('call' if w&1 else 'jmp'),t
    if op==16:
        t=ppc.bd(w); t=t&M32 if w&2 else (a+t)&M32
        bo=(w>>21)&31
        if w&1: return 'seq',None
        return ('jmp' if bo&0x14==0x14 else 'cond'),t
    if op==19:
        xo=(w>>1)&0x3ff; bo=(w>>21)&31
        if xo==16: return (('blrl' if w&1 else 'ret') if bo&0x14==0x14 else ('seq' if w&1 else 'condret')),None
        if xo==528:
            if bo&0x14==0x14: return ('bctrl' if w&1 else 'bctr'),None
            return 'seq',None
        if xo==50: return 'ret',None
    return 'seq',None
def jump_table(img,a,fstart):
    """find jump-table targets for bctr at address a. returns list of targets or None"""
    W=img.words; base=None; count=None
    for k in range(1,28):
        p=a-4*k
        if p not in W: break
        w=W[p]
        if count is None and w>>26==10 and ((w>>21)&3)==0:   # cmplwi crf0
            count=(w&0xffff)+1
        if base is None and w>>26==14:   # addi rD,rA,lo  with rA from lis
            rd=ppc.rD(w); ra=ppc.rA(w); lo=ppc.simm(w)
            for j in range(1,12):
                q=p-4*j
                if q not in W: break
                v=W[q]
                if v>>26==15 and ppc.rD(v)==ra: base=((ppc.uimm(v)<<16)+lo)&M32; break
        if base is not None and count is not None: break
    if base is None: return None
    # T99m: a code image translated at a build address of its own because another image took its place (link.py overlay_slot)
    # still names its jump table, and the table's targets, at the address it was loaded at.  Read the table from the translated
    # copy and move the targets there too, or the switch is not found and every case is a call into code that has no entry
    # (Ed, Edd n Eddy: 80dec660, a case of the switch at 80dec65c, once its module moved into a slot).  GC2PC_NO_SLOTJT=1: as before.
    d=0; slo=shi=0
    if not _os.environ.get('GC2PC_NO_SLOTJT'):
        for lo_,hi_,V_ in getattr(getattr(img,'prog',img),'overlay_slot',None) or []:
            if V_<=a<V_+(hi_-lo_): d=V_-lo_; slo,shi=lo_,hi_; break
    tbase=base+d if d and slo<=base<shi else base
    # GCC / SN ProDG switch tables hold offsets from the table base: lwzx r0,rB,rI ; add r0,r0,rB ; mtctr r0 ; bctr
    rel=False
    for k in range(1,5):
        w=W.get(a-4*k)
        if w is not None and w>>26==31 and (w>>1)&0x3ff==266: rel=True; break
    tg=[]
    n=count if count else 512
    for i in range(n):
        v=img.read32(tbase+4*i)
        if v is not None and rel: v=(base+(v-(1<<32) if v&0x80000000 else v))&M32
        if v is not None and d and slo<=v<shi: v=(v+d)&M32
        if v is None or v&3 or v not in W: break
        if not (fstart-0x10000<=v<=fstart+0x40000): break
        tg.append(v)
    return tg if tg else None
def trace(img,start,hard,limit=None,strict=None,info=None):
    """returns (visited_set, jumptables{addr:[targets]}, tailcalls, calls).  strict(a): a lies in a run-time code dump; then
    info['bad'] is set when the flow meets an undecodable word there (gc2pc_dumpstrict, see partition)"""
    W=img.words; seen=set(); work=[start]; jt={}; tails=set(); calls=set()
    while work:
        a=work.pop()
        while True:
            if a in seen or a not in W: break
            if a!=start and a in hard: break
            seen.add(a); w=W[a]
            if w==0: seen.discard(a); break
            # Data inside a text section (run-time code dumps and some linkers put tables between functions) decodes as
            # endless "instructions": two undecodable words in a row end the flow, otherwise every false call target
            # found in the data became a function that ran on to the end of the segment (Madden's 390 KB code dump
            # produced 256 functions of 56,000 lines each).  One undecodable word alone is still code the lifter lacks.
            if ppc.decode(w) is None and ppc.decode(W.get(a+4,0)) is None and W.get(a+4,0)!=0: seen.discard(a); break
            if strict is not None and info is not None and ppc.decode(w) is None and strict(a): info['bad']=True
            k,t=classify(a,w)
            if k=='seq' or k=='blrl' or k=='bctrl': a+=4; continue
            if k=='call': calls.add(t); a+=4; continue
            if k=='cond':
                if t in W and t not in hard: work.append(t)
                elif t in hard: tails.add(t)
                a+=4; continue
            if k=='condret': a+=4; continue
            if k=='jmp':
                if t in W and t not in hard: work.append(t)
                else: tails.add(t)
                break
            if k=='bctr':
                tg=jump_table(img,a,start)
                if tg:
                    jt[a]=tg
                    for x in tg:
                        if x not in hard: work.append(x)
                break
            break  # ret
    return seen,jt,tails,calls
def partition(img,hard_seed,gapok=None,strict=None,keep=()):
    """iteratively build functions: list of dict(start,end,size,visited,jt).
    T99z39 gc2pc_dumpstrict: strict(a) = a lies in a run-time code dump (gc2pc_overlays).  A dump is a copy of memory, code and
    data together, and its data decodes as "code" with only a few undecodable words: a start that lands in the data (a table of
    pointers, a word after one that looks like a branch) traced on through it.  NBA Street V3: 342 such starts, 147,000 of the
    162,000 instructions translated from its 1.3 MB dump, four of them 34,000 instructions each (94,000 C lines; 12 hours of
    compiling one file, so the conversion seemed never to finish).  The dump's real code has no undecodable word (NBA: none in
    15,000 instructions), so a start in a dump whose flow meets one is data: no function there.  Entries the game was seen to
    call at run time (keep) always stay."""
    W=img.words; hard=set(hard_seed); funcs={}
    addrs=sorted(W)
    changed=True
    todo=sorted(hard)
    while True:
        for s in todo:
            info={}
            seen,jt,tails,calls=trace(img,s,hard,strict=strict,info=info)
            if info.get('bad') and s not in keep and strict(s): seen,jt,tails,calls=set(),{},set(),set()   # gc2pc_dumpstrict
            funcs[s]=dict(start=s,vis=seen,jt=jt,tails=tails,calls=calls)
        covered=set()
        for f in funcs.values(): covered|=f['vis']
        # find first uncovered nonzero decodable word runs
        new=[]
        prev_end=None
        gap_start=None
        for a in addrs:
            if a in covered or W[a]==0:
                gap_start=None; continue
            if gap_start is None:
                if ppc.decode(W[a]) is None: continue
                if gapok is not None and not gapok(a,W[a]): continue   # data inside a run-time code dump: only a prologue starts a function
                gap_start=a
                new.append(a)
        new=[n for n in new if n not in hard]
        if not new: break
        # only add gap starts: gap start = first uncovered decodable word following covered/zero
        hard|=set(new); todo=new
    return funcs
