"""Function database for any GameCube program (DOL + statically linked RELs), no symbols required.

Function pieces are found by control-flow tracing from every known entry (DOL entry, bl targets, code addresses stored
in data, lis/addi-materialised code pointers, REL prolog/epilog).  Names come from one of:
  dtk:<config dir>   decomp-toolkit symbols.txt / splits.txt for this exact version (names + translation units)
  sig:<sdk_sigs.json> SDK signature matching (names only; library inferred from the name)
  none
usage: funcdb.py <stage dir with main.dol + *.rel> <out.pkl> <provider> [main.dol]"""
import sys, os, pickle, struct, time, re
HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, HERE)
import link, cfg, symbols, ppc, splits as splits_mod


class Img:
    def __init__(s, prog):
        s.prog = prog; s.words = dict(prog.code_words()); s.read32 = prog.read32


def discover(P, extra_starts=()):
    img = Img(P); W = img.words
    real = {P.dol.entry} | {a for a in extra_starts if a in W}
    # Run-time code dumps (<disc>/gc2pc_overlays) hold data between their functions: a word there that happens to look like a
    # "bl" is not a call.  Their functions are the saved entries plus whatever the code reachable from them calls.
    ovr = [(g['addr'], g['addr'] + len(g['data'])) for g in P.seg if g.get('noimage')]
    in_ovr = lambda x: any(lo <= x < hi for lo, hi in ovr)
    for a, w in W.items():
        if w >> 26 == 18 and w & 3 == 1:
            if ovr and in_ovr(a): continue
            t = cfg.classify(a, w)[1]
            if t in W: real.add(t)
    # T99z39 gc2pc_dumpstrict (cfg.partition): a start in a dump whose flow meets an undecodable word is data.  Off: GC2PC_NO_DUMPSTRICT=1
    strict = in_ovr if ovr and not os.environ.get('GC2PC_NO_DUMPSTRICT') else None
    keep = {P.dol.entry} | set(getattr(P, 'overlay_saved', ())) if strict else set()
    if ovr:
        work = [a for a in real if in_ovr(a)]
        while work:
            s0 = work.pop(); info = {}
            _seen, _jt, tails, calls = cfg.trace(img, s0, real, strict=strict, info=info)
            if info.get('bad') and s0 not in keep: continue   # data: what it seems to call is data too
            for t in (calls | tails):
                if t in W and in_ovr(t) and t not in real: real.add(t); work.append(t)
    for m in P.modules:
        for a in (m.prolog, m.epilog, m.unres):
            if a in W: real.add(a)
    dp = set()
    for g in P.seg:
        d = g['data']
        vals = [struct.unpack('>I', d[i:i + 4])[0] for i in range(0, len(d) - 3, 4)]
        if g['kind'] == 'data':
            for v in vals:
                if v in W and v & 3 == 0: dp.add(v)
        else:
            # Some linkers (Camelot's Mario Golf / Mario Power Tennis) put the data tables inside the text section: take
            # code pointers found there too, but only in runs of two or more (tables of function pointers), so a stray
            # constant that happens to look like a code address is not taken.
            isp = [v in W and v & 3 == 0 for v in vals]
            for i, v in enumerate(vals):
                if isp[i] and ((i > 0 and isp[i - 1]) or (i + 1 < len(vals) and isp[i + 1])): dp.add(v)
    lp = set()
    for a, w in W.items():
        if w >> 26 != 15 or ppc.rA(w) != 0: continue
        rd = ppc.rD(w); hi = (w & 0xffff) << 16
        for k in range(1, 9):
            wq = W.get(a + 4 * k)
            if wq is None: break
            op = wq >> 26
            if op == 14 and ppc.rA(wq) == rd: v = (hi + ppc.simm(wq)) & 0xffffffff
            elif op == 24 and ppc.rD(wq) == rd: v = hi | (wq & 0xffff)
            else: continue
            pw = W.get(v - 4)
            if v in W and v & 3 == 0 and (W[v] >> 16 == 0x9421 or W[v] == 0x7c0802a6) and (pw in (None, 0, 0x4e800020) or (pw >> 26 == 18 and not pw & 1)): lp.add(v)
    dp |= lp
    gapok = (lambda a, w: not in_ovr(a) or w >> 16 == 0x9421 or w == 0x7c0802a6) if ovr else None
    F1 = cfg.partition(img, real, gapok, strict, keep)
    jt_targets = set(t for f in F1.values() for tg in f['jt'].values() for t in tg)
    hard = real | (dp - jt_targets)
    F = cfg.partition(img, hard, gapok, strict, keep); F = {k: v for k, v in F.items() if v['vis']}
    if strict:
        nd = sum(1 for k in hard if in_ovr(k) and k not in F)
        if nd: print(f"note: T99z39: {nd} start(s) in run-time code dumps run into data (an undecodable word): not translated")
    pieces = sorted(F.values(), key=lambda f: f['start']); starts = [f['start'] for f in pieces]
    for i, f in enumerate(pieces):
        nxt = starts[i + 1] if i + 1 < len(starts) else 1 << 32
        v = [a for a in f['vis'] if a < nxt]; f['size'] = max(v) + 4 - f['start']; f['real'] = f['start'] in real; f['hard'] = f['start'] in hard
    return img, pieces, hard


def dtk_names(P, cfgdir):
    """-> {addr: (name, size)}, [(lo, hi, unit)] for DOL + modules (module symbols are section-relative)"""
    funcs = {}; units = []
    def secmap(spl_path, m):
        names = []
        for l in open(spl_path, encoding='utf-8', errors='replace'):
            mm = re.match(r'\s+(\.?\w+)\s+type:', l)
            if mm: names.append(mm.group(1))
            elif names and not l.startswith(('\t', ' ', 'Sections')): break
        nz = [i for i, (o, l_, x) in enumerate(m.rel.secs) if l_]
        return {nm: m.secaddr[i] for nm, i in zip(names, nz) if i in m.secaddr}
    for s in symbols.load(os.path.join(cfgdir, 'symbols.txt')):
        if s.get('type') == 'function': funcs[s['addr']] = (s['name'], s.get('size', 0))
    for u, secs in splits_mod.load(os.path.join(cfgdir, 'splits.txt')):
        for k in ('.init', '.text'):
            if k in secs: units.append((secs[k][0], secs[k][1], u))
    for m in P.modules:
        d = os.path.join(cfgdir, m.name)
        if not os.path.exists(os.path.join(d, 'symbols.txt')): continue
        sm = secmap(os.path.join(d, 'splits.txt'), m)
        for s in symbols.load(os.path.join(d, 'symbols.txt')):
            if s.get('type') == 'function' and s['sec'] in sm: funcs[sm[s['sec']] + s['addr']] = (s['name'], s.get('size', 0))
        for u, secs in splits_mod.load(os.path.join(d, 'splits.txt')):
            if '.text' in secs and '.text' in sm: units.append((sm['.text'] + secs['.text'][0], sm['.text'] + secs['.text'][1], u))
    return funcs, units


def map_names(path):
    """CodeWarrior linker .MAP shipped on some discs -> ({addr: (name, size)}, [(lo, hi, unit)]), unit = 'lib/file.c'"""
    import re
    funcs = {}; units = []; sec = None
    for line in open(path, encoding='latin-1', errors='replace'):
        m = re.match(r'^\.?(\w+) section layout', line.strip())
        if m: sec = m.group(1); continue
        if sec not in ('text', 'init'): continue
        p = line.split()
        if len(p) < 6 or not re.fullmatch(r'[0-9a-f]{8}', p[0]) or not re.fullmatch(r'[0-9a-f]{6,8}', p[1]) or not re.fullmatch(r'[0-9a-f]{8}', p[2]): continue
        size = int(p[1], 16); addr = int(p[2], 16)
        if not re.fullmatch(r'\d+', p[3]): continue
        name = p[4]; rest = p[5:]
        unit = (rest[0][:-2] + '/' + rest[1]) if len(rest) >= 2 and rest[0].endswith('.a') else rest[0]
        if name.startswith('.') or not size: continue
        funcs[addr] = (name, size); units.append((addr, addr + size, unit))
    return funcs, units


