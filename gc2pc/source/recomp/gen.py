"""Generate C from the function database.
usage: gen.py <dir with main.dol + rels> <db.pkl> <jp_units.json> <outdir>
Output (all derived from the user's own game files, never to be redistributed):
  outdir/funcs_NNN.c  func_table.c  hle_required.txt  image.bin  layout.json"""
import sys,os,pickle,json,struct,re,collections
HERE=os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0,os.path.join(HERE,'..','tools')); sys.path.insert(0,HERE)
import link,ppc,lift

# ---- policy: which JP translation units are replaced by host code ----
KEEP_UNITS=('os/__start.c','os/__ppc_eabi_init.c')
HLE_PREFIX=('os/','dvd/','card/','gx/','vi/','pad/','si/','exi/','ai/','ar/','dsp/','base/','demo/','thp/','vm/','vmbase/')
STUB_PREFIX=('trk_minnow_dolphin','odemuexi2','amcstubs','odenotstub','db/','hio/')   # hio: development-kit host I/O over EXI (no such device on a retail console: "none found")
# The MusyX audio engine is recompiled like the rest of the game; only its hardware glue (AI DMA, the DSP, ARAM
# queue) is replaced by host code (runtime/hle/audio.c + dsp_mix.c).
MUSYX_HLE=frozenset()
# Per-game policy (games/<id>/config.py): GAME_HLE = game functions replaced by host code, PRE_HOOKS = C injected
# before an instruction, ARQ_DEFER_CB = ARQ callback that must fire late (see runtime/hle/audio.c).
GAME_HLE=frozenset()
PRE_HOOKS={}
# GC2PC_FPTRAP=1 at translate time (diagnostics): after every instruction that writes a floating-point register, report
# the first places a NaN appears (runtime/rt.c rt_fptrap) - games that run but draw nothing usually compute NaN matrices
FPTRAP=bool(os.environ.get('GC2PC_FPTRAP'))
def writes_fpr(w):
    op=w>>26; n=ppc.decode(w) or ''
    if op in(48,49,50,51,56,57): return True
    if op==4: return (n.startswith('ps_') and not n.startswith('ps_cmp')) or n in('psq_lx','psq_lux')
    if op in(59,63): return not n.startswith(('fcmp','mtfs','mcrfs','fctiw')) and n!='mffs'   # fctiw(z) leaves 0xFFF8xxxx_iiiiiiii on purpose
    if op==31: return n in('lfsx','lfsux','lfdx','lfdux')
    return False

def norm_unit(u):
    if u is None: return None
    p=u.replace('\\','/').split('/')
    while len(p)>1 and p[0].lower() in ('dolphin','sdk','src','libs','lib'): p=p[1:]
    # some decomp projects keep a whole SDK library in one file ("dolphin/vi.c", "dolphin/ai.c" in Mario Party 4): that is
    # the library itself, not game code (left as game code, VI and AI ran translated and Mario Party 4 hung in AIInit)
    if len(p)==1:
        stem=p[0].rsplit('.',1)[0].lower()
        if stem+'/' in HLE_PREFIX or stem+'/' in STUB_PREFIX: p=[stem,p[0]]
    return '/'.join(p)
RUNTIME_HLE={'memcpy','memmove','SelectThread'}   # SelectThread: the SDK scheduler's static helper (runtime/hle/thread.c).  # C runtime functions with a host version (memcpy also has to see copies of EFB-copy buffers: runtime/gx/gx_wrap.cpp)
def mode_of(unit,name=None):
    if name in GAME_HLE or name in RUNTIME_HLE: return 'hle'
    unit=norm_unit(unit)
    if unit is not None and unit.lower().startswith('musyx/') and name in MUSYX_HLE: return 'hle'
    if unit is None or unit in KEEP_UNITS or os.path.basename(unit).startswith(('__start','__ppc_eabi_init')): return 'keep'
    lu=unit.lower()
    if lu.startswith(HLE_PREFIX): return 'hle'
    if lu.startswith(STUB_PREFIX): return 'stub'
    return 'keep'
# Names from the signature database / linker maps carry the object for duplicated statics, e.g.
# "OSInitMutex__os_a_OSMutex_o" (os.a OSMutex.o).  The host implementation is keyed by the plain SDK name.
OBJ_SUFFIX=re.compile(r'__[A-Za-z0-9]+_a_[A-Za-z0-9_]+_o$')
def sdk_name(n): return OBJ_SUFFIX.sub('',n) if n else n
def host_impls():
    """names of SDK functions that have a host implementation (HLE(name) bodies in runtime/hle and runtime/gx)"""
    rt=os.path.join(HERE,'..','runtime'); impl=set()
    for sub,pat in (('hle','*.c'),('gx','*.c'),('gx','*.cpp'),('gx','*.inc')):
        for f in __import__('glob').glob(os.path.join(rt,sub,pat)):
            b=os.path.basename(f)
            if b in('gx_null.c','mock_gx.c'): continue
            impl|=set(re.findall(r'\bHLE\((\w+)\)\s*\{',open(f,encoding='utf-8',errors='replace').read()))
    return impl
def load_game_config(game_id):
    global GAME_HLE,PRE_HOOKS
    cfg={}   # T79: no per-game policy files (the games\\ folder is gone): every game gets the same treatment
    GAME_HLE=frozenset(cfg.get('GAME_HLE',()))
    PRE_HOOKS=dict(cfg.get('PRE_HOOKS',{}))
    return cfg


STACK_TOP=[0]   # _stack_addr (r1 set by __init_registers), found by find_arena_lo
def find_arena_lo(W,G,entry,bss_end):
    """Where the SDK's OSInit would put the arena: the linker symbol __ArenaLo (after the main and debugger stacks).
    CodeWarrior places _stack_end.._stack_addr (and _db_stack) right after .bss, so the end of .bss is NOT free memory.
    1) __init_registers loads r1 = _stack_addr with lis/ori;  2) OSInit materialises __ArenaLo with lis/addi."""
    def consts(addrs):
        out=[]
        for a in addrs:
            w=W.get(a)
            if w is None or w>>26!=15 or (w>>16)&31!=0: continue
            rd=(w>>21)&31; hi=(w&0xffff)<<16
            for k in range(1,6):
                q=W.get(a+4*k)
                if q is None: break
                op=q>>26
                if op==14 and (q>>16)&31==rd: out.append((rd,(hi+((q&0xffff)^0x8000)-0x8000)&0xffffffff)); break
                if op==24 and (q>>21)&31==rd: out.append((rd,hi|(q&0xffff))); break
        return out
    byname={g['name']:g for g in G if g.get('name')}
    ent=[g for g in G if entry in g['vis']]
    near=set(); 
    for g in ent:
        near|=set(g['vis'])
        for t in g.get('calls',()):
            for h in G:
                if h['start']==t: near|=set(h['vis'])
    tops=[v for rd,v in consts(sorted(near)) if rd==1 and v>bss_end and v<bss_end+0x200000]
    if not tops:
        # Not the CodeWarrior layout (e.g. SN ProDG: the stack is near the top of RAM, and the DOL header may carry no .bss
        # at all).  OSInit materialises __ArenaLo itself: the lowest RAM constant it builds above the loaded image.
        g=byname.get('OSInit')
        if g:
            # T99u: the value OSInit hands to OSSetArenaLo first (lis r3 / addi r3 just before the call; OSInit aligns it to 32 itself).
            # Burnout 2: __ArenaLo = 0x813794E0 (not 256-aligned, so the rule below skipped it and the arena started at the end of
            # .bss): the game keeps its tracks, cars and sounds at fixed addresses 0x80446000-0x81347000 and checks only that .bss
            # ends below 0x80446000, so its heap (2.2 MB pool, 640x480 copy buffer...) was built on top of its own track buffer
            # and the track load overwrote the game's objects (crash at the race start, call to 0x5b0c4228).
            sal=byname.get('OSSetArenaLo')
            if sal:
                vis=sorted(g['vis']); setlo=[]
                for a in vis:
                    w=W.get(a,0)
                    if w>>26==18 and w&1 and not w&2:
                        li=w&0x3fffffc; li=li-0x4000000 if li&0x2000000 else li
                        if (a+li)&0xffffffff==sal['start']:
                            setlo+=[v for rd,v in consts([x for x in vis if a-0x20<=x<a]) if rd==3 and bss_end<v<0x81700000]
                if setlo: return (setlo[0]+31)&~31   # the first call: __ArenaLo (the second is the debugger-stack case)
            c=[v for rd,v in consts(sorted(g['vis'])) if bss_end<v<0x81700000 and not v&0xff]
            if c: return (min(c)+31)&~31
    if not tops: tops=[v for rd,v in consts(sorted(W)) if rd==1 and v>bss_end and v<bss_end+0x200000][:1]
    if not tops: return (bss_end+31)&~31
    top=min(tops); lo=top; STACK_TOP[0]=top
    g=byname.get('OSInit')
    if g:
        c=[v for rd,v in consts(g['vis']) if top<=v<=top+0x10000]
        if c: lo=max(c)
    if lo==top: lo=top+0x2000          # no OSInit to read it from: leave room for a typical 8 KB debugger stack
    return (lo+31)&~31

