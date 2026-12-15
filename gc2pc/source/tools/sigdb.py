"""SDK function identification by signature (for games without a symbol map).

The checksum is Dolphin's HashSignatureDB::ComputeCodeChecksum (opcode bits only, immediates/registers masked) so
Dolphin's own Sys/totaldb.dsy can be used as a source.  A signature is (checksum, size, name).

Sources merged into one database (sdk_sigs.json, shipped with the tool, contains only checksums and names):
  - Dolphin totaldb.dsy
  - symbol maps of games whose symbols are public (decomp projects / debug .MAP files on the disc)
usage:
  sigdb.py build <out.json> [--dsy totaldb.dsy] [--map <dol> <map-or-dtk-symbols>]...
  sigdb.py add <sigs.json> <dol> <map-or-dtk-symbols>   (merge one more game's SDK functions in place; existing keys win)
  sigdb.py match <sigs.json> <dol>            (prints what would be named)"""
import json, os, re, struct, sys, collections
HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, HERE)


def checksum(words):
    s = 0
    for w in words:
        op = w & 0xFC000000; aux = op >> 26; op2 = 0; op3 = 0
        if aux == 4:
            op2 = w & 0x3F
            if op2 in (0, 8, 16, 21, 22): op3 = w & 0x7C0
        elif aux in (7, 8, 10, 11, 12, 13, 14, 15): op2 = w & 0x03FF0000
        elif aux in (19, 31, 63): op2 = w & 0x7FF
        elif aux == 59:
            op2 = w & 0x3F
            if op2 < 16: op3 = w & 0x7C0
        elif 32 <= aux < 56: op2 = w & 0x03FF0000
        s = ((s << 17) & 0xFFFE0000) | ((s >> 15) & 0x0001FFFF)
        s ^= (op | op2 | op3)
    return s


def strict(words):
    """second, stricter key: opcode + register fields, only branch targets / 16-bit immediates masked"""
    h = 0x811C9DC5
    for w in words:
        op = w >> 26
        if op == 18: w &= 0xFC000003
        elif op in (14, 15, 24, 25, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 48, 49, 50, 51, 52, 53, 54, 55): w &= 0xFFFF0000
        h = ((h ^ w) * 0x01000193) & 0xFFFFFFFF
    return h


def load_dsy(path):
    d = open(path, 'rb').read(); n = struct.unpack('<I', d[:4])[0]; out = []
    for i in range(n):
        o = 4 + i * 136
        cs, sz = struct.unpack('<II', d[o:o + 8]); name = d[o + 8:o + 136].split(b'\0')[0].decode('latin-1')
        out.append((cs, sz, name))
    return out


def dol_words(path):
    import dol
    D = dol.Dol(path); W = {}
    for a, b in D.text():
        for i in range(0, len(b), 4): W[a + i] = struct.unpack('>I', b[i:i + 4])[0]
    return D, W


def load_map(path):
    """CodeWarrior linker .MAP (section layout lines) or decomp-toolkit symbols.txt -> [(addr,size,name)] functions"""
    out = []
    txt = open(path, encoding='latin-1', errors='replace').read()
    if ' = .text:' in txt or ' = .init:' in txt:
        for m in re.finditer(r'^(\S+) = \.(?:text|init):0x([0-9A-Fa-f]+); // type:function size:0x([0-9A-Fa-f]+)', txt, re.M):
            out.append((int(m.group(2), 16), int(m.group(3), 16), m.group(1)))
        return out
    sec = None
    for line in txt.splitlines():
        m = re.match(r'^\.(\w+) section layout', line.strip())
        if m: sec = m.group(1); continue
        if sec not in ('text', 'init'): continue
        # "  00000000 000040 80003100  1 .init 	__start.o" / "  000000e4 000088 800031e4 004 funcname 	file.o"
        p = line.split()
        if len(p) >= 5 and re.fullmatch(r'[0-9a-f]{8}', p[0]) and re.fullmatch(r'[0-9a-f]{6,8}', p[1]) and re.fullmatch(r'[0-9a-f]{8}', p[2]):
            size = int(p[1], 16); addr = int(p[2], 16); name = p[4] if re.fullmatch(r'\d+', p[3]) else p[3]
            if size and not name.startswith('.') and name not in ('*fill*',):
                obj = p[-1] if len(p) >= 6 else ''
                out.append((addr, size, name))
    return out


