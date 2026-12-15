#!/usr/bin/env python3
"""gc2pc: translate YOUR OWN extracted GameCube disc into C source + a game image, entirely on your machine.

usage: translate.py --game <extracted disc dir (sys/ + files/)> --out <dir> [--decomp <dir>] [--ref <dol> <provider>]...
  --decomp  clone of this game's own decomp project, when one describes this exact disc (optional: exact function names)
Every game is converted on its own: no other disc is read and nothing is looked up by game ID (T79).
Outputs: <out>/funcs_*.c, func_table.c, modules.c, protos.h, hle_stubs.c and <out>/ttyd.img (the translated image)."""
import argparse, os, sys, shutil, glob, time, struct, subprocess, importlib.util, hashlib, re
HERE = os.path.dirname(os.path.abspath(__file__)); ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE); sys.path.insert(0, os.path.join(ROOT, 'recomp'))


def fst_rels(disc):
    """plain .rel modules listed on the disc"""
    out = []
    for p in glob.glob(os.path.join(disc, 'files', '**', '*.rel'), recursive=True): out.append(p)
    return sorted(out)


def lzss_decode(src, size):
    """Okumura LZSS (4 KB ring, 18-byte matches, ring filled with 0, writes start at 0xFEE): the Genius Sonority archives"""
    N, F = 4096, 18; ring = bytearray(N); r = N - F; out = bytearray(); i = 0; flags = 0; n = len(src)
    while len(out) < size and i < n:
        flags >>= 1
        if not flags & 0x100: flags = src[i] | 0xff00; i += 1
        if flags & 1:
            if i >= n: break
            ch = src[i]; i += 1; out.append(ch); ring[r] = ch; r = (r + 1) & (N - 1)
        else:
            if i + 1 >= n: break
            a, b = src[i], src[i + 1]; i += 2
            pos = a | ((b & 0xf0) << 4)
            for k in range((b & 0x0f) + 3):
                ch = ring[(pos + k) & (N - 1)]; out.append(ch); ring[r] = ch; r = (r + 1) & (N - 1)
    return bytes(out[:size])


def is_rel(b):
    if len(b) < 0x40: return False
    mid, nxt, prv, nsec, soff, _, _, ver = struct.unpack('>8I', b[:32])
    return 1 <= ver <= 3 and 2 <= nsec <= 40 and soff in (0x40, 0x48, 0x4c) and nxt == 0 and prv == 0 and 0 < mid < 0x10000


def bitlz_decode(src, limit, lb_bits=11, len_bits=4):
    """LZ bit stream read as big-endian 32-bit words from the low bit upward: 1 + 8 bits = a literal byte,
    0 + lookback + length = copy length+2 bytes from that far back.  Decodes up to limit bytes; stops at bad data."""
    out = bytearray(); pos = 0; buf = 0; nbits = 0; n = len(src)
    def bits(k):
        nonlocal pos, buf, nbits
        if k <= nbits:
            v = buf & ((1 << k) - 1); buf >>= k; nbits -= k; return v
        if pos >= n: raise EOFError
        w = int.from_bytes(src[pos:pos + 4].ljust(4, b'\0'), 'big'); pos += 4
        need = k - nbits; v = buf << need; nbits = 32 - need
        v |= w & (0xffffffff >> nbits); buf = w >> need
        return v
    try:
        while len(out) < limit:
            if bits(1): out.append(bits(8))
            else:
                back = bits(lb_bits); ln = bits(len_bits) + 2
                if back >= len(out): break
                for _ in range(ln): out.append(out[-1 - back])
    except EOFError: pass
    return bytes(out[:limit])