# SDK functions that load the address of a string no other function uses, on every SDK version (for games whose SDK the
# signature database does not cover, e.g. Luigi's Mansion): string -> function name
STRING_ANCHORS = [(b'Dolphin OS $Revision', 'OSInit'),
                  # SDK functions that print their own (release-build) messages: the one piece that loads the string is the function.
                  # OSCheckHeap was left unnamed in most games (newer SDK builds than the signature references): the translated copy
                  # walks the SDK's heap table, which the host heap never fills in, so it failed every call (Star Fox Assault).
                  (b'OSCheckHeap: Failed HeapArray', 'OSCheckHeap', 'self'), (b'\nOSDumpHeap(%d):', 'OSDumpHeap', 'self')]
def string_anchor_names(P, W, pieces, named):
    """-> {piece start: name} for unnamed pieces that materialise (lis + addi/ori) the address of an anchor string"""
    have = set(named.values()); out = {}
    for needle, name, *mode in STRING_ANCHORS:
        if name in have: continue
        targets = set()
        for g in P.seg:
            if g['kind'] != 'data': continue
            d = bytes(g['data']); i = d.find(needle)
            while i >= 0:
                j = i
                while j > 0 and d[j - 1] != 0 and i - j < 8: j -= 1   # the literal may start a few bytes earlier ("\n...")
                targets.add(g['addr'] + j); targets.add(g['addr'] + i)
                i = d.find(needle, i + 1)
        if not targets: continue
        hits = []
        for p in pieces:   # every piece (the banner helper itself may already carry a name)
            regs = {}
            for a in p['vis']:   # linear register tracking of lis / addi / ori chains (string tables use base + offset)
                w = W.get(a)
                if w is None: continue
                op = w >> 26; rd = ppc.rD(w); ra = ppc.rA(w)
                v = None
                if op == 15 and ra == 0: v = (w & 0xffff) << 16
                elif op == 15 and ra in regs: v = (regs[ra] + ((w & 0xffff) << 16)) & 0xffffffff
                elif op == 14 and ra in regs: v = (regs[ra] + ppc.simm(w)) & 0xffffffff
                elif op == 24 and rd in regs: v = regs[rd] | (w & 0xffff); rd = ra   # ori rA, rS, imm
                if v is not None:
                    regs[rd] = v
                    if v in targets: hits.append(p['start']); break
                elif op in (14, 15, 24, 31, 32, 21): regs.pop(rd if op != 24 else ra, None)
        hits = sorted(set(hits))
        if len(hits) != 1: continue
        if mode and mode[0] == 'self':
            if hits[0] not in named: out[hits[0]] = name
            continue
        # The banner may be printed by a helper that OSInit calls: OSInit is the function __start (the DOL entry) calls that
        # either is that piece or calls it directly.
        h = hits[0]; byst = {p['start']: p for p in pieces}
        ent = byst.get(P.dol.entry)
        chosen = None
        if ent:
            for cal in ent.get('calls', ()):
                cp = byst.get(cal)
                if cal == h or (cp and h in cp.get('calls', ())): chosen = cal; break
        if chosen is not None and chosen not in named: out[chosen] = name
    return out


def card_getter_kind(W, p):
    """CARDGetEncoding stores id->encode, a halfword 0x24 into the card's work area (lwz workArea; lhz 0x24); CARDGetMemSize
    stores card->size, the halfword at 8 of the control block itself"""
    lhz = {W[a] & 0xffff for a in p.get('vis', ()) if W.get(a, 0) >> 26 == 40}
    if 0x24 in lhz: return 'CARDGetEncoding'
    if 8 in lhz: return 'CARDGetMemSize'
    return None


