"""Function discovery for the DOL (and later RELs)."""
import struct,sys
import os as _os; sys.path.insert(0,_os.path.dirname(_os.path.abspath(__file__)))
import ppc,dol,rel
class Image:
    """flat view of DOL text/data by guest address"""
    def __init__(s,dolpath):
        s.dol=dol.Dol(dolpath); s.text=s.dol.text()
        s.lo=min(a for a,_ in s.text); s.hi=max(a+len(b) for a,b in s.text)
        s.words={}
        for a,b in s.text:
            for i in range(0,len(b),4): s.words[a+i]=struct.unpack('>I',b[i:i+4])[0]
    def in_text(s,a): return a in s.words
def discover(img, rels=()):
    W=img.words; starts=set([img.dol.entry]); calls={}
    for a,w in W.items():
        if w>>26==18 and (w&3)==1:  # bl
            t=(a+ppc.li(w))&0xffffffff
            if t in W: starts.add(t); calls[t]=calls.get(t,0)+1
    # data pointers
    dp=set()
    for base,blob in img.dol.data():
        for i in range(0,len(blob)-3,4):
            v=struct.unpack('>I',blob[i:i+4])[0]
            if v in W and v&3==0: dp.add(v)
    starts|=dp
    # rel -> dol references
    rp=set()
    for r in rels:
        for m,sec,o,typ,tsec,add in r.relocs():
            if m==0 and typ in(1,10) and add in W: rp.add(add)
    starts|=rp
    return sorted(starts),dp,rp
if __name__=='__main__':
    import glob
    U=sys.argv[1]
    img=Image(U+'/1371ca85-main.dol')
    rels=[rel.Rel(p) for p in sorted(glob.glob(U+'/*.rel'))]
    st,dp,rp=discover(img,rels)
    print("starts",len(st),"data-ptr",len(dp),"rel-ref",len(rp))