def rel_size(b):
    """length of a REL module from its own tables (sections, import table, relocation lists), or 0 if they do not hold together"""
    try:
        nsec, soff = struct.unpack('>II', b[0x0c:0x14]); reloff, impoff, impsize = struct.unpack('>III', b[0x24:0x30])
        end = max(soff + nsec * 8, impoff + impsize)
        for i in range(nsec):
            o, sz = struct.unpack('>II', b[soff + i * 8:soff + i * 8 + 8])
            if o & ~3: end = max(end, (o & ~3) + sz)
        if not (0 < impsize <= 0x400 and impsize % 8 == 0 and impoff + impsize <= len(b)): return 0
        for i in range(0, impsize, 8):
            p = struct.unpack('>I', b[impoff + i + 4:impoff + i + 8])[0]
            while True:
                if p + 8 > len(b): return 0
                if b[p + 2] == 203: p += 8; break      # R_DOLPHIN_END
                p += 8
            end = max(end, p)
        return end if end <= len(b) else 0
    except (struct.error, IndexError): return 0


def bitlz_rels(disc, stage):
    """code modules stored in that LZ bit stream at sector (0x800) boundaries inside a data file, with no file name or
    table to find them by (Mario Superstar Baseball keeps its three modules in aaaa.dat): every sector start of the
    disc's smaller data files whose stream begins like a REL header is decoded and kept when the module's own tables
    hold together.  Found by content, for any game."""
    skip = ('.rel', '.thp', '.adp', '.dsp', '.ast', '.afc', '.hps', '.bnr', '.h4m', '.bik', '.sfd', '.str', '.pcm', '.txt', '.ini', '.map', '.dol', '.elf', '.fsys', '.szs', '.arc', '.tpl')
    seen = set(); out = []
    for p in sorted(glob.glob(os.path.join(disc, 'files', '**', '*'), recursive=True)):
        try:
            if not os.path.isfile(p) or p.lower().endswith(skip) or not (0x1000 <= os.path.getsize(p) <= 64 << 20): continue
            d = open(p, 'rb').read()
        except OSError: continue
        for o in range(0, len(d) - 0x40, 0x800):
            # a module id below 0x10000 starts with a zero byte: literal bit 1 + eight 0 bits in the first word's low bits
            if d[o + 3] != 1 or d[o + 2] & 1: continue
            if not is_rel(bitlz_decode(d[o:o + 0x80], 0x40)): continue
            b = bitlz_decode(d[o:o + (8 << 20)], 12 << 20); n = rel_size(b)
            mid = struct.unpack('>I', b[:4])[0]
            if not n or mid in seen: continue
            seen.add(mid)
            dst = os.path.join(stage, f'{os.path.splitext(os.path.basename(p))[0]}_{mid:04d}.rel'); open(dst, 'wb').write(b[:n]); out.append(dst)
    return out


def archive_rels(disc, stage):
    """code modules (.rel) stored LZSS-compressed inside .fsys archives (Pokemon Colosseum / XD keep theirs in
    common.fsys): each 'LZSS' block whose start decodes to a REL header is unpacked into the stage folder"""
    seen = set(); out = []
    for p in sorted(glob.glob(os.path.join(disc, 'files', '**', '*.fsys'), recursive=True)):
        try: d = open(p, 'rb').read()
        except OSError: continue
        if d[:4] != b'FSYS': continue
        o = 0
        while True:
            o = d.find(b'LZSS', o)
            if o < 0: break
            us, cs = struct.unpack('>II', d[o + 4:o + 12]); o += 4
            if not (0x40 <= us < 0x1000000 and 16 < cs <= len(d) - o + 4): continue
            if not is_rel(lzss_decode(d[o + 12:o + 12 + 0x60], 0x40)): continue
            b = lzss_decode(d[o + 12:o - 4 + cs], us); mid = struct.unpack('>I', b[:4])[0]
            if len(b) != us or mid in seen: continue
            seen.add(mid); q = os.path.join(stage, f"fsys-{os.path.splitext(os.path.basename(p))[0]}_{mid}.rel")
            open(q, 'wb').write(b); out.append(q)
    return out