FORCED = {}   # T60: address -> name found by a decisive shape test; replaces the same name on another address (by_shape)
def shape_names(W, pieces, named):
    """SDK functions recognised by their (version-independent) shape when signatures miss them:
       VIWaitForRetrace: OSDisableInterrupts; x = __VIRetraceCount(r13); do OSSleepThread(&queue(r13)) while (count == x);
                         OSRestoreInterrupts"""
    have = set(named.values()); out = {}
    addr = {v: k for k, v in named.items()}
    need = ('OSDisableInterrupts', 'OSSleepThread', 'OSRestoreInterrupts')
    if 'VIWaitForRetrace' not in have and all(n in addr for n in need):
        cand = []
        for p in pieces:
            if p['start'] in named or p['size'] > 0x80: continue
            calls = set(p.get('calls', ()))
            if calls != {addr[n] for n in need}: continue
            loads = [W[a] & 0xffff for a in p['vis'] if W.get(a, 0) >> 26 == 32 and (W[a] >> 16) & 31 == 13]
            if len(loads) >= 2 and len(set(loads)) == 1: cand.append(p['start'])
        if len(cand) == 1: out[cand[0]] = 'VIWaitForRetrace'
    # VISetNextFrameBuffer(fb) (vi.c): enabled = OSDisableInterrupts(); HorVer.bufAddr = fb; FlushFlag = 1 (small data);
    # setFbbRegs(&HorVer, &tfbb, &bfbb, &rtfbb, &rbfbb) (five pointers into one record); OSRestoreInterrupts(enabled).
    # VISetNextRightFrameBuffer looks the same but stores rbufAddr, the field before rtfbb (4th argument); bufAddr is
    # the field before tfbb (2nd argument).  Games whose VI library the signatures miss (Tony Hawk's Pro Skater 3: no
    # "vi" range at all) ran the SDK's own copy, which only fills register shadows: a movie player that decodes
    # straight into the frame buffer (HVQM4) was never shown - black boot movies, no present for minutes, Windows
    # "not responding".  The host version shows such CPU-written frames (runtime/hle/vi_dvd_pad.c).  Checked on THPS3
    # (0x80131b8c) and on Sunshine, Viewtiful Joe and Pikmin, where it finds the function the signatures name.
    if 'VISetNextFrameBuffer' not in have and 'OSDisableInterrupts' in addr and 'OSRestoreInterrupts' in addr:
        di, ri = addr['OSDisableInterrupts'], addr['OSRestoreInterrupts']; cand = []
        for p in pieces:
            if p['start'] in named or p['size'] > 0x80: continue
            cs = set(p.get('calls', ()))
            if len(cs) != 3 or not {di, ri} <= cs: continue
            if named.get(next(iter(cs - {di, ri}))) not in (None, 'setFbbRegs'): continue   # the SDK's static helper (alignment may name it)
            ws = [W.get(a, 0) for a in sorted(p['vis'])]
            one = {(w >> 21) & 31 for w in ws if w >> 26 == 14 and (w >> 16) & 31 == 0 and (w & 0xffff) == 1}           # li rX, 1
            if not any(w >> 26 == 36 and (w >> 16) & 31 == 13 and (w >> 21) & 31 in one for w in ws): continue       # stw rX, FlushFlag(r13)
            args = {}
            for w in ws:   # addi r3..r7, rB, d
                if w >> 26 == 14 and 3 <= (w >> 21) & 31 <= 7 and (w >> 16) & 31 not in (0, 1, 2, 13): args[(w >> 21) & 31] = ((w >> 16) & 31, w & 0xffff)
            if set(args) != {3, 4, 5, 6, 7} or len({b for b, _ in args.values()}) != 1: continue
            base, d4 = args[4]
            if any(w >> 26 == 36 and (w >> 16) & 31 == base and (w & 0xffff) + 4 == d4 for w in ws): cand.append(p['start'])   # stw fb, bufAddr(rB)
        if len(cand) == 1: out[cand[0]] = 'VISetNextFrameBuffer'
    # CARDFastDeleteAsync(chan, fileNo, cb) sits right before CARDDeleteAsync (CARDDelete.c) and, like it, updates the
    # directory (__CARDUpdateDir); games whose reference disc never linked it left it unnamed, so deleting a save ran
    # the hardware card code and failed ("Failed to delete save data").  Its sync wrapper CARDFastDelete (two calls:
    # CARDFastDeleteAsync, __CARDSync) follows it when linked.
    if 'CARDDeleteAsync' in addr and '__CARDUpdateDir' in addr:
        ps = sorted(pieces, key=lambda p: p['start'])
        i = next((k for k, p in enumerate(ps) if p['start'] == addr['CARDDeleteAsync']), None)
        if i and i >= 2:
            p1, p2 = ps[i - 1], ps[i - 2]
            ud = addr['__CARDUpdateDir']; sy = addr.get('__CARDSync')
            if p1['start'] not in named and ud in set(p1.get('calls', ())):   # ... CARDFastDeleteAsync | CARDDeleteAsync
                if 'CARDFastDeleteAsync' not in have: out[p1['start']] = 'CARDFastDeleteAsync'
            elif p1['start'] not in named and p2['start'] not in named and sy and ud in set(p2.get('calls', ())) \
                    and set(p1.get('calls', ())) == {p2['start'], sy}:       # CARDFastDeleteAsync | CARDFastDelete | CARDDeleteAsync
                if 'CARDFastDeleteAsync' not in have: out[p2['start']] = 'CARDFastDeleteAsync'
                if 'CARDFastDelete' not in have: out[p1['start']] = 'CARDFastDelete'
    # CARDGetEncoding / CARDGetMemSize (CARDBios.c) sit right before CARDGetSectorSize and look exactly like it (lock the
    # control block, store one field, unlock).  Left unnamed they read the SDK's control block, which the host card never
    # fills, and failed: Naruto: Clash of Ninja 2 called the card damaged.
    if 'CARDGetSectorSize' in addr:
        ps = sorted(pieces, key=lambda p: p['start'])
        i = next((k for k, p in enumerate(ps) if p['start'] == addr['CARDGetSectorSize']), None)
        if i is not None:
            want = set(ps[i].get('calls', ()))
            for k, nm in ((i - 1, 'CARDGetMemSize'), (i - 2, 'CARDGetEncoding')):
                if k < 0: break
                q = ps[k]
                if q['start'] in named or set(q.get('calls', ())) != want or q['size'] > 0x100: break
                nm = card_getter_kind(W, q) or nm   # by what it reads: SDKs without CARDGetMemSize have only the encoding getter here
                if nm not in have and nm not in out.values(): out[q['start']] = nm
    # DVD seeks (dvd.c / dvdfs.c): DVDSeekAbsAsyncPrio sits between DVDReadAbsAsyncPrio and DVDReadAbsAsyncForBS and
    # calls the same routines; DVDSeekAsyncPrio(fi, off, cb, prio) is the only other caller of it without a sleep and
    # DVDSeekPrio (the synchronous one) the caller that sleeps on the DVD thread queue.  Left unnamed (Crash Tag Team
    # Racing), the game's loader thread issued a seek to the drive hardware and slept forever.
    ps = sorted(pieces, key=lambda p: p['start'])
    if 'DVDSeekAbsAsyncPrio' not in have and 'DVDReadAbsAsyncPrio' in addr:
        i = next((k for k, p in enumerate(ps) if p['start'] == addr['DVDReadAbsAsyncPrio']), None)
        if i is not None and i + 1 < len(ps):
            q = ps[i + 1]; rc = set(ps[i].get('calls', ()))
            if q['start'] not in named and rc and set(q.get('calls', ())) == rc and ('DVDReadAbsAsyncForBS' not in addr or i + 2 < len(ps) and ps[i + 2]['start'] == addr['DVDReadAbsAsyncForBS']):
                out[q['start']] = 'DVDSeekAbsAsyncPrio'; addr['DVDSeekAbsAsyncPrio'] = q['start']
    if 'DVDSeekAbsAsyncPrio' in addr:
        sk = addr['DVDSeekAbsAsyncPrio']; slp = addr.get('OSSleepThread')
        callers = [p for p in pieces if p['start'] not in named and p['start'] not in out and sk in set(p.get('calls', ())) and p['size'] <= 0x140]
        asy = [p for p in callers if slp not in set(p.get('calls', ()))]; syn = [p for p in callers if slp and slp in set(p.get('calls', ()))]
        if 'DVDSeekAsyncPrio' not in have and len(asy) == 1: out[asy[0]['start']] = 'DVDSeekAsyncPrio'
        if 'DVDSeekPrio' not in have and len(syn) == 1: out[syn[0]['start']] = 'DVDSeekPrio'
    # ARQGetChunkSize (arq.c): "lwz r3, __ARQChunkSize(r13); blr", the last function of arq.c.  Too small for a
    # signature; left unnamed it reads the SDK's chunk size, which the host ARQInit never sets, and returns 0 - Pokemon
    # Colosseum then sized its sound buffers with it, failed "can't open WAVE File" for every sample bank and played no
    # sound or music at all.  The chunk-size global is one of the small-data words __ARQServiceQueueLo loads.
    if 'ARQGetChunkSize' not in have and '__ARQServiceQueueLo' in addr:
        q = next((p for p in pieces if p['start'] == addr['__ARQServiceQueueLo']), None)
        offs = {W[a] & 0xffff for a in (q['vis'] if q else ()) if W.get(a, 0) >> 26 == 32 and (W[a] >> 16) & 31 == 13}
        lo = addr['__ARQServiceQueueLo']
        cand = [p['start'] for p in pieces if p['start'] not in named and lo < p['start'] < lo + 0x800
                and W.get(p['start'], 0) >> 16 == 0x806d and (W[p['start']] & 0xffff) in offs and W.get(p['start'] + 4) == 0x4e800020]
        if len(cand) == 1: out[cand[0]] = 'ARQGetChunkSize'
    # GXGetGPStatus(overhi, underlow, readIdle, cmdIdle, brkpt): a leaf that loads __cpReg from small data, reads the
    # 16-bit CP status register and stores one bit to each of r3..r7.  Translated, it reads RAM (0xCC000000 aliases the
    # disc header) and reports a GPU that is never idle -- Pokemon XD then resets the GPU forever.
    if 'GXGetGPStatus' not in have:
        cand = []
        for p in pieces:
            if p['start'] in named or p['size'] > 0x80 or p.get('calls'): continue
            ws = [W.get(a, 0) for a in sorted(p['vis'])]
            if not ws or ws[0] >> 26 != 32 or (ws[0] >> 16) & 31 != 13: continue           # lwz rX, d(r13)
            if not any(w >> 26 == 40 for w in ws): continue                                # lhz
            stb = {(w >> 16) & 31 for w in ws if w >> 26 == 38}
            if stb == {3, 4, 5, 6, 7}: cand.append(p['start'])
        if len(cand) == 1: out[cand[0]] = 'GXGetGPStatus'
    # MSL __setjmp / longjmp by their first instructions (the register save/restore layout is fixed):
    #   __setjmp: mflr r5; mfcr r6; stw r5,0(r3)      longjmp: lwz r5,0(r3); lwz r6,4(r3); mtlr r5
    # They need special code (a host setjmp at the call site): unnamed, longjmp's return to the setjmp call site looked
    # like a task switch and died on "no function at guest address" (Simpsons, Ed Edd n Eddy, Digimon World 4).
    for nm_, sig in (('__setjmp', (0x7ca802a6, 0x7cc00026, 0x90a30000)), ('longjmp', (0x80a30000, 0x80c30004, 0x7ca803a6))):
        if nm_ in have or (nm_ == '__setjmp' and 'setjmp' in have): continue
        hits = [p['start'] for p in pieces if all(W.get(p['start'] + 4 * k) == w for k, w in enumerate(sig))]
        if len(hits) == 1 and hits[0] not in named: out[hits[0]] = nm_
    # OSLink / OSLinkFixed: one-call wrappers around OSLink.c's static Link(info, bss, fixed).  Unnamed, the game linked
    # its modules itself, in RAM, and called their prolog at the load address - code that only exists translated at the
    # module's build address ("no function at guest address 0x801ac3f8": Super Monkey Ball 2).
    if 'Link' in addr and ('OSLink' not in have or 'OSLinkFixed' not in have):
        for p in pieces:
            if p['start'] in named or p['size'] > 0x40 or set(p.get('calls', ())) != {addr['Link']}: continue
            li5 = [W[a] & 0xffff for a in sorted(p['vis']) if W.get(a, 0) >> 26 == 14 and (W[a] >> 21) & 31 == 5 and (W[a] >> 16) & 31 == 0]
            nm_ = 'OSLinkFixed' if li5 == [1] else 'OSLink' if li5 == [0] else None
            if nm_ and nm_ not in have and nm_ not in out.values(): out[p['start']] = nm_
        # older SDKs have no wrapper: OSLink(info, bss) is the whole function, which the signatures call "Link"
        if 'OSLink' not in have and 'OSLink' not in out.values() and 'OSLinkFixed' not in out.values():
            out[addr['Link']] = 'OSLink'
    # gc2pc_oldlink: the oldest SDKs (Super Monkey Ball 1, 2001) have no signature match for OSLink.c: Link(info, bss) is one
    # big function calling an empty notify stub and Relocate(), which reports through OSReport and decodes the REL
    # relocation opcodes (cmplwi 201 = R_DOLPHIN_NOP, 203 = R_DOLPHIN_END).  Unnamed, the game relocated the module in
    # its own heap and called the prolog there: "no function at guest address 0x813a12d0".  OSUnlink is the same shape, smaller.
    # T60: this shape is decisive, so it is also tried when something else already carries the name: on a PC with reference
    # discs the alignment put "OSLink" on an unrelated function (later dropped as an outlier, or kept), the shape test was
    # skipped, and the game linked its modules itself again (Super Monkey Ball 1 and 2: "code that is not part of the
    # translated program").  A hit here replaces the other name (see FORCED and by_shape).
    # T60b: also when alignment called the function "Link" (the reference SDK's internal name): Wario World on a PC with
    # reference discs got no OSLink at all and ran its own loader ("no function at guest address 0x381ac3d6").
    if 'OSLink' not in out.values() and 'OSReport' in addr and W is not None and (('OSLink' not in have) or not os.environ.get('GC2PC_NO_LINKSHAPE')):
        import struct as _st_
        by_start = {p['start']: p for p in pieces}
        def _size(p): return max(p['vis']) + 4 - p['start']
        def _is_stub(a): return a in by_start and _size(by_start[a]) == 4 and W.get(a) == 0x4e800020
        def _has_reloc_ops(p):
            imms = {W.get(a, 0) & 0xffff for a in p['vis'] if W.get(a, 0) >> 26 in (10, 11)}
            return {201, 203} <= imms
        relocs = {p['start'] for p in pieces if 0x100 <= _size(p) <= 0x400 and addr['OSReport'] in p.get('calls', ()) and _has_reloc_ops(p)}
        lk = []
        for p in pieces:
            if (p['start'] in named and named[p['start']] not in ('OSLink', 'OSUnlink', 'Link')) or not (0x40 <= _size(p) <= 0x300): continue
            cs = set(p.get('calls', ()))
            if len(cs & relocs) == 1 and any(_is_stub(c) for c in cs): lk.append(p)
        lk.sort(key=_size, reverse=True)
        if len(lk) == 2 and _size(lk[0]) > 0x150:
            for _n in ('OSLink', 'OSLinkFixed'):
                _cur = by_start.get(addr.get(_n))
                if _cur is not None and (_cur['start'] == lk[0]['start'] or lk[0]['start'] in _cur.get('calls', ())):
                    lk = []; break   # the name is already on this function (or on its one-call wrapper)
        if len(lk) == 2 and _size(lk[0]) > 0x150:
            out[lk[0]['start']] = 'OSLink'; FORCED[lk[0]['start']] = 'OSLink'
            if 'OSUnlink' not in out.values(): out[lk[1]['start']] = 'OSUnlink'; FORCED[lk[1]['start']] = 'OSUnlink'
            if named.get(lk[0]['start']) != 'OSLink': print(f"named by its shape (old SDK link code): OSLink at {lk[0]['start']:08x}, OSUnlink at {lk[1]['start']:08x}")
    # VISetPreRetraceCallback / VISetPostRetraceCallback: OSDisableInterrupts; old = cb(r13); cb(r13) = new;
    # OSRestoreInterrupts; return old.  Left unnamed, the game's callbacks go into the SDK's variables, which the host
    # retrace never reads - Pokemon Colosseum's triple-buffer manager waited forever for its retrace callback to free a
    # framebuffer.  Which one is which: the retrace handler loads the pre-retrace callback first (else link order).
    if 'OSDisableInterrupts' in addr and 'OSRestoreInterrupts' in addr:
        di = {addr['OSDisableInterrupts'], addr['OSRestoreInterrupts']}
        cand = {}
        for p in pieces:
            if p['start'] in named or p['size'] > 0x60 or set(p.get('calls', ())) != di: continue
            ws = [W.get(a, 0) for a in sorted(p['vis'])]
            lds = {w & 0xffff for w in ws if w >> 26 == 32 and (w >> 16) & 31 == 13}
            sts = {w & 0xffff for w in ws if w >> 26 == 36 and (w >> 16) & 31 == 13}
            if len(lds) == 1 and lds == sts: cand[p['start']] = lds.pop()
        # many libraries have setters of this shape: keep the adjacent pair of neighbouring variables inside the VI library
        vi = [k for k, v in list(named.items()) + list(out.items()) if v.startswith('VI')]   # (VIWaitForRetrace may only just have been named above)
        ks = sorted(cand); pairs = []
        for a, b in zip(ks, ks[1:]):
            if b - a <= 0x60 and abs(cand[a] - cand[b]) == 4 and any(abs(a - v) < 0x2000 for v in vi): pairs.append((a, b))
        if len(pairs) == 1 and ('VISetPreRetraceCallback' not in have or 'VISetPostRetraceCallback' not in have):
            a, b = pairs[0]
            order = None
            for p in pieces:   # the retrace handler: the one function that loads both callback variables
                seq = [W[x] & 0xffff for x in sorted(p['vis']) if W.get(x, 0) >> 26 == 32 and (W[x] >> 16) & 31 == 13 and (W[x] & 0xffff) in (cand[a], cand[b])]
                if cand[a] in seq and cand[b] in seq: order = seq; break
            pre, post = (a, b) if not order or order.index(cand[a]) < order.index(cand[b]) else (b, a)
            if 'VISetPreRetraceCallback' not in have: out[pre] = 'VISetPreRetraceCallback'
            if 'VISetPostRetraceCallback' not in have: out[post] = 'VISetPostRetraceCallback'
        # a lone setter (the other one was not linked: Luigi's Mansion has only VISetPostRetraceCallback): the retrace
        # handler loads both callbacks into r12 to call them, pre-retrace first
        if not pairs and ('VISetPreRetraceCallback' not in have or 'VISetPostRetraceCallback' not in have):
            near = [a for a in cand if any(abs(a - v) < 0x2000 for v in vi)]
            def r12_loads(p):
                return [W[x] & 0xffff for x in sorted(p['vis']) if W.get(x, 0) >> 26 == 32 and (W[x] >> 16) & 31 == 13 and (W[x] >> 21) & 31 == 12]
            for a in near:
                for p in pieces:
                    if p['start'] == a or not any(abs(p['start'] - v) < 0x2000 for v in vi): continue
                    seq = list(dict.fromkeys(r12_loads(p)))
                    # gc2pc_visetter: some SDK builds' handler loads a third callback (Tiger Woods 2005: [x, pre, post]):
                    # the last one loaded is the post-retrace callback
                    if cand[a] in seq and len(seq) >= 2:
                        k_ = seq.index(cand[a])
                        nm_ = 'VISetPreRetraceCallback' if k_ == 0 and len(seq) == 2 else 'VISetPostRetraceCallback' if k_ == len(seq) - 1 else None
                        if nm_ and nm_ not in have and nm_ not in out.values(): out[a] = nm_
                        break
        # GX's two callback setters sit right before the interrupt handlers that call them (GXMisc.c):
        # GXSetDrawSyncCallback | GXTokenInterruptHandler | GXSetDrawDoneCallback | GXFinishInterruptHandler.
        # Unnamed, a game waiting for its draw-done callback to clear a flag waited forever (Pokemon Colosseum).
        for handler, setter in (('GXTokenInterruptHandler', 'GXSetDrawSyncCallback'), ('GXFinishInterruptHandler', 'GXSetDrawDoneCallback')):
            if setter in have or handler not in addr: continue
            for st in cand:
                pc = next(p for p in pieces if p['start'] == st)
                if st + pc['size'] == addr[handler] or 0 < addr[handler] - st <= pc['size'] + 8: out[st] = setter
        # gc2pc_bpsetter: GXSetBreakPtCallback (GXFifo.c) has the same shape and sits in the GX library, away from the
        # GXMisc pair above.  Unnamed it stored the game's frame-sync callback in the SDK's own variable, which the host
        # never calls, so Tiger Woods 2005 waited forever for it.  Only when exactly one other GX setter is left.
        if 'GXSetBreakPtCallback' not in have and 'GXSetBreakPtCallback' not in out.values():
            gx = [k for k, v in list(named.items()) + list(out.items()) if v.startswith('GX')]
            if gx:
                lo_, hi_ = min(gx) - 0x1000, max(gx) + 0x1000
                left = [st for st in cand if lo_ <= st <= hi_ and st not in out and st not in named]
                if len(left) == 1: out[left[0]] = 'GXSetBreakPtCallback'
        # gc2pc_bpenable: in GXFifo.c GXSetBreakPtCallback is followed by GXEnableBreakPt and GXDisableBreakPt.  Left
        # translated they write the CP breakpoint registers in guest memory, which the host never reads, so the
        # breakpoint callback (a game's frame-sync) never fired.  Named only when the sizes fit.
        bp_ = [a for a, n in list(named.items()) + list(out.items()) if n == 'GXSetBreakPtCallback']
        if bp_:
            by_ = {p_['start']: p_ for p_ in pieces}
            p0_ = by_.get(bp_[0])
            p1_ = by_.get(bp_[0] + p0_['size']) if p0_ else None
            p2_ = by_.get(p1_['start'] + p1_['size']) if p1_ else None
            if p1_ and p2_ and 0x60 <= p1_['size'] <= 0xc0 and 0x30 <= p2_['size'] <= 0x70:
                for p_, nm_ in ((p1_, 'GXEnableBreakPt'), (p2_, 'GXDisableBreakPt')):
                    if p_['start'] not in named and p_['start'] not in out and nm_ not in have and nm_ not in out.values() and nm_ not in named.values():
                        out[p_['start']] = nm_
        # gc2pc_bpshape: GXEnableBreakPt by what it does, for an SDK build where the neighbours of GXSetBreakPtCallback do not
        # line up with the layout above (Mario Golf: the setter sits inside a piece the partition started earlier): the
        # function that writes the breakpoint address (sth 0x3c / 0x3e of the CP registers) and sets the control register's
        # 0x22 bits (ori ...,0x22).  Left translated, its CP stores never reached the host and the game's frame-sync
        # breakpoint callback never fired.
        if 'GXEnableBreakPt' not in have and 'GXEnableBreakPt' not in named.values():
            for p_ in pieces:
                if p_['size'] > 0x120 or p_['start'] in named or p_['start'] in out: continue
                ws_ = [W.get(x, 0) for x in sorted(p_['vis'])]
                if (any(w >> 26 == 44 and (w & 0xffff) == 0x3c for w in ws_) and any(w >> 26 == 44 and (w & 0xffff) == 0x3e for w in ws_)
                        and (any(w >> 26 == 24 and (w & 0xffff) == 0x22 for w in ws_)
                             or (any(w >> 26 == 24 and (w & 0xffff) == 0x02 for w in ws_) and any(w >> 26 == 24 and (w & 0xffff) == 0x20 for w in ws_)))   # T60: older builds set the two bits one at a time (Tony Hawk's Pro Skater 3)
                        and sum(1 for w in ws_ if w >> 26 == 21) >= 3):   # (it first clears both bits: two more rlwinm)
                    out[p_['start']] = 'GXEnableBreakPt'; break
        # T60: some SDK builds (Mario Golf, Mario Power Tennis) have a second, simpler copy right before it (no bit clearing:
        # ori 0x22 + sth 0x3c/0x3e, fewer than 3 rlwinm) that the game also calls.  Left translated, its breakpoints never
        # reached the host either.  Named GXEnableBreakPt2 (same host function).  GC2PC_NO_BP2=1 turns this off.
        _en = [a for a, n in list(named.items()) + list(out.items()) if n == 'GXEnableBreakPt']
        if _en and 'GXEnableBreakPt2' not in have and not os.environ.get('GC2PC_NO_BP2'):
            for p_ in pieces:
                if p_['size'] > 0x120 or p_['start'] in named or p_['start'] in out or abs(p_['start'] - _en[0]) > 0x200: continue
                ws_ = [W.get(x, 0) for x in sorted(p_['vis'])]
                if (any(w >> 26 == 44 and (w & 0xffff) == 0x3c for w in ws_) and any(w >> 26 == 44 and (w & 0xffff) == 0x3e for w in ws_)
                        and any(w >> 26 == 24 and (w & 0xffff) == 0x22 for w in ws_)):
                    out[p_['start']] = 'GXEnableBreakPt2'; break
    # T99z69: __OSSetInterruptHandler(n, fn) (OSInterrupt.c) is 6 words, too short for a signature, and look-alikes elsewhere
    # take its signature hit (the Game Boy Player disc: matched at 0x80067a64, dropped as far away).  It sits right before
    # __OSGetInterruptHandler and reads the same table: lwz rB, table(r13) ... lwzx r3, rB, rX; stwx r4, rB, rX; blr.
    # Left unnamed, the game's interrupt handlers went into its own table, never into gc2pc's.  GC2PC_NO_SETIRQSHAPE=1: off.
    if '__OSSetInterruptHandler' not in have and '__OSGetInterruptHandler' in addr and not os.environ.get('GC2PC_NO_SETIRQSHAPE'):
        g_ = addr['__OSGetInterruptHandler']
        gt = {W.get(g_ + i, 0) & 0xffff for i in range(0, 0x18, 4) if W.get(g_ + i, 0) >> 26 == 32 and (W.get(g_ + i, 0) >> 16) & 31 == 13}
        for p_ in pieces:
            if p_['start'] + p_['size'] != g_ or p_['size'] > 0x20 or p_['start'] in named or p_['start'] in out: continue
            ws_ = [W.get(x, 0) for x in range(p_['start'], g_, 4)]
            base = {(w >> 21) & 31 for w in ws_ if w >> 26 == 32 and (w >> 16) & 31 == 13 and (w & 0xffff) in gt}   # lwz rB, table(r13)
            if (base and any(w >> 26 == 31 and (w >> 1) & 0x3ff == 23 and (w >> 16) & 31 in base for w in ws_)      # lwzx r3, rB, rX
                    and any(w >> 26 == 31 and (w >> 1) & 0x3ff == 151 and (w >> 16) & 31 in base for w in ws_)):     # stwx r4, rB, rX
                out[p_['start']] = '__OSSetInterruptHandler'
    return out


