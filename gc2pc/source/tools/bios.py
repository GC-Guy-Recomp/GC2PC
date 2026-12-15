"""gc2pc: turn the user's own GameCube boot ROM (BIOS dump, e.g. gc-ntsc-12.bin) into a disc folder that gc2pc converts like a game:
the GameCube menu launcher (T99z58).

    python bios.py <bios.bin> <out folder>

1. The boot ROM is scrambled from 0x100 to 0x1B0000; it is unscrambled with the published bit-stream algorithm (own code).
2. Its menu program (BS2) is at ROM offset 0x820 and runs at 0x81300000.  Its sections come from its own start-up tables (the
   ROM-copy table and the zero-fill table its __init_data reads), found by looking at the addresses its start code loads.
3. The program is written as <out>/sys/main.dol, with a small <out>/sys/boot.bin (ID GIPL01, "GameCube Menu"), an empty
   <out>/files and the marker <out>/sys/gc2pc_empty_drive (the runtime then starts with an empty disc drive: launcher mode).

Nothing from the ROM is kept except in <out> on the user's own computer.  Exit code 0 = done, 1 = not a GameCube boot ROM.
"""
import os
import re
import struct
import sys

BASE, ROMOFF = 0x81300000, 0x820
SCRAMBLED = (0x100, 0x1AFE00)


def descramble(data, start, size):
    t, u, v, x = 0x2953, 0xd9c2, 0x3ff1, 1
    acc = nacc = 0
    it, end = start, start + size
    while it < end:
        t0 = t & 1; t1 = (t >> 1) & 1; u0 = u & 1; u1 = (u >> 1) & 1; v0 = v & 1
        x ^= t1 ^ v0
        x ^= (u0 | u1)
        x ^= (t0 ^ u1 ^ v0) & (t0 ^ u0)
        if t0 == u0:
            v >>= 1
            if v0: v ^= 0xb3d0
        if t0 == 0:
            u >>= 1
            if u0: u ^= 0xfb10
        t >>= 1
        if t0: t ^= 0xa740
        nacc += 1
        acc = ((acc << 1) | x) & 0xff
        if nacc == 8:
            data[it] ^= acc
            it += 1
            nacc = 0
    return data