def rarc_rels(disc, stage):
    """code modules stored inside a RARC archive (Wind Waker: files/RELS.arc holds 180 of its ~410 d_a_*.rel, each Yaz0
    compressed; the rest are loose files in files/rels): every .rel entry that decodes to a REL header is written to the
    stage folder under its own name"""
    out = []
    for p in sorted(glob.glob(os.path.join(disc, 'files', '**', '*'), recursive=True)):
        if not os.path.isfile(p) or os.path.getsize(p) < 0x40: continue
        try:
            with open(p, 'rb') as f: h = f.read(4)
            if h == b'Yaz0' and 'rel' in os.path.basename(p).lower() and os.path.getsize(p) < 0x4000000: d = yaz0_decode(open(p, 'rb').read())
            elif h == b'RARC': d = open(p, 'rb').read()
            else: continue
            if d[:4] != b'RARC': continue
            base = 0x20; nd, doff, nf, foff, ssz, soff = struct.unpack('>6I', d[base:base + 24]); dataoff = struct.unpack('>I', d[12:16])[0]
            for i in range(nf):
                o = base + foff + i * 20
                fid, hv, tn, off, sz = struct.unpack('>HHIII', d[o:o + 16])
                nm = d[base + soff + (tn & 0xffffff):].split(b'\0')[0].decode('latin-1')
                if not nm.lower().endswith('.rel'): continue
                b = d[base + dataoff + off:base + dataoff + off + sz]
                if b[:4] == b'Yaz0': b = yaz0_decode(b)
                if not is_rel(b): continue
                q = os.path.join(stage, os.path.basename(nm)); open(q, 'wb').write(b); out.append(q)
        except Exception as e:
            print(f'note: {os.path.basename(p)}: archive scan failed: {e}')
    return out


def yaz0_decode(d):
    """Nintendo Yaz0 (.szs): 'Yaz0', u32 size, 8 reserved bytes, then groups of a flag byte and 8 literal / back-reference
    items (2 bytes: 4-bit length-2 and 12-bit distance-1; length 0 -> a third byte holds length-0x12)"""
    size = struct.unpack('>I', d[4:8])[0]; out = bytearray(size); i = 16; o = 0; n = len(d)
    while o < size and i < n:
        flags = d[i]; i += 1
        for bit in range(8):
            if o >= size or i >= n: break
            if flags & (0x80 >> bit):
                out[o] = d[i]; o += 1; i += 1
            else:
                b1, b2 = d[i], d[i + 1]; i += 2
                dist = ((b1 & 0x0f) << 8 | b2) + 1; ln = b1 >> 4
                if ln == 0: ln = d[i] + 0x12; i += 1
                else: ln += 2
                s0 = o - dist
                if dist >= ln: out[o:o + ln] = out[s0:s0 + ln]; o += ln
                else:
                    for k in range(ln): out[o] = out[s0 + k]; o += 1
    return bytes(out)


def yaz0_rels(disc, stage):
    """code modules shipped Yaz0-compressed (Animal Crossing: files/foresta.rel.szs): unpacked into the stage folder so
    they are translated like plain .rel files"""
    out = []
    for p in sorted(glob.glob(os.path.join(disc, 'files', '**', '*'), recursive=True)):
        if not os.path.isfile(p) or os.path.getsize(p) < 0x40: continue
        with open(p, 'rb') as f: h = f.read(16)
        if h[:4] != b'Yaz0': continue
        name = os.path.basename(p)
        if not (name.lower().endswith(('.rel.szs', '.rel.yaz0')) or '.rel' in name.lower()): continue
        b = yaz0_decode(open(p, 'rb').read())
        if not is_rel(b): continue
        q = os.path.join(stage, name.split('.')[0] + '.rel'); open(q, 'wb').write(b); out.append(q)
    return out


