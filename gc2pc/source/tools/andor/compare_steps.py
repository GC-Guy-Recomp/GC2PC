import sys, json, struct
from unicorn import *
from unicorn.ppc_const import *
d=sys.argv[1]; entry=int(sys.argv[2],16); head=int(sys.argv[3],16); base=int(sys.argv[4],16); size=int(sys.argv[5],16)
BASE=0x80000000; MAGIC=0x81fff000
rin=open(d+'/ram_in','rb').read(); regs=json.load(open(d+'/regs_in.json'))
mu=Uc(UC_ARCH_PPC, UC_MODE_PPC32|UC_MODE_BIG_ENDIAN)
mu.mem_map(BASE, 0x2000000); mu.mem_write(BASE, rin); mu.mem_write(MAGIC, b'\x48\x00\x00\x00')
for i in range(32): mu.reg_write(UC_PPC_REG_0+i, regs['r'][i])
cr=0
for i,v in enumerate(regs['cr']): cr|=(v&15)<<(28-4*i)
mu.reg_write(UC_PPC_REG_CR, cr); mu.reg_write(UC_PPC_REG_LR, MAGIC)
try: mu.reg_write(UC_PPC_REG_MSR, mu.reg_read(UC_PPC_REG_MSR)|0x2000)
except Exception: pass
snaps=[]
def hk(uc,addr,sz,ud): snaps.append(bytes(uc.mem_read(base,size)))
mu.hook_add(UC_HOOK_CODE, hk, begin=head, end=head)
mu.emu_start(entry, MAGIC, count=400000000)
open(d+'/ref_steps.bin','wb').write(b''.join(snaps)); print('ref steps',len(snaps))
o=open(d+'/ours_steps.bin','rb').read(); n=len(o)//size
for k in range(min(n,len(snaps))):
    a=snaps[k]; b=o[k*size:(k+1)*size]
    if a!=b:
        diff=[i for i in range(size) if a[i]!=b[i]]
        print('first divergence at loop step',k,'bytes',len(diff),'from DMEM+%x to +%x'%(diff[0],diff[-1]))
        i=diff[0]&~15; print(' ref ',a[i:i+32].hex()); print(' ours',b[i:i+32].hex()); break
else: print('no divergence in',min(n,len(snaps)),'steps')
