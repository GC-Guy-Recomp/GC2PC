"""Gekko PowerPC -> C lifter.  Emits one C function per function group.
Registers live in a Ctx struct (see rt.h).  Control flow is preserved with gotos."""
import sys,os
sys.path.insert(0,os.path.join(os.path.dirname(__file__),'..','tools'))
import ppc
M32=0xffffffff
OVL_SITES={}   # T99z43 gc2pc_ovlreloc (gen.py): instruction address -> (3 high half | 2 low half, image number, offset of the half from the dumped address, dumped address)
A2M_SITES={}   # T99m: instruction address -> (relocation type, module number, offset of the relocated place from the image start)
A2M_MODS=[]    # T99m: (build start, build end, module number) of each module translated from the game's own packages (link.py a2m_modules)
OVL_SLOTS=[]   # T99m: (V, V+size, V-lo) for each code image translated at a build address in a shared slot (set by gen.py)
SLOT_CALLS=[]  # T99z6: (lo, hi, nb, ne) per shared slot: its run-time range and the image linked natively there (set by gen.py)
def slot_dispatch(t,a):
    """T99z6 gc2pc_slotcall: a direct call or branch into a memory range that several code images share (link.py overlay_slot) from
    code outside the image linked there natively.  Which image is in memory is only known at run time (runtime/rt.c rt_ovl_slot_bad /
    rt_ovl_map), so it goes through rt_call.  Mario Golf: Toadstool Tour's DOL enters its menu module with 'bl 0x80400008'; that call
    ran the natively linked image (0xe3600 bytes) while the game had loaded the other one (0x7a7f0, translated at 0x81800000), and the
    menu then ran code that was not in memory: no draws, no file loads, a black screen for good."""
    for lo_,hi_,nb_,ne_ in SLOT_CALLS:
        if lo_<=t<hi_ and not (a is not None and nb_<=a<ne_): return True
    return False

# T99z14 gc2pc_lrjump: after a call returns, the CPU continues wherever the callee's final blr pointed (lr).  Compiled code
# always returns to the call's own return address, but hand-written code also uses blr as a jump (Nintendo's NES emulator in
# Zelda: Collector's Edition: its 6502 loop calls opcode handlers with blrl, a handler sets lr to a memory-read routine and
# 'returns' into it, one handler is the loop head itself, and the loop's exit unwinds the whole frame).  RT_RET (rt.h) checks
# lr after such a call and runtime/rt.c rt_lrjump follows it.  Not emitted after host (HLE) functions, setjmp, the context
# switchers (OSLoadContext, stack-switching schedulers: they have their own resume path) or inside those functions.
# GC2PC_NO_LRJUMP=1 at conversion leaves it out (and at run time turns it off).
LRJUMP=not os.environ.get('GC2PC_NO_LRJUMP')

def mask32(mb,me):
    if mb<=me: return ((0xffffffff>>mb)&((0xffffffff<<(31-me))&M32))&M32
    return ((0xffffffff>>mb)|((0xffffffff<<(31-me))&M32))&M32

def hx(v): return f"0x{v&M32:08x}u"

class FnCtx:
    """per-function emission context"""
    def __init__(s,lifter,group,hw,vis,words=None):
        s.L=lifter; s.g=group; s.hw=hw; s.vis=vis
        W=words if words is not None else lifter.W
        # stack switch: the function loads r1 from memory that is not its own frame (lwz r1,d(rA), rA != r1) - a
        # game's own task scheduler.  Its blr then "returns" into another task: see rt_stack_switch (runtime/hle/thread.c)
        nm=(group.get('name') or '')
        # T99z46 gc2pc_fprf: a function that reads the FPU result class back (mcrfs / mffs) gets it set by its FP arithmetic too
        s.fprf=any((W[a]>>26)==63 and ((W[a]>>1)&0x3ff) in (64,583) for a in vis)
        s.lj=nm in ('longjmp','__longjmp')   # MSL longjmp: its blr lands at the setjmp call site (runtime rt_longjmp)
        s.sw=not nm.startswith(('__AI','__OS','OS','TRK','__TRK','DB','__DB','longjmp','setjmp')) and any((W[a]>>26)==32 and ((W[a]>>21)&31)==1 and ((W[a]>>16)&31) not in (0,1) for a in vis)