def sdk_outliers(named, gap=0x3000, margin=0x2000, min_core=6):
    """{addr: name} -> the SDK names that lie outside their library's main address run.  The SDK links each library
    as one contiguous block, so a short getter in game code that happens to match an SDK one byte for byte (Dragon Ball
    Z 2: four "OSGetArenaHi/Lo/SetArenaHi/Lo" in game code, the real ones unnamed; Kirby Air Ride: a game function
    named CARDFormatAsync) is wrong, and runs host code in place of the game's.  Exempt: libraries the SDK ships as
    separate objects (DB, the EXI2 debugger stub, THP player sources compiled with the game), C++ names."""
    import sigdb
    by = {}
    for a, n in named.items():
        lb = sigdb.lib_of(n)
        if not lb or a < 0x80006000 or lb in ('db', 'thp', 'demo') or n.startswith('EXI2_') or '__F' in n or '__Q' in n: continue
        if n in ('__OSEnableBarnacle', 'OSReport_PrintSpaces', 'OSPanic', 'OSReport'): continue
        by.setdefault(lb, []).append(a)
    out = {}
    for lb, ad in by.items():
        ad.sort(); runs = [[ad[0]]]
        for a in ad[1:]:
            if a - runs[-1][-1] <= gap: runs[-1].append(a)
            else: runs.append([a])
        core = max(runs, key=len)
        if len(core) < min_core: continue
        lo, hi = core[0] - margin, core[-1] + margin
        for a in ad:
            if not lo <= a <= hi: out[a] = named[a]
    return out