SDK_PREFIX = ('OS', '__OS', 'GX', '__GX', 'VI', '__VI', 'DVD', '__DVD', 'dvd', 'PAD', '__PAD', 'SI', '__SI', 'EXI', '__EXI',
              'CARD', '__CARD', 'AI', '__AI', 'AR', '__AR', 'ARQ', '__ARQ', 'DSP', '__DSP', 'PPC', 'DC', 'IC', 'LC', 'DB', 'THP',
              'DEMO', 'MTX', 'PSMTX', 'C_MTX', 'VEC', 'PSVEC', 'C_VEC', 'QUAT', 'PSQUAT', 'AX', '__AX', 'MIX', 'SP', 'SND', 'snd',
              'synth', 'hw', 'salt', 'sal', 'Init', 'Save', 'Restore', 'SystemCallVector', 'Decrementer', 'cb', 'Default',
              'SelectThread', 'SetRun', 'UnsetRun', 'Insert', 'Remove', 'InsertAlarm', 'GetFontCode', 'Run', 'Callback',
              'Set', 'Get', 'Write', 'Read', 'Is', 'Do', 'Stop', 'Start', 'Alarm', 'Make', 'Unlock', 'Probe', 'Mount',
              'Format', 'Check', 'Verify', 'Update', 'TRK', 'InitMetro', 'JW_', 'stateReady', 'state', 'AlarmHandler',
              'FST', 'ClampStick', 'ClampTrigger', 'SPEC', 'Process', 'OnReset', 'Release', 'Ext', 'Attach', 'Detach',
              'Lock', 'GetCount', 'cbForState', 'Align', 'Entrynum', 'Dmac', 'BlockRead', 'BlockWrite', 'EraseCallback',
              'WriteCallback', 'ReadCallback', 'CreateCallback', 'DeleteCallback', 'FormatCallback', 'UpdateIconOffsets',
              'GetConsoleType', 'ScreenReport', 'Report', 'ResetCallback', 'Hide', 'ConfigBuffer', 'Memory', 'ProtectionError',
              'ARAM', 'arq', 'ar', 'ai', '__ai')


def build(out, dsy=None, maps=()):
    db = {}   # key "cs:size" -> {name: count}
    strict_db = {}
    def add(cs, sz, name, st=None):
        k = f'{cs:08x}:{sz:x}'
        db.setdefault(k, collections.Counter())[name] += 1
        if st is not None: strict_db.setdefault(f'{st:08x}:{sz:x}', collections.Counter())[name] += 1
    if dsy:
        for cs, sz, name in load_dsy(dsy): add(cs, sz, name)
    for dolp, mp in maps:
        D, W = dol_words(dolp); n = 0
        for addr, size, name in load_map(mp):
            ws = [W.get(addr + i) for i in range(0, size, 4)]
            if None in ws or not size: continue
            add(checksum(ws), size, name, strict(ws)); n += 1
        print(f'{os.path.basename(mp)}: {n} functions')
    sigs = {k: v.most_common(1)[0][0] if len(v) == 1 else sorted(v) for k, v in db.items()}
    strict_sigs = {k: v.most_common(1)[0][0] if len(v) == 1 else sorted(v) for k, v in strict_db.items()}
    json.dump(dict(loose=sigs, strict=strict_sigs), open(out, 'w'), separators=(',', ':'))
    print(f'{len(sigs)} loose / {len(strict_sigs)} strict signatures -> {out}')