def embedded_rels(disc, stage):
    """T99s: code modules stored as they are (not compressed) inside the game's own archive files, under any name (Yu-Gi-Oh!
    The Falsebound Kingdom keeps 233 modules in effect/B_MODULE.MRG and Z_MODULE.MRG).  Every disc file is searched for a REL
    header at a 4-byte boundary (module id, no next/prev link, 2..40 sections, section table right after the header, version
    1..3); a hit is kept when the module's own tables hold together (rel_size).  A module already staged (same bytes) or a
    module id already staged is not added again.  Found by content, for any game.  Off-switch: GC2PC_NO_EMBEDREL=1."""
    if os.environ.get('GC2PC_NO_EMBEDREL'): return []
    skip = ('.rel', '.thp', '.adp', '.dsp', '.ast', '.afc', '.hps', '.h4m', '.bik', '.sfd', '.pcm', '.mpg', '.mp3', '.bnr', '.dol')
    have = set(); ids = set()
    for r in glob.glob(os.path.join(stage, '*.rel')):
        b = open(r, 'rb').read(); have.add(hashlib.sha1(b).hexdigest())
        if len(b) >= 4: ids.add(struct.unpack('>I', b[:4])[0])
    pat = re.compile(rb'\x00\x00\x00[\x02-\x28]\x00\x00\x00[\x40\x48\x4c]')
    out = []
    for root, _, fs in os.walk(os.path.join(disc, 'files')):
        for fn in sorted(fs):
            if fn.lower().endswith(skip): continue
            p = os.path.join(root, fn)
            try: d = open(p, 'rb').read()
            except OSError: continue
            for m in pat.finditer(d):
                o = m.start() - 0x0c
                if o < 0 or o & 3: continue
                h = d[o:o + 0x40]
                if len(h) < 0x40: continue
                mid, nxt, prv = struct.unpack('>III', h[:12]); ver = struct.unpack('>I', h[0x1c:0x20])[0]
                if not (0 < mid < 0x10000 and nxt == 0 and prv == 0 and 1 <= ver <= 3) or mid in ids: continue
                n = rel_size(d[o:o + (16 << 20)])
                if not n: continue
                nsec, soff = struct.unpack('>II', d[o + 0x0c:o + 0x14])
                if not any(struct.unpack('>II', d[o + soff + 8 * k:o + soff + 8 * k + 8])[0] & 1 and struct.unpack('>II', d[o + soff + 8 * k:o + soff + 8 * k + 8])[1] for k in range(nsec)): continue   # no code section
                b = d[o:o + n]; sh = hashlib.sha1(b).hexdigest()
                if sh in have: continue
                have.add(sh); ids.add(mid)
                rel = os.path.relpath(p, os.path.join(disc, 'files')).replace(os.sep, '_').replace('.', '_')
                q = os.path.join(stage, f'emb_{rel}_{o:x}.rel'); open(q, 'wb').write(b); out.append(q)
    return out


def a2m_packages(disc, stage):
    """T99m: code modules inside the game's own resource packages (A2M: Ed, Edd n Eddy, files/eee/*/*.gc; tools/a2m.py).  For each
    package that holds one, the package header and the module's resource are written to the stage folder as <name>.a2m, and
    link.py translates the module ahead of time.  GC2PC_NO_A2M=1: off."""
    import a2m
    out = []
    if os.environ.get('GC2PC_NO_A2M'): return out
    for p in sorted(glob.glob(os.path.join(disc, 'files', '**', '*'), recursive=True)):
        if not os.path.isfile(p) or os.path.getsize(p) < 0x900: continue
        with open(p, 'rb') as fh:
            if fh.read(4) != b'\x03\x01\x04\x24': continue
        d = open(p, 'rb').read()
        for m in a2m.modules(d):
            end = m['desc'] + struct.unpack('>I', d[m['desc'] + 0x24:m['desc'] + 0x28])[0] + 4096
            blob = d[:0x840] + d[m['pkg_off']:min(len(d), end)]
            rel = os.path.relpath(p, os.path.join(disc, 'files')).replace(os.sep, '_').replace('.', '_')
            q = os.path.join(stage, f'{rel}_{m["name"]}.a2m'); open(q, 'wb').write(blob); out.append(q)
    return out


