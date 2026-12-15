"""T99z9 gc2pc_packedcode: code images a game keeps compressed in its own files, found and placed at conversion time.

Some games load extra code at a fixed address from a compressed file of their own (Mario Power Tennis: files/A/O/T unpacks to the
module the game runs at 0x80400000).  The converter could not read those files, so that code was only found when the runtime saved
it during play (gc2pc_overlays/ovl_*.bin) and the game had to be converted again.  Now every disc file is unpacked with the
compressions this module knows, and whatever unpacks to PowerPC code is placed at the address its calls into the main program say
it runs at, and staged like a run-time dump (stage/overlays/ovl_<addr>_<size>_<crc>.bin).  Nothing here is looked up by game.

Compressions:
  * 'LZ-1': byte 0x01, 24-bit big-endian unpacked size, then groups of a flag byte (MSB first, 1 = back-reference) and 8 items;
    a back-reference is b0 b1 [b2]: distance (b0 >> 4) << 8 | b1, length (b0 & 15) + 1, or b2 + 17 when (b0 & 15) == 0.
    (Verified byte for byte against the module Mario Power Tennis ran at 0x80400000.)
  * Yaz0 (Nintendo .szs).
  * none (a plain code image in a file).

Placing: every relative call (bl) in the image that leaves the image must, at the right address, land on a place the main
program's own code calls.  The address with the most such landings wins if at least 85% of the image's outgoing calls agree and
there are at least 8 of them.  GC2PC_NO_PACKEDCODE=1 (at convert time): off.
"""
import os, struct, zlib

MAX_FILE = 32 << 20          # bigger files are streams (movies, sound banks), not code
PROBE = 0x4000               # bytes unpacked to decide whether a file holds code


def lz1(d, limit=None):
    if len(d) < 8 or d[0] != 1: return None
    n = int.from_bytes(d[1:4], 'big')
    if n < 0x400 or n > 0x1000000: return None
    want = min(n, limit) if limit else n
    out = bytearray(); i = 4; L = len(d)
    try:
        while len(out) < want:
            fl = d[i]; i += 1
            for b in range(8):
                if len(out) >= want: break
                if fl & (0x80 >> b):
                    b0, b1 = d[i], d[i + 1]; dist = ((b0 >> 4) << 8) | b1
                    if b0 & 15: ln = (b0 & 15) + 1; i += 2
                    else: ln = d[i + 2] + 17; i += 3
                    if not 0 < dist <= len(out): return None
                    s = len(out) - dist
                    if dist >= ln: out += out[s:s + ln]
                    else:
                        for k in range(ln): out.append(out[s + k])
                else:
                    out.append(d[i]); i += 1
    except IndexError:
        return None
    if limit is None and i < L - 32: return None   # a real stream ends at the end of its file (padding aside)
    return bytes(out[:want])


def yaz0(d, limit=None):
    if len(d) < 16 or d[:4] != b'Yaz0': return None
    size = struct.unpack('>I', d[4:8])[0]; want = min(size, limit) if limit else size
    out = bytearray(); i = 16; n = len(d)
    try:
        while len(out) < want and i < n:
            fl = d[i]; i += 1
            for bit in range(8):
                if len(out) >= want or i >= n: break
                if fl & (0x80 >> bit): out.append(d[i]); i += 1
                else:
                    b1, b2 = d[i], d[i + 1]; i += 2
                    dist = ((b1 & 0x0f) << 8 | b2) + 1; ln = b1 >> 4
                    if ln == 0: ln = d[i] + 0x12; i += 1
                    else: ln += 2
                    if dist > len(out): return None
                    s = len(out) - dist
                    for k in range(ln): out.append(out[s + k])
    except IndexError:
        return None
    return bytes(out[:want])


def code_like(b):
    """PowerPC code: stack-frame prologues and returns, mostly valid primary opcodes"""
    if len(b) < 0x400: return False
    w = [struct.unpack_from('>I', b, k)[0] for k in range(0, len(b) - 3, 4)]
    pro = sum(1 for x in w if x >> 16 == 0x9421 and x & 0x8000)
    mflr = sum(1 for x in w if x == 0x7c0802a6)
    blr = sum(1 for x in w if x == 0x4e800020)
    bad = sum(1 for x in w if x and (x >> 26) in (1, 4, 5, 6, 9, 22, 30, 56, 57, 58, 60, 61, 62))
    return pro >= 4 and mflr >= 4 and blr >= 4 and bad < 0.05 * len(w)


def dol_sections(dol):
    off = struct.unpack_from('>18I', dol, 0); addr = struct.unpack_from('>18I', dol, 0x48); size = struct.unpack_from('>18I', dol, 0x90)
    bss, bsssz = struct.unpack_from('>II', dol, 0xd8)
    text = [(addr[i], size[i], off[i]) for i in range(7) if size[i]]
    allsec = [(addr[i], size[i]) for i in range(18) if size[i]] + [(bss, bsssz)]
    return text, allsec