def add_map(path, dolp, mp, libs=('gx', 'pad')):
    """merge the SDK functions of one more symbol map into an existing database; keys already present are left alone
    (a different name for the same bytes would make the key ambiguous for every game).  Only the GX and PAD libraries by default (PAD: a game whose PADRead is not recognised reads no input at all):
    its HLE is only coherent when the whole library is recognised (state set by host functions has to reach the renderer
    the same way), while newly naming OS/PAD/DVD functions changes how games that already work are scheduled."""
    d = json.load(open(path)); L, S = d['loose'], d.setdefault('strict', {})
    D, W = dol_words(dolp); add = same = conf = 0
    for addr, size, name in load_map(mp):
        if lib_of(name) not in libs: continue
        ws = [W.get(addr + i) for i in range(0, size, 4)]
        if None in ws or not size: continue
        kl, ks = f'{checksum(ws):08x}:{size:x}', f'{strict(ws):08x}:{size:x}'
        # a name another game already gave these bytes wins: the strict key is checked before the loose one, so adding
        # it for a different name would rename (and re-route) the function in every game that matched it loosely
        known = [v for v in (L.get(kl), S.get(ks)) if v is not None]
        if any(not (v == name or (isinstance(v, list) and name in v)) for v in known): conf += 1; continue
        for tab, key in ((L, kl), (S, ks)):
            if key not in tab: tab[key] = name; add += 1
            else: same += 1
    json.dump(d, open(path, 'w'), separators=(',', ':'))
    print(f'{os.path.basename(mp)}: {add} new, {same} known, {conf} conflicting keys')


def lib_of(name):
    """SDK library a name belongs to (for HLE policy); None for game code / runtime libs that stay recompiled"""
    n = name.lstrip('_')
    for pre, lib in (('OS', 'os'), ('PPC', 'base'), ('DC', 'os'), ('IC', 'os'), ('LC', 'os'), ('GX', 'gx'), ('VI', 'vi'),
                     ('DVD', 'dvd'), ('dvd', 'dvd'), ('PAD', 'pad'), ('SI', 'si'), ('EXI', 'exi'), ('CARD', 'card'),
                     ('ARQ', 'ar'), ('AR', 'ar'), ('AI', 'ai'), ('DSP', 'dsp'), ('DB', 'db'), ('THP', 'thp'), ('DEMO', 'demo'), ('HIO', 'hio')):
        if n.startswith(pre) and (len(n) == len(pre) or not n[len(pre)].islower() or pre in ('dvd',)):
            return lib
    return None


# SDK functions whose code differs only in constants (same loose and strict keys), always linked in this order: a later
# copy of the first name is the next one of the family.  Leaving those unnamed kept them recompiled, writing the game's
# stale copy of the GX state over the host's (alpha ops, alpha/Z update, material colours...).
TWINS = {'GXSetDispCopySrc': ('GXSetTexCopySrc',), 'GXSetChanAmbColor': ('GXSetChanMatColor',),
         'GXSetTevColorOp': ('GXSetTevAlphaOp',), 'GXSetTevKColorSel': ('GXSetTevKAlphaSel',),
         'GXSetColorUpdate': ('GXSetAlphaUpdate', 'GXSetZCompLoc', 'GXSetDither'),
         'GXSetTexRegionCallback': ('GXSetTlutRegionCallback',)}


ALARM_FUNCS = {'OSCreateAlarm', 'OSSetAlarm', 'OSSetAbsAlarm', 'OSSetPeriodicAlarm', 'OSCancelAlarm', 'OSCancelAlarms', 'OSSetAlarmTag', 'OSSetAlarmUserData', 'OSGetAlarmUserData'}