def find_arena_vars(W,named_at=None):
    """OSArena.c is four 2-instruction functions in this order on every SDK version:
         OSGetArenaHi: lwz r3,H(r13)  OSGetArenaLo: lwz r3,L(r13)  OSSetArenaHi: stw r3,H(r13)  OSSetArenaLo: stw r3,L(r13)
    -> the r13-relative offsets of __OSArenaHi / __OSArenaLo, or None"""
    BLR=0x4e800020
    def ld(w): return w>>26==32 and (w>>21)&31==3 and (w>>16)&31==13
    def st(w): return w>>26==36 and (w>>21)&31==3 and (w>>16)&31==13
    def off(w): v=w&0xffff; return v-0x10000 if v&0x8000 else v
    hits=[]
    for a in sorted(W):
        q=[W.get(a+4*i) for i in range(8)]
        if None in q or q[1]!=BLR or q[3]!=BLR or q[5]!=BLR or q[7]!=BLR: continue
        if ld(q[0]) and ld(q[2]) and st(q[4]) and st(q[6]) and off(q[0])==off(q[4]) and off(q[2])==off(q[6]) and off(q[0])!=off(q[2]):
            hits.append((a,(off(q[0]),off(q[2]))))
    if not hits: return None
    # game code has the same get/get/set/set accessor runs (Shadow the Hedgehog, Rampage): the first one in the image was
    # taken, the host arena then lived in a game variable, the game's own allocator took all memory and malloc found none
    # ("rt_call: no function at guest address 0x80000000").  Use the one the SDK names say is OSGetArenaHi, else the
    # last one (the SDK is linked after the game).
    if named_at:
        for a,v in hits:
            if named_at.get(a)=='OSGetArenaHi': return v
    return hits[-1][1]
def find_sda_var(W,G,names):
    """r13-relative offset of the first small-data variable a named SDK function loads (e.g. __VIRetraceCount from
    VIGetRetraceCount / VIWaitForRetrace).  The original code is still in the image even when the host replaces it."""
    for g in G:
        if sdk_name(g.get('name')) in names:
            for a in sorted(g['vis'])[:40]:
                w=W.get(a,0)
                if w>>26==32 and (w>>16)&31==13:
                    v=w&0xffff; return v-0x10000 if v&0x8000 else v
    return None
def write_if_changed(path,text):
    if os.path.exists(path) and open(path).read()==text: return
    open(path,'w').write(text)

def sym(name): return re.sub(r'[^A-Za-z0-9_]','_',name)

def falls_through(a,w):
    op=w>>26
    if op==18: return bool(w&1)
    if op==16:
        return True
    if op==19:
        xo=(w>>1)&0x3ff; bo=(w>>21)&31
        if xo==16: return bool(w&1) or not (bo&0x14==0x14)
        if xo==528: return bool(w&1) or not (bo&0x14==0x14)
        if xo==50: return False
    return True

# T99z43 gc2pc_ovlreloc (main(), below): find the instructions that hold the 16-bit halves of addresses inside a code image
_ST31={151,183,215,247,407,439,663,695,727,759,918,662,150,662,983,151,247,439,0,32,144,467,339,371,595,659,210,242,54,86,246,278,470,982,1014,598,854}
_RA31={28,60,124,284,316,412,444,476,24,536,792,824,26,954,922,  # logical / shifts: write rA
       55,119,311,375,567,631,759,823,183,247,439,695}             # update-form loads/stores write rA
def _simm(x): x&=0xffff; return x-0x10000 if x&0x8000 else x
def _writes(x,rd):
    op=x>>26; d=(x>>21)&31; a=(x>>16)&31
    if op in (14,15,7,8,12,13,32,34,40,42,10,11): return op not in (10,11) and d==rd
    if op in (20,21,23,24,25,26,27,28,29): return a==rd
    if op in (33,35,41,43): return d==rd or a==rd
    if op in (37,39,45,49,51,53,55): return a==rd
    if op==46: return rd>=d
    if op in (36,38,44,47,48,50,52,54,3,63,59,4,16,17,18,19,56,57,60,61): return False
    if op==31:
        xo=(x>>1)&1023
        if xo in _RA31: return a==rd or (xo in (55,119,311,375,567,631,759,823) and d==rd)
        if xo in _ST31: return False
        return d==rd
    return True
def ovl_reloc_sites(data,lo,ext=0):
    """{instruction address: 3 high half | 2 low half} for lis rX,HI ... op rY,LO(rX) pairs whose sum lies in [lo, lo+len+ext)"""
    hi=lo+len(data)+ext; n=len(data)//4
    W=[int.from_bytes(data[4*i:4*i+4],'big') for i in range(n)]
    out={}
    for i,w in enumerate(W):
        if w>>26!=15 or (w>>16)&31!=0: continue
        rd=(w>>21)&31; H=(w&0xffff)<<16; uses=[]; dead=0
        for j in range(i+1,min(n,i+600)):
            x=W[j]; op=x>>26
            if x==0x4e800020 or x>>16==0x9421 or op==17: break      # blr / next function's stwu r1 / sc
            if op==18 and (x&1) and rd<14: dead=1; continue          # a call clobbers volatile registers
            if op==19 and (x>>1)&1023==528 and x&1 and rd<14: dead=1; continue  # bctrl
            if op==18 and not (x&3):
                dead=0; continue   # code after an unconditional jump is reached from earlier branches, where rX can still hold HI
            a=(x>>16)&31; s=(x>>21)&31; v=None
            if op==14 and a==rd: v=(H+_simm(x))&0xffffffff
            elif op==24 and s==rd: v=H|(x&0xffff)
            elif 32<=op<=55 and a==rd: v=(H+_simm(x))&0xffffffff
            if v is not None and lo<=v<hi and not dead: uses.append(j)
            if _writes(x,rd):
                if v is None: break
                dead=1
        if uses:
            out[lo+4*i]=3
            for j in uses: out[lo+4*j]=2
    return out

