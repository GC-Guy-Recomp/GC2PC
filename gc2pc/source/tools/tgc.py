"""T99z11 gc2pc_tgc: a .tgc file is a whole GameCube disc inside a disc file (The Legend of Zelda: Collector's Edition keeps each of
its games in one; other compilations and demo discs use the same SDK format).  This unpacks one into the layout the converter reads
for a disc (sys/boot.bin, bi2.bin, apploader.img, main.dol, fst.bin and files/...), so each program inside can be translated like
a game of its own.  Nothing here is looked up by game.

TGC header (big-endian words): 0 magic 0xAE0F38A2, 2 offset of the inner disc header (boot.bin + bi2.bin), 3 apploader offset,
4 FST offset, 5 FST size, 6 FST max size, 7 DOL offset, 8 DOL size, 9 where the file area starts in the .tgc, 10 file area size,
11 banner offset, 12 banner size, 13 the file area's start as the FST counts it (FST offset - word 13 + word 9 = place in the .tgc).
"""
import os, struct, sys

MAGIC = 0xAE0F38A2


def is_tgc(head):
    return len(head) >= 64 and struct.unpack('>I', head[:4])[0] == MAGIC


def header(t):
    return struct.unpack('>16I', t[:64])


def dol_size(d):
    off = struct.unpack('>18I', d[:72]); sz = struct.unpack('>18I', d[0x90:0xd8])
    return max((off[i] + sz[i] for i in range(18) if sz[i]), default=0)


def fst_entries(f):
    n = struct.unpack('>I', f[8:12])[0]; st = n * 12; out = []
    for i in range(n):
        fl = f[i * 12]; no = int.from_bytes(f[i * 12 + 1:i * 12 + 4], 'big'); a, b = struct.unpack('>II', f[i * 12 + 4:i * 12 + 12])
        nm = '' if i == 0 else f[st + no:f.index(b'\0', st + no)].decode('latin-1')
        out.append((fl, nm, a, b))
    return out


def unpack(tgc_path, out, log=print):
    """write the disc inside tgc_path to out/ (sys/, files/); returns the inner game id or None"""
    t = open(tgc_path, 'rb').read()
    if not is_tgc(t): return None
    h = header(t)
    hdr, app, fo, fs, dolo, dols, area, shift = h[2], h[3], h[4], h[5], h[7], h[8], h[9], h[13]
    os.makedirs(os.path.join(out, 'sys'), exist_ok=True); os.makedirs(os.path.join(out, 'files'), exist_ok=True)
    open(os.path.join(out, 'sys', 'boot.bin'), 'wb').write(t[hdr:hdr + 0x440])
    open(os.path.join(out, 'sys', 'bi2.bin'), 'wb').write(t[hdr + 0x440:hdr + 0x2440])
    if app:
        asz = 0x20 + struct.unpack('>I', t[app + 0x14:app + 0x18])[0] + struct.unpack('>I', t[app + 0x18:app + 0x1c])[0]
        if fo > app: asz = min(asz, fo - app)
        open(os.path.join(out, 'sys', 'apploader.img'), 'wb').write(t[app:app + asz])
    dol = t[dolo:dolo + dols]; open(os.path.join(out, 'sys', 'main.dol'), 'wb').write(dol)
    f = t[fo:fo + fs]
    # the FST as a plain disc would hold it: file offsets made relative to the start of the unpacked image is not needed by the
    # converter (it reads files/ by path); keep the TGC's own numbers so the runtime can map them back (word 13 / word 9)
    open(os.path.join(out, 'sys', 'fst.bin'), 'wb').write(f)
    ents = fst_entries(f); stack = [(len(ents), '')]; nfiles = 0
    for i, (fl, nm, a, b) in enumerate(ents):
        if i == 0: continue
        while stack and i >= stack[-1][0]: stack.pop()
        base = stack[-1][1] if stack else ''
        p = os.path.join(base, nm) if base else nm
        if fl:
            os.makedirs(os.path.join(out, 'files', p), exist_ok=True); stack.append((b, p))
        else:
            src = a - shift + area
            if 0 <= src and src + b <= len(t):
                d = os.path.join(out, 'files', os.path.dirname(p)); os.makedirs(d, exist_ok=True)
                open(os.path.join(out, 'files', p), 'wb').write(t[src:src + b]); nfiles += 1
            else:
                log(f'note: {os.path.basename(tgc_path)}: file {p} lies outside the .tgc ({src:#x}+{b:#x}): skipped')
    gid = t[hdr:hdr + 6].decode('ascii', 'replace')
    log(f'note: {os.path.basename(tgc_path)}: disc {gid} inside, program {len(dol)} bytes, {nfiles} file(s)')
    return gid


if __name__ == '__main__':
    print(unpack(sys.argv[1], sys.argv[2]))