def identify(sigs, W, pieces, min_words=16):
    """pieces: [(start,size)] -> {start: name}.  Small functions (under min_words; short wrappers look alike across
    libraries, e.g. a 9-word JAudio helper matched GXSetViewport) are only accepted inside the address range already
    covered by confident matches of the same SDK library (libraries are linked contiguously)."""
    loose, strict_ = sigs['loose'], sigs.get('strict', {})
    cand = {}; exact = set()
    for st, sz in pieces:
        ws = [W[st + i] for i in range(0, sz, 4) if st + i in W]
        if len(ws) * 4 != sz: continue
        k = f'{checksum(ws):08x}:{sz:x}'; v = loose.get(k)
        ks = f'{strict(ws):08x}:{sz:x}'; vs = strict_.get(ks)
        if isinstance(vs, str): v = vs; exact.add(st)
        if v is None: continue
        if isinstance(v, list):
            libs = set(lib_of(x) for x in v)
            if len(v) > 1 and not (len(libs) == 1 and None not in libs and len(set(x.lstrip('_') for x in v)) == 1): continue
            v = v[0]
        cand[st] = (v, len(ws))
    # A short function far away from the rest of its library is a look-alike from another library: callback setters
    # ({old = cb; disable; cb = new; restore; return old}) are byte-identical in GX, VI, DVD...  Luigi's Mansion's
    # VISetPreRetraceCallback matched GXSetDrawDoneCallback, so the game's retrace callback was never called and it
    # waited for its frame message forever.  Keep such a match only near its library's densest run of matches.
    runs = {}
    by = {}
    for st, (n, nw) in cand.items():
        lb = lib_of(n)
        if lb and lb not in ('db', 'base') and nw >= min_words: by.setdefault(lb, []).append(st)
    for lb, xs in by.items():
        xs.sort(); best = cur = [xs[0]]
        for a, b in zip(xs, xs[1:]):
            cur = cur + [b] if b - a <= 0x2000 else [b]
            if len(cur) > len(best): best = cur
        if len(best) >= 3: runs[lb] = (best[0], best[-1])
    for st in list(cand):
        n, nw = cand[st]; lb = lib_of(n)
        # T99z69: an exact (strict) match of 24+ words of an alarm function is kept anywhere.  The runtime runs the game's
        # alarms itself, so an alarm function left unnamed means the game's alarms never fire; and the OS library can sit in
        # more than one cluster (the Game Boy Player disc's OSAlarm is 0x3800 before its OSThread block).  The look-alikes
        # above are 16-18-word setters.  Only alarm functions: other far OS matches (heap, font, semaphores on 8 discs) stay
        # ignored as before.  GC2PC_NO_SIGEXACT=1: old rule.
        if st in exact and nw >= 24 and lb == 'os' and n.split()[0] in ALARM_FUNCS and not os.environ.get('GC2PC_NO_SIGEXACT'): continue
        if lb in runs and nw < 40 and not (runs[lb][0] - 0x3000 <= st <= runs[lb][1] + 0x3000):
            print(f'  signature {n} at {st:08x} ignored: far from the rest of {lb} ({runs[lb][0]:08x}-{runs[lb][1]:08x})')
            del cand[st]
    # library ranges from confident matches
    rng, weak = {}, {}
    for st, (n, nw) in cand.items():
        lb = lib_of(n)
        if lb and nw >= min_words:
            lo, hi = rng.get(lb, (st, st)); rng[lb] = (min(lo, st), max(hi, st))
        if lb and nw >= 6:
            lo, hi = weak.get(lb, (st, st)); weak[lb] = (min(lo, st), max(hi, st))
    for lb, r in weak.items():   # a library made only of short functions (PPC*): its 6+ word matches give the range
        rng.setdefault(lb, r)
    out = {}
    for st, (n, nw) in cand.items():
        lb = lib_of(n)
        if nw >= min_words: out[st] = n
        elif lb is None and nw >= 6: out[st] = n          # runtime / MSL helpers: no library range to check against
        elif lb and lb in rng and rng[lb][0] - 0x1000 <= st <= rng[lb][1] + 0x1000: out[st] = n
    # one address per name: keep the first (largest confidence = earliest in its library range)
    seen = {}
    for st in sorted(out):
        n = out[st]
        if n in seen and lib_of(n):
            # byte-identical SDK twins, always linked in this order: the second copy is the other function
            lo, hi = rng.get(lib_of(n), (0, 0xffffffff))
            for tw in TWINS.get(n, ()):
                if tw in seen: continue
                if not any(v == tw for v in out.values()) and lo - 0x1000 <= st <= hi + 0x1000: seen[tw] = st
                break
            continue
        seen[n] = st
    return {st: n for n, st in seen.items()}, rng


if __name__ == '__main__':
    a = sys.argv[1:]
    if a and a[0] == 'build':
        out = a[1]; dsy = None; maps = []; i = 2
        while i < len(a):
            if a[i] == '--dsy': dsy = a[i + 1]; i += 2
            elif a[i] == '--map': maps.append((a[i + 1], a[i + 2])); i += 3
            else: raise SystemExit(__doc__)
        build(out, dsy, maps)
    elif a and a[0] == 'add' and len(a) == 4:
        add_map(a[1], a[2], a[3])
    else:
        raise SystemExit(__doc__)
