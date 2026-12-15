#!/usr/bin/env python3
"""Extract a GameCube disc image (.iso / .gcm) into sys/ and files/ folders.  Usage: gcm_extract.py <image> <outdir>"""
import os, struct, sys

def u32(b, o): return struct.unpack(">I", b[o:o + 4])[0]

def extract(img, out):
    with open(img, "rb") as f:
        hdr = f.read(0x440)
        if len(hdr) < 0x440 or hdr[0x1c:0x20] != b"\xc2\x33\x9f\x3d":
            raise SystemExit("not a raw GameCube disc image (expected .iso/.gcm). For .rvz/.ciso/.gcz convert it to ISO first "
                             "(Dolphin: right-click the game > Convert File).")
        dol_off, fst_off, fst_size = u32(hdr, 0x420), u32(hdr, 0x424), u32(hdr, 0x428)
        sysd = os.path.join(out, "sys"); os.makedirs(sysd, exist_ok=True)
        f.seek(0); open(os.path.join(sysd, "boot.bin"), "wb").write(f.read(0x440))
        f.seek(0x440); open(os.path.join(sysd, "bi2.bin"), "wb").write(f.read(0x2000))
        f.seek(0x2440); head = f.read(0x20); size = u32(head, 0x14) + u32(head, 0x18)
        f.seek(0x2440); open(os.path.join(sysd, "apploader.img"), "wb").write(f.read(0x20 + size))
        f.seek(fst_off); fst = f.read(fst_size); open(os.path.join(sysd, "fst.bin"), "wb").write(fst)
        # DOL size from its header
        f.seek(dol_off); dh = f.read(0x100)
        dsize = max((u32(dh, 0x00 + i * 4) + u32(dh, 0x90 + i * 4) for i in range(18) if u32(dh, 0x90 + i * 4)), default=0x100)
        f.seek(dol_off); open(os.path.join(sysd, "main.dol"), "wb").write(f.read(dsize))
        n = u32(fst, 8); names = fst[n * 12:]
        def name(o):
            e = names.index(b"\0", o); return names[o:e].decode("shift_jis", "replace")
        filesd = os.path.join(out, "files"); os.makedirs(filesd, exist_ok=True)
        def walk(i, path, end):
            while i < end:
                e = fst[i * 12:i * 12 + 12]; isdir = e[0]; no = int.from_bytes(e[1:4], "big"); a, b = u32(e, 4), u32(e, 8)
                if isdir:
                    p = os.path.join(path, name(no)); os.makedirs(p, exist_ok=True); walk(i + 1, p, b); i = b
                else:
                    p = os.path.join(path, name(no)); f.seek(a)
                    with open(p, "wb") as o:
                        left = b
                        while left:
                            c = f.read(min(left, 1 << 22)); o.write(c); left -= len(c)
                    i += 1
        walk(1, filesd, n)

if __name__ == "__main__":
    if len(sys.argv) != 3: raise SystemExit(__doc__)
    extract(sys.argv[1], sys.argv[2]); print("extracted to", sys.argv[2])