def drop_outliers(named, log=True):
    far = sdk_outliers(named)
    for a, n in sorted(far.items()):
        if log: print(f'name {n} at {a:08x} dropped: far from the rest of its SDK library')
        del named[a]
    return named


def fix_names(pieces, named, W=None):
    """Renames for names alignment gets wrong in a known way.  A two-call wrapper of CARDDeleteAsync + __CARDSync is
    CARDDelete (by name), not CARDFastDelete (by file number): SDK revisions without CARDFastDeleteAsync kept the
    reference's name on it, and deleting a save failed (Crash Bandicoot)."""
    addr = {v: k for k, v in named.items()}
    if 'CARDFastDelete' in addr and 'CARDDeleteAsync' in addr and '__CARDSync' in addr and 'CARDDelete' not in addr:
        p = next((q for q in pieces if q['start'] == addr['CARDFastDelete']), None)
        if p and set(p.get('calls', ())) == {addr['CARDDeleteAsync'], addr['__CARDSync']}:
            named[p['start']] = 'CARDDelete'; print(f"renamed CARDFastDelete at {p['start']:08x} to CARDDelete (it wraps CARDDeleteAsync)")
    # CARDGetMemSize / CARDGetEncoding look alike: a name the reference gave one of them is checked against what the code
    # reads.  SpongeBob: Battle for Bikini Bottom's CARDGetEncoding was called CARDGetMemSize; the host version wrote the
    # card size (4) as the encoding, the game saw a card in the wrong character set and called it corrupt (formatting
    # did not help).
    if W is not None:
        for a, nm in list(named.items()):
            if nm in ('CARDGetMemSize', 'CARDGetEncoding'):
                p = next((q for q in pieces if q['start'] == a), None)
                k = card_getter_kind(W, p) if p else None
                if k and k != nm and k not in named.values():
                    named[a] = k; print(f"renamed {nm} at {a:08x} to {k} (by the field it reads)")
    # CARDGetAttributes / CARDSetAttributes: a small function that only calls __CARDGetStatusEx reads the attributes
    # (CARDGetAttributes); the setter goes through __CARDSync or __CARDSetStatusExAsync.  Pokemon Colosseum's
    # reference called its getter CARDSetAttributes; the host setter wrote nothing back, the game OR'd garbage into the
    # attribute byte and then ran the unnamed guest CARDSetAttributesAsync over card structures that don't exist.
    addr = {v: k for k, v in named.items()}
    gs, ss = addr.get('__CARDGetStatusEx'), addr.get('__CARDSetStatusExAsync')
    if gs:
        for a, nm in list(named.items()):
            if nm in ('CARDSetAttributes', 'CARDGetAttributes'):
                p = next((q for q in pieces if q['start'] == a), None)
                if not p: continue
                cs = set(p.get('calls', ()))
                k = 'CARDGetAttributes' if cs == {gs} else None
                if k and k != nm and k not in named.values():
                    named[a] = k; print(f"renamed {nm} at {a:08x} to {k} (it only reads the status)")
        if ss and 'CARDSetAttributesAsync' not in named.values():
            for p in pieces:
                if p['start'] not in named and set(p.get('calls', ())) == {gs, ss}:
                    named[p['start']] = 'CARDSetAttributesAsync'
                    print(f"named {p['start']:08x} CARDSetAttributesAsync (get status, set status async)"); break
    # __OSReadROM (buffer, length, offset): the boot-ROM read the SDK's font loader uses.  Unnamed, the translated version
    # talked EXI to a ROM that is not there and the font stayed empty (Star Fox Assault drew all its text from that font:
    # every letter came out as nothing).  It has the same calls as the SRAM read, but builds its command from the
    # offset (rlwinm rX,rY,6,0,25) instead of a constant.
    exi = [addr.get(n) for n in ('DCInvalidateRange', 'EXILock', 'EXISelect', 'EXIImm', 'EXISync', 'EXIDma', 'EXIDeselect', 'EXIUnlock')]
    if W is not None and all(exi) and '__OSReadROM' not in named.values():
        want = set(exi)
        for p in pieces:
            if p['start'] in named and named[p['start']] != '__OSReadROM': continue
            if set(p.get('calls', ())) != want: continue
            ws = [W[a] for a in p.get('vis', ()) if a in W]
            if any(w >> 26 == 21 and (w >> 11) & 31 == 6 and (w >> 6) & 31 == 0 and (w >> 1) & 31 == 25 for w in ws):
                named[p['start']] = '__OSReadROM'; print(f"named {p['start']:08x} __OSReadROM (boot-ROM read: EXI calls, command from the offset)"); break
    # GXSetDrawSyncCallback / GXSetDrawDoneCallback have the same shape (swap a callback variable with interrupts off).
    # GXMisc.c keeps them in this order: GXSetDrawSyncCallback, GXTokenInterruptHandler, GXSetDrawDoneCallback,
    # GXFinishInterruptHandler - the two interrupt handlers differ and place them.  Super Monkey Ball's sync setter was
    # called GXSetDrawDoneCallback and its real draw-done setter stayed unnamed: the game's draw-done callback was never
    # called and it waited for it about a second per frame ("GP WAIT TimeOut").
    addr = {v: k for k, v in named.items()}
    tih, fih = addr.get('GXTokenInterruptHandler'), addr.get('GXFinishInterruptHandler')
    if tih and fih and tih < fih:
        st = sorted(q['start'] for q in pieces)
        i = st.index(tih) if tih in st else -1
        if 0 < i < len(st) - 1 and st[i + 1] < fih:
            for a, want in ((st[i - 1], 'GXSetDrawSyncCallback'), (st[i + 1], 'GXSetDrawDoneCallback')):
                p = next((q for q in pieces if q['start'] == a), None)
                if not p or len(p.get('vis', ())) > 24 or named.get(a) == want: continue
                other = addr.get(want)
                if other is not None and other != a: del named[other]
                print(f"named {a:08x} {want} (was {named.get(a)}; by its place next to the GX interrupt handlers)")
                named[a] = want
    # gc2pc_bpcb2: GXSetBreakPtCallback(cb) (GXFifo.c) sits right before GXEnableBreakPt: old = BreakPtCB(r13);
    # OSDisableInterrupts; BreakPtCB = cb; OSRestoreInterrupts; return old.  A 2001-era SDK has no reference signature for it
    # (alignment guessed GXSetDrawDoneCallback, the rule above removed that), so it ran the game's own copy, which writes a
    # guest variable the host never reads: the breakpoint callback of a game that drives its display through the GX FIFO
    # breakpoints (Tony Hawk's Pro Skater 3, Neversoft's engine) never ran and its display thread woke on an empty queue
    # ("queue underflow" OSPanic).
    addr = {v: k for k, v in named.items()}
    if W is not None and 'GXSetBreakPtCallback' not in addr and all(n in addr for n in ('OSDisableInterrupts', 'OSRestoreInterrupts', 'GXEnableBreakPt')):
        ps_ = sorted(pieces, key=lambda p: p['start'])
        for i_, p_ in enumerate(ps_[1:], 1):
            if p_['start'] != addr['GXEnableBreakPt']: continue
            # T60: one or two functions back (Mario Golf has a second GXEnableBreakPt copy in between)
            for q_ in (ps_[i_ - 1], ps_[i_ - 2] if i_ >= 2 else None):
                if q_ is None or (q_['start'] in named and named[q_['start']] != 'GXEnableBreakPt2') or q_['size'] > 0x60: continue
                if set(q_.get('calls', ())) != {addr['OSDisableInterrupts'], addr['OSRestoreInterrupts']}: continue
                ld_ = [W[a] & 0xffff for a in q_['vis'] if W.get(a, 0) >> 26 == 32 and (W[a] >> 16) & 31 == 13]
                st_ = [W[a] & 0xffff for a in q_['vis'] if W.get(a, 0) >> 26 == 36 and (W[a] >> 16) & 31 == 13]
                if len(ld_) == 1 and len(st_) == 1 and ld_ == st_:
                    named[q_['start']] = 'GXSetBreakPtCallback'; print(f"named {q_['start']:08x} GXSetBreakPtCallback (just before GXEnableBreakPt)")
                    break
            break
    # Small OSThread accessors are matched by shape alone, and a game helper of the same shape takes the name: Pokemon XD's
    # heap code has "lwz r0,0xc(r3); cmpwi r0,0; bne; li r3,0x20; blr" (a header size), which was called
    # OSIsThreadSuspended.  The host version returned 0/1 instead of 0x20, the heap placed its free-block links inside
    # blocks it had just handed out, and the game's object pool and heap gave out the same memory (the boot task then
    # read a pointer as its state and spun forever: "stopped responding after 1 frame").  The name is kept only when the
    # function reads the OSThread field it is about.
    if W is not None:
        FIELD = {'OSIsThreadSuspended': 0x2cc, 'OSIsThreadTerminated': 0x2c8}
        for a, nm in list(named.items()):
            want = FIELD.get(nm)
            if want is None: continue
            p = next((q for q in pieces if q['start'] == a), None)
            if not p: continue
            offs = [W[x] & 0xffff for x in sorted(p.get('vis', ()))[:8] if x in W and W[x] >> 26 in (32, 40, 42) and (W[x] >> 16) & 31 == 3]
            if offs and want not in offs:
                del named[a]; print(f"unnamed {nm} at {a:08x} (reads field {offs[0]:#x}, not the OSThread field {want:#x})")
    # The asynchronous DVD stream requests all have one shape (store the command number in the block, issue it), so
    # alignment can shift their names by one.  Each one's command number is checked and gives the right name: Pac-Man
    # World Rally's DVDStopStreamAtEndAsync (command 8) was called DVDCancelStreamAsync, so the host stopped the music
    # stream right after the game started it ("music missing, sound effects fine").
    if W is not None:
        CMD = {6: 'DVDPrepareStreamAbsAsync', 7: 'DVDCancelStreamAsync', 8: 'DVDStopStreamAtEndAsync', 9: 'DVDGetStreamErrorStatusAsync',
               10: 'DVDGetStreamPlayAddrAsync', 11: 'DVDGetStreamStartAddrAsync', 12: 'DVDGetStreamLengthAsync'}
        def dvd_cmd(p):
            if not p or len(p.get('vis', ())) > 160: return None
            vis = sorted(p.get('vis', ()))
            cmd = [W[x] & 0xffff for x in vis[:10] if x in W and W[x] >> 26 == 14 and (W[x] >> 16) & 31 == 0]   # li rD, N
            st8 = any(x in W and W[x] >> 26 == 36 and (W[x] & 0xffff) == 8 for x in vis[:16])   # stw rS, 8(rA): block->command
            cb4 = any(x in W and W[x] >> 26 == 36 and (W[x] & 0xffff) == 0x28 and (W[x] >> 21) & 31 == 4 for x in vis[:16])   # stw r4, 0x28(rA): the caller's callback (the synchronous version stores its own)
            return cmd[0] if st8 and cb4 and len(cmd) == 1 and cmd[0] in CMD else None
        fix = {}
        at = [a for a, nm in named.items() if nm in CMD.values()]
        for p in pieces:   # the named stream requests and their unnamed neighbours (the one a shifted name left out)
            a = p['start']
            if not at or not (min(at) - 0x400 <= a <= max(at) + 0x400): continue
            nm = named.get(a)
            if nm is not None and nm not in CMD.values(): continue
            k = dvd_cmd(p)
            if k is not None and CMD[k] != nm: fix[a] = CMD[k]
        for a, want in fix.items():
            print(f"named {a:08x} {want} (was {named.get(a)}; it issues DVD command {[k for k, v in CMD.items() if v == want][0]})")
        if fix:
            wanted = set(fix.values())
            for a in [a for a, nm in named.items() if nm in wanted and a not in fix]: del named[a]
            named.update(fix)
    # OSDisableScheduler / OSEnableScheduler: interrupts off, a small-data counter +1 / -1, interrupts back on, the old
    # count returned.  Unnamed, they ran translated and changed a counter the host scheduler never read, so it switched
    # threads inside a section the game had closed to switching (Digimon World 4: its loader thread ran on objects the
    # main thread was still building - a NULL call at frame 1).
    if W is not None:
        addr = {v: k for k, v in named.items()}
        di, ri = addr.get('OSDisableInterrupts'), addr.get('OSRestoreInterrupts')
        if di and ri and not ('OSDisableScheduler' in addr and 'OSEnableScheduler' in addr):
            found = {}
            for p in pieces:
                vis = sorted(p.get('vis', ()))
                if len(vis) > 20 or set(p.get('calls', ())) != {di, ri} or (p['start'] in named and named[p['start']] not in ('OSDisableScheduler', 'OSEnableScheduler')): continue
                ws = [W.get(x, 0) for x in vis]
                for k in range(len(ws) - 2):
                    a, b, cc = ws[k], ws[k + 1], ws[k + 2]
                    if a >> 26 == 32 and (a >> 16) & 31 == 13 and b >> 26 == 14 and (b >> 16) & 31 == (a >> 21) & 31 and cc >> 26 == 36 and (cc >> 16) & 31 == 13 and (cc & 0xffff) == (a & 0xffff) and (cc >> 21) & 31 == (b >> 21) & 31:
                        d = b & 0xffff; d = d - 0x10000 if d & 0x8000 else d
                        if d in (1, -1): found.setdefault((a & 0xffff, d), []).append(p['start'])
                        break
            for off in {o for o, _ in found}:
                up, dn = found.get((off, 1), []), found.get((off, -1), [])
                if len(up) == 1 and len(dn) == 1:
                    for a, want in ((up[0], 'OSDisableScheduler'), (dn[0], 'OSEnableScheduler')):
                        if named.get(a) != want:
                            other = addr.get(want)
                            if other is not None and other != a: del named[other]
                            named[a] = want; print(f"named {a:08x} {want} (scheduler counter at r13{off - 0x10000 if off & 0x8000 else off:+#x})")
    # T99z91 gc2pc_tlutshape (Resident Evil 4: the boot logos and title drew nothing, no texture was ever uploaded).  An SDK revision
    # whose GXLoadTlut matches no reference signature stayed translated: it called the TLUT region callback that the host GXInit
    # never set (answered with an empty region, T99s) and wrote the palette load straight to the GPU FIFO, which the host renderer
    # does not turn into a palette, so every colour-indexed texture had none.  GXLoadTlut has a shape of its own: it calls a
    # callback (blrl / bctrl), then writes exactly two BP registers to the FIFO port (li rX,0x61; lis rY,0xCC01; two
    # stb rX,-0x8000(rY)), where GXLoadTexObj writes four or more.  The one unnamed function of that shape is named GXLoadTlut,
    # so the host version runs (it keeps the palette).  GC2PC_NO_TLUTSHAPE=1: off.
    import os as _os
    addr = {v: k for k, v in named.items()}
    if W is not None and not _os.environ.get('GC2PC_NO_TLUTSHAPE') and 'GXLoadTlut' not in addr and 'GXLoadTexObj' in addr:
        cands = []
        for p in pieces:
            if p['start'] in named: continue
            vis = sorted(p.get('vis', ()))
            if not vis or len(vis) > 80: continue
            ws = [W.get(x, 0) for x in vis]
            n61 = sum(1 for w in ws if (w & 0xfc1fffff) == 0x38000061)
            stb = sum(1 for w in ws if w >> 26 == 38 and (w & 0xffff) == 0x8000)
            stw = sum(1 for w in ws if w >> 26 == 36 and (w & 0xffff) == 0x8000)
            lis = any((w & 0xfc1fffff) == 0x3c00cc01 for w in ws)
            cb = any(w in (0x4e800021, 0x4e800421) for w in ws)
            if n61 >= 1 and stb == 2 and stw == 2 and lis and cb: cands.append(p['start'])
        if len(cands) == 1:
            named[cands[0]] = 'GXLoadTlut'
            print(f"named {cands[0]:08x} GXLoadTlut (region callback, then two BP register writes to the FIFO: gc2pc_tlutshape)")
        elif cands:
            print('gc2pc_tlutshape: ' + str(len(cands)) + ' functions have the GXLoadTlut shape: none named (' + ' '.join(f'{a:08x}' for a in cands[:6]) + ')')
    return named


