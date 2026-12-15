# gdb python: capture guest state at entry/exit of one translated function (nth call) for the and/or compare.
# env: CMP_FN=f_80016d80 CMP_NTH=200 CMP_OUT=dir
import gdb, os, struct
fn=os.environ['CMP_FN']; nth=int(os.environ.get('CMP_NTH','1')); out=os.environ['CMP_OUT']
gdb.execute("set pagination off"); gdb.execute("set confirm off")
gdb.execute("break "+fn); gdb.execute("run")
for i in range(nth-1): gdb.execute("continue", to_string=True)
inf=gdb.selected_inferior()
gm=int(gdb.parse_and_eval("(unsigned long)g_mem"))
SZ=0x1800000
def dump(tag):
    open(out+'/ram_'+tag,'wb').write(bytes(inf.read_memory(gm, SZ)))
c=gdb.parse_and_eval("c")
regs={'r':[int(c['r'][i])&0xffffffff for i in range(32)],'f':[float(c['f'][i]) for i in range(32)],'p1':[float(c['p1'][i]) for i in range(32)],
      'cr':[int(c['cr'][i]) for i in range(8)],'lr':int(c['lr'])&0xffffffff,'ctr':int(c['ctr'])&0xffffffff,'ca':int(c['ca']),'gqr':[int(c['gqr'][i])&0xffffffff for i in range(8)],'fpscr':int(c['fpscr'])}
import json; json.dump(regs,open(out+'/regs_in.json','w'))
dump('in')
cptr=int(gdb.parse_and_eval("(unsigned long)c"))
line=os.environ.get('CMP_LINE')
if line:
    base=int(os.environ['CMP_BASE'],16); size=int(os.environ['CMP_SIZE'],16); maxn=int(os.environ.get('CMP_MAX','100'))
    gdb.execute("delete")
    bl=gdb.Breakpoint(line); f=open(out+'/ours_steps.bin','wb')
    fr=gdb.selected_frame()
    for k in range(maxn):
        gdb.execute("continue", to_string=True)
        f.write(bytes(inf.read_memory(gm+(base&0x1ffffff), size)))
    f.close(); bl.delete()
gdb.execute("finish", to_string=True)
c2=gdb.parse_and_eval("*(Ctx*)%d"%cptr)
regs2={'r':[int(c2['r'][i])&0xffffffff for i in range(32)]}
json.dump(regs2,open(out+'/regs_out.json','w'))
dump('out')
print("CAPTURED", fn, nth)
gdb.execute("kill"); gdb.execute("quit")