def map_matches_dol(mp, dolpath):
    """a CodeWarrior linker map describes this main.dol when its Memory map lists .init and .text at the DOL's code
    section addresses with the same sizes (the DOL rounds sizes up to 32 bytes)"""
    import re
    try: txt = open(mp, 'r', errors='replace').read()
    except OSError: return False
    i = txt.find('Memory map:')
    if i < 0: return False
    secs = {}
    for m in re.finditer(r'^\s*(\.init|\.text)\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})', txt[i:], re.M): secs[m.group(1)] = (int(m.group(2), 16), int(m.group(3), 16))
    if '.text' not in secs: return False
    d = open(dolpath, 'rb').read(0x100)
    addr = struct.unpack('>7I', d[72:100]); size = struct.unpack('>7I', d[144:172])
    code = {a: z for a, z in zip(addr, size) if z}
    return all(a in code and 0 <= code[a] - z < 0x40 for a, z in secs.values())


def write_banner(disc, path):
    """files/opening.bnr (96x32 RGB5A3 tiles) -> banner.png, shown by the launcher"""
    import zlib
    b = open(os.path.join(disc, 'files', 'opening.bnr'), 'rb').read()
    if b[:4] not in (b'BNR1', b'BNR2'): raise ValueError('no BNR header')
    img = b[0x20:0x20 + 0x1800]; px = bytearray(96 * 32 * 4); i = 0
    for ty in range(0, 32, 4):
        for tx in range(0, 96, 4):
            for y in range(4):
                for x in range(4):
                    v = (img[i] << 8) | img[i + 1]; i += 2
                    if v & 0x8000: c = ((v >> 10 & 31) * 255 // 31, (v >> 5 & 31) * 255 // 31, (v & 31) * 255 // 31, 255)
                    else: c = ((v >> 8 & 15) * 17, (v >> 4 & 15) * 17, (v & 15) * 17, (v >> 12 & 7) * 255 // 7)
                    o = ((ty + y) * 96 + tx + x) * 4; px[o:o + 4] = bytes(c)
    raw = b''.join(b'\0' + bytes(px[r * 384:(r + 1) * 384]) for r in range(32))
    def chunk(t, d): return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    open(path, 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', 96, 32, 8, 6, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))


def decomp_configs(roots):
    """decomp-toolkit configs found under the given folders -> {sha1 of the main executable: config dir}.  Public decomp
    projects publish exact symbol maps (symbols.txt, splits.txt) for specific disc versions; build.sha1's first line is
    the checksum of that version's main.dol, so a config is only ever used for exactly the disc it describes."""
    out = {}
    for r in roots:
        for f in glob.glob(os.path.join(r, '*', 'config', '*', 'build.sha1')) + glob.glob(os.path.join(r, 'config', '*', 'build.sha1')):
            try: first = open(f).readline().split()
            except OSError: continue
            if len(first) >= 2 and first[1].lower().endswith('.dol') and os.path.exists(os.path.join(os.path.dirname(f), 'symbols.txt')):
                out.setdefault(first[0].lower(), os.path.dirname(f))
    return out


def sibling_names(stage, cfgdir, db, out):
    """T81: name this disc from the decomp project of another region of the same game.  True when the alignment carried
    over nearly everything (then the database and units.json are written); otherwise nothing is kept and the caller
    names the game from signatures and the reference profile like any other."""
    import build_db, units as _u
    print(f'[1/2] analysing functions (names carried over from this game\'s own decomp project, another region: {cfgdir})...')
    try: stats = build_db.main(stage, cfgdir, db, 'main.dol')
    except Exception as e:
        print('note: carrying the names over failed (%s): using signatures and the reference profile instead' % e); return False
    pcs, theirs, matched = (stats or {}).get('dol', (0, 0, 0))
    if not theirs or matched < 0.9 * theirs:
        print(f'note: only {matched} of {theirs} functions lined up with that region: using signatures and the reference profile instead'); return False
    _u.build(cfgdir, os.path.join(out, 'units.json'))
    return True


def sibling_config(roots, gid):
    """a decomp-toolkit config for another region / revision of this same game (the game code before the region letter is
    the same, e.g. G8MJ01 for G8ME01), or None.  Its functions are in the same order with nearly the same code, so its
    names can be carried over by alignment (build_db) - this game's own names, from this game's own project."""
    out = []
    for r in roots:
        for f in glob.glob(os.path.join(r, '*', 'config', '*', 'symbols.txt')) + glob.glob(os.path.join(r, 'config', '*', 'symbols.txt')):
            d = os.path.dirname(f); n = os.path.basename(d)
            if n[:3] == gid[:3] and os.path.exists(os.path.join(d, 'splits.txt')): out.append(d)
    return sorted(out)[0] if out else None


def sha1_of(path):
    import hashlib
    return hashlib.sha1(open(path, 'rb').read()).hexdigest()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--game', required=True); ap.add_argument('--out', required=True); ap.add_argument('--decomp')
    ap.add_argument('--ref', nargs=2, action='append', default=[], help='ignored since T79 (no conversion uses another disc)')
    ap.add_argument('--decomps', action='append', default=[], help='folder(s) holding decomp project clones (their config/<ID>/symbols.txt)')
    ap.add_argument('--as-program', type=int, default=0, help='T99z17: translate as program k of another disc (tools/programs.py)')
    a = ap.parse_args()
    disc = a.game
    if not os.path.exists(os.path.join(disc, 'sys', 'main.dol')):
        cand = [d for d in glob.glob(os.path.join(disc, '*')) if os.path.exists(os.path.join(d, 'sys', 'main.dol'))]
        if not cand: sys.exit(f'error: {disc} has no sys/main.dol (extract the disc with Dolphin: right-click > Properties > Filesystem > Extract Entire Disc)')
        disc = cand[0]
    gid = open(os.path.join(disc, 'sys', 'boot.bin'), 'rb').read(6).decode('ascii', 'replace')
    title = open(os.path.join(disc, 'sys', 'boot.bin'), 'rb').read(0x60)[0x20:].split(b'\0')[0].decode('latin-1').strip()
    print(f'game {gid}  "{title}"')
    out = os.path.abspath(a.out); stage = os.path.join(out, '_stage'); os.makedirs(stage, exist_ok=True)
    for old in glob.glob(os.path.join(stage, '*.rel')) + glob.glob(os.path.join(stage, '*.a2m')): os.remove(old)
    shutil.copyfile(os.path.join(disc, 'sys', 'main.dol'), os.path.join(stage, 'main.dol'))
    try:
        import selfpatch   # code the game's entry stub patches at start-up (THPS3 redirects `bl main` to a wrapper)
        selfpatch.apply(os.path.join(stage, 'main.dol'))
    except Exception as e: print('note: entry self-patch scan failed:', e)
    # code the game loaded at run time on an earlier run (the runtime saves it next to the extracted disc, see rt.c)
    odst = os.path.join(stage, 'overlays'); shutil.rmtree(odst, ignore_errors=True)
    osrc = os.path.join(disc, 'gc2pc_overlays')
    if os.path.isdir(osrc):
        os.makedirs(odst, exist_ok=True)
        for fn in os.listdir(osrc):
            if fn.startswith('ovl_') and fn.endswith('.bin') or fn == 'entries.txt' or fn.startswith('ld_') and fn[-4:] in ('.txt', '.bin'): shutil.copyfile(os.path.join(osrc, fn), os.path.join(odst, fn))
        print(f'run-time code from an earlier run: {len([f for f in os.listdir(odst) if f.startswith("ovl_")])} dump(s) in {osrc}')
        try:   # T99n: what the game's own routine was run on (tools/loaderreplay.py), from the disc files
            import loaderreplay
            nl = loaderreplay.stage_sources(disc, odst)
            if nl: print(f'code the game prepared with its own routine on an earlier run: {nl} record(s)')
        except Exception as e: print('note: loader records not used:', e)
    # T79: every game is handled the same way; nothing is looked up by game ID (the games\ folder is gone)
    for r in fst_rels(disc): shutil.copyfile(r, os.path.join(stage, os.path.basename(r)))
    ar = archive_rels(disc, stage)
    yz = yaz0_rels(disc, stage)
    rr = rarc_rels(disc, stage)
    bl = bitlz_rels(disc, stage)
    am = a2m_packages(disc, stage)
    em = embedded_rels(disc, stage)
    # T99q: code modules the game linked on an earlier run that none of the above found on the disc (packed or compressed in a
    # format of the game's own); the runtime saves each one as the game loaded it, at OSLink (runtime/rt.c rt_save_rel)
    rs = 0; rsrc = os.path.join(disc, 'gc2pc_overlays')
    if os.path.isdir(rsrc):
        have = {sha1_of(r) for r in glob.glob(os.path.join(stage, '*.rel'))}
        for fn in sorted(os.listdir(rsrc)):
            if not (fn.startswith('rel_') and fn.endswith('.rel')): continue
            q = os.path.join(rsrc, fn); h = sha1_of(q)
            if h in have: continue
            have.add(h); shutil.copyfile(q, os.path.join(stage, fn)); rs += 1
    if rs: print(f'code modules the game linked on an earlier run (saved at OSLink): {rs}')
    try:   # T99z9 gc2pc_packedcode: code images kept compressed in the game's own files (tools/packedcode.py), placed now
        import packedcode
        pk = packedcode.find(disc, odst, skip=is_rel)
        if pk: print(f'code images unpacked from the game\'s own files and placed by their calls (no run needed): {pk}')
    except Exception as e: print('note: packed code scan failed:', e)
    if am: print(f'code modules in the game\'s own packages (A2M): {len(am)}')
    if em: print(f'code modules stored inside the game\'s own files: {len(em)}')
    if rr: print(f'code modules unpacked from RARC archives: {len(rr)}')
    if yz: print(f'code modules unpacked from Yaz0 files: {len(yz)}')
    if ar: print(f'code modules unpacked from archives: {len(ar)}')
    if bl: print(f'code modules unpacked from LZ streams in data files: {len(bl)}')
    t0 = time.time()
    db = os.path.join(out, 'functions.pkl')
    if True:
        import funcdb, gen
        units_json = '-'
        cfg = os.path.join(a.decomp, 'config', gid) if a.decomp else None
        roots = a.decomps + [os.path.join(os.path.dirname(ROOT), '.cache'), os.path.join(os.path.dirname(ROOT), '.cache', 'decomps')]
        known = decomp_configs([r for r in roots if os.path.isdir(r)])
        mysha = sha1_of(os.path.join(disc, 'sys', 'main.dol'))
        if not (cfg and os.path.exists(os.path.join(cfg, 'symbols.txt'))) and mysha in known:
            cfg = known[mysha]; print(f'symbols: exact names from the decomp project for this disc ({cfg})')
        if cfg and os.path.exists(os.path.join(cfg, 'build.sha1')):
            # the decomp project lists each code module by checksum: a module found by content takes the project's name for it
            want = {}
            for l in open(os.path.join(cfg, 'build.sha1')):
                f = l.split()
                if len(f) >= 2 and f[1].lower().endswith('.rel'): want[f[0].lower()] = os.path.basename(f[1])
            for r in sorted(glob.glob(os.path.join(stage, '*.rel'))):
                nm = want.get(sha1_of(r))
                if nm and nm != os.path.basename(r) and not os.path.exists(os.path.join(stage, nm)): os.replace(r, os.path.join(stage, nm))
        maps = sorted(glob.glob(os.path.join(disc, 'files', '*.MAP')) + glob.glob(os.path.join(disc, 'files', '*.map')))
        dolmap = None
        for mp in maps:   # a linker map shipped on the disc that matches main.dol exactly (e.g. Mario Strikers' MarioSoccerZ.MAP + mariosoccerz.dol)
            twin = os.path.splitext(mp)[0] + '.dol'
            for t in (twin, twin.lower(), os.path.join(os.path.dirname(mp), os.path.basename(os.path.splitext(mp)[0]).lower() + '.dol')):
                if os.path.exists(t) and open(t, 'rb').read() == open(os.path.join(disc, 'sys', 'main.dol'), 'rb').read(): dolmap = mp
        if not dolmap:   # no twin .dol: a map whose "Memory map" code sections are exactly main.dol's (Animal Crossing's static.map)
            for mp in maps:
                if map_matches_dol(mp, os.path.join(disc, 'sys', 'main.dol')): dolmap = mp; break
        def analyse():
            nonlocal units_json
            if dolmap and not (cfg and os.path.exists(os.path.join(cfg, 'symbols.txt'))):
                print(f'[1/2] analysing functions (names from the linker map on the disc: {os.path.basename(dolmap)})...')
                funcdb.main(stage, db, 'map:' + dolmap, 'main.dol')
            elif cfg and os.path.exists(os.path.join(cfg, 'symbols.txt')):
                print('[1/2] analysing functions (names from the decomp project)...')
                funcdb.main(stage, db, 'dtk:' + cfg, 'main.dol')
            elif (sib := sibling_config([r for r in roots if os.path.isdir(r)], gid)) and sibling_names(stage, sib, db, out):
                units_json = os.path.join(out, 'units.json')
            else:
                # T79: the reference SDKs are the profile shipped with the tool (tools\sdk_refs.json.gz, fingerprints only).  The
                # user's other discs are never read, so a game converts the same alone as in a full library.
                print('[1/2] analysing functions (SDK named by signatures + the built-in reference profile)...')
                funcdb.main(stage, db, 'sig:' + os.path.join(HERE, 'sdk_sigs.json'), 'main.dol')
        analyse()
        # T99s: modules the game builds with its own routine from its own files (tools/relreplay.py); found ones are added and
        # the analysis is run again so they are translated like any module on the disc
        try:
            import relreplay, pickle, zlib
            nm = {g['name']: g['start'] for g in pickle.load(open(db, 'rb'))['groups'] if g.get('name')}
            new = relreplay.find(os.path.join(stage, 'main.dol'), nm, disc, sorted(glob.glob(os.path.join(stage, '*.rel'))))
            for mid, b in new: open(os.path.join(stage, f'rr_{mid}_{zlib.crc32(b):08x}.rel'), 'wb').write(b)
            if new:
                print(f'code modules the game builds with its own routine (found by running it in the converter): {len(new)}; analysing again')
                analyse()
        except Exception as e: print('note: module start-up replay not used:', e)
        print('[2/2] generating C code...')
        gen.main(stage, db, units_json, out, 'main.dol', gid)
        try:   # T99z75 gc2pc_n64: an N64 emulator program gets its N64 game translated (tools/n64/n64port.py)
            sys.path.insert(0, os.path.join(HERE, 'n64')); import n64port
            n64port.build(disc, out)
        except Exception as e: print('note: N64 code not translated:', e)
    shutil.copyfile(os.path.join(out, 'image.bin'), os.path.join(out, 'ttyd.img'))
    open(os.path.join(out, 'game_info.txt'), 'w').write(f'{gid}\n{title}\n{os.path.abspath(disc)}\n')
    try: write_banner(disc, os.path.join(out, 'banner.png'))
    except Exception as e: print('note: no banner image:', e)
    rc = subprocess.call([sys.executable, '-I', os.path.join(ROOT, 'recomp', 'gen_hle_stubs.py'), out, os.path.join(ROOT, 'runtime')])
    if rc: sys.exit('error: generating host-function stubs failed')
    try:   # T99z17 gc2pc_programs: programs the disc starts besides its own, linked into the same exe (tools/programs.py)
        import programs
        if a.as_program: programs.prefix_outputs(out, a.as_program)
        else:
            progs = programs.translate_all(disc, out, os.path.abspath(__file__))
            programs.desc(out, 0, 'main', 0, disc, programs.image_entry(os.path.join(out, 'ttyd.img')))
            programs.list_file(out, progs)
            if progs: print(f'programs the disc starts besides its own, in the same exe: {len(progs)}')
    except Exception as e:
        if a.as_program: sys.exit(f'error: program {a.as_program}: {e}')
        print('note: inner programs not translated:', e)
        try:
            import programs
            programs.desc(out, 0, 'main', 0, disc, programs.image_entry(os.path.join(out, 'ttyd.img'))); programs.list_file(out, [])
        except Exception as e2: sys.exit(f'error: program list: {e2}')
    print(f'done in {time.time() - t0:.0f}s -> {out}')


if __name__ == '__main__': main()
