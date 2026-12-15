import struct
class Rel:
    def __init__(s,path):
        d=s.d=open(path,'rb').read()
        (s.id,_,_,n,so,_,_,s.ver,s.bss,s.reloff,s.impoff,s.impsz)=struct.unpack('>12I',d[:48])
        s.prolog_sec,s.epilog_sec,s.unres_sec,s.bss_sec=struct.unpack('>4B',d[48:52])
        s.prolog,s.epilog,s.unres=struct.unpack('>3I',d[52:64])
        s.secs=[]
        for i in range(n):
            o,l=struct.unpack('>2I',d[so+8*i:so+8*i+8]); s.secs.append((o&~1,l,bool(o&1)))
        s.imps=[struct.unpack('>2I',d[s.impoff+8*i:s.impoff+8*i+8]) for i in range(s.impsz//8)]
    def relocs(s):
        """yield (module, section, offset, type, target_sec, addend) in file order"""
        out=[]
        for mod,off in s.imps:
            sec=None;o=0;p=off
            while True:
                ofs,typ,tsec,add=struct.unpack('>HBBI',s.d[p:p+8]);p+=8
                if typ==202: sec=tsec;o=0;continue   # R_DOLPHIN_SECTION
                if typ==203: break                   # R_DOLPHIN_END
                o+=ofs
                if typ in(201,204): continue         # NOP / MRKREF
                out.append((mod,sec,o,typ,tsec,add))
        return out
