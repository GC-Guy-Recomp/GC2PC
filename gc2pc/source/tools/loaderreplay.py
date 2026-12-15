"""T99n: code a game loads into its heap and prepares with its own routine, translated ahead of time with no guessing.

A run records, for a disc read that holds code (runtime/rt.c, "loader trace"), every call of a game function that was handed a
pointer into it, plus the buffer as the game left it (gc2pc_overlays/ld_<addr>_<size>_<crc>.txt and .bin).  Here, at convert
time only, the game's own calls are run again in tools/ppcsandbox.py on the bytes from the disc: once with the file where the game
had it (X) and once DELTA bytes higher.  Then, word by word:
  - the same in both runs: does not depend on where the file is; used as it is
  - higher by exactly DELTA: an address inside the file (a pointer; in code, a jump table entry)
  - only the low half changed, by DELTA's low half / by DELTA's high half (+1): the low / high half of an address inside the file
    (the two halves of a lis/addi pair): the translated instruction reads that half from the game's copy when it runs
  - a branch whose target stayed put while the branch moved: a call out of the file (a name the game resolved); the translated
    call reads its target from the game's copy when it runs
  - anything else: not understood: the file is not used (no guessing)
The first run must also give exactly the bytes the game had in code (the .bin), or the file is not used.
The result is handed to link.py like a module from an A2M package (same run-time mapping: runtime/rt.c rt_a2m_map).
"""
import os, re, struct
import ppcsandbox as S

M32 = 0xffffffff
DELTA = 0x00211240   # low half 0x1240 and high half 0x21/0x22 can never be confused with each other


def parse(txt):
    r = dict(sources=[], calls=[])
    for ln in txt.splitlines():
        p = ln.split()
        if not p: continue
        if p[0] == 'buffer': r['a'], r['n'] = int(p[1], 16), int(p[2], 16)
        elif p[0] == 'sda': r['r2'], r['r13'] = int(p[1], 16), int(p[2], 16)
        elif p[0] == 'source': r['sources'].append((int(p[1], 16), int(p[2], 16), int(p[3], 16), ln.split(None, 4)[4]))
        elif p[0] == 'call':
            k = ln.index('|'); v = [int(x, 16) for x in ln[5:k].split()]; ch = [int(x, 16) for x in ln[k + 1:].split()]
            r['calls'].append(dict(fa=v[0], r1=v[1], lr=v[2], args=v[3:11], anc={(ch[i], ch[i + 1]) for i in range(0, len(ch) - 1, 2) if ch[i]}))
    return r


def outermost(calls):
    """the calls made from outside any other recorded call (running those runs the ones inside them too).  A recorded call i is
    still running at a later call j when i's caller frame (r1 at i's entry) is among j's ancestor frames and still holds i's
    return address; a call entered with i's frame and return address but another function is i's tail branch."""
    out = []; act = []
    for j in calls:
        while act and not ((act[-1]['r1'], act[-1]['lr']) in j['anc'] or (j['r1'] == act[-1]['r1'] and j['lr'] == act[-1]['lr'] and j['fa'] != act[-1]['fa'])):
            act.pop()
        if act: continue
        out.append(j); act.append(j)
    return out


def code_pages(img):
    """1 KB pages that are mostly instructions and hold returns: the parts of the file that are code"""
    import ppc
    pages = set()
    for p in range(0, len(img) - 3, 0x400):
        ws = [int.from_bytes(img[o:o + 4], 'big') for o in range(p, min(p + 0x400, len(img) - 3), 4)]
        ok = sum(1 for w in ws if w and ppc.decode(w) is not None); blr = sum(1 for w in ws if w == 0x4e800020)
        if blr and ok * 10 >= len(ws) * 8: pages.add(p)
    return pages


def run(dol, rec, src, base, limit=15_000_000):
    sb = S.Sandbox(); S.load_dol(sb, dol); sb.limit = limit
    sb.load(base, src); a = rec['a']
    for c in outermost(rec['calls']):
        for i in range(8): sb.r[3 + i] = 0
        for i, v in enumerate(c['args']): sb.r[3 + i] = (v - a + base) & M32 if 0 <= v - a < rec['n'] else v
        sb.r[2] = rec.get('r2', 0); sb.r[13] = rec.get('r13', 0)
        sb.call(c['fa'], [sb.r[3 + i] for i in range(8)], stack_top=c['r1'])
    return bytes(sb.mem[base - 0x80000000:base - 0x80000000 + rec['n']]), sb.steps


