import sys,glob,struct,collections;import os as _os; sys.path.insert(0,_os.path.dirname(_os.path.abspath(__file__)))
import ppc,rel
tot=bad=0;tc=collections.Counter();names=collections.Counter()
for p in sorted(glob.glob(sys.argv[1]+'/*.rel')):
    r=rel.Rel(p)
    for i,(o,l,x) in enumerate(r.secs):
        if x and l:
            for k in range(0,l,4):
                w=struct.unpack('>I',r.d[o+k:o+k+4])[0];tot+=1
                if ppc.decode(w) is None: bad+=1;names[w>>26]+=1
    rl=r.relocs()
    for m,s,o,t,ts,a in rl: tc[(t,'self' if m==r.id else 'dol' if m==0 else 'other')]+=1
print("REL insns",tot,"undecoded",bad,dict(names));print("reloc types",sorted(tc.items()))
