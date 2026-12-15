"""SDK reference profile: what the translator needs to name the SDK functions of a game that has no symbol map, shipped
with the tool so that a conversion never depends on which other discs the user owns.

Until T79 the translator compared each game against the user's other discs (the ones a decomp project or a linker map
describes exactly).  A game converted alone was named from signatures only and lost a quarter of its SDK names (Burnout:
GXSetProjectionv, GXInit, VIInit... - its picture was squeezed at 48:9).  The profile holds, for each of those reference
SDK builds, only fingerprints - never instructions:
  - per function: its name, library, a 16-bit hash of each alignment token (enough to measure how alike two functions
    are, not to recover them), its opcode shape, the argument registers it reads, the names of the functions it calls
  - for the second look (sdkverify): one hash of the whole function, one with calls masked, its special instructions
    (cache ops, SPR numbers) and the order of its small-data accesses
Same nature as sdk_sigs.json (checksums and names).

  sdkprofile.py build <out.json.gz> <dol> <provider> [<dol> <provider>...]     provider = dtk:<config dir> | map:<file>
      (maintainer only; alignment uses the dtk: ones, the second look uses all, in the order given)"""
import base64, gzip, hashlib, json, os, struct, sys
HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, HERE)
FILE = os.path.join(HERE, 'sdk_refs.json.gz')


def h16(t):
    t &= 0xFFFFFFFF
    return ((((t ^ (t >> 15)) * 0x2C1B3C6D) & 0xFFFFFFFF) >> 16) & 0xFFFF


def khash(t):
    """one key for a whole function (sdkverify's fine tokens: ints and ('call', name) pairs)"""
    return hashlib.sha1(repr(tuple(t)).encode()).hexdigest()[:16]


def _pack(xs): return base64.b64encode(struct.pack('<%dH' % len(xs), *xs)).decode()
def _unpack(s):
    b = base64.b64decode(s); return list(struct.unpack('<%dH' % (len(b) // 2), b))


class RT(list):
    """a reference function's hashed alignment tokens, with what the alignment otherwise read from the instructions"""
    ops = None; args = None


class TT(list):
    """a target function's alignment tokens hashed the same way; raw = the tokens themselves"""
    raw = None


def hashed(toks):
    t = TT(h16(x) for x in toks); t.raw = toks; return t


def build(out, pairs):
    import sdkalign, sdkverify
    prof = dict(format=2, align=[], verify=[])
    for dolp, prov in pairs:
        if prov.startswith('dtk:'):
            ref = sdkalign.build_reference(dolp, prov)
            fns = []
            for a, n, lb, toks in ref:
                ar = sdkalign.arg_reads(toks)
                fns.append([n, lb, _pack([h16(t) for t in toks]), _pack([sdkalign._optok(t) for t in toks]), None if ar is None else sorted(ar)])
            prof['align'].append(dict(fns=fns, calls=ref.calls))
        rf = sdkverify.reference_tokens(dolp, prov)
        nocall = lambda t: tuple((0x48000001 if isinstance(x, tuple) else x) for x in t)
        fns = [[n, lb, khash(t), khash(nocall(t)), khash(sdkverify.tiny_key(t)) if len(t) < 16 else ''] for a, n, lb, t in rf]
        spec = {}; sda = {}
        for n, (a, sz) in rf.sizes.items():
            if sigdb_lib(n) is None: continue
            sp = sdkverify.special_set(rf.W, a, sz)
            spec[n] = sorted([x if isinstance(x, str) else list(x) for x in sp], key=str)
            sd = sdkverify.sda_refs(rf.W, a, sz)
            if sd: sda[n] = [[k, d] for k, d in sd]
        prof['verify'].append(dict(fns=fns, spec=spec, sda=sda))
        print(f'{os.path.basename(os.path.dirname(os.path.dirname(dolp)))}: {len(fns)} functions')
    with gzip.GzipFile(out, 'wb', mtime=0) as f: f.write(json.dumps(prof, separators=(',', ':')).encode())
    print(f'{out}: {os.path.getsize(out) / 1e6:.2f} MB')


def sigdb_lib(n):
    import sigdb
    return sigdb.lib_of(n)


_cache = None
def load(path=FILE):
    """-> (alignment references, second-look references) in the shapes sdkalign / sdkverify work on, or (None, None)"""
    global _cache
    if _cache is not None: return _cache
    if not os.path.exists(path): _cache = (None, None); return _cache
    import sdkalign, sdkverify
    prof = json.loads(gzip.open(path, 'rb').read())
    A = []
    for r in prof['align']:
        rl = sdkalign.RefList()
        for i, (n, lb, toks, ops, args) in enumerate(r['fns']):
            t = RT(_unpack(toks)); t.ops = _unpack(ops); t.args = None if args is None else set(args)
            rl.append((i, n, lb, t))
        rl.calls = r['calls']; A.append(rl)
    V = []
    for r in prof['verify']:
        rf = ProfFns((i, n, lb, HK(k, nc, tk)) for i, (n, lb, k, nc, tk) in enumerate(r['fns']))
        rf.spec = {n: frozenset(x if isinstance(x, str) else tuple(x) for x in sp) for n, sp in r['spec'].items()}
        rf._sda = {n: [(k, d) for k, d in v] for n, v in r['sda'].items()}
        V.append(rf)
    _cache = (A, V); return _cache


class HK(str):
    """key of a reference function in the second look; nc = the key with every call masked"""
    def __new__(cls, k, nc, tiny=''):
        o = str.__new__(cls, k); o.nc = nc; o.tiny = tiny; return o


class ProfFns(list):
    hashed = True; spec = None; _sda = None
    def has(self, n): return n in self.spec
    def sda(self, n): return self._sda.get(n, [])


if __name__ == '__main__':
    a = sys.argv[1:]
    if len(a) >= 4 and a[0] == 'build': build(a[1], list(zip(a[2::2], a[3::2])))
    else: print(__doc__)