def dol_call_targets(dol):
    text, _ = dol_sections(dol); S = set()
    for a, n, o in text:
        for k in range(0, n - 3, 4):
            w = struct.unpack_from('>I', dol, o + k)[0]
            if w >> 26 == 18 and w & 1 and not w & 2:
                t = w & 0x3fffffc; t = t - 0x4000000 if t & 0x2000000 else t
                S.add((a + k + t) & 0xffffffff)
    return S


def place(img, S, allsec):
    L = len(img); ext = []
    for k in range(0, L - 3, 4):
        w = struct.unpack_from('>I', img, k)[0]
        if w >> 26 == 18 and w & 1 and not w & 2:
            t = w & 0x3fffffc; t = t - 0x4000000 if t & 0x2000000 else t
            v = k + t
            if not 0 <= v < L: ext.append(v)
    if len(ext) < 8: return None, 0, len(ext)
    freq = {}
    for v in ext: freq[v] = freq.get(v, 0) + 1
    top = sorted(freq, key=lambda v: -freq[v])[:24]
    overl = lambda B: any(B < a + n and a < B + L for a, n in allsec)
    votes = {}
    for v in top:
        for s in S:
            B = s - v
            if B & 3 or B < 0x80003000 or B + L > 0x81800000: continue
            votes[B] = votes.get(B, 0) + freq[v]
    for B in sorted(votes, key=lambda x: -votes[x])[:8]:
        if overl(B): continue
        hit = sum(1 for v in ext if (B + v) & 0xffffffff in S)
        return B, hit, len(ext)
    return None, 0, len(ext)


def same_code(a, b):
    n = min(len(a), len(b)) & ~3
    if n < 0x400: return False
    diff = sum(1 for k in range(0, n, 4) if a[k:k + 4] != b[k:k + 4])
    return diff <= n // 4 // 100   # at most 1% of the words changed by the game at run time


def find(disc, odst, log=print, skip=None):
    if os.environ.get('GC2PC_NO_PACKEDCODE'): return 0
    dol = open(os.path.join(disc, 'sys', 'main.dol'), 'rb').read()
    S = dol_call_targets(dol); _, allsec = dol_sections(dol)
    have = []
    if os.path.isdir(odst):
        for fn in os.listdir(odst):
            if fn.startswith('ovl_') and fn.endswith('.bin'):
                try: have.append((int(fn.split('_')[1], 16), open(os.path.join(odst, fn), 'rb').read()))
                except Exception: pass
    found = 0; root = os.path.join(disc, 'files')
    for dp, dn, fns in os.walk(root):
        dn.sort()
        for fn in sorted(fns):
            p = os.path.join(dp, fn)
            try: sz = os.path.getsize(p)
            except OSError: continue
            if sz < 0x400 or sz > MAX_FILE: continue
            with open(p, 'rb') as f: head = f.read(PROBE)
            kind = None
            if head[:4] == b'Yaz0': dec = yaz0; kind = 'Yaz0'
            elif head[0] == 1 and 0x400 <= int.from_bytes(head[1:4], 'big') <= 0x1000000: dec = lz1; kind = 'LZ-1'
            elif head[:4] in (b'RARC', b'\x55\xaa\x38\x2d') or fn.lower().endswith(('.rel', '.dol', '.str', '.thp', '.adp', '.dsp', '.ast', '.afc', '.h4m', '.sfd', '.adx', '.aw')): continue
            else: dec = None; kind = 'plain'
            if dec:
                d = open(p, 'rb').read()
                pre = dec(d, PROBE)
                if not pre or not code_like(pre): continue
                img = dec(d)
                if not img: continue
            else:
                if not code_like(head): continue
                img = open(p, 'rb').read()
            if skip and skip(img): continue                       # a .rel module: handled by the REL extractors
            if len(img) >= 0x100 and struct.unpack_from('>I', img, 0)[0] == 0x100: continue   # a DOL program image
            B, hit, n = place(img, S, allsec)
            rel = os.path.relpath(p, disc)
            if B is None or n < 8 or hit < 8 or hit < 0.85 * n:
                if n >= 8: log(f'note: {rel} ({kind}) holds {len(img)} bytes of code, but its {n} outgoing calls do not agree on one address ({hit} at best): not placed')
                continue
            if any(a == B and same_code(img, b) for a, b in have):
                log(f'note: {rel} ({kind}): the code it holds was already saved by an earlier run at {B:08x}')
                continue
            crc = zlib.crc32(img) & 0xffffffff
            os.makedirs(odst, exist_ok=True)
            q = os.path.join(odst, f'ovl_{B:08x}_{len(img):x}_{crc:08x}.bin')
            open(q, 'wb').write(img); have.append((B, img)); found += 1
            log(f'note: {rel} ({kind}) unpacks to {len(img)} bytes of code that runs at {B:08x} ({hit} of its {n} outgoing calls land on the main program\'s functions there): translated in')
    return found
