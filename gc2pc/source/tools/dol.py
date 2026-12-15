import struct
class Dol:
    def __init__(s,path):
        s.d=open(path,'rb').read(); d=s.d
        s.off=struct.unpack('>18I',d[0:72]); s.addr=struct.unpack('>18I',d[0x48:0x90]); s.size=struct.unpack('>18I',d[0x90:0xd8])
        s.bss,s.bsssz,s.entry=struct.unpack('>3I',d[0xd8:0xe4])
    def code_like(s):
        """indices of DOL 'data' sections that really hold code: a small section that starts exactly where a text section ends and
        is full of function prologues/returns (Tony Hawk's Pro Skater 3 keeps three float-matrix routines at 0x80186800, header index 7,
        right after .text; a static translator that trusts the header never emits them and the game dies on `rt_call: no function`)."""
        out = []
        ends = {s.addr[i] + s.size[i] for i in range(7) if s.size[i]}
        for i in range(7, 18):
            if not s.size[i] or s.addr[i] not in ends or s.size[i] > 0x4000: continue
            b = s.d[s.off[i]:s.off[i] + s.size[i]]; w = struct.unpack('>%dI' % (len(b) // 4), b[:len(b) // 4 * 4])
            blr = sum(1 for x in w if x == 0x4e800020); pro = sum(1 for x in w if x >> 16 == 0x9421)
            # T60: 0.5% (was 1%): Tony Hawk's Underground's section starts with a 120-byte pointer table and then 5 KB of
            # paired-single math routines (13 prologue/return words in 1368); the old ratio rejected it and the game died on
            # "no function at guest address 0x8024c800".  Plain data sections have no such words at all.
            if blr >= 2 and pro >= 2 and (blr + pro) * 200 >= len(w): out.append(i)
        return out
    def text(s):
        return [(s.addr[i],s.d[s.off[i]:s.off[i]+s.size[i]]) for i in list(range(7)) + s.code_like() if s.size[i]]
    def data(s):
        cl = set(s.code_like())
        return [(s.addr[i],s.d[s.off[i]:s.off[i]+s.size[i]]) for i in range(7,18) if s.size[i] and i not in cl]
    def read32(s,a):
        for i in range(18):
            if s.size[i] and s.addr[i]<=a<s.addr[i]+s.size[i]:
                o=s.off[i]+a-s.addr[i]; return struct.unpack('>I',s.d[o:o+4])[0]
        return None