def main(upload,dbp,unitsp,outdir,dolname='main.dol',game_id=None):
    os.makedirs(outdir,exist_ok=True)
    gcfg=load_game_config(game_id)
    P=link.build(upload,dolname)
    # T99m: modules from the game's own packages (link.py a2m_modules): their relocated places are read at run time
    for x_ in getattr(P,'a2m',[]):
        lift.A2M_MODS.append((x_['b'],x_['b']+x_['size'],x_['k']))
        for p_,(t_,s_) in x_['sites'].items():
            if t_ in (2,3) and p_&3==2: lift.A2M_SITES[p_-2]=(t_,x_['k'],p_-x_['b'])
            elif t_==4 and s_ in x_['imports'] and p_&3==0: lift.A2M_SITES[p_]=(4,x_['k'],p_-x_['b'])
    # T99z43 gc2pc_ovlreloc: a code image saved from a run (overlay dump) can be loaded at another heap address next time (Mario
    # Power Tennis' module at 806d0068, then at 806e81c4 after a save existed: "no function at 806e81e8").  Its calls are relative,
    # but every lis/addi pair that builds an address inside the image (its data and its BSS) differs.  Those 16-bit halves are read
    # from the copy in memory when the code runs (runtime/rt.c g_ovl_rt: 0 = the dumped address), and the signatures leave out
    # every word that moves with the image, so runtime/rt.c rt_ovl_map finds the copy.  GC2PC_NO_OVLRELOC=1 at conversion: off.
    OVL_MASK={}   # image address -> set of word addresses that differ when the image moves
    if not os.environ.get('GC2PC_NO_OVLRELOC'):
        k_=0; ns_=0
        for (oa_,on_,_fn) in getattr(P,'overlays',[]):
            sg_=[g_ for g_ in P.seg if g_['addr']==oa_ and g_.get('noimage')]
            if not sg_: continue
            k_+=1
            if sg_[0].get('orig') or k_>256: continue   # an image re-aimed into a shared slot (T65c) has its own scheme; runtime/rt.c OVL_RT_MAX
            dd_=bytes(sg_[0]['data']); st_=ovl_reloc_sites(dd_,oa_,0x10000); mk_=set(st_)
            for a_,t_ in st_.items():
                if a_ not in lift.A2M_SITES: lift.OVL_SITES[a_]=(t_,k_-1,a_+2-oa_,oa_)
            for o_ in range(0,len(dd_)-3,4):
                w_=int.from_bytes(dd_[o_:o_+4],'big')
                if w_>>26==18 and not w_&2:
                    t_=w_&0x3fffffc; t_=t_-0x4000000 if t_&0x2000000 else t_
                    if not oa_<=(oa_+o_+t_)&0xffffffff<oa_+on_: mk_.add(oa_+o_)   # a branch out of the image: its offset moves
                elif oa_<=w_<oa_+on_+0x10000: mk_.add(oa_+o_)   # a pointer into the image
            OVL_MASK[oa_]=mk_; ns_+=len(st_)
        if ns_: print(f"note: T99z43: {ns_} address halves in overlay code are read from where the game loaded the image")
    if not os.environ.get('GC2PC_NO_SLOTJT'): lift.OVL_SLOTS=[(V_,V_+(hi_-lo_),V_-lo_) for lo_,hi_,V_ in getattr(P,'overlay_slot',[])]   # T99m
    if not os.environ.get('GC2PC_NO_SLOTCALL'):   # T99z6 gc2pc_slotcall (lift.slot_dispatch): calls into a shared slot from outside its native image
        nat_=[(g_['addr'],g_['addr']+len(g_['data'])) for g_ in P.seg if g_.get('noimage') and g_['name'].startswith('overlay.') and not g_.get('orig')]
        for lo_,hi_,V_ in getattr(P,'overlay_slot',[]):
            nb_=[(a_,b_) for a_,b_ in nat_ if a_<=lo_<b_]
            lift.SLOT_CALLS.append((lo_,hi_)+(nb_[0] if nb_ else (0,0)))
        if lift.SLOT_CALLS: print(f"note: T99z6: {len(lift.SLOT_CALLS)} memory range(s) hold several code images: direct calls into them from other code go through the run-time image check")
    W={a:w for a,w in P.code_words()}
    db=pickle.load(open(dbp,'rb')); G=db['groups']
    units=json.load(open(unitsp)) if unitsp and unitsp!='-' else {}; name2unit={}
    for u,ns in units.items():
        for n in ns: name2unit.setdefault(n,u)
    owner={}
    impl=host_impls(); translated_sdk=[]
    # A named SDK function that unnamed code runs straight into (no return, no branch, not a call to a no-return
    # function) was matched on its tail: the game's SDK version has a longer function, so the real entry is the start
    # of the unnamed code before it (Mario Kart DD's VIConfigure).  Give the name to the real entry, or the host
    # version is entered halfway through with whatever the registers hold.
    byst=sorted(range(len(G)),key=lambda i:G[i]['start'])
    for i,j in zip(byst,byst[1:]):
        A,B=G[i],G[j]
        if A['name'] or not B['name'] or not A['vis'] or not B['vis']: continue
        av=set(A['vis']); pb=B['start']-4
        if pb in av:   # A runs into B but also has code after it (its epilogue below B): B is an entry in A's middle
            w=W[pb]
            if not falls_through(pb,w) or (w>>26)==18: continue
            bw=[W.get(B['start']+4*k,0) for k in range(3)]
            if any(x==0x7c0802a6 or (x>>16)==0x9421 for x in bw): continue   # B opens its own frame: a real function
        else:
            last=max(A['vis']); w=W[last]
            if last+4!=B['start'] or not falls_through(last,w) or (w>>26)==18: continue
        opens=lambda X: len(X['vis'])>=4 and any(X['start']+4*k in set(X['vis']) and (W.get(X['start']+4*k,0)==0x7c0802a6 or (W.get(X['start']+4*k,0)>>16)==0x9421) for k in range(3))
        if not opens(A):
            # T99z11 gc2pc_namechain: the code before B can be split into several unnamed pieces that each run into the next (a
            # branch target in the middle starts a new piece): NES Zelda's emulator (Collector's Edition) has its VIInit at
            # 8003a8c8 split at 8003a900 and 8003a940, the name matched at 8003a980, so the piece next to it did not open a frame
            # and the name stayed in the middle: VIInit's start ran into the host VIInit and returned without restoring r31,
            # and main's r31 was 0 from then on.  Walk back over such pieces to the one that opens the frame.
            # GC2PC_NO_NAMECHAIN=1 (convert time): only the piece next to B, as before.
            if os.environ.get('GC2PC_NO_NAMECHAIN'): continue
            k=byst.index(i); found=None
            for _ in range(8):
                if k<=0: break
                P_,N_=G[byst[k-1]],G[byst[k]]
                if P_['name'] or not P_['vis']: break
                lw=N_['start']-4; ww=W.get(lw,0)   # the word just before the next piece is this piece's and runs on into it
                if lw not in set(P_['vis']) or not falls_through(lw,ww) or (ww>>26)==18: break
                k-=1
                if opens(P_): found=P_; break
            if not found: continue
            print(f"note: T99z11: {B['name']} really starts at {found['start']:08x} (split pieces up to {A['start']:08x} run into {B['start']:08x})")
            A=found
        if mode_of(B.get('unit') or name2unit.get(B['name']),B['name'])!='hle': continue
        print(f"note: {B['name']} really starts at {A['start']:08x} (code there runs into {B['start']:08x})")
        A['name'],A['unit']=B['name'],B.get('unit'); B['name']=None
    # SDK functions that report through OSReport carry their own name in the message: an unnamed function that builds
    # the address of such a string is that function.  The Simpsons: Hit & Run's OSCheckHeap was unnamed, ran translated
    # against __OSHeapArray (which the host heaps never fill), failed ("OSCheckHeap: Failed HeapArray in 893") and the
    # game built its threads in memory it never got (an OSThread at 0x1090; no frame after the first).
    STR_NAMES={b'OSCheckHeap: ':'OSCheckHeap'}
    have={g['name'] for g in G if g.get('name')}
    want={k:v for k,v in STR_NAMES.items() if v not in have}
    if want:
        hits={}
        for sg in P.seg:
            if sg['kind']!='data': continue
            d=bytes(sg['data'])
            for k,v in want.items():
                i=d.find(k)
                while i>=0:
                    hits.setdefault(v,set()).add(sg['addr']+i); i=d.find(k,i+1)
        for v,addrs in hits.items():
            cands=[]
            for g in G:
                if g.get('name') or not g['vis']: continue
                vis=sorted(g['vis']); hi={}
                for a in vis:
                    w=W.get(a,0); op=w>>26; rd=(w>>21)&31; ra=(w>>16)&31; im=w&0xffff
                    if op==15 and ra==0: hi[rd]=im<<16
                    elif op==14 and ra in hi and ((hi[ra]+(im-0x10000 if im&0x8000 else im))&0xffffffff) in addrs: cands.append(g); break
            if len(cands)==1:
                cands[0]['name']=v; cands[0]['unit']=cands[0].get('unit') or 'os/os.c'; print(f"named {cands[0]['start']:08x} {v} (it reports through its own message string)")
    def old_thp_decode(a0):   # u16 loads at +0 and +2 of the first argument (or a copy of it) near the start
        regs={3}; offs=set()
        for k in range(48):
            w=W.get(a0+4*k,0); op=w>>26; rd=(w>>21)&31; ra=(w>>16)&31
            if op==14 and ra in regs and (w&0xffff)==0: regs.add(rd)                                    # addi rD,rA,0
            elif op==31 and (w>>1)&0x3ff==444 and rd in regs and ((w>>11)&31)==rd: regs.add(ra)        # mr rA,rS
            elif op==40 and ra in regs: offs.add(w&0xffff)                                              # lhz rD,d(rA)
        return {0,2}<=offs
    # ... and the early library's THPInit sets up the decoder's locked-cache work buffers, which its THPVideoDecode writes
    # through: with the host THPInit those pointers stayed 0 and every frame was assembled in low memory (Melee's intro
    # movie: green and purple bands).  The two go together.
    early_thp=any(sdk_name(g['name'] or '')=='THPVideoDecode' and old_thp_decode(g['start']) for g in G if g.get('name'))
    for gi,g in enumerate(G):
        g['mode']=mode_of(g.get('unit') or name2unit.get(g['name']),g['name']) if g['name'] else 'keep'
        # An SDK function with no host implementation runs the game's own (translated) code instead of aborting:
        # the original is in the image, and most such functions are pure software (heap lists, queues, version
        # strings) or touch only cache/SPR state the lifter already models.  Only functions with a host
        # implementation cross over to host code.
        if g['mode']=='hle' and sdk_name(g['name']) not in impl and g['vis']:
            g['mode']='keep'; translated_sdk.append(g['name'])
        # A host function only fits the API it was written for.  The early THP library (Super Smash Bros. Melee's
        # movie player, for example) has a THPVideoDecode with another shape: it takes a header struct (u16 width and
        # height at +0/+2) and a separate decoder state, and the planes are written later by a second call.  The host
        # version (file, tileY, tileU, tileV) would read that struct as a JPEG frame and fail, so such a copy runs as
        # the game's own code.
        # DCZeroRange zeroes memory on the console (dcbz clears each 32-byte line).  The host version only noted a
        # cache flush (it was written when a symbol transfer had put this name on a dcbst loop), so every buffer a game
        # cleared this way kept its old contents: Animal Crossing's sound engine clears its mixing buffers with it,
        # its mix piled up frame after frame into a loud growing tone.  The game's own code is exact whatever it is
        # (dcbz -> zero 32 bytes, dcbst/dcbf -> nothing), so it always runs translated.
        if g['mode']=='hle' and sdk_name(g['name'])=='DCZeroRange':
            g['mode']='keep'; translated_sdk.append(g['name']+' (cache-line zeroing runs as the game\'s code)')
        if g['mode']=='hle' and sdk_name(g['name']) in ('THPVideoDecode','THPInit') and early_thp:
            g['mode']='keep'; translated_sdk.append(g['name']+' (early THP API)')
        if g['mode']=='keep':
            for a in g['vis']: owner[a]=gi
    # T64c widescreen pop-in fix: the SDK's camera setup C_MTXPerspective(m, fovY, aspect, near, far) runs as the game's own code
    # with a host call in front of it (runtime/gx/gx_wrap.cpp rt_hook_mtxpersp) that can widen the aspect argument, so the
    # game's camera -- and the culling it derives from it -- covers a wide screen.
    for g in G:
        if g.get('name') and sdk_name(g['name']) in ('C_MTXPerspective','MTXPerspective') and g['mode']=='keep' and g['start'] in g['vis'] and g['start'] not in PRE_HOOKS:
            PRE_HOOKS[g['start']]=("rt_hook_mtxpersp(c);",None); print(f"note: {g['name']} at {g['start']:08x}: widescreen camera hook")
    # T99z41 gc2pc_discpush (Tiger Woods PGA Tour 2005 froze at "insert disc 2"): the SDK's DVDChangeDiskAsync has no host
    # version when its signature is not known, so the game's own copy runs and puts its disc-change request on the SDK's
    # translated drive queue, which nothing serves (the drive is the host's).  The queue's push (__DVDPushWaitingQueue)
    # gets a host call in front of it (runtime/hle/extra.c rt_hook_dvdpush) that does a disc-change request at once,
    # as the host DVDChangeDiskAsync does.  GC2PC_NO_DISCPUSH=1 at play time: off.
    for g in G:
        if g.get('name') and sdk_name(g['name'])=='__DVDPushWaitingQueue' and g['mode']=='keep' and g['start'] in g['vis'] and g['start'] not in PRE_HOOKS:
            PRE_HOOKS[g['start']]=("if(rt_hook_dvdpush(c)) return;",None); print(f"note: {g['name']} at {g['start']:08x}: disc-change hook")
    # T99z58 gc2pc_cardmenu: the GameCube menu (launcher) shows the memory cards with the boot ROM's own card screen, which works on the
    # card library's directory and block map in memory and writes them back with __CARDUpdateDir / __CARDUpdateFatBlock (through the
    # memory card hardware, which gc2pc does not have).  Those two get a host call in front (runtime/hle/card.c rt_hook_cardupdate):
    # in the launcher it takes the change into the save files; in a game it does nothing and the SDK code runs as before.
    for g in G:
        if g.get('name') and sdk_name(g['name']) in ('__CARDUpdateDir','__CARDUpdateFatBlock') and g['mode']=='keep' and g['start'] in g['vis'] and g['start'] not in PRE_HOOKS:
            k = 1 if sdk_name(g['name'])=='__CARDUpdateDir' else 2
            PRE_HOOKS[g['start']]=(f"if(rt_hook_cardupdate(c,{k})) return;",None); print(f"note: {g['name']} at {g['start']:08x}: card menu hook")
    # T99z46 gc2pc_flatvm (Tony Hawk's American Wasteland froze on its first frame): the SDK's VM library maps 0x7E000000-0x7FFFFFFF
    # onto RAM pages through the MMU and fills a page in when the game first touches it (a page-fault exception).  The runtime keeps
    # that whole range as plain memory (rt.h GUEST_MASK) and has no page faults, so the SDK's "physical page of this address" (the
    # small VMBASE function that reads the page-table entry: pte[1] & 0x0ffff000 | 0x80000000) found no page and said 0x80000000:
    # the game read its script pack into the bottom of RAM and its script engine spun.  Host calls in front of it give the
    # address itself (the plain memory that holds the page), and in front of VMBASESetPageLocked skip page numbers that are not
    # swap pages (such an address is not one).  GC2PC_NO_FLATVM=1 at play time: off.
    vm_pta=[g['start'] for g in G if g.get('name') and sdk_name(g['name'])=='__VMBASEVirtualAddrToPageTableAddr']
    if vm_pta:
        for g in G:
            if g['mode']!='keep' or g['start'] not in g['vis'] or g['start'] in PRE_HOOKS or len(g['vis'])>16: continue
            ws=[W.get(a,0) for a in sorted(g['vis'])]
            bl_pta=any(w>>26==18 and w&1 and ((a+(((w&0x3fffffc)^0x2000000)-0x2000000))&0xffffffff)==vm_pta[0] for a,w in zip(sorted(g['vis']),ws))
            if bl_pta and any(w>>26==21 and (w>>6)&31==4 and (w>>1)&31==19 for w in ws) and any(w>>26==15 and w&0xffff==0x8000 for w in ws):
                PRE_HOOKS[g['start']]=("if(rt_hook_vmphys(c)) return;",None); print(f"note: f_{g['start']:08x}: VM physical-address lookup (flat VM)")
    for g in G:
        if g.get('name') and sdk_name(g['name'])=='VMBASESetPageLocked' and g['mode']=='keep' and g['start'] in g['vis'] and g['start'] not in PRE_HOOKS:
            PRE_HOOKS[g['start']]=("if(rt_hook_vmlock(c)) return;",None); print(f"note: {g['name']} at {g['start']:08x}: flat VM page lock")
        # the plain memory is the page's only copy, so a page is never "dirty" (nothing to write back to ARAM: the game's page-out
        # found no ARAM slot for such a page and stopped itself)
        if g.get('name') and sdk_name(g['name'])=='VMBASEIsPageDirty' and g['mode']=='keep' and g['start'] in g['vis'] and g['start'] not in PRE_HOOKS:
            PRE_HOOKS[g['start']]=("if(rt_hook_vmdirty(c)) return;",None); print(f"note: {g['name']} at {g['start']:08x}: flat VM pages are never dirty")
    allown={}
    for gi,g in enumerate(G):
        for a in g['vis']: allown[a]=gi
    # entries: add extra entry points required by branches/calls/fallthrough
    entries=[set(g['entries'])|{g['start']} for g in G]
    for gi,g in enumerate(G):
        vis=set(g['vis'])
        for a in g['vis']:
            w=W[a]; op=w>>26; tg=None
            if op==18:
                t=w&0x3fffffc; t=t-0x4000000 if t&0x2000000 else t
                tg=t&0xffffffff if w&2 else ppc.far(a,(a+t)&0xffffffff)
            elif op==16:
                tg=ppc.bd(w)&0xffffffff if w&2 else (a+ppc.bd(w))&0xffffffff
            if tg is not None and tg not in vis:
                o=allown.get(tg)
                if o is not None: entries[o].add(tg)
            if falls_through(a,w) and (a+4) not in vis:
                o=allown.get(a+4)
                if o is not None: entries[o].add(a+4)
        for a,tl in g['jt'].items():
            for t in tl:
                if t not in vis:
                    o=allown.get(t)
                    if o is not None: entries[o].add(t)
    # Code addresses stored in data that land inside a function (not at its start) are called or jumped to through a
    # pointer: a handler table pointing into the middle of a big routine (Super Smash Bros. Melee's AXDriverCallback
    # into AXDriverInterp), or a switch table read by a bctr whose table load was not recognised (Rampage).  Each one
    # becomes an entry of the function that holds it, so rt_call finds it.
    nde=0
    for sg in (P.seg if not os.environ.get('GC2PC_NO_DATA_ENTRIES') else ()):
        if sg['kind']!='data': continue
        d=sg['data']
        for i in range(0,len(d)-3,4):
            v=(d[i]<<24)|(d[i+1]<<16)|(d[i+2]<<8)|d[i+3]
            if v&3: continue
            o=allown.get(v)
            if o is not None and v not in entries[o]: entries[o].add(v); nde+=1
    if nde: print(f"code addresses in data inside functions: {nde} extra entries")
    # symbol maps
    entry_name={}; hle={}; req=collections.Counter(); hle_names={}
    for gi,g in enumerate(G):
        base=f"f_{g['start']:08x}"
        if g['mode']=='keep':
            for e in entries[gi]: entry_name[e]=f"f_{e:08x}"
        else:
            hn=f"hle_{sym(sdk_name(g['name']))}"
            for e in entries[gi]: hle[e]=hn
            hle_names[hn]=(g['name'],g['mode'])
    L=lift.Lifter(W,owner,entry_name,hle)
    L.setjmp={e for gi,g in enumerate(G) if g['mode']=='keep' and g['name'] in ('__setjmp','setjmp') for e in entries[gi]}
    # game fibers (runtime/hle/thread.c): a fiber resumed by OSLoadContext continues where its OSSaveContext returned
    ctx_save={e for gi,g in enumerate(G) if g['name']=='OSSaveContext' for e in entries[gi]}
    ctx_load={e for gi,g in enumerate(G) if g['name']=='OSLoadContext' for e in entries[gi]}
    # A game's own setjmp/longjmp (Mario Party 4's gcsetjmp/gclongjmp process system): the setjmp side stores r1 and the
    # return address into the buffer at r3 and returns; the longjmp side loads r1 from memory (a stack switch, see
    # FnCtx.sw) and its blr lands right after the setjmp call that filled the buffer, in the middle of the function
    # that made it.  Those return addresses become resume points: after a call into a stack switcher, the task
    # resumed by rt_stack_switch jumps to the one it was given (rt_ctx_resume), like a fiber resumed by OSLoadContext.
    def is_setjmp_like(g):
        if g['mode']!='keep' or (g.get('name') or '') in ('OSSaveContext','__setjmp','setjmp'): return False
        vis=sorted(g['vis'])
        if len(vis)>80 or any(W[a]>>26==18 and W[a]&1 for a in vis): return False
        return any(W[a]>>26==36 and ((W[a]>>21)&31)==1 and ((W[a]>>16)&31)==3 for a in vis) and any(W[a]&0xfc1fffff==0x7c0802a6 for a in vis)
    sjmp={e for gi,g in enumerate(G) if is_setjmp_like(g) for e in entries[gi]}
    swf={e for gi,g in enumerate(G) if g['mode']=='keep' and lift.FnCtx(None,g,False,set(g['vis']),W).sw for e in entries[gi]} if sjmp else set()
    if sjmp: print(f"setjmp-like functions: {len(sjmp)}  stack switchers: {len(swf)}")
    ctx_save=ctx_save|sjmp; ctx_load=ctx_load|swf
    # T99z14 gc2pc_lrjump: calls into context switchers (OSSaveContext/OSLoadContext, setjmp-like functions, every stack-switching
    # scheduler function) keep their own resume path (rt_stack_switch / rt_ctx_resume): no lr check after them
    L.noret=set(ctx_save)|set(ctx_load)|(swf or {e for gi,g in enumerate(G) if g['mode']=='keep' and lift.FnCtx(None,g,False,set(g['vis']),W).sw for e in entries[gi]})
    def bl_target(a,w):
        if w>>26!=18 or not w&1: return None
        t=w&0x3fffffc; t=t-0x4000000 if t&0x2000000 else t
        return t&0xffffffff if w&2 else ppc.far(a,(a+t)&0xffffffff)
    # emit
    CH=300; files=[]; cur=[]; ncur=0; idx=0
    HDR='#include "rt.h"\n#include "live_hle.h"\n'
    def flush():
        nonlocal cur,idx,ncur
        if not cur: return
        fn=f"funcs_{idx:03d}.c"; write_if_changed(os.path.join(outdir,fn),HDR.replace('rt.h','protos.h')+"".join(cur)); files.append(fn); idx+=1; cur=[]; ncur=0
    decl=[]
    # Hardware pointers kept in memory: a game that stores the write-gather pipe address (0xCC008000) in a variable
    # and writes vertices through it (Shadow the Hedgehog's particle code: lwz r27,0x19c0(r2); stw r31,0(r27)) has
    # no "lis rX,0xCC00" in that function, so its stores must still be checked for the hardware range.  Found from the
    # data words holding a 0xCC00xxxx address and the r2/r13-relative or lis/lwz loads of them.
    hwptr=set()
    for sg in P.seg:
        if sg['kind']!='data': continue
        d=sg['data']
        for i in range(0,len(d)-3,4):
            if d[i]==0xCC and d[i+1]==0x00: hwptr.add(sg['addr']+i)
    sda={}
    st=P.dol.entry; hi={}
    for k in range(200):
        w=W.get(st+4*k)
        if w is None: break
        op=w>>26; rd=(w>>21)&31; ra=(w>>16)&31; im=w&0xffff
        if op==15 and ra==0 and rd in(2,13): hi[rd]=(im<<16)&0xffffffff
        elif op==24 and rd==ra and rd in hi: sda[rd]=hi[rd]|im
        elif op==14 and rd==ra and rd in hi: sda[rd]=(hi[rd]+(im-0x10000 if im&0x8000 else im))&0xffffffff
    def loads_hw_ptr(addrs):
        if not hwptr: return False
        lis={}
        for a in addrs:
            w=W[a]; op=w>>26; rd=(w>>21)&31; ra=(w>>16)&31; im=w&0xffff; sim=im-0x10000 if im&0x8000 else im
            if op==15 and ra==0: lis[rd]=(im<<16)&0xffffffff; continue
            if op==32:
                base=sda.get(ra) if ra in(2,13) else lis.get(ra)
                if base is not None and ((base+sim)&0xffffffff) in hwptr: return True
            if op==14 and ra in lis: lis[rd]=(lis[ra]+sim)&0xffffffff
            elif op==24 and ra in lis and ra==rd: lis[rd]=lis[ra]|im
            elif op in(14,24,32): lis.pop(rd if op!=24 else ra,None)
        return False
    # ... and the variables the SDK's own init code fills in at run time (stw 0xCC00xxxx,__cpReg(r13): Camelot's Mario Golf
    # runs a GX library none of whose functions is named, so its CP register stores (GXEnableBreakPt writing the control
    # register through that pointer) never reached the hardware window and the frame-sync breakpoint never fired).
    def _cval(a,reg):
        lo=None; want=reg
        for k in range(1,12):
            x=W.get(a-4*k,0); op=x>>26; rd=(x>>21)&31; ra=(x>>16)&31
            if lo is None and op==14 and rd==want and ra: lo=x&0xffff; lo=lo-0x10000 if lo&0x8000 else lo; want=ra
            elif lo is None and op==24 and ra==want: lo=x&0xffff; want=rd
            elif op==15 and rd==want and ra==0: return (((x&0xffff)<<16)+(lo or 0))&0xffffffff
        return None
    for a_ in sorted(W):
        w_=W[a_]
        if w_>>26!=36: continue
        ra_=(w_>>16)&31
        if ra_ not in sda: continue
        v_=_cval(a_,(w_>>21)&31)
        if v_ != 0xCC000000: continue   # only __cpReg (the CP registers are modelled, see runtime/hw.c); the other register bases keep storing to plain memory
        d_=w_&0xffff; d_=d_-0x10000 if d_&0x8000 else d_
        hwptr.add((sda[ra_]+d_)&0xffffffff)
    print("hardware pointers in data:",len(hwptr),"small-data bases:",{f"r{k}":f"{v:08x}" for k,v in sda.items()})
    kept=[(gi,g) for gi,g in enumerate(G) if g['mode']=='keep']
    # Which functions may store to the hardware window (the write-gather pipe / register block)?  Those with a 0xCCxxxxxx
    # constant or a hardware pointer loaded from data (above) ... and the small leaf helpers they call: an SDK function
    # that builds the FIFO address and hands it to a helper as an argument (Luigi's Mansion: GXLoadNrmMtxImm calls the
    # J3D matrix copy, whose last float store `stfs f4,0(r4)` is the 9th word of the XF load) has no constant of its own.
    # A plain store there went to RAM, the XF load came up one word short and the whole GPU command stream
    # went out of step (renderer "Reader overrun").  Float / paired-single stores are always checked (lift.py).
    hw_of={}
    # T99z2: a store to -0x8000(rX) is the write-gather pipe's own form (0xCC010000 - 0x8000 = 0xCC008000).  A game function the
    # translator splits at a branch target can leave the `lis rX,0xCC01` in one piece and the vertex loop in the next: Capcom vs. SNK
    # 2 EO's sprite loops (f_8003665c and 11 more) were translated as plain RAM stores, so their draws reached the GPU with no vertex
    # data and the renderer dropped the rest of each command list (flashing).  Such stores now count as hardware stores (checked at run
    # time; a RAM address still goes to RAM).  The stack, small-data and r0 bases are not counted.  GC2PC_NO_WGSPLIT=1 at convert time.
    _wgsplit=os.environ.get('GC2PC_NO_WGSPLIT')!='1'
    def _wg_store(a):
        w=W[a]; op=w>>26
        return op in (36,37,38,39,44,45) and (w&0xffff)==0x8000 and ((w>>16)&31) not in (0,1,2,13)
    _n_wg=0
    for gi,g in kept:
        _ad=sorted(g['vis'])
        hw_of[gi]=any((W[a]>>26)==15 and ((W[a]&0xffff)>>8)==0xCC for a in _ad) or loads_hw_ptr(_ad)
        if not hw_of[gi] and _wgsplit and any(_wg_store(a) for a in _ad): hw_of[gi]=True; _n_wg+=1
    if _n_wg: print(f"T99z2: {_n_wg} translated functions store to the write-gather pipe through a register set in another piece: stores checked at run time")
    _start2gi={g['start']:gi for gi,g in kept}
    def _small_leaf(g):
        _ad=sorted(g['vis'])
        if len(_ad)>64: return False
        for a in _ad:
            w=W[a]; op=w>>26
            if op==18 and w&1: return False                  # bl
            if op==19 and w&1: return False                  # bclrl / bcctrl
        return True
    _n_prop=0
    for gi,g in kept:
        if not hw_of[gi]: continue
        for a in sorted(g['vis']):
            t=bl_target(a,W[a]); cg=_start2gi.get(t) if t is not None else None
            if cg is not None and not hw_of[cg] and _small_leaf(G[cg]): hw_of[cg]=True; _n_prop+=1
    if _n_prop: print(f"hardware-store checks extended to {_n_prop} small helper functions called with a FIFO pointer")
    a2m_code=set()   # T99n: every translated instruction address (to tell look-alike code modules apart, below)
    for gi,g in kept:
        ents=sorted(entries[gi]); vis=set(g['vis']); addrs=sorted(vis)
        if lift.A2M_MODS: a2m_code.update(addrs)
        hw=hw_of[gi]
        fc=lift.FnCtx(L,g,hw,vis)
        # leaders
        labels=set()
        for a in addrs:
            w=W[a]; op=w>>26
            if op==18 and not w&1:
                t=w&0x3fffffc; t=t-0x4000000 if t&0x2000000 else t
                labels.add(t&0xffffffff if w&2 else ppc.far(a,(a+t)&0xffffffff))
            elif op==16:
                labels.add(ppc.bd(w)&0xffffffff if w&2 else (a+ppc.bd(w))&0xffffffff)
        for a,tl in g['jt'].items(): labels.update(tl)
        saves=[a+4 for a in addrs if bl_target(a,W[a]) in ctx_save and a+4 in vis] if ctx_save else []
        labels.update(saves)
        labels&=vis
        for ha,(hc,ht) in PRE_HOOKS.items():
            if ha in vis and ht is not None and ht in vis: labels.add(ht)
        multi=[e for e in ents if e!=g['start']]
        # the function's code can sit below its entry (a tail branch back into a shared block, e.g. a
        # GCC static-init stub "li r3,1; li r4,0xffff; b body"): blocks are emitted in address order,
        # so execution has to jump to the entry explicitly instead of starting at the lowest block
        low_entry=addrs and addrs[0]!=g['start'] and g['start'] in vis
        if low_entry: labels.add(g['start'])
        lines=[]
        body=f"g_{g['start']:08x}"
        cname=f"/* {g['name'] or '?'} */"
        if multi:
            labels.update(e for e in ents if e in vis)
            lines.append(f"static void {body}(Ctx* c,int e){{ "+("u32 sp0=c->r[1],lr0=c->lr; " if fc.sw else "")+("u32 jb_=c->r[3],jsp_=c->r[1]; " if fc.lj else "")+"switch(e){ "+" ".join(f"case {i+1}: goto L_{e:08x};" for i,e in enumerate(multi))+(f" default: goto L_{g['start']:08x};" if low_entry else " default: break;")+" }\n")
        else:
            lines.append(f"{cname}\nvoid f_{g['start']:08x}(Ctx* c){{\n  RT_LDP(c,0x{g['start']:08x}u);\n")   # T99n: rt.h
            if fc.lj: lines.append("  u32 jb_=c->r[3],jsp_=c->r[1];   /* the jmp_buf: rt_longjmp finds the setjmp call site that filled it; jsp_: the stack it leaves (T99z46) */\n")
            if fc.sw: lines.append("  u32 sp0=c->r[1],lr0=c->lr;\n"); print(f"note: f_{g['start']:08x} switches stacks (task scheduler): its returns continue the task that owns the new stack")
            if low_entry: lines.append(f"  goto L_{g['start']:08x};\n")
        prev=None
        for a in addrs:
            if a in PRE_HOOKS and (PRE_HOOKS[a][1] is None or PRE_HOOKS[a][1] in vis): lines.append("  "+PRE_HOOKS[a][0]+"\n")
            if a in labels: lines.append(f"L_{a:08x}:;\n")
            for ln in L.insn_a2m(a,W[a],fc,labels,vis): lines.append("  "+ln+"\n")
            if saves and bl_target(a,W[a]) in ctx_load:
                lines.append("  {u32 rp_=rt_ctx_resume(c); "+" ".join(f"if(rp_==0x{t:08x}u) goto L_{t:08x};" for t in saves)+"}\n")
            if FPTRAP and writes_fpr(W[a]): lines.append(f"  FPTRAP(c,0x{a:08x}u,{ppc.rD(W[a])});\n")
            w=W[a]
            if falls_through(a,w) and (a+4) not in vis:
                lines.append("  "+L.tail(a+4)+f" /* fallthrough */\n")
        lines.append("}\n")
        if multi:
            lines.append(f"void f_{g['start']:08x}(Ctx* c){{ RT_LDP(c,0x{g['start']:08x}u); {body}(c,0); }}\n")
            for i,e in enumerate(multi): lines.append(f"void f_{e:08x}(Ctx* c){{ RT_LDP(c,0x{e:08x}u); {body}(c,{i+1}); }}\n")
        # prototypes for all entries
        for e in ents: decl.append(f"void f_{e:08x}(Ctx*);\n")
        cur.append("".join(lines)); ncur+=1
        if ncur>=CH: flush()
    flush()
    for old in __import__('glob').glob(os.path.join(outdir,'funcs_*.c')):   # a re-conversion that needs fewer files must not leave old ones behind (duplicate functions)
        if os.path.basename(old) not in files: os.remove(old)
    # prepend prototypes into a shared header
    with open(os.path.join(outdir,'protos.h'),'w') as f:
        f.write('#include "rt.h"\n'); f.writelines(decl)
        f.write("extern u32 g_a2m_rt[]; u32 rt_a2m_b24(u32 k, u32 off);   /* T99m: runtime/rt.c */\n")
        f.write("extern u32 g_ovl_rt[];   /* T99z43: runtime/rt.c */\n#define RT_OVLB(k,b) (g_ovl_rt[k]?g_ovl_rt[k]:(b))\n")
        for hn in sorted(hle_names): f.write(f"void {hn}(Ctx*);\n")
    # live graph view: every call into a host (HLE) function from translated code is counted, so a viewer can show which
    # part of the runtime the game is in right now (runtime/platform_aurora.cpp writes graphify-out/live_state.js)
    live=sorted(hle_names)
    with open(os.path.join(outdir,'live_hle.h'),'w') as f:
        # T99t: the last 256 host calls with the guest return address (runtime/rt.c rt_report: printed when the game is closed,
        # crashes or stops drawing)
        f.write('extern unsigned g_live_hits[]; extern volatile unsigned g_live_last; extern unsigned long long g_live_ring[256]; extern unsigned g_live_ri;\n')
        for i,hn in enumerate(live): f.write(f"#define {hn}(c) (g_live_hits[{i}]++, g_live_last = {i}u, g_live_ring[g_live_ri++ & 255u] = ((unsigned long long)(c)->lr << 32) | {i}u, {hn}(c))\n")
    # function table (guest addr -> host fn)
    tbl=[]
    for gi,g in enumerate(G):
        for e in entries[gi]:
            tbl.append((e,f"f_{e:08x}" if g['mode']=='keep' else hle[e]))
    tbl.sort()
    with open(os.path.join(outdir,'func_table.c'),'w') as f:
        f.write('#include "protos.h"\ntypedef struct{u32 a;GuestFn f;}FT;\nconst FT g_func_table[]={\n')
        for a,n in tbl: f.write(f"{{0x{a:08x}u,{n}}},\n")
        f.write(f"}};\nconst u32 g_func_table_n={len(tbl)};\n")
        # names of the identified functions, for readable guest call stacks in hang / crash reports (runtime/rt.c rt_describe)
        nm=sorted({(g['start'],sdk_name(g['name'])) for g in G if g['name']})
        f.write('typedef struct{u32 a;const char* n;}FN;\nconst FN g_fname_table[]={\n')
        for a,n in nm: f.write(f'{{0x{a:08x}u,"{re.sub(r"[^A-Za-z0-9_:<>~]","_",n)[:60]}"}},\n')
        f.write(f"{{0u,0}}}};\nconst u32 g_fname_table_n={len(nm)};\n")
        # code images the game loads at run time (overlays): a copy of the same image at another base address is mapped onto the
        # translated one by these signatures (runtime/rt.c rt_ovl_map): per image its base and size, and per function its
        # offset and the CRC of its first words
        import zlib
        ovd=[];ovs=[]
        for (oa,on,ofn) in getattr(P,'overlays',[]):
            sg=[g_ for g_ in P.seg if g_['addr']==oa and g_.get('noimage')]
            if not sg: continue
            dd=sg[0].get('orig') or sg[0]['data']; first=len(ovs)   # T65c: a second image in a shared slot is matched by its bytes as loaded, not as re-aimed
            for a,_n in tbl:
                if oa<=a<oa+on and a&3==0 and a-oa+48<=on:
                    wb=bytes(dd[a-oa:a-oa+48])
                    # words that differ between two copies of the image (pointers into itself, in data the function runs into) are no signature
                    if any(ad[a-oa:a-oa+48]!=wb for (_ab,_pa,_pn,ad) in getattr(P,'overlay_alias',[]) if _pa==oa): continue
                    mk=0; mw_=OVL_MASK.get(oa,()); wb=bytearray(wb)   # T99z43: words that move with the image count as 0
                    for i in range(12):
                        if a+4*i in mw_: mk|=1<<i; wb[4*i:4*i+4]=b'\0\0\0\0'
                    if sum(1 for i in range(0,48,4) if wb[i:i+4]!=b'\0\0\0\0')>=8: ovs.append((a-oa,zlib.crc32(bytes(wb))&0xffffffff,mk))
            ovd.append((oa,on,first,len(ovs)-first))
        f.write('typedef struct{u32 off,crc,mask;}OVS;\nconst OVS g_ovl_sig[]={\n')
        for o_,c_,m_ in ovs: f.write(f"{{0x{o_:x}u,0x{c_:08x}u,0x{m_:x}u}},\n")
        f.write('{0,0,0}};\ntypedef struct{u32 base,size,first,n;}OVD;\nconst OVD g_ovl_desc[]={\n')
        for d_ in ovd: f.write("{0x%08xu,0x%xu,%du,%du},\n"%d_)
        f.write(f'{{0,0,0,0}}}};\nconst u32 g_ovl_n={len(ovd)};\n')
        # T65c: memory ranges that several different code images share (link.py overlay_slot): a call there runs the image whose
        # function signature matches what is in memory (runtime/rt.c rt_ovl_slot_ok)
        sl_=sorted({(a_,b_) for a_,b_,_v in getattr(P,'overlay_slot',[])})
        f.write('const u32 g_ovl_slot[]={'+''.join(f"0x{a_:08x}u,0x{b_:08x}u," for a_,b_ in sl_)+f'0u,0u}};\nconst u32 g_ovl_slot_n={len(sl_)};\n')
        # T99m: modules from the game's own packages (link.py a2m_modules): per module its build address, size and name, and per
        # function its offset and the CRC of its first 12 words with every word the game's loader patches left out (mask bit set),
        # so runtime/rt.c rt_a2m_map finds the package wherever the game loaded it
        a2d=[];a2s=[]
        for x_ in getattr(P,'a2m',[]):
            sg=[g_ for g_ in P.seg if g_['addr']==x_['b'] and g_.get('noimage')]
            if not sg: continue
            dd=sg[0]['data']; first=len(a2s); pw={p_&~3 for p_ in x_['sites']}
            for a,_n in tbl:
                if x_['b']<=a<x_['b']+x_['size'] and a&3==0 and a-x_['b']+48<=x_['size']:
                    o_=a-x_['b']; mk=0; wb=bytearray(dd[o_:o_+48])
                    for i in range(12):
                        if a+4*i in pw: mk|=1<<i; wb[4*i:4*i+4]=b'\0\0\0\0'
                    if sum(1 for i in range(0,48,4) if wb[i:i+4]!=b'\0\0\0\0')>=8: a2s.append((o_,zlib.crc32(bytes(wb))&0xffffffff,mk))
            a2d.append((x_['b'],x_['size'],first,len(a2s)-first,x_['name']))
        # T99n: modules that look alike (Ed's loading screens: the same functions at the same offsets, with a different resource
        # number in a lis/ori pair) pass each other's signature test, and the run-time would run the wrong one.  For each pair whose
        # signatures mostly match, words of translated code where the two differ (and neither module's loader patches) are written
        # out; runtime/rt.c checks them before it takes a loaded package for a module.
        a2x=[]
        imgs=[]   # in g_a2m_desc order (a module with no segment has no entry there)
        for b_,_s,_f,_n,_nm in a2d:
            x_=[x for x in getattr(P,'a2m',[]) if x['b']==b_][0]; sg=[g_ for g_ in P.seg if g_['addr']==b_ and g_.get('noimage')]
            imgs.append((bytes(sg[0]['data']),{p_&~3 for p_ in x_['sites']}))
        def _crc(dd,o_,mk):
            wb=bytearray(dd[o_:o_+48])
            if len(wb)<48: return None
            for i in range(12):
                if mk>>i&1: wb[4*i:4*i+4]=b'\0\0\0\0'
            return zlib.crc32(bytes(wb))&0xffffffff
        import bisect
        codes=sorted(a2m_code)
        for k_,(b_,sz_,f_,n_,nm_) in enumerate(a2d):
            dk,rk=imgs[k_]; ck=[a-b_ for a in codes[bisect.bisect_left(codes,b_):bisect.bisect_left(codes,b_+sz_)]]
            for q_,(bq,szq,fq,nq,nmq) in enumerate(a2d):
                if q_==k_ or not n_: continue
                dq,rq=imgs[q_]; st=n_//48 if n_>48 else 1; tr=ok=0
                for i in range(f_,f_+n_,st):
                    tr+=1; ok+=_crc(dq,a2s[i][0],a2s[i][2])==a2s[i][1]
                if ok*2<tr: continue
                dif=[o_ for o_ in ck if o_+4<=len(dq) and (b_+o_) not in rk and (bq+o_) not in rq and dk[o_:o_+4]!=dq[o_:o_+4]]
                for o_ in dif[::max(1,len(dif)//8)][:8]: a2x.append((k_,o_,int.from_bytes(dk[o_:o_+4],'big')))
        a2x=sorted(set(a2x))
        if a2x: print(f"note: {len({k_ for k_,_o,_v in a2x})} code modules have look-alikes; {len(a2x)} words of their code tell them apart at run time")
        f.write('typedef struct{u32 k,off,val;}A2MX;\nconst A2MX g_a2m_disc[]={\n')
        for k_,o_,v_ in a2x: f.write(f"{{{k_}u,0x{o_:x}u,0x{v_:08x}u}},\n")
        f.write(f'{{0,0,0}}}};\nconst u32 g_a2m_disc_n={len(a2x)};\n')
        f.write('typedef struct{u32 off,crc,mask;}A2MS;\nconst A2MS g_a2m_sig[]={\n')
        for o_,c_,m_ in a2s: f.write(f"{{0x{o_:x}u,0x{c_:08x}u,0x{m_:x}u}},\n")
        f.write('{0,0,0}};\ntypedef struct{u32 b,size,first,n;const char* name;}A2MD;\nconst A2MD g_a2m_desc[]={\n')
        for b_,s_,f_,n_,nm_ in a2d: f.write(f'{{0x{b_:08x}u,0x{s_:x}u,{f_}u,{n_}u,"{re.sub(r"[^A-Za-z0-9_]","_",nm_)[:40]}"}},\n')
        f.write(f'{{0,0,0,0,0}}}};\nconst u32 g_a2m_n={len(a2d)};\n')
        f.write(f"unsigned g_live_hits[{len(live)+1}]; volatile unsigned g_live_last; const unsigned g_live_n={len(live)};\nconst char* const g_live_names[]={{\n")
        for hn in live: f.write(f'"{hn[4:]}",\n')
        f.write('0};\n')
    # which HLE functions does kept code actually need?
    needed=collections.Counter()
    for gi,g in kept:
        vis=set(g['vis'])
        for a in g['vis']:
            w=W[a]
            if w>>26 in(16,18):
                op=w>>26
                if op==18: t=w&0x3fffffc; t=t-0x4000000 if t&0x2000000 else t; tg=t&0xffffffff if w&2 else ppc.far(a,(a+t)&0xffffffff)
                else: tg=ppc.bd(w)&0xffffffff if w&2 else (a+ppc.bd(w))&0xffffffff
                if tg in hle: needed[hle[tg]]+=1
    # function-pointer references from data
    for g_ in P.seg:
        if g_['kind']=='data':
            d=g_['data']
            for i in range(0,len(d)-3,4):
                v=struct.unpack('>I',d[i:i+4])[0]
                if v in hle: needed[hle[v]]+=1
    with open(os.path.join(outdir,'hle_required.txt'),'w') as f:
        for n,c in sorted(needed.items()): f.write(f"{n}\t{hle_names[n][1]}\t{c}\n")
    json.dump({n:list(v) for n,v in hle_names.items()},open(os.path.join(outdir,'hle_all.json'),'w'))
    # image + layout
    segs=[g_ for g_ in P.seg]
    with open(os.path.join(outdir,'image.bin'),'wb') as f:
        f.write(b'TTYDIMG1'); f.write(struct.pack('>II',len(segs),P.dol.entry))
        meta=[];off=0
        for g_ in segs:
            meta.append((g_['addr'],len(g_['data']),0 if g_['kind']=='bss' or g_.get('noimage') else 1));
        for m in meta: f.write(struct.pack('>III',*m))
        for g_,m in zip(segs,meta):
            if m[2]: f.write(bytes(g_['data']))
    lay=dict(entry=P.dol.entry,modules=[dict(id=m.id,name=m.name,secaddr=m.secaddr,secsize=m.secsize,bss=sorted(getattr(m,'bss_secs',[])),
             prolog=m.prolog,epilog=m.epilog,unres=m.unres) for m in P.modules],rel_end=P.rel_end)
    json.dump(lay,open(os.path.join(outdir,'layout.json'),'w'),indent=1)
    # modules table for OSLink / reset
    with open(os.path.join(outdir,'modules.c'),'w') as f:
        f.write('#include "rt.h"\n#include <string.h>\n')
        f.write('typedef struct { u32 id; u32 secaddr[24]; u32 secsize[24]; u32 prolog, epilog, unres; int nsec; } ModInfo;\n')
        f.write(f"u32 g_dol_bss_end=0x{P.dol.bss+P.dol.bsssz:08x}u;\n")
        bss_end=P.dol.bss+P.dol.bsssz
        if not P.dol.bss or not P.dol.bsssz:   # header without .bss: use the end of the loaded image
            bss_end=max(P.dol.addr[i]+P.dol.size[i] for i in range(18) if P.dol.size[i])
        arena_lo=find_arena_lo(W,G,P.dol.entry,bss_end)
        f.write(f"u32 g_arena_lo_init=0x{arena_lo:08x}u;   /* __ArenaLo: first byte after .bss + main/debugger stacks */\n")
        f.write(f"u32 g_stack_addr_init=0x{STACK_TOP[0]:08x}u;   /* _stack_addr: top of the main thread's stack (0: not found) */\n")
        # _stack_end: the SDK's __OSThreadInit stores it as the default thread's stackEnd (OSThread +0x308) and writes the
        # stack magic there.  It is read from that store; guessing it (the end of .bss) put the magic on Animal
        # Crossing's data between .bss and its 4 KB stack, and its sound thread never went back to sleep.
        def val(a,reg,win=12):   # constant in reg just before a: addi/ori reg,rX,lo ... lis rX,hi
            lo=None; want=reg
            for k in range(1,win):
                x=W.get(a-4*k,0); op=x>>26; rd=(x>>21)&31; ra=(x>>16)&31
                if lo is None and op==14 and rd==want and ra: lo=x&0xffff; lo=lo-0x10000 if lo&0x8000 else lo; want=ra
                elif lo is None and op==24 and ra==want: lo=x&0xffff; want=rd
                elif op==15 and rd==want and ra==0: return ((x&0xffff)<<16)+(lo or 0)&0xffffffff
            return None
        def stack_end(top):   # stw <top>,d(rB) ... stw <end>,d+4(rB): stackBase and stackEnd of the default thread
            if not top: return 0
            best=0
            for a in sorted(W):
                w=W[a]
                if w>>26!=36: continue
                rb=(w>>16)&31; d=w&0xffff
                if val(a,(w>>21)&31)!=top: continue
                for k in range(1,9):
                    x=W.get(a+4*k,0)
                    if x>>26==36 and (x>>16)&31==rb and (x&0xffff)==d+4:
                        v=val(a+4*k,(x>>21)&31)
                        if v and top-0x100000<v<top and v>best: best=v
                        break
            return best
        f.write(f"u32 g_stack_end_init=0x{stack_end(STACK_TOP[0]):08x}u;   /* _stack_end: bottom of the main thread's stack (0: not found) */\n")
        # SDK hardware base pointers (__cpReg, __piReg, __peReg, __memReg, __VIRegs...): the SDK's init routines store
        # 0xCC00xxxx constants into small-data variables (lis r3,0xCC00; addi r0,r3,0x3000; stw r0,__piReg(r13)).  When the
        # host replaces those routines (GXInit is HLE) the variables stay 0, and SDK code the tool did not name reads the
        # registers through them from low memory instead.  Pokemon XD's FIFO manager (__GXSaveCPUFifoAux, translated)
        # read garbage write/read pointers that way and waited for the GPU to drain a FIFO it believed full.  The host
        # sets every such variable to the one constant the game ever stores there (runtime/hle/os.c hle_hwbase_apply).
        hwb={}
        for a in sorted(W):
            w=W[a]
            if w>>26!=36: continue
            ra=(w>>16)&31
            if ra not in sda: continue
            v=val(a,(w>>21)&31)
            if v is None or (v>>16)!=0xCC00: continue
            d=w&0xffff; d=d-0x10000 if d&0x8000 else d
            hwb.setdefault((sda[ra]+d)&0xffffffff,set()).add(v)
        hwb={k:list(v)[0] for k,v in hwb.items() if len(v)==1}
        # T99u: GXInit's four GPU register pointers (__piReg, __cpReg, __peReg, __memReg: four words in a row, 0xCC003000,
        # 0xCC000000, 0xCC001000, 0xCC004000) when the compiler loaded the constants further ahead than 12 instructions (one lis
        # 0xCC00 shared by four addi): NFS Hot Pursuit 2, Beach Spikers, Luigi's Mansion, Crash: Wrath of Cortex.  Without them the
        # game's own GXRedirectWriteGatherPipe (not named) wrote the CPU FIFO registers to low memory, the runtime never saw the
        # redirect, and the vertex arrays the game builds in RAM went to the renderer as commands ("could not decode a command list").
        far={}
        for a in sorted(W):
            w=W[a]
            if w>>26!=36 or (w>>16)&31 not in sda: continue
            v=val(a,(w>>21)&31,40)
            if v in (0xCC003000,0xCC000000,0xCC001000,0xCC004000):
                d=w&0xffff; d=d-0x10000 if d&0x8000 else d
                far.setdefault((sda[(w>>16)&31]+d)&0xffffffff,set()).add(v)
        for k in sorted(far):
            q=[far.get(k+4*i,set()) for i in range(4)]
            if all(len(x)==1 for x in q) and [list(x)[0] for x in q]==[0xCC003000,0xCC000000,0xCC001000,0xCC004000]:
                for i,v in enumerate((0xCC003000,0xCC000000,0xCC001000,0xCC004000)): hwb.setdefault(k+4*i,v)
        f.write("const u32 g_hwbase_init[] = {"+"".join(f"0x{k:08x}u,0x{v:08x}u," for k,v in sorted(hwb.items()))+"0};   /* (variable, value) pairs */\n")
        print("SDK hardware base pointers:", " ".join(f"{k:08x}={v:08x}" for k,v in sorted(hwb.items())) or "none")
        # SDK routines the host calls into when the game has them translated: the host replaces the caller (DVDInit),
        # but the game's own unnamed copies of the routines after it read the variables it sets up
        for fn in ('__DVDFSInit',):
            at=[g['start'] for g in G if g.get('name')==fn and g['mode']=='keep']
            f.write(f"u32 g_game_{fn.strip('_')}=0x{(at[0] if at else 0):08x}u;\n")
        print(f"arena lo 0x{arena_lo:08x} (bss end 0x{P.dol.bss+P.dol.bsssz:08x})")
        rv=find_sda_var(W,G,('VIGetRetraceCount','VIWaitForRetrace'))
        f.write("const int g_vi_retrace_sda_ok=%d, g_vi_retrace_sda=%d;   /* __VIRetraceCount, r13-relative */\n"%((1,rv) if rv is not None else (0,0)))
        print("VI retrace counter:", f"r13{rv:+#x}" if rv is not None else "not found")
        ch=None   # OSSetCurrentHeap: lwz rX,H(r13); stw r3,H(r13) -> H
        for g in G:
            if sdk_name(g.get('name'))=='OSSetCurrentHeap':
                ws=[W.get(a,0) for a in sorted(g['vis'])[:8]]
                lo_={w&0xffff for w in ws if w>>26==32 and (w>>16)&31==13}; st_={w&0xffff for w in ws if w>>26==36 and (w>>16)&31==13 and (w>>21)&31==3}
                if len(lo_)==1 and lo_==st_: v=lo_.pop(); ch=v-0x10000 if v&0x8000 else v
        f.write("const int g_currheap_sda_ok=%d, g_currheap_sda=%d;   /* __OSCurrHeap, r13-relative */\n"%((1,ch) if ch is not None else (0,0)))
        print("current heap variable:", f"__OSCurrHeap=r13{ch:+#x}" if ch is not None else "not found")
        av=find_arena_vars(W,{g['start']:sdk_name(g['name']) for g in G if g.get('name')})
        f.write("const int g_arena_sda_ok=%d, g_arena_sda_hi=%d, g_arena_sda_lo=%d;   /* __OSArenaHi/Lo, r13-relative */\n"%((1,)+av if av else (0,0,0)))
        print("arena variables:", f"__OSArenaHi=r13{av[0]:+#x} __OSArenaLo=r13{av[1]:+#x}" if av else "not found (host-side arena)")
        f.write('const char g_game_id[8]="%s";\n'%((game_id or "GAME01")[:6]))
        f.write("const u32 g_arq_defer_cb=0x%08xu;\n"%gcfg.get('ARQ_DEFER_CB',0))
        f.write("const int g_legacy_sched=%d;\n"%(1 if gcfg.get('LEGACY_SCHEDULER') else 0))
        f.write(f"const u32 g_rel_lo=0x{link.REL_BASE:08x}u, g_rel_hi=0x{P.rel_end:08x}u;\n")
        f.write("static const ModInfo g_mods[]={\n")
        for m in P.modules:
            sa=[0]*24; ss=[0]*24
            for k,v in m.secaddr.items(): sa[k]=v; ss[k]=m.secsize[k]
            f.write("{%d,{%s},{%s},0x%xu,0x%xu,0x%xu,%d},\n"%(m.id,",".join("0x%xu"%x for x in sa),",".join("0x%xu"%x for x in ss),m.prolog,m.epilog,m.unres,max(m.secaddr)+1))
        f.write("};\n")
        f.write("const ModInfo* rt_find_module(u32 id){for(unsigned i=0;i<sizeof g_mods/sizeof g_mods[0];i++)if(g_mods[i].id==id)return &g_mods[i];return 0;}\n")
        bss={m.id:sorted(getattr(m,'bss_secs',[])) for m in P.modules}
        f.write("void rt_pristine_restore(u32 addr,u32 size);\nvoid rt_zero(u32 addr,u32 size);\n")
        f.write("static const struct{u32 id;u32 mask;}B2[]={"+",".join("{%d,0x%x}"%(i,sum(1<<k for k in v)) for i,v in bss.items())+"};\n")
        f.write("void rt_reset_module(u32 id){const ModInfo*m=rt_find_module(id);if(!m)return;\n")
        f.write("  static const struct{u32 id;u32 mask;}B[]={"+",".join("{%d,0x%x}"%(i,sum(1<<k for k in v)) for i,v in bss.items())+"};\n")
        f.write("  u32 mask=0;for(unsigned i=0;i<sizeof B/sizeof B[0];i++)if(B[i].id==id)mask=B[i].mask;\n")
        f.write("  for(int s=0;s<m->nsec;s++){if(!m->secaddr[s])continue;if(mask&(1u<<s))rt_zero(m->secaddr[s],m->secsize[s]);else rt_pristine_restore(m->secaddr[s],m->secsize[s]);}}\n")
        # gc2pc_reldata: the address range of a module's initialised sections (text/data, not .bss) at its static build address
        f.write("int rt_module_data_range(u32 id,u32* lo,u32* hi){const ModInfo*m=rt_find_module(id);if(!m)return 0;\n")
        f.write("  u32 mask=0;for(unsigned i=0;i<sizeof B2/sizeof B2[0];i++)if(B2[i].id==id)mask=B2[i].mask;\n")
        f.write("  u32 a=0xffffffffu,b=0;for(int s=0;s<m->nsec;s++){if(!m->secaddr[s]||(mask&(1u<<s)))continue;if(m->secaddr[s]<a)a=m->secaddr[s];if(m->secaddr[s]+m->secsize[s]>b)b=m->secaddr[s]+m->secsize[s];}\n")
        f.write("  if(b<=a)return 0;*lo=a;*hi=b;return 1;}\n")
        # modules told apart by index: Mario Party 4's overlays all carry REL id 1, so the id alone picks the wrong module.
        # OSLink matches the loaded header's section sizes against these entries (runtime/hle/os.c).
        f.write("int rt_module_count(void){return (int)(sizeof g_mods/sizeof g_mods[0]);}\n")
        f.write("const ModInfo* rt_module_at(int i){return &g_mods[i];}\n")
        f.write("static const u32 BMI[]={"+",".join("0x%x"%sum(1<<k for k in sorted(getattr(m,'bss_secs',[]))) for m in P.modules)+"};\n")
        f.write("void rt_reset_module_i(int i){const ModInfo*m=&g_mods[i];u32 mask=BMI[i];\n")
        f.write("  for(int s=0;s<m->nsec;s++){if(!m->secaddr[s])continue;if(mask&(1u<<s))rt_zero(m->secaddr[s],m->secsize[s]);else rt_pristine_restore(m->secaddr[s],m->secsize[s]);}}\n")
        f.write("int rt_module_data_range_i(int i,u32* lo,u32* hi){const ModInfo*m=&g_mods[i];u32 mask=BMI[i];\n")
        f.write("  u32 a=0xffffffffu,b=0;for(int s=0;s<m->nsec;s++){if(!m->secaddr[s]||(mask&(1u<<s)))continue;if(m->secaddr[s]<a)a=m->secaddr[s];if(m->secaddr[s]+m->secsize[s]>b)b=m->secaddr[s]+m->secsize[s];}\n")
        f.write("  if(b<=a)return 0;*lo=a;*hi=b;return 1;}\n")
    with open(os.path.join(outdir,'sdk_translated.txt'),'w') as f:
        f.write("# SDK functions without a host implementation: the game's original code is translated and runs instead\n")
        for n in sorted(set(translated_sdk)): f.write(n+"\n")
    print(f"SDK functions translated from the game (no host implementation): {len(set(translated_sdk))}")
    print(f"kept groups {len(kept)}  hle/stub groups {len(G)-len(kept)}  files {len(files)}  table {len(tbl)}  hle needed {len(needed)}")
if __name__=='__main__': main(*sys.argv[1:7])
