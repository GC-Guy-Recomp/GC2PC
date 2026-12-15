"""N64 ROM reader for gc2pc's N64 recompiler: header, the Zelda-engine file table (dmadata), Yaz0, overlay relocations."""
import struct

def be32(b, o): return struct.unpack_from('>I', b, o)[0]

def yaz0(src):
    assert src[:4] == b'Yaz0', 'not Yaz0'
    size = be32(src, 4); dst = bytearray(size); s = 16; d = 0
    while d < size:
        code = src[s]; s += 1
        for bit in range(8):
            if d >= size: break
            if code & (0x80 >> bit):
                dst[d] = src[s]; d += 1; s += 1
            else:
                b1 = src[s]; b2 = src[s+1]; s += 2
                dist = ((b1 & 0xF) << 8 | b2) + 1
                n = b1 >> 4
                if n == 0: n = src[s] + 0x12; s += 1
                else: n += 2
                p = d - dist
                for _ in range(n):
                    dst[d] = dst[p]; d += 1; p += 1
    return bytes(dst)

class Rom:
    def __init__(self, data):
        if be32(data, 0) == 0x37804012:   # byte-swapped (v64)
            data = bytes(b for i in range(0, len(data), 2) for b in (data[i+1], data[i]))
        assert be32(data, 0) == 0x80371240, 'not an N64 ROM (z64)'
        self.d = data
        self.entry = be32(data, 8)
        self.title = data[0x20:0x34].decode('ascii', 'replace').strip()
        self.code = data[0x3B:0x3F].decode('ascii', 'replace')
        self.files = self.find_filetable()

    def find_filetable(self):
        """Zelda-engine ROMs list every file as (vromStart, vromEnd, romStart, romEnd); entry 0 is the ROM header block."""
        d = self.d
        for i in range(0, min(len(d), 0x100000), 16):
            if be32(d, i) != 0 or be32(d, i+8) != 0 or be32(d, i+12) != 0: continue
            e0 = be32(d, i+4)
            if not (0x1000 <= e0 <= 0x2000): continue
            if be32(d, i+16) != e0: continue
            files = []; o = i
            while o + 16 <= len(d):
                vs, ve, ps, pe = struct.unpack_from('>4I', d, o)
                if ve == 0 and vs == 0 and o != i: break
                files.append((vs, ve, ps, pe)); o += 16
            if len(files) > 8: return files
        return []

    def file(self, k):
        vs, ve, ps, pe = self.files[k]
        if ps == 0xFFFFFFFF: return None
        if pe == 0: return self.d[ps:ps + (ve - vs)]
        return yaz0(self.d[ps:pe])

def overlay_relocs(f):
    """Zelda-engine overlay: the last word is the distance from the file's end back to the relocation header
    {text, data, rodata, bss sizes, count, entries}.  Returns (sizes, relocs) or None."""
    if len(f) < 0x20: return None
    off = be32(f, len(f) - 4)
    if off == 0 or off > len(f) or off & 3: return None
    h = len(f) - off
    t, dsz, r, b, n = struct.unpack_from('>5I', f, h)
    if t + dsz + r != h or t == 0 or t & 3: return None
    if h + 20 + n * 4 > len(f): return None
    rel = struct.unpack_from('>%dI' % n, f, h + 20)
    return (t, dsz, r, b), rel