def replay(dol, rec, src, final, V):
    """-> (result dict, None) or (None, reason).  V: the build address (same low 16 bits as the game's address)."""
    X = rec['a']; n = rec['n'] & ~3
    if not rec['calls']: return None, 'no calls recorded'
    B = X + DELTA if X + DELTA + n <= 0x81800000 else X - DELTA
    d = (B - X) & M32
    try:
        ia, steps = run(dol, rec, src, X); ib, _ = run(dol, rec, src, B)
    except S.Stop as e:
        return None, f'the game\'s routine could not be run here ({e})'
    pages = code_pages(final)
    sites = {}; img = bytearray(final[:n]); bad = []; ext = 0
    dlo, dhi = d & 0xffff, (d >> 16) & 0xffff
    for o in range(0, n, 4):
        wa, wb, wd, ws = (int.from_bytes(x[o:o + 4], 'big') for x in (ia, ib, final, src))
        code = (o & ~0x3ff) in pages
        if wa == wb:
            if wa != wd and code and wd != ws: bad.append((o, 'changed by the game but not by its recorded calls'))
            continue
        if (wa - wb) & M32 == d or ((wa >> 26) == 18 and (wa ^ wb) & ~0x3fffffc == 0 and ((wa - wb) & 0x3fffffc) == (d & 0x3fffffc)):
            if (wa >> 26) == 18:   # a call out of the file: its target is read from the game's copy when it runs
                sites[V + o] = (4, 'x'); img[o:o + 4] = struct.pack('>I', (wd & 0xfc000001) | 2); ext += 1
            continue   # (a 32-bit distance out of the file is data the game reads itself)
        if wa != wd: bad.append((o, 'first run differs from the game')); continue
        if (wa - wb) & M32 == (-d) & M32:
            sites[V + o] = (1, 'l'); img[o:o + 4] = struct.pack('>I', (wa - X + V) & M32); continue
        if (wa ^ wb) >> 16 == 0:
            la, lb = wa & 0xffff, wb & 0xffff; dd = (la - lb) & 0xffff
            if dd == (-dlo) & 0xffff:
                sites[V + o + 2] = (2, 'l'); continue   # V has X's low 16 bits: the low half is the same at V
            if dd in ((-dhi) & 0xffff, (-dhi - 1) & 0xffff):
                sites[V + o + 2] = (3, 'l'); img[o + 2:o + 4] = struct.pack('>H', (la + ((V - X) >> 16)) & 0xffff); continue
        bad.append((o, f'{wa:08x}/{wb:08x}: not understood'))
    if bad:
        o, why = bad[0]
        return None, f'{len(bad)} words do not fit (first at +{o:x}: {why})'
    pages |= {(p - V) & ~0x3ff for p, (t, _) in sites.items() if t in (3, 4)}   # a lis of an address in the file or a call out of it is code
    ninsn = sum(1 for p, (t, _) in sites.items() if t in (2, 3, 4) and ((p - V) & ~0x3ff) in pages)
    return dict(img=bytes(img), sites=sites, pages=pages, steps=steps, ninsn=ninsn, X=X, V=V, n=n), None


def entries(res):
    """function starts: prologues in the code pages, local calls, and addresses inside the file that the file points at"""
    img, V, X, pages = res['img'], res['V'], res['X'], res['pages']; n = len(img); ents = set()
    W = lambda o: int.from_bytes(img[o:o + 4], 'big') if 0 <= o and o + 4 <= n else 0
    for o in range(0, n - 4, 4):
        if (o & ~0x3ff) not in pages: continue
        w, pw = W(o), W(o - 4)
        if (w >> 16) == 0x9421 and (w & 0x8000) and pw != 0x7c0802a6: ents.add(V + o)
        elif w == 0x7c0802a6 and (W(o + 4) >> 16) != 0x9421 and (pw >> 16) != 0x9421: ents.add(V + o)
        elif (w >> 26) == 18 and (w & 3) == 1 and (V + o) not in res['sites']:   # bl inside the file
            t = w & 0x3fffffc; t = t - 0x4000000 if t & 0x2000000 else t
            if 0 <= o + t < n: ents.add(V + o + t)
    for p, (t, _) in res['sites'].items():
        if t != 1: continue
        o = W(p - V) - V
        if 0 <= o < n and (o & ~0x3ff) in pages and not o & 3:
            w, pw = W(o), W(o - 4)
            if (w >> 16) == 0x9421 or w == 0x7c0802a6 or pw in (0x4e800020, 0): ents.add(V + o)
    return ents


def records(updir):
    """(name, record, source bytes, final bytes) for every loader record staged by translate.py"""
    d = os.path.join(updir, 'overlays'); out = []
    if not os.path.isdir(d): return out
    for fn in sorted(os.listdir(d)):
        m = re.fullmatch(r'(ld_[0-9a-f]{8}_[0-9a-f]+_[0-9a-f]{8})\.txt', fn)
        if not m: continue
        st = m.group(1); p = lambda e: os.path.join(d, st + e)
        if not (os.path.exists(p('.bin')) and os.path.exists(p('.src'))): continue
        out.append((st, parse(open(p('.txt'), encoding='utf-8', errors='replace').read()), open(p('.src'), 'rb').read(), open(p('.bin'), 'rb').read()))
    return out


def stage_sources(disc, odst):
    """translate.py: for each loader record, the bytes the game read, from the disc files (ld_*.src beside the record)"""
    k = 0
    for fn in os.listdir(odst):
        if not (fn.startswith('ld_') and fn.endswith('.txt')): continue
        r = parse(open(os.path.join(odst, fn), encoding='utf-8', errors='replace').read())
        if 'a' not in r: continue
        buf = bytearray(r['n']); ok = bool(r['sources'])
        for dst, n, off, path in r['sources']:
            fp = os.path.join(disc, *path.split('/'))
            if not os.path.isfile(fp): ok = False; break
            with open(fp, 'rb') as f: f.seek(off); b = f.read(n)
            buf[dst - r['a']:dst - r['a'] + len(b)] = b
        if ok: open(os.path.join(odst, fn[:-4] + '.src'), 'wb').write(buf); k += 1
        else: print(f'note: loader record {fn}: its disc file is not in the extracted game: not used')
    return k
