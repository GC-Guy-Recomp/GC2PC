"""Generate hle_stubs.c: default bodies for host functions the runtime hasn't implemented.
usage: gen_hle_stubs.py <gendir> <runtime dir> [--null-gx]
Scans runtime/hle/*.c and runtime/gx/*.{c,cpp,inc}; runtime/hle/gx_null.c only counts with --null-gx."""
import sys,os,re,json,glob
gen,rtdir=sys.argv[1:3]; null_gx='--null-gx' in sys.argv
allh=json.load(open(os.path.join(gen,'hle_all.json')))
impl=set()
files=glob.glob(os.path.join(rtdir,'hle','*.c'))+glob.glob(os.path.join(rtdir,'gx','*.c'))+glob.glob(os.path.join(rtdir,'gx','*.cpp'))+glob.glob(os.path.join(rtdir,'gx','*.inc'))
for p in files:
    b=os.path.basename(p)
    if b=='gx_null.c' and not null_gx: continue
    if b=='mock_gx.c': continue
    impl|=set(re.findall(r'\bHLE\((\w+)\)\s*\{',open(p,encoding='utf-8',errors='replace').read()))
out=['#include "rt.h"\n#include "protos.h"\nvoid hle_note_stub(const char*);\n']
n=0
for hn,(name,mode) in sorted(allh.items()):
    short=hn[4:]
    if short in impl: continue
    n+=1
    if mode=='stub': out.append(f'void {hn}(Ctx* c){{ hle_note_stub("{name}"); c->r[3]=0; }}\n')
    else: out.append(f'void {hn}(Ctx* c){{ rt_unimpl_hle(c,"{name}"); }}\n')
open(os.path.join(gen,'hle_stubs.c'),'w').write("".join(out))
print("implemented",len(impl),"stubbed",n)
