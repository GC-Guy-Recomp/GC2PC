"""Gekko (PowerPC 750CL + paired singles) instruction decoder. Pure python, no deps.
decode(word) -> (name, oe, rc) or None.  Field helpers below operate on the raw word."""
def _tbl(d):
    return d
X31 = {0:'cmp',4:'tw',8:'subfc',10:'addc',11:'mulhwu',19:'mfcr',20:'lwarx',23:'lwzx',24:'slw',26:'cntlzw',28:'and',
 32:'cmpl',40:'subf',54:'dcbst',55:'lwzux',60:'andc',75:'mulhw',83:'mfmsr',86:'dcbf',87:'lbzx',104:'neg',119:'lbzux',
 124:'nor',136:'subfe',138:'adde',144:'mtcrf',146:'mtmsr',150:'stwcx.',151:'stwx',183:'stwux',200:'subfze',202:'addze',
 210:'mtsr',215:'stbx',232:'subfme',234:'addme',235:'mullw',242:'mtsrin',246:'dcbtst',247:'stbux',266:'add',278:'dcbt',
 279:'lhzx',284:'eqv',306:'tlbie',310:'eciwx',311:'lhzux',316:'xor',339:'mfspr',343:'lhax',371:'mftb',375:'lhaux',
 407:'sthx',412:'orc',438:'ecowx',444:'or',459:'divwu',467:'mtspr',470:'dcbi',476:'nand',491:'divw',512:'mcrxr',
 533:'lswx',534:'lwbrx',535:'lfsx',536:'srw',566:'tlbsync',567:'lfsux',595:'mfsr',597:'lswi',598:'sync',599:'lfdx',
 631:'lfdux',659:'mfsrin',662:'stwbrx',663:'stfsx',695:'stfsux',725:'stswi',727:'stfdx',759:'stfdux',790:'lhbrx',
 792:'sraw',824:'srawi',854:'eieio',918:'sthbrx',922:'extsh',954:'extsb',982:'icbi',983:'stfiwx',1014:'dcbz',
 661:'stswx',407+0:'sthx',439:'sthux',375+0:'lhaux'}
X31[439]='sthux'
OE_OK = {8,10,40,104,136,138,200,202,232,234,235,266,459,491}
X19 = {0:'mcrf',16:'bclr',33:'crnor',50:'rfi',129:'crandc',150:'isync',193:'crxor',225:'crnand',257:'crand',289:'creqv',
 417:'crorc',449:'cror',528:'bcctr'}
A4 = {18:'ps_div',20:'ps_sub',21:'ps_add',23:'ps_sel',24:'ps_res',25:'ps_mul',26:'ps_rsqrte',28:'ps_msub',29:'ps_madd',
 30:'ps_nmsub',31:'ps_nmadd',10:'ps_sum0',11:'ps_sum1',12:'ps_muls0',13:'ps_muls1',14:'ps_madds0',15:'ps_madds1'}
X4 = {0:'ps_cmpu0',32:'ps_cmpo0',64:'ps_cmpu1',96:'ps_cmpo1',40:'ps_neg',72:'ps_mr',136:'ps_nabs',264:'ps_abs',
 528:'ps_merge00',560:'ps_merge01',592:'ps_merge10',624:'ps_merge11',1014:'dcbz_l',6:'psq_lx',7:'psq_stx',38:'psq_lux',39:'psq_stux'}
A59 = {18:'fdivs',20:'fsubs',21:'fadds',24:'fres',25:'fmuls',28:'fmsubs',29:'fmadds',30:'fnmsubs',31:'fnmadds'}
A63 = {18:'fdiv',20:'fsub',21:'fadd',23:'fsel',25:'fmul',26:'frsqrte',28:'fmsub',29:'fmadd',30:'fnmsub',31:'fnmadd'}
X63 = {0:'fcmpu',12:'frsp',14:'fctiw',15:'fctiwz',32:'fcmpo',38:'mtfsb1',40:'fneg',64:'mcrfs',70:'mtfsb0',72:'fmr',
 134:'mtfsfi',136:'fnabs',264:'fabs',583:'mffs',711:'mtfsf'}
