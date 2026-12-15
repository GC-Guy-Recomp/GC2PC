# and/or compare: run the same guest function from the captured entry state in Unicorn (reference PowerPC) and diff
# guest memory against what the translated code produced.  usage: emu.py <capture dir> <entry hex>
import sys, json, struct
from unicorn import *
from unicorn.ppc_const import *
d=sys.argv[1]; entry=int(sys.argv[2],16)
SZ=0x1800000; BASE=0x80000000; MAGIC=0x81fff000
rin=open(d+'/ram_in','rb').read(); rout=open(d+'/ram_out','rb').read()
regs=json.load(open(d+'/regs_in.json'))
mu=Uc(UC_ARCH_PPC, UC_MODE_PPC32|UC_MODE_BIG_ENDIAN)
mu.mem_map(BASE, 0x2000000); mu.mem_write(BASE, rin)
mu.mem_write(MAGIC, b'\x48\x00\x00\x00')   # b . (stop target)
for i in range(32): mu.reg_write(UC_PPC_REG_0+i, regs['r'][i])
for i in range(32):
    try: mu.reg_write(UC_PPC_REG_FPR0+i, struct.unpack('<Q',struct.pack('<d',regs['f'][i]))[0])
    except Exception: pass
cr=0
for i,v in enumerate(regs['cr']): cr|=(v&15)<<(28-4*i)
mu.reg_write(UC_PPC_REG_CR, cr)
mu.reg_write(UC_PPC_REG_LR, MAGIC); mu.reg_write(UC_PPC_REG_CTR, regs['ctr'])
try: mu.reg_write(UC_PPC_REG_XER, regs['ca']<<29)
except Exception: pass
try:
    msr=mu.reg_read(UC_PPC_REG_MSR); mu.reg_write(UC_PPC_REG_MSR, msr|0x2000)  # FP available
except Exception as e: print('msr',e)
calls={}
def hook_code(uc,addr,size,ud):
    pass
try:
    mu.emu_start(entry, MAGIC, timeout=120*1000000, count=400000000)
except UcError as e:
    print("emu stopped:", e, "pc=%08x"%mu.reg_read(UC_PPC_REG_PC))
ref=mu.mem_read(BASE, SZ)
print("r3 ref %08x ours %08x"%(mu.reg_read(UC_PPC_REG_3), json.load(open(d+'/regs_out.json'))['r'][3]))
# diff: where translated result and reference differ (ignore the stack below r1)
sp=regs['r'][1]-BASE
diffs=[]; i=0
import numpy as np
a=np.frombuffer(bytes(ref),dtype=np.uint8); b=np.frombuffer(rout,dtype=np.uint8); z=np.frombuffer(rin,dtype=np.uint8)
idx=np.nonzero(a!=b)[0]
idx=idx[(idx< sp-0x10000)|(idx>sp+0x100)]
print("bytes differing:", len(idx), " (changed by ref: %d, by ours: %d)"%(int((a!=z).sum()), int((b!=z).sum())))
# group into ranges
if len(idx):
    st=idx[0]; pv=idx[0]; n=0
    for x in list(idx[1:])+[None]:
        if x is None or x>pv+16:
            print("  %08x-%08x  ref %s  ours %s  orig %s"%(BASE+st,BASE+pv, bytes(a[st:min(pv+1,st+16)]).hex(), bytes(b[st:min(pv+1,st+16)]).hex(), bytes(z[st:min(pv+1,st+16)]).hex()))
            n+=1
            if n>40: break
            if x is not None: st=x
        if x is not None: pv=x
def ranges(mask,label):
    idx=np.nonzero(mask)[0]; idx=idx[(idx< sp-0x10000)|(idx>sp+0x100)]
    out=[]; 
    if not len(idx): print(label,'none'); return
    st=pv=idx[0]
    for x in list(idx[1:])+[None]:
        if x is None or x>pv+64:
            out.append((BASE+st,BASE+pv))
            if x is not None: st=x
        if x is not None: pv=x
    print(label, ' '.join('%08x-%08x'%r for r in out[:30]))
ranges(a!=z,'ref changed:')
ranges(b!=z,'ours changed:')