class Lifter:
    def __init__(s,words,owner_of,entry_name,hle):
        s.W=words                 # addr -> instruction word
        s.owner_of=owner_of       # addr -> group index
        s.entry_name=entry_name   # addr -> C symbol of a callable entry
        s.hle=hle                 # addr -> C symbol for HLE replacement (overrides)
        s.setjmp=set()            # entries of MSL __setjmp: called through RT_SETJMP_CALL (a host setjmp at the call site)
        s.noret=set()             # T99z14: call targets that get no RT_RET (context switchers, set by gen.py)

    def retchk(s,a,t,fc):
        """T99z14 gc2pc_lrjump: the check after a call at a whose return address is a+4 (see LRJUMP above)"""
        if not LRJUMP or fc is None or fc.sw or fc.lj: return ""
        if t is not None and (t in s.hle or t in s.setjmp or t in s.noret): return ""
        return f"RT_RET(c,{hx(a+4)});"

    # ---------- helpers ----------
    @staticmethod
    @staticmethod
    def hwld(expr):
        """loads inside functions that address the 0xCC000000 register window go through the hardware-aware path
        (inert registers read as 0 = idle) instead of reading whatever RAM the masked address aliases"""
        return expr.replace('LD32(','LD32H(').replace('LD16(','LD16H(').replace('LD8(','LD8H(')
    def R(n): return f"c->r[{n}]"
    def ea_d(s,w):
        a=ppc.rA(w); i=ppc.simm(w)
        return hx(i) if a==0 else (f"(c->r[{a}]+{hx(i)})" if i else f"c->r[{a}]")
    def ea_x(s,w):
        a=ppc.rA(w); b=ppc.rB(w)
        return f"c->r[{b}]" if a==0 else f"(c->r[{a}]+c->r[{b}])"

    def call_target(s,t,a=None):
        """C statement(s) calling guest address t (from the instruction at a)"""
        if t in s.hle: return f"{s.hle[t]}(c);"
        if SLOT_CALLS and slot_dispatch(t,a): return f'rt_call(c,{hx(t)});'   # T99z6
        n=s.entry_name.get(t)
        if n and t in s.setjmp: return f"RT_SETJMP_CALL(c,{n});"
        if n: return f"{n}(c);RT_DRAIN(c);"
        return f'rt_call(c,{hx(t)});'

    def branch_cond(s,bo,bi):
        parts=[];pre=[]
        if not bo&4:
            pre.append("c->ctr--;")
            parts.append("c->ctr==0" if bo&2 else "c->ctr!=0")
        if not bo&0x10:
            parts.append(f"CRBIT(c,{bi})" if bo&8 else f"!CRBIT(c,{bi})")
        return pre," && ".join(parts) if parts else "1"

    # ---------- main per-instruction emitter ----------
    def insn(s,a,w,fc,labels,vis):
        """returns list of C lines for instruction at a.  fc: FnCtx"""
        op=w>>26; name=ppc.decode(w)
        d=ppc.rD(w); A=ppc.rA(w); B=ppc.rB(w); rc=w&1
        out=[]
        def cr0(reg):
            if rc: out.append(f"setcr0(c,c->r[{reg}]);")
        def ST(width,ea,val):
            f={8:'ST8',16:'ST16',32:'ST32'}[width]
            return f"{f}{'H' if fc.hw else ''}({ea},{val});"
        if name is None:
            return [f'rt_trap(c,{hx(a)},"undecoded {w:08x}");']
        # ---- branches ----
        if op==18:
            k,t=s.classify(a,w)
            if k=='call':
                r_=s.retchk(a,t,fc)
                out.append(f"c->lr={hx(a+4)};"+(f"RT_PUSH(c,{hx(a+4)});" if r_ else "")); out.append(s.call_target(t,a))
                if r_: out.append(r_)
                return out
            return out+s.jump(a,t,None,fc,labels,vis)
        if op==16:
            bo=(w>>21)&31; bi=(w>>16)&31
            t=(a+ppc.bd(w))&M32 if not w&2 else ppc.bd(w)&M32
            pre,cond=s.branch_cond(bo,bi)
            out+=pre
            if w&1:
                r_=s.retchk(a,t,fc)
                out.append(f"if({cond}){{c->lr={hx(a+4)};"+(f"RT_PUSH(c,{hx(a+4)});" if r_ else "")+f"{s.call_target(t,a)}{r_}}}"); return out
            return out+s.jump(a,t,cond,fc,labels,vis)
        if op==19:
            xo=(w>>1)&0x3ff
            if xo in (16,528):
                bo=(w>>21)&31; bi=(w>>16)&31
                pre,cond=s.branch_cond(bo,bi); out+=pre
                lk=w&1
                if xo==16:
                    tgt="c->lr"
                    if lk:  # blrl
                        r_=s.retchk(a,None,fc)
                        p_=f"RT_PUSH(c,{hx(a+4)});" if r_ else ""
                        out.append(f"{{u32 t=c->lr;c->lr={hx(a+4)};{p_}rt_call(c,t);{r_}}}" if cond=="1" else f"if({cond}){{u32 t=c->lr;c->lr={hx(a+4)};{p_}rt_call(c,t);{r_}}}")
                    elif fc.lj:   # longjmp: continue right after the setjmp call that filled the buffer
                        out.append("{rt_longjmp_sp(c,jb_,jsp_);return;}" if cond=="1" else f"if({cond}){{rt_longjmp_sp(c,jb_,jsp_);return;}}")   # T99z46 gc2pc_jmptask
                    elif fc.sw:   # a different stack than on entry: continue the task that owns it
                        r='{if(c->r[1]!=sp0) rt_stack_switch(c,sp0,lr0,c->lr); return;}'
                        out.append(r if cond=="1" else f"if({cond}) {r}")
                    else:
                        out.append("return;" if cond=="1" else f"if({cond}) return;")
                else:
                    if lk:
                        r_=s.retchk(a,None,fc)
                        p_=f"RT_PUSH(c,{hx(a+4)});" if r_ else ""
                        out.append(f"if({cond}){{c->lr={hx(a+4)};{p_}rt_call(c,c->ctr);{r_}}}" if cond!="1" else f"c->lr={hx(a+4)};{p_}rt_call(c,c->ctr);{r_}")
                    else:
                        out+=s.bctr(a,cond,fc,labels)
                return out
            if name=='mcrf': return [f"c->cr[{d>>2}]=c->cr[{(A)>>2}];"]
            if name in('crand','cror','crxor','crnand','crnor','creqv','crandc','crorc'):
                x=f"CRBIT(c,{A})"; y=f"CRBIT(c,{B})"
                e={'crand':f"{x}&{y}",'cror':f"{x}|{y}",'crxor':f"{x}^{y}",'crnand':f"!({x}&{y})",'crnor':f"!({x}|{y})",
                   'creqv':f"!({x}^{y})",'crandc':f"{x}&!{y}",'crorc':f"{x}|!{y}"}[name]
                return [f"crset(c,{d},{e});"]
            if name=='isync': return []
            if name in('rfi',): return ["rt_rfi(c);return;  /* rfi: continue at SRR0 (a function entry is called; the return address is a return) */"]
        # ---- D-form integer ----
        if op==14:
            i=ppc.simm(w); return [f"c->r[{d}]={hx(i)};" if A==0 else f"c->r[{d}]=c->r[{A}]+{hx(i)};"]
        if op==15:
            i=(ppc.uimm(w)<<16)&M32; return [f"c->r[{d}]={hx(i)};" if A==0 else f"c->r[{d}]=c->r[{A}]+{hx(i)};"]
        if op==12: return [f"c->r[{d}]=add_c(c,c->r[{A}],{hx(ppc.simm(w))},0);"]
        if op==13: return [f"c->r[{d}]=add_c(c,c->r[{A}],{hx(ppc.simm(w))},0);",f"setcr0(c,c->r[{d}]);"]
        if op==8:  return [f"c->r[{d}]=add_c(c,~c->r[{A}],{hx(ppc.simm(w))},1);"]
        if op==7:  return [f"c->r[{d}]=(u32)((s32)c->r[{A}]*{ppc.simm(w)});"]
        S=d  # rS shares field
        if op==24: return [f"c->r[{A}]=c->r[{S}]|{hx(ppc.uimm(w))};"]
        if op==25: return [f"c->r[{A}]=c->r[{S}]|{hx(ppc.uimm(w)<<16)};"]
        if op==26: return [f"c->r[{A}]=c->r[{S}]^{hx(ppc.uimm(w))};"]
        if op==27: return [f"c->r[{A}]=c->r[{S}]^{hx(ppc.uimm(w)<<16)};"]
        if op==28: return [f"c->r[{A}]=c->r[{S}]&{hx(ppc.uimm(w))};",f"setcr0(c,c->r[{A}]);"]
        if op==29: return [f"c->r[{A}]=c->r[{S}]&{hx(ppc.uimm(w)<<16)};",f"setcr0(c,c->r[{A}]);"]
        if op in(10,11):
            f=(w>>23)&7
            if op==11: return [f"cmp_s(c,{f},(s32)c->r[{A}],{ppc.simm(w)});"]
            return [f"cmp_u(c,{f},c->r[{A}],{hx(ppc.uimm(w))});"]
        if op in(20,21,23):
            sh=(w>>11)&31; mb=(w>>6)&31; me=(w>>1)&31; m=mask32(mb,me)
            if op==21:
                if sh==0: out.append(f"c->r[{A}]=c->r[{S}]&{hx(m)};")
                else: out.append(f"c->r[{A}]=ROTL(c->r[{S}],{sh})&{hx(m)};")
            elif op==20:
                out.append(f"c->r[{A}]=(ROTL(c->r[{S}],{sh})&{hx(m)})|(c->r[{A}]&{hx(~m)});")
            else:
                out.append(f"c->r[{A}]=ROTL(c->r[{S}],c->r[{B}])&{hx(m)};")
            cr0(A); return out
        # ---- loads / stores D-form ----
        ldm={32:("LD32(%s)",0,0),33:("LD32(%s)",0,1),34:("LD8(%s)",0,0),35:("LD8(%s)",0,1),40:("LD16(%s)",0,0),41:("LD16(%s)",0,1),
             42:("(u32)(s32)(s16)LD16(%s)",0,0),43:("(u32)(s32)(s16)LD16(%s)",0,1)}
        if op in ldm:
            expr,_,upd=ldm[op]
            if fc.hw: expr=s.hwld(expr)
            if upd:
                return [f"{{u32 ea=c->r[{A}]+{hx(ppc.simm(w))};c->r[{d}]={expr%'ea'};c->r[{A}]=ea;}}"]
            return [f"c->r[{d}]={expr%s.ea_d(w)};"]
        stm={36:32,37:32,38:8,39:8,44:16,45:16}
        if op in stm:
            upd=op in(37,39,45)
            if upd: return [f"{{u32 ea=c->r[{A}]+{hx(ppc.simm(w))};{ST(stm[op],'ea',f'c->r[{S}]')}c->r[{A}]=ea;}}"]
            return [ST(stm[op],s.ea_d(w),f"c->r[{S}]")]
        if op==46:
            ea=s.ea_d(w); out.append(f"{{u32 ea={ea};")
            for r in range(d,32): out.append(f"c->r[{r}]=LD32(ea+{(r-d)*4});")
            out.append("}"); return out
        if op==47:
            ea=s.ea_d(w); out.append(f"{{u32 ea={ea};")
            for r in range(d,32): out.append(ST(32,f"ea+{(r-d)*4}",f"c->r[{r}]"))
            out.append("}"); return out
        # ---- FP loads/stores D-form ----
        if op in(48,49,50,51,52,53,54,55):
            upd=op in(49,51,53,55)
            ea = f"ea" if upd else s.ea_d(w)
            pre=f"u32 ea=c->r[{A}]+{hx(ppc.simm(w))};" if upd else ""
            post=f"c->r[{A}]=ea;" if upd else ""
            if op in(48,49): body=f"c->f[{d}]=c->p1[{d}]=(double)ldf32({ea});"
            elif op in(50,51): body=f"c->f[{d}]=ldf64({ea});"
            elif op in(52,53): body=f"stf32H({ea},c->f[{d}]);"   # float stores always check for the hardware window (a FIFO pointer may arrive as an argument)
            else: body=f"stf64H({ea},c->f[{d}]);"
            return [f"{{{pre}{body}{post}}}"]
        if op in(56,57,60,61):   # psq_l(u)/psq_st(u)
            I=(w>>12)&7; Wb=(w>>15)&1; disp=w&0xfff
            if disp&0x800: disp-=0x1000
            ea=f"c->r[{A}]+{hx(disp)}" if A else hx(disp)
            ld=op in(56,57); upd=op in(57,61)
            fn="rt_psq_ld" if ld else "rt_psq_st"
            ln=f"{{u32 ea={ea};{fn}(c,ea,{Wb},{I},{d});"+(f"c->r[{A}]=ea;" if upd else "")+"}"
            return [ln]
        if op==3:  return [f'rt_trap(c,{hx(a)},"twi");']
        if op==17: return ["/* sc: the Dolphin OS system call handler only does sync/isync (PPCSync) - a no-op on the host */"]
        if op==4: return s.paired(a,w,name,fc)
        if op==31: return s.x31(a,w,name,fc)
        if op==59 or op==63: return s.fp(a,w,name,fc)
        return [f'rt_trap(c,{hx(a)},"unhandled {name}");']

    # ---------- X-form integer ----------
    def x31(s,a,w,name,fc):
        d=ppc.rD(w); A=ppc.rA(w); B=ppc.rB(w); rc=w&1; oe=(w>>10)&1; S=d
        out=[]
        def cr0(reg):
            if rc: out.append(f"setcr0(c,c->r[{reg}]);")
        def ST(width,ea,val):
            f={8:'ST8',16:'ST16',32:'ST32'}[width]; return f"{f}{'H' if fc.hw else ''}({ea},{val});"
        ra=f"c->r[{A}]"; rb=f"c->r[{B}]"; rd=f"c->r[{d}]"
        if name in('add','addc','adde','subf','subfc','subfe','neg','addze','addme','subfze','subfme'):
            if name=='add': e=f"{ra}+{rb}"; ov=f"ovf_add({ra},{rb},{rd})";
            if name=='add': out.append(f"{{u32 x={ra},y={rb};{rd}=x+y;"+(f"set_ov(c,ovf_add(x,y,{rd}));" if oe else "")+"}")
            elif name=='addc': out.append(f"{{u32 x={ra},y={rb};{rd}=add_c(c,x,y,0);"+(f"set_ov(c,ovf_add(x,y,{rd}));" if oe else "")+"}")
            elif name=='adde': out.append(f"{{u32 x={ra},y={rb};{rd}=add_c(c,x,y,c->ca);"+(f"set_ov(c,ovf_add(x,y,{rd}));" if oe else "")+"}")
            elif name=='subf': out.append(f"{{u32 x={ra},y={rb};{rd}=y-x;"+(f"set_ov(c,ovf_sub(y,x,{rd}));" if oe else "")+"}")
            elif name=='subfc': out.append(f"{{u32 x={ra},y={rb};{rd}=add_c(c,~x,y,1);"+(f"set_ov(c,ovf_sub(y,x,{rd}));" if oe else "")+"}")
            elif name=='subfe': out.append(f"{{u32 x={ra},y={rb};{rd}=add_c(c,~x,y,c->ca);"+(f"set_ov(c,ovf_add(~x,y,{rd}));" if oe else "")+"}")
            elif name=='neg': out.append(f"{{u32 x={ra};{rd}=0u-x;"+("set_ov(c,x==0x80000000u);" if oe else "")+"}")
            elif name=='addze': out.append(f"{{u32 x={ra};{rd}=add_c(c,x,0,c->ca);"+(f"set_ov(c,ovf_add(x,0,{rd}));" if oe else "")+"}")
            elif name=='addme': out.append(f"{{u32 x={ra};{rd}=add_c(c,x,0xffffffffu,c->ca);"+(f"set_ov(c,ovf_add(x,0xffffffffu,{rd}));" if oe else "")+"}")
            elif name=='subfze': out.append(f"{{u32 x={ra};{rd}=add_c(c,~x,0,c->ca);"+(f"set_ov(c,ovf_add(~x,0,{rd}));" if oe else "")+"}")
            elif name=='subfme': out.append(f"{{u32 x={ra};{rd}=add_c(c,~x,0xffffffffu,c->ca);"+(f"set_ov(c,ovf_add(~x,0xffffffffu,{rd}));" if oe else "")+"}")
            cr0(d); return out
        if name=='mullw':
            out.append(f"{{s64 p=(s64)(s32){ra}*(s64)(s32){rb};{rd}=(u32)p;"+("set_ov(c,p!=(s64)(s32)p);" if oe else "")+"}"); cr0(d); return out
        if name=='mulhw': out.append(f"{rd}=do_mulhw({ra},{rb});"); cr0(d); return out
        if name=='mulhwu': out.append(f"{rd}=do_mulhwu({ra},{rb});"); cr0(d); return out
        if name=='divw': out.append(f"{{u32 ov;{rd}=do_divw({ra},{rb},&ov);"+("set_ov(c,ov);" if oe else "")+"}"); cr0(d); return out
        if name=='divwu': out.append(f"{{u32 ov;{rd}=do_divwu({ra},{rb},&ov);"+("set_ov(c,ov);" if oe else "")+"}"); cr0(d); return out
        lg={'and':"{s}&{b}",'andc':"{s}&~{b}",'or':"{s}|{b}",'orc':"{s}|~{b}",'xor':"{s}^{b}",'nand':"~({s}&{b})",
            'nor':"~({s}|{b})",'eqv':"~({s}^{b})"}
        if name in lg:
            out.append(f"c->r[{A}]="+lg[name].format(s=f"c->r[{S}]",b=rb)+";"); cr0(A); return out
        if name=='slw': out.append(f"c->r[{A}]=do_slw(c->r[{S}],{rb});"); cr0(A); return out
        if name=='srw': out.append(f"c->r[{A}]=do_srw(c->r[{S}],{rb});"); cr0(A); return out
        if name=='sraw': out.append(f"c->r[{A}]=do_sraw(c,c->r[{S}],{rb});"); cr0(A); return out
        if name=='srawi': out.append(f"c->r[{A}]=do_srawi(c,c->r[{S}],{B});"); cr0(A); return out
        if name=='cntlzw': out.append(f"c->r[{A}]=clz32(c->r[{S}]);"); cr0(A); return out
        if name=='extsb': out.append(f"c->r[{A}]=(u32)(s32)(s8)c->r[{S}];"); cr0(A); return out
        if name=='extsh': out.append(f"c->r[{A}]=(u32)(s32)(s16)c->r[{S}];"); cr0(A); return out
        if name=='cmp': return [f"cmp_s(c,{(w>>23)&7},(s32){ra},(s32){rb});"]
        if name=='cmpl': return [f"cmp_u(c,{(w>>23)&7},{ra},{rb});"]
        ea=s.ea_x(w)
        ldx={'lwzx':"LD32(ea)",'lbzx':"LD8(ea)",'lhzx':"LD16(ea)",'lhax':"(u32)(s32)(s16)LD16(ea)",
             'lwzux':"LD32(ea)",'lbzux':"LD8(ea)",'lhzux':"LD16(ea)",'lhaux':"(u32)(s32)(s16)LD16(ea)",
             'lwbrx':"BSWAP32(LD32(ea))",'lhbrx':"BSWAP16(LD16(ea))"}
        if name in ldx:
            upd=name.endswith('ux')
            if fc.hw: ldx={k:s.hwld(v) for k,v in ldx.items()}
            e2=f"c->r[{A}]+{rb}" if upd else ea
            return [f"{{u32 ea={e2};c->r[{d}]={ldx[name]};"+(f"c->r[{A}]=ea;" if upd else "")+"}"]
        stx={'stwx':32,'stbx':8,'sthx':16,'stwux':32,'stbux':8,'sthux':16}
        if name in stx:
            upd=name.endswith('ux'); e2=f"c->r[{A}]+{rb}" if upd else ea
            return [f"{{u32 ea={e2};{ST(stx[name],'ea',f'c->r[{S}]')}"+(f"c->r[{A}]=ea;" if upd else "")+"}"]
        if name=='stwbrx': return [f"{{u32 ea={ea};ST32(ea,BSWAP32(c->r[{S}]));}}"]
        if name=='sthbrx': return [f"{{u32 ea={ea};ST16(ea,BSWAP16((u16)c->r[{S}]));}}"]
        if name=='lwarx': return [f"{{u32 ea={ea};c->resv_addr=ea;c->resv_valid=1;c->r[{d}]=LD32(ea);}}"]
        if name=='stwcx.': return [f"{{u32 ea={ea};if(c->resv_valid&&c->resv_addr==ea){{ST32(ea,c->r[{S}]);c->cr[0]=2|c->so;}}else c->cr[0]=c->so;c->resv_valid=0;}}"]
        if name=='lswi':
            n=B if B else 32; ln=[f"{{u32 ea={hx(0) if A==0 else 'c->r[%d]'%A};"]
            for i in range(n):
                r=(d+i//4)&31; sh=24-8*(i%4)
                if i%4==0: ln.append(f"c->r[{r}]=0;")
                ln.append(f"c->r[{r}]|=(u32)LD8(ea+{i})<<{sh};")
            ln.append("}"); return ln
        if name=='stswi':
            n=B if B else 32; ln=[f"{{u32 ea={hx(0) if A==0 else 'c->r[%d]'%A};"]
            for i in range(n):
                r=(d+i//4)&31; sh=24-8*(i%4); ln.append(f"ST8(ea+{i},c->r[{r}]>>{sh});")
            ln.append("}"); return ln
        if name=='lswx':
            return [f"{{u32 ea={ea};u32 n=c->xer_bc;for(u32 i=0;i<n;i++){{u32 r=({d}+i/4)&31;if(i%4==0)c->r[r]=0;c->r[r]|=(u32)LD8(ea+i)<<(24-8*(i%4));}}}}"]
        if name=='stswx':
            return [f"{{u32 ea={ea};u32 n=c->xer_bc;for(u32 i=0;i<n;i++){{u32 r=({d}+i/4)&31;ST8(ea+i,c->r[r]>>(24-8*(i%4)));}}}}"]
        if name=='dcbz': return [f"{{u32 ea=({ea})&~31u;memset(MP(ea),0,32);}}"]
        if name in('dcbf','dcbst','dcbt','dcbtst','dcbi','icbi','sync','eieio','tlbie','tlbsync','isync'): return []
        if name=='dcbz_l': return [f"{{u32 ea=({ea})&~31u;memset(MP(ea),0,32);}}"]
        if name=='mfcr': return [f"c->r[{d}]=get_cr(c);"]
        if name=='mtcrf': return [f"mtcrf(c,{(w>>12)&0xff},c->r[{S}]);"]
        if name=='mcrxr': return [f"{{c->cr[{d>>2}]=(c->so<<3)|(c->ov<<2)|(c->ca<<1);c->ca=0;c->ov=0;c->so=0;}}"]
        if name=='mfmsr': return [f"c->r[{d}]=c->msr;"]
        if name=='mtmsr': return [f"c->msr=c->r[{S}];"]
        if name in('mfspr','mtspr','mftb'):
            n=ppc.spr(w)
            if name=='mfspr' or name=='mftb':
                if n==8: return [f"c->r[{d}]=c->lr;"]
                if n==9: return [f"c->r[{d}]=c->ctr;"]
                if n==1: return [f"c->r[{d}]=get_xer(c);"]
                if n==268: return [f"c->r[{d}]=rt_mftb_lo();"]
                if n==269: return [f"c->r[{d}]=rt_mftb_hi();"]
                if 912<=n<=919: return [f"c->r[{d}]=c->gqr[{n-912}];"]
                return [f"c->r[{d}]=rt_mfspr(c,{n});"]
            if n==8: return [f"c->lr=c->r[{S}];"]
            if n==9: return [f"c->ctr=c->r[{S}];"]
            if n==1: return [f"set_xer(c,c->r[{S}]);"]
            if 912<=n<=919: return [f"c->gqr[{n-912}]=c->r[{S}];"]
            return [f"rt_mtspr(c,{n},c->r[{S}]);"]
        if name in('mfsr','mtsr','mfsrin','mtsrin','eciwx','ecowx','tw','mtfsb0'):
            if name in('mfsr','mfsrin'): return [f"c->r[{d}]=0;"]
            if name in('mtsr','mtsrin'): return []
            return [f'rt_trap(c,{hx(a)},"{name}");']
        if name in('lfsx','lfsux','lfdx','lfdux','stfsx','stfsux','stfdx','stfdux','stfiwx'):
            upd=name.endswith('ux'); e2=f"c->r[{A}]+{rb}" if upd else ea
            H='H' if fc.hw else ''
            HF='H'   # float stores: always checked
            body={'lfsx':f"c->f[{d}]=c->p1[{d}]=(double)ldf32(ea);",'lfsux':f"c->f[{d}]=c->p1[{d}]=(double)ldf32(ea);",
                  'lfdx':f"c->f[{d}]=ldf64(ea);",'lfdux':f"c->f[{d}]=ldf64(ea);",
                  'stfsx':f"stf32{HF}(ea,c->f[{d}]);",'stfsux':f"stf32{HF}(ea,c->f[{d}]);",
                  'stfdx':f"stf64{HF}(ea,c->f[{d}]);",'stfdux':f"stf64{HF}(ea,c->f[{d}]);",
                  'stfiwx':f"ST32{HF}(ea,(u32)d2b(c->f[{d}]));"}[name]
            return [f"{{u32 ea={e2};{body}"+(f"c->r[{A}]=ea;" if upd else "")+"}"]
        return [f'rt_trap(c,{hx(a)},"x31 {name}");']

    # ---------- floating point ----------
    def fp(s,a,w,name,fc):
        d=ppc.rD(w); A=ppc.rA(w); B=ppc.rB(w); C=ppc.rC(w); rc=w&1
        fa=f"c->f[{A}]"; fb=f"c->f[{B}]"; fc_=f"c->f[{C}]"; fd=f"c->f[{d}]"; pd=f"c->p1[{d}]"
        out=[]
        def setd(expr,single):
            if single: out.append(f"{fd}=fsingle({expr});{pd}={fd};")
            else: out.append(f"{fd}={expr};")
            if fc.fprf: out.append(f"set_fprf(c,{fd});")   # T99z46
        single = name.endswith('s') and name not in('fabs','fnabs','fmuls0')
        ops={'fadd':f"{fa}+{fb}",'fsub':f"{fa}-{fb}",'fmul':f"{fa}*{fc_}",'fdiv':f"{fa}/{fb}",
             'fmadd':f"fma({fa},{fc_},{fb})",'fmsub':f"fma({fa},{fc_},-{fb})",'fnmadd':f"-fma({fa},{fc_},{fb})",'fnmsub':f"-fma({fa},{fc_},-{fb})"}
        base=name[:-1] if name in('fadds','fsubs','fmuls','fdivs','fmadds','fmsubs','fnmadds','fnmsubs') else name
        if base in ops:
            if name.endswith('s') and base!=name:
                e=ops[base]
                if base in('fmul','fmadd','fmsub','fnmadd','fnmsub'):
                    e=e.replace(fc_,f"force25({fc_})")
                setd(e,True)
            else: setd(ops[base],False)
            if rc: out.append("upd_cr1(c);")
            return out
        if name=='fsel': out.append(f"{fd}=fsel_({fa},{fc_},{fb});")   # fsel frD,frA,frC,frB: A>=0 ? C : B
        elif name=='fres': out.append(f"{fd}=rt_fres({fb});{pd}={fd};"+(f"set_fprf(c,{fd});" if fc.fprf else ""))
        elif name=='frsqrte': out.append(f"{fd}=rt_frsqrte({fb});"+(f"set_fprf(c,{fd});" if fc.fprf else ""))
        elif name=='frsp': out.append(f"{fd}=fsingle({fb});{pd}={fd};set_fprf(c,{fd});")   # T99z46: records the result's class (FPSCR[FPRF])
        elif name=='fmr': out.append(f"{fd}={fb};")
        elif name=='fneg': out.append(f"{fd}=b2d(d2b({fb})^0x8000000000000000ull);")
        elif name=='fabs': out.append(f"{fd}=b2d(d2b({fb})&0x7fffffffffffffffull);")
        elif name=='fnabs': out.append(f"{fd}=b2d(d2b({fb})|0x8000000000000000ull);")
        elif name=='fctiw': out.append(f"{fd}=b2d(0xfff8000000000000ull|rt_fctiw_rn({fb},c->fpscr));")   # T99z46: rounds the way FPSCR[RN] says
        elif name=='fctiwz': out.append(f"{fd}=b2d(0xfff8000000000000ull|rt_fctiw({fb},1));")
        elif name in('fcmpu','fcmpo'): out.append(f"fcmp(c,{(w>>23)&7},{fa},{fb});"); return out
        elif name=='mffs': out.append(f"{fd}=b2d(0xfff8000000000000ull|c->fpscr);")
        elif name=='mtfsf':
            fm=(w>>17)&0xff
            out.append(f"{{u32 m=0;for(int i=0;i<8;i++)if({fm}&(0x80>>i))m|=0xfu<<(28-4*i);c->fpscr=(c->fpscr&~m)|((u32)d2b({fb})&m);}}")
        elif name=='mtfsfi': out.append(f"c->fpscr=(c->fpscr&~(0xfu<<(28-4*{(w>>23)&7})))|((u32){(w>>12)&15}<<(28-4*{(w>>23)&7}));")
        elif name=='mtfsb0': out.append(f"c->fpscr&=~(1u<<(31-{d}));")
        elif name=='mtfsb1': out.append(f"c->fpscr|=(1u<<(31-{d}));")
        elif name=='mcrfs': out.append(f"c->cr[{d>>2}]=(c->fpscr>>(28-4*{(w>>18)&7}))&15;")
        else: out.append(f'rt_trap(c,{hx(a)},"fp {name}");')
        if rc: out.append("upd_cr1(c);")
        return out

    # ---------- paired singles ----------
    def paired(s,a,w,name,fc):
        d=ppc.rD(w); A=ppc.rA(w); B=ppc.rB(w); C=ppc.rC(w)
        p=lambda r:f"c->f[{r}]"; q=lambda r:f"c->p1[{r}]"
        out=[]
        def both(e0,e1): out.append(f"{{double r0=fsingle({e0}),r1=fsingle({e1});{p(d)}=r0;{q(d)}=r1;}}"+(f"set_fprf(c,{p(d)});" if fc.fprf else ""))   # T99z46
        n=name
        if n=='ps_add': both(f"{p(A)}+{p(B)}",f"{q(A)}+{q(B)}")
        elif n=='ps_sub': both(f"{p(A)}-{p(B)}",f"{q(A)}-{q(B)}")
        elif n=='ps_mul': both(f"{p(A)}*force25({p(C)})",f"{q(A)}*force25({q(C)})")
        elif n=='ps_div': both(f"{p(A)}/{p(B)}",f"{q(A)}/{q(B)}")
        elif n=='ps_madd': both(f"fma({p(A)},force25({p(C)}),{p(B)})",f"fma({q(A)},force25({q(C)}),{q(B)})")
        elif n=='ps_msub': both(f"fma({p(A)},force25({p(C)}),-{p(B)})",f"fma({q(A)},force25({q(C)}),-{q(B)})")
        elif n=='ps_nmadd': both(f"-fma({p(A)},force25({p(C)}),{p(B)})",f"-fma({q(A)},force25({q(C)}),{q(B)})")
        elif n=='ps_nmsub': both(f"-fma({p(A)},force25({p(C)}),-{p(B)})",f"-fma({q(A)},force25({q(C)}),-{q(B)})")
        elif n=='ps_muls0': both(f"{p(A)}*force25({p(C)})",f"{q(A)}*force25({p(C)})")
        elif n=='ps_muls1': both(f"{p(A)}*force25({q(C)})",f"{q(A)}*force25({q(C)})")
        elif n=='ps_madds0': both(f"fma({p(A)},force25({p(C)}),{p(B)})",f"fma({q(A)},force25({p(C)}),{q(B)})")
        elif n=='ps_madds1': both(f"fma({p(A)},force25({q(C)}),{p(B)})",f"fma({q(A)},force25({q(C)}),{q(B)})")
        elif n=='ps_sum0': both(f"{p(A)}+{q(B)}",f"{q(C)}")
        elif n=='ps_sum1': both(f"{p(C)}",f"{p(A)}+{q(B)}")
        elif n=='ps_sel': out.append(f"{{double r0=({p(A)}>=0.0)?{p(C)}:{p(B)},r1=({q(A)}>=0.0)?{q(C)}:{q(B)};{p(d)}=r0;{q(d)}=r1;}}")
        elif n=='ps_res': out.append(f"{{double r0=rt_fres({p(B)}),r1=rt_fres({q(B)});{p(d)}=fsingle(r0);{q(d)}=fsingle(r1);}}")
        elif n=='ps_rsqrte': out.append(f"{{double r0=rt_frsqrte({p(B)}),r1=rt_frsqrte({q(B)});{p(d)}=fsingle(r0);{q(d)}=fsingle(r1);}}")
        elif n=='ps_mr': out.append(f"{{double r0={p(B)},r1={q(B)};{p(d)}=r0;{q(d)}=r1;}}")
        elif n=='ps_neg': out.append(f"{{double r0=-{p(B)},r1=-{q(B)};{p(d)}=r0;{q(d)}=r1;}}")
        elif n=='ps_abs': out.append(f"{{double r0=fabs({p(B)}),r1=fabs({q(B)});{p(d)}=r0;{q(d)}=r1;}}")
        elif n=='ps_nabs': out.append(f"{{double r0=-fabs({p(B)}),r1=-fabs({q(B)});{p(d)}=r0;{q(d)}=r1;}}")
        elif n=='ps_merge00': out.append(f"{{double r0={p(A)},r1={p(B)};{p(d)}=r0;{q(d)}=r1;}}")
        elif n=='ps_merge01': out.append(f"{{double r0={p(A)},r1={q(B)};{p(d)}=r0;{q(d)}=r1;}}")
        elif n=='ps_merge10': out.append(f"{{double r0={q(A)},r1={p(B)};{p(d)}=r0;{q(d)}=r1;}}")
        elif n=='ps_merge11': out.append(f"{{double r0={q(A)},r1={q(B)};{p(d)}=r0;{q(d)}=r1;}}")
        elif n in('ps_cmpu0','ps_cmpo0'): out.append(f"fcmp(c,{(w>>23)&7},{p(A)},{p(B)});")
        elif n in('ps_cmpu1','ps_cmpo1'): out.append(f"fcmp(c,{(w>>23)&7},{q(A)},{q(B)});")
        elif n in('psq_lx','psq_lux','psq_stx','psq_stux'):
            I=(w>>7)&7; Wb=(w>>10)&1
            ea=f"c->r[{A}]+c->r[{B}]" if A else f"c->r[{B}]"
            if n.startswith('psq_l'): out.append(f"{{u32 ea={ea};rt_psq_ld(c,ea,{Wb},{I},{d});"+(f"c->r[{A}]=ea;" if n=='psq_lux' else "")+"}")
            else: out.append(f"{{u32 ea={ea};rt_psq_st(c,ea,{Wb},{I},{d});"+(f"c->r[{A}]=ea;" if n=='psq_stux' else "")+"}")
        elif n=='dcbz_l':
            ea=f"c->r[{A}]+c->r[{B}]" if A else f"c->r[{B}]"
            out.append(f"{{u32 ea=({ea})&~31u;memset(MP(ea),0,32);}}")
        else: out.append(f'rt_trap(c,{hx(a)},"ps {n}");')
        if w&1 and n.startswith('ps_') and not n.startswith('ps_cmp'): out.append("upd_cr1(c);")
        return out

    # ---------- control-flow helpers ----------
    @staticmethod
    def classify(a,w):
        op=w>>26
        if op==18:
            t=w&0x3fffffc; t=t-0x4000000 if t&0x2000000 else t
            t=t&M32 if w&2 else ppc.far(a,(a+t)&M32)
            return ('call' if w&1 else 'jmp'),t
        return None,None

    def jump(s,a,t,cond,fc,labels,vis):
        """unconditional (cond None/'1') or conditional jump to t"""
        if t in vis:
            body=f"goto L_{t:08x};" if t>a else f"RT_BACKEDGE(c); goto L_{t:08x};"
        else:
            body=s.tail(t,a)
        if cond is None or cond=="1": return [body]
        return [f"if({cond}){{{body}}}"]

    def tail(s,t,a=None):
        """a branch to another function: left for the C caller to run (rt.h RT_DRAIN), so loops of tail branches
        run at a fixed host stack depth"""
        if t in s.hle: return f"{s.hle[t]}(c); return;"
        if SLOT_CALLS and slot_dispatch(t,a): return f"c->tail_pc={hx(t)}; return;"   # T99z6
        n=s.entry_name.get(t)
        if n and t in s.setjmp: return f"RT_SETJMP_CALL(c,{n}); return;"
        if n: return f"c->tail_fn={n}; return;"
        return f"c->tail_pc={hx(t)}; return;"

    def insn_a2m(s,a,w,fc,labels,vis):
        """T99m: an instruction of a module the game links itself (link.py a2m_modules).  A place the game's loader patches is
        read from the copy in memory when the code runs: the 16-bit half of an address (lis / addi / lwz ...) and a call to a
        function the module imports by name."""
        st=A2M_SITES.get(a)
        if st: t,k,off=st; p=f"g_a2m_rt[{k}]+{hx(off)}"
        else:
            st=OVL_SITES.get(a)
            if not st: return s.insn(a,w,fc,labels,vis)
            t,k,off,b_=st; p=f"RT_OVLB({k},{hx(b_)})+{hx(off)}"   # T99z43
        if t==4:
            tg=f"rt_a2m_b24({k},{hx(off)})"
            r_=s.retchk(a,None,fc)
            return ([f"c->lr={hx(a+4)};"+(f"RT_PUSH(c,{hx(a+4)});" if r_ else ""),f"rt_call(c,{tg});"]+([r_] if r_ else [])) if w&1 else [f"c->tail_pc={tg}; return;"]
        S=0x5a5a; op=w>>26
        if op in (15,25,27,29): rep=[(hx(S<<16),f"((u32)LD16({p})<<16)")]
        elif op in (24,26,28,10): rep=[(hx(S),f"(u32)LD16({p})")]
        elif op in (7,11): rep=[(hx(S),f"(u32)(s32)(s16)LD16({p})"),(str(S),f"(s32)(s16)LD16({p})")]
        else: rep=[(hx(S),f"(u32)(s32)(s16)LD16({p})")]
        out=[]
        for ln in s.insn(a,(w&0xffff0000)|S,fc,labels,vis):
            for x_,y_ in rep: ln=ln.replace(x_,y_)
            out.append(ln)
        return out
    def bctr(s,a,cond,fc,labels):
        jt=fc.g.get('jt',{}).get(a)
        if jt:
            uniq=sorted(set(jt))
            cases=" ".join((f"case {hx(x)}: goto L_{x:08x};" if x in fc.vis else f"case {hx(x)}: {s.tail(x,a)}") for x in uniq)
            # T99m: in a code image translated away from the address it runs at (link.py overlay_slot), ctr holds the run-time address
            for lo_,hi_,d_ in OVL_SLOTS:
                if lo_<=a<hi_:
                    cases+=" "+" ".join((f"case {hx(x-d_)}: goto L_{x:08x};" if x in fc.vis else f"case {hx(x-d_)}: {s.tail(x,a)}") for x in uniq if lo_<=x<hi_ and x-d_ not in uniq)
                    break
            sw="c->ctr"
            for lo_,hi_,k_ in A2M_MODS:   # T99m: the module runs where the game loaded it; its cases are at the build address
                if lo_<=a<hi_: sw=f"(c->ctr-g_a2m_rt[{k_}]+{hx(lo_)})"; break
            body=f"switch({sw}){{{cases} default: c->tail_pc=c->ctr; return;}}"
        elif fc.sw:   # entering a task on its own stack (game scheduler): see rt_stack_switch
            body="if(c->r[1]!=sp0){rt_stack_switch(c,sp0,lr0,c->ctr);return;} c->tail_pc=c->ctr; return;"
        else:
            body="c->tail_pc=c->ctr; return;"
        return [body] if cond=="1" else [f"if({cond}){{{body}}}"]