PRIM = {3:'twi',7:'mulli',8:'subfic',10:'cmpli',11:'cmpi',12:'addic',13:'addic.',14:'addi',15:'addis',16:'bc',17:'sc',
 18:'b',20:'rlwimi',21:'rlwinm',23:'rlwnm',24:'ori',25:'oris',26:'xori',27:'xoris',28:'andi.',29:'andis.',32:'lwz',
 33:'lwzu',34:'lbz',35:'lbzu',36:'stw',37:'stwu',38:'stb',39:'stbu',40:'lhz',41:'lhzu',42:'lha',43:'lhau',44:'sth',
 45:'sthu',46:'lmw',47:'stmw',48:'lfs',49:'lfsu',50:'lfd',51:'lfdu',52:'stfs',53:'stfsu',54:'stfd',55:'stfdu',
 56:'psq_l',57:'psq_lu',60:'psq_st',61:'psq_stu'}
def decode(w):
    op=w>>26
    if op in PRIM: return PRIM[op]
    xo=(w>>1)&0x3ff
    if op==31:
        if xo in X31 and xo!=0 or xo==0: pass
        n=X31.get(xo)
        if n: return n
        if xo&0x200 and (xo&0x1ff) in OE_OK: return X31[xo&0x1ff]
        return None
    if op==19: return X19.get(xo)
    if op==4:
        n={6:'psq_lx',7:'psq_stx',38:'psq_lux',39:'psq_stux'}.get((w>>1)&0x3f)
        if n: return n
        n=X4.get(xo)
        if n: return n
        return A4.get(xo&0x1f)
    if op==59: return A59.get(xo&0x1f)
    if op==63:
        n=X63.get(xo)
        return n or A63.get(xo&0x1f)
    return None
# field helpers
rD=lambda w:(w>>21)&31
rS=rD
rA=lambda w:(w>>16)&31
rB=lambda w:(w>>11)&31
rC=lambda w:(w>>6)&31
def simm(w):
    v=w&0xffff
    return v-0x10000 if v&0x8000 else v
uimm=lambda w:w&0xffff
Rc=lambda w:w&1
OE=lambda w:(w>>10)&1
def spr(w):
    v=(w>>11)&0x3ff
    return ((v&31)<<5)|(v>>5)
def bd(w):
    v=w&0xfffc
    return v-0x10000 if v&0x8000 else v
def li(w):
    v=w&0x3fffffc
    return v-0x4000000 if v&0x2000000 else v
# T99m: a relative branch from a code module to the game's main program, when the module is translated at a build address more than
# 32 MB away (Sonic Heroes links 22 modules from 0x81800000 up; movieD sits at 0x82776840).  REL24 can only hold +-32 MB, so the
# relocation wrapped: "bl __register_global_object" (0x801b8f18) was decoded as a call to 0x841b8f18, and the game stopped with
# "jumped to missing code 0x841b8f18" after character select.  All code lives in the 64 MB window 0x80000000-0x83ffffff, and a wrapped
# displacement always decodes to an address outside it, so the target is put back into the window (the low 26 bits are exact).
# GC2PC_NO_FARBRANCH=1 (when converting): as before.
import os as _os_far
_FAR_OFF=_os_far.environ.get('GC2PC_NO_FARBRANCH') is not None
# Only for branches in module code (translated from 0x81800000 up): the main program never needs it, and a data word there that
# happens to decode as a branch must not turn into a new function entry.
def far(a,t):
    if _FAR_OFF or not (0x81800000<=a<0x84000000) or 0x80000000<=t<0x84000000: return t
    return 0x80000000|((t-0x80000000)&0x3ffffff)
