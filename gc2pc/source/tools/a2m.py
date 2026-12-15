"""T99m: code modules inside A2M (Artificial Mind and Movement) resource packages (Ed, Edd n Eddy: The Mis-Edventures, files/eee/*/*.gc).

A package is loaded whole into memory by the game, which then links the code module inside it itself.  Everything the converter needs
is in the file, so the module is translated ahead of time like a .rel module; nothing is captured at run time and nothing is guessed.

Package layout (checked against eee/*.gc and against copies of loaded packages saved by earlier runs):
  0x000  header (version 03 01 04 24, name, "Build")
  0x040  table of 256 x (u32 count, s32 offset) by resource type; offset -1 = none
  ...    resources, each:  abababab 03010424 00000000 <u32 id: type<<24 | n> <name, 16 bytes> ... efefefef pad, body at +0x40
Type 0x26 is the code module.  Its body (the module descriptor, all offsets from the descriptor):
  +0x00 link word (written by the game)     +0x04 image size        +0x08 image offset (0x40)   +0x0c (unused here)
  +0x10 symbol table offset                 +0x14 import count      +0x18 import table offset   +0x1c relocation count
  +0x20 relocation table offset             +0x24 import name strings
Symbol table: one u32 per symbol, its offset from the image start.  Imports (the import table lists their symbol numbers) are
resolved by name by the game's loader.
Relocations: 12 bytes each, u16 type, u16 symbol, u32 offset from the image start, u32 addend; with S = image address + symbol offset:
  1 = ADDR32 (S+A)   2 = ADDR16_LO   3 = ADDR16_HA   4 = REL24 (S+A-P, the branch)   5 = REL32 (S+A-P)
All 6,089 relocations of mainmenu.gc give exactly the values in the copy of that package the game had loaded at 80cdeb80.
"""
import struct, hashlib

MAGIC = b'\xab\xab\xab\xab\x03\x01\x04\x24'


def is_package(d):
    return len(d) >= 0x840 and d[0:4] == b'\x03\x01\x04\x24'


def modules(d):
    """the code modules in package bytes d: list of dicts (name, desc, img, size, sym, imports, relocs)"""
    out = []
    if not is_package(d): return out
    i = d.find(MAGIC)
    while i >= 0:
        if i + 0x40 > len(d): break   # a resource header cut off at the end (the staged copy ends after the module's names)
        rid = struct.unpack('>I', d[i + 12:i + 16])[0]
        if rid >> 24 == 0x26 and i + 0x40 + 0x28 <= len(d):
            M = i + 0x40
            f = struct.unpack('>10I', d[M:M + 40])
            size, imo, symo, nimp, impo, nrel, relo, nameo = f[1], f[2], f[4], f[5], f[6], f[7], f[8], f[9]
            ok = (imo == 0x40 and symo == imo + size and impo >= symo and (impo - symo) % 4 == 0 and relo == impo + 4 * nimp
                  and nameo >= relo + 12 * nrel and M + nameo <= len(d) and size > 0 and nrel < 0x100000)
            if ok:
                nsym = (impo - symo) // 4
                sym = list(struct.unpack('>%dI' % nsym, d[M + symo:M + symo + 4 * nsym]))
                imports = [x & 0xffff for x in struct.unpack('>%dI' % nimp, d[M + impo:M + impo + 4 * nimp])]
                names = d[M + nameo:].split(b'\0')[:nimp]
                relocs = [struct.unpack('>HHII', d[M + relo + 12 * k:M + relo + 12 * k + 12]) for k in range(nrel)]
                name = d[i + 16:i + 32].split(b'\0')[0].decode('latin-1')
                out.append(dict(name=name, rid=rid, desc=M, img=M + imo, size=size, sym=sym, imports=imports,
                                import_names=[n.decode('latin-1') for n in names], relocs=relocs, pkg_off=i))
        i = d.find(MAGIC, i + 8)
    return out


def link_at(d, m, B):
    """the module image linked at build address B (as the game would link it there), plus what the lifter needs:
    returns (image bytes, sites) with sites = {address: (type, symbol)} for every relocated place in the image.
    Imports stay unresolved (the game resolves them by name); their calls are made absolute calls to 0 here, so the
    function finder does not take the call site for a function."""
    img = bytearray(d[m['img']:m['img'] + m['size']]); sym = m['sym']; imp = set(m['imports']); sites = {}
    for t, s, off, add in m['relocs']:
        if off + 4 > len(img) and t in (1, 4, 5): continue
        P = B + off; local = s < len(sym) and s not in imp
        sites[P] = (t, s)
        if not local:
            if t == 4:
                w = struct.unpack('>I', img[off:off + 4])[0]
                img[off:off + 4] = struct.pack('>I', (w & 0xfc000001) | 2)   # ba/bla 0
            continue
        v = (B + sym[s] + add) & 0xffffffff
        if t == 1: img[off:off + 4] = struct.pack('>I', v)
        elif t == 2: img[off:off + 2] = struct.pack('>H', v & 0xffff)
        elif t == 3: img[off:off + 2] = struct.pack('>H', ((v + 0x8000) >> 16) & 0xffff)
        elif t == 4:
            w = struct.unpack('>I', img[off:off + 4])[0]
            img[off:off + 4] = struct.pack('>I', (w & 0xfc000003) | ((v - P) & 0x3fffffc))
        elif t == 5: img[off:off + 4] = struct.pack('>I', (v - P) & 0xffffffff)
    return img, sites


def targets(m, B):
    """addresses inside the image that the game's own relocations point at (B-based): data pointers (types 1/5) and
    lis/addi pairs (3/2) to local symbols"""
    sym = m['sym']; imp = set(m['imports']); out = set()
    for t, s, off, add in m['relocs']:
        if s >= len(sym) or s in imp: continue
        v = sym[s] + add
        if 0 <= v < m['size'] and v & 3 == 0: out.add((t, B + v))
    return out


def key(d, m):
    """identity of a module image: its bytes with every relocated place blanked (the same module in two packages is one)"""
    img = bytearray(d[m['img']:m['img'] + m['size']])
    for t, s, off, add in m['relocs']:
        if t in (1, 4, 5) and off + 4 <= len(img): img[off:off + 4] = b'\0\0\0\0'
        elif t in (2, 3) and off + 2 <= len(img): img[off:off + 2] = b'\0\0'
    return hashlib.sha1(bytes(img)).hexdigest()