def main():
    if len(sys.argv) != 3:
        print(__doc__); return 2
    src, out = sys.argv[1], sys.argv[2]
    d = bytearray(open(src, 'rb').read())
    if len(d) < ROMOFF + 0x1000 or len(d) > 0x200000:
        print(f"bios: {src} is not a GameCube boot ROM (size {len(d)})"); return 1
    descramble(d, SCRAMBLED[0], min(SCRAMBLED[1], len(d) - SCRAMBLED[0]))
    m = re.search(rb'(NTSC|MPAL|PAL) +Revision [0-9.]+', bytes(d[:0x200000]))
    name = ' '.join(m.group(0).decode('ascii').split()) if m else 'GameCube boot ROM'
    if not m and d.find(b'Dolphin OS $Revision: 36') > 0:
        # NTSC 1.0 (the first boot ROM): its SDK is older than any gc2pc knows; the converter names its disc functions one place
        # off and it stops before the menu.  Not usable yet.
        print(f"bios: {src} is the NTSC 1.0 BIOS, which gc2pc cannot use yet. Use an NTSC 1.1 / 1.2 or PAL BIOS file."); return 1
    hi_lim = BASE + (len(d) - ROMOFF)

    def ok(a): return BASE <= a < hi_lim

    def r32(a): o = a - BASE + ROMOFF; return struct.unpack('>I', d[o:o + 4])[0]

    def blob(a, n): o = a - BASE + ROMOFF; return bytes(d[o:o + n])

    if r32(BASE) >> 26 != 18:   # crt0 starts with a branch
        print(f"bios: {src}: no menu program at 0x820 (not a GameCube boot ROM?)"); return 1
    # addresses the start code builds with lis + addi/ori (any register)
    vals = []
    for a in range(BASE, BASE + 0x600, 4):
        w = r32(a)
        if w >> 26 == 15 and (w >> 16) & 31 == 0:
            rd, hi = (w >> 21) & 31, w & 0xffff
            for k in range(1, 4):
                w2 = r32(a + 4 * k)
                if w2 >> 26 in (14, 24) and (w2 >> 16) & 31 == rd:
                    lo = w2 & 0xffff
                    if w2 >> 26 == 14: lo = struct.unpack('>h', struct.pack('>H', lo))[0]
                    vals.append(((hi << 16) + lo) & 0xffffffff)
                    break
    rom = bss = None
    for t in vals:
        if not ok(t): continue
        n, a = 0, t   # ROM-copy table: (rom, ram, size) with rom == ram (the program runs where it is loaded), ends with size 0
        while n < 32 and ok(a + 12) and r32(a + 8) and r32(a) == r32(a + 4) and ok(r32(a)): n += 1; a += 12
        if rom is None and n >= 3 and r32(a + 8) == 0: rom = (t, n); continue
        n, a = 0, t   # zero-fill table: (address, size), ends with size 0
        while n < 32 and ok(a + 8) and r32(a + 4) and r32(a) != r32(a + 4) and BASE <= r32(a) < 0x81800000 and r32(a + 4) < 0x400000: n += 1; a += 8
        if bss is None and n >= 1 and r32(a + 4) == 0: bss = (t, n)
    if not rom or not bss:
        print(f"bios: {src} ({name}): the menu program's section tables were not found"); return 1
    secs = [(r32(rom[0] + 12 * i + 4), r32(rom[0] + 12 * i + 8)) for i in range(rom[1])]
    zero = [(r32(bss[0] + 8 * i), r32(bss[0] + 8 * i + 4)) for i in range(bss[1])]
    text, data = secs[:2], secs[2:]   # .init and .text come first (the SDK's link order), then ctors, dtors, rodata, data, sdata, sdata2
    if len(data) > 11:
        print(f"bios: {src}: {len(data)} data sections (a DOL holds 11)"); return 1
    bss_lo = min(a for a, _ in zero); bss_hi = max(a + n for a, n in zero)
    hdr = bytearray(0x100); body = bytearray(); off = 0x100
    for kind, lst in (('t', text), ('d', data)):
        for i, (a, n) in enumerate(lst):
            raw = blob(a, n); pad = (-len(raw)) % 32
            struct.pack_into('>I', hdr, (0 if kind == 't' else 0x1c) + 4 * i, off)
            struct.pack_into('>I', hdr, (0x48 if kind == 't' else 0x64) + 4 * i, a)
            struct.pack_into('>I', hdr, (0x90 if kind == 't' else 0xac) + 4 * i, n)
            body += raw + b'\0' * pad; off += len(raw) + pad
    struct.pack_into('>III', hdr, 0xd8, bss_lo, bss_hi - bss_lo, BASE)
    os.makedirs(os.path.join(out, 'sys'), exist_ok=True); os.makedirs(os.path.join(out, 'files'), exist_ok=True)
    open(os.path.join(out, 'sys', 'main.dol'), 'wb').write(hdr + body)
    boot = bytearray(0x440); boot[0:6] = b'GIPL01'; struct.pack_into('>I', boot, 0x1c, 0xC2339F3D)
    title = b'GameCube Menu'; boot[0x20:0x20 + len(title)] = title
    open(os.path.join(out, 'sys', 'boot.bin'), 'wb').write(boot)
    open(os.path.join(out, 'sys', 'gc2pc_empty_drive'), 'wb').write(b'gc2pc: this disc folder is the GameCube menu launcher (the drive starts empty)\n')
    open(os.path.join(out, 'sys', 'bios_version.txt'), 'w').write(name + '\n')
    print(f"bios: {name}: menu program {len(text)} code + {len(data)} data sections, zero-filled {bss_lo:08x}-{bss_hi:08x} -> {out}")
    return 0


if __name__ == '__main__':
    sys.exit(main())