def norm_unit(u):
    """'Dolphin/os/OS.c' / 'sdk/os/OS.c' / 'os/OS.c' -> 'os/OS.c' (the HLE policy works on library-relative paths)"""
    if u is None: return None
    p = u.replace('\\', '/').split('/')
    while len(p) > 1 and p[0].lower() in ('dolphin', 'sdk', 'src', 'libs', 'lib', 'revolution', 'rvl'): p = p[1:]
    return '/'.join(p)


def main(stage, out, provider, dolname='main.dol', refs=(), verify_refs=()):
    t0 = time.time(); P = link.build(stage, dolname)
    known = {}; units = []
    kind, _, arg = provider.partition(':')
    if kind == 'dtk': known, units = dtk_names(P, arg)
    elif kind == 'map': known, units = map_names(arg)
    img, pieces, hard = discover(P, extra_starts=set(known.keys()) | set(getattr(P, 'overlay_entries', ())))
    W = img.words
    print(f'code words {len(W)}  modules {len(P.modules)}  pieces {len(pieces)}  ({time.time() - t0:.0f}s)')
    groups = []
    if kind in ('dtk', 'map'):
        # group pieces under the named function that contains them
        fstarts = sorted(a for a in known if a in W); import bisect
        by = {}
        for i, p in enumerate(pieces):
            j = bisect.bisect_right(fstarts, p['start']) - 1
            if j >= 0:
                fa = fstarts[j]; nm, sz = known[fa]
                if fa <= p['start'] < fa + max(sz, 4): by.setdefault(fa, []).append(i); continue
            by.setdefault(p['start'], []).append(i)
        ustarts = sorted(units)
        def unit_of(a):
            for lo, hi, u in ustarts:
                if lo <= a < hi: return u
            return None
        for fa, idx in sorted(by.items()):
            nm = known.get(fa, (None, 0))[0]
            groups.append(dict(pieces=idx, name=nm, unit=norm_unit(unit_of(fa))))
    elif kind == 'sig':
        import json, sigdb
        sigs = json.load(open(arg))
        plist = [(p['start'], p['size']) for p in pieces]
        named, rng = sigdb.identify(sigs, W, plist)
        print('signature matches:', len(named), ' library ranges:', {k: (f'{a:08x}', f'{b:08x}') for k, (a, b) in sorted(rng.items())})
        def by_shape(named, log):
            add = {}
            for a, nm in list(string_anchor_names(P, W, pieces, named).items()) + list(shape_names(W, pieces, named).items()):
                if FORCED.get(a) == nm and named.get(a) != nm:   # T60: a decisive shape wins over a name alignment put elsewhere
                    for a2 in [x for x, n2 in named.items() if n2 == nm and x != a]:
                        if log: print(f'name {nm} at {a2:08x} replaced: the function with its shape is at {a:08x}')
                        del named[a2]
                    named.pop(a, None)
                if a not in named and nm not in named.values() and nm not in add.values():
                    add[a] = nm
                    if log: print(f'named by its {"string" if nm in ("OSInit", "OSCheckHeap", "OSDumpHeap") else "shape"}: {nm} at {a:08x}')
            return add
        # T79: the reference SDKs come from the profile shipped with the tool (sdk_refs.json.gz), never from the user's
        # other discs, so a game converts the same alone as in a full library.  (refs / verify_refs: maintainer tests only.)
        import sdkprofile
        PA, PV = sdkprofile.load() if not refs else (None, None)
        if refs or PA:
            import sdkalign
            R = PA if PA else [sdkalign.build_reference(d, pr) for d, pr in refs]
            # alignment and shape naming feed each other: a library with no signature hit at all (Luigi's Mansion's VI)
            # is aligned once shapes have named two of its functions, and shapes need the OS names alignment gives
            for rnd in range(3):
                named = sdkalign.name_sdk(W, plist, named, R)
                named = sdkalign.fill_gaps(W, plist, named, R)
                named = drop_outliers(named)
                add = by_shape(named, True)
                named.update(add)
                if not add: break
            print('after alignment with', len(R), 'reference game(s):', len(named))
            import sdkverify
            named = sdkverify.verify(W, plist, named, PV if PA else [sdkverify.reference_tokens(d, pr) for d, pr in list(refs) + list(verify_refs)], rng)
        named.update(by_shape(named, True))
        named = drop_outliers(named)
        named.update(by_shape(named, True))   # T60: a name dropped as an outlier frees its shape test (OSLink in Super Monkey Ball)
        # T86: OSLink.c's Link(info, bss[, fixed]) carries the SDK's internal name "Link" when the profile named it, and nothing
        # replaces a function called "Link": the game then linked its modules itself, in RAM, and called a prolog that only exists
        # translated at the module's build address (Wario World: "no function at guest address 0x381ac3d6" after its first module
        # load).  When no OSLink / OSLinkFixed was named at all, the one "Link" is the game's OSLink (old SDKs have no wrapper; with
        # unnamed wrappers the host OSLink is still reached through them).
        if not any(n in ('OSLink', 'OSLinkFixed') for n in named.values()):
            _l = [a for a, n in named.items() if n == 'Link']
            if len(_l) == 1: named[_l[0]] = 'OSLink'; print(f'Link at {_l[0]:08x} is this game\'s OSLink (no OSLink wrapper named)')
        _lk = sorted((n, a) for a, n in named.items() if n in ('OSLink', 'OSLinkFixed', 'OSUnlink', 'Link'))
        print('module link functions:', ', '.join(f'{n} at {a:08x}' for n, a in _lk) if _lk else 'none named')
        named = fix_names(pieces, named, W)
        # gc2pc_tlutcb: GXSetTlutRegionCallback replaced by the host keeps the callback on the host side only, but the
        # game's own GXLoadTlut (when it was not recognised and stays translated) reads it from the game's GX state:
        # it called a NULL pointer (Tiger Woods 2005, THPS3: "no function at 0x80000000").  Keep the setter translated
        # (it then writes the game's state) unless GXLoadTlut is replaced too, which makes the pair consistent.
        if 'GXSetTlutRegionCallback' in named.values() and 'GXLoadTlut' not in named.values():
            for a in [a for a, n in named.items() if n == 'GXSetTlutRegionCallback']:
                print(f'GXSetTlutRegionCallback at {a:08x} stays translated: GXLoadTlut was not recognised (it reads the callback from the game state)')
                del named[a]
        for i, p in enumerate(pieces):
            nm = named.get(p['start'])
            lb = sigdb.lib_of(nm) if nm else None
            groups.append(dict(pieces=[i], name=nm, unit=(f'{lb}/{lb}.c' if lb else None)))
    else:
        for i, p in enumerate(pieces): groups.append(dict(pieces=[i], name=None, unit=None))
    out_g = []
    for g in groups:
        ps = [pieces[i] for i in g['pieces']]
        vis = set(); jt = {}
        for p in ps: vis |= set(p['vis']); jt.update(p['jt'])
        entries = sorted(set(p['start'] for p in ps if p['hard'] or p['start'] == ps[0]['start']))
        out_g.append(dict(name=g['name'], unit=g['unit'], exact=bool(g['name']), entries=entries, start=ps[0]['start'], vis=sorted(vis), jt=jt,
                          tails=sorted(set().union(*[p['tails'] for p in ps])), calls=sorted(set().union(*[p['calls'] for p in ps]))))
    out_g.sort(key=lambda g: g['start'])
    pickle.dump(dict(groups=out_g, entry=P.dol.entry), open(out, 'wb'))
    print(f'groups {len(out_g)} named {sum(1 for g in out_g if g["name"])} ({time.time() - t0:.0f}s)')


if __name__ == '__main__':
    a = sys.argv[1:]; refs = []
    while '--ref' in a:
        i = a.index('--ref'); refs.append((a[i + 1], a[i + 2])); del a[i:i + 3]
    main(*a[:4], refs=refs)
