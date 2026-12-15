"""Second look at SDK names given by signatures / alignment (games without a symbol map).

Signature keys and the alignment ignore immediates, so SDK siblings whose code differs only in a constant, a struct
offset, an extended opcode or the function they call get each other's names.  In Super Mario Sunshine that turned
DCZeroRange into DCStoreRangeNoSync (memory the game expects zeroed was not), LCStoreData into LCLoadData (locked-cache
results never written back), GXInitLightAttnA into GXInitLightPos and VISetPostRetraceCallback into
VISetPreRetraceCallback.

Every SDK function is compared instruction by instruction with the reference games' functions of the same library.
Immediates are kept except those that are addresses (they legitimately differ between games: SDA-relative offsets,
lis/addi/ori pairs, branch targets); a call compares by the name of the function it calls.  Functions with the same
code form a class: a class with one reference name names its one target function; a class of N identical reference
functions (true twins, e.g. VISetPre/PostRetraceCallback) and N target functions is named in link order.  Anything
else keeps the name it had (SDK revisions differ, so a non-match proves nothing).  Unnamed functions inside a library's
range are named the same way (Sunshine's CARDOpen was left unnamed, so the game's own card code ran against no card).

References are built locally from the user's own discs (decomp symbols, debug maps on the disc); nothing is shipped."""
import os, sys
HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, HERE)
import sigdb

DFORM = {14, 15, 24, 25, 26, 27, 28, 29, 7, 8, 10, 11, 12, 13} | set(range(32, 56))
SHORT_WORDS = 7   # T81: functions under this many instructions must match a reference copy of their name


def tiny_key(t):
    """fine tokens with calls and every 16-bit immediate masked: what a few-instruction accessor is, whatever the
    structure offsets of its SDK revision (opcodes, registers, shift/mask fields)"""
    return tuple((0x48000001 if isinstance(x, tuple) else (x & 0xFFFF0000 if (x >> 26) in DFORM else x)) for x in t)
HLE_LIBS = ('os', 'dvd', 'card', 'gx', 'vi', 'pad', 'si', 'exi', 'ai', 'ar', 'dsp', 'thp', 'base', 'demo')


def _base(n):
    return n.split(' \t')[0].split('\t')[0].strip() if n else n


def fine_tokens(W, start, size, callee=None):
    """instruction words with only address-like fields masked; callee(target) -> name for calls (or None)"""
    out = []; addr_regs = set()
    for i in range(0, size, 4):
        w = W.get(start + i)
        if w is None: return None
        op = w >> 26; rd = (w >> 21) & 31; ra = (w >> 16) & 31
        t = w
        if op == 18:
            t = w & 0xFC000003
            if callee and (w & 3) == 1:
                li = w & 0x03fffffc
                if li & 0x02000000: li -= 0x04000000
                n = callee((start + i + li) & 0xffffffff)
                if n: t = ('call', _base(n))
        elif op == 16: t = w & 0xFFFF0003
        elif op in DFORM:
            masked = False
            if op == 15 and ra == 0: masked = True                           # lis
            elif op == 14 and ra in addr_regs | {0, 2, 13}: masked = True    # addi: low half of an address / SDA offset
            elif op == 24 and rd in addr_regs: masked = True                 # ori rA,rS: low half of an address in rS
            elif op >= 32 and ra in addr_regs | {2, 13}: masked = True       # load/store through an address
            if masked: t = w & 0xFFFF0000
        out.append(t)
        if op == 15 and ra == 0: addr_regs.add(rd)
        elif op == 14 and ra in addr_regs: addr_regs.add(rd)
        elif op == 24 and rd in addr_regs: addr_regs.add(ra)
        elif op in (24, 25, 26, 27, 28, 29): addr_regs.discard(ra)
        elif op in (7, 8, 12, 13, 14) or 32 <= op <= 35 or op in (40, 41, 42, 43): addr_regs.discard(rd)
        elif op == 31: addr_regs.discard(rd); addr_regs.discard(ra)
    return tuple(out)


SPECIAL_XO31 = {54: 'dcbst', 86: 'dcbf', 470: 'dcbi', 1014: 'dcbz', 982: 'icbi', 598: 'sync', 854: 'eieio', 4: 'tw',
                83: 'mfmsr', 146: 'mtmsr', 339: 'mfspr', 467: 'mtspr', 371: 'mftb'}


def special_set(W, start, size):
    """the instructions that give a low-level SDK function its meaning (cache ops, sync, MSR/SPR access with the
    register number, locked-cache dcbz_l): siblings that differ only here (DCZeroRange / DCStoreRangeNoSync) look the
    same to every other key"""
    out = set()
    for i in range(0, size, 4):
        w = W.get(start + i)
        if w is None: continue
        op = w >> 26
        if op == 31:
            xo = (w >> 1) & 0x3ff
            if xo in SPECIAL_XO31:
                if xo in (339, 467):
                    spr = ((w >> 16) & 31) | (((w >> 11) & 31) << 5)
                    if spr not in (1, 8, 9): out.add((SPECIAL_XO31[xo], spr))   # LR/CTR/XER moves are ordinary code
                elif xo not in (598, 854): out.add(SPECIAL_XO31[xo])            # sync/eieio placement varies by SDK revision
        elif op == 4 and (w >> 1) & 0x3ff == 1014: out.add('dcbz_l')
        elif op == 19 and (w >> 1) & 0x3ff == 50: out.add('rfi')
    return frozenset(out)


def sda_refs(W, start, size):
    """[(kind, offset)] of r13-relative loads ('l') and stores ('s') in order"""
    out = []
    for i in range(0, size, 4):
        w = W.get(start + i)
        if w is None: continue
        op = w >> 26
        if (w >> 16) & 31 == 13 and 32 <= op <= 47:
            d = w & 0xffff; d = d - 0x10000 if d & 0x8000 else d
            out.append(('l' if op < 36 or 40 <= op < 44 else 's', d))
    return out


def reference_tokens(dol_path, provider):
    """-> [(addr, name, lib, tokens)] for the SDK functions of a reference game, in address order"""
    D, W = sigdb.dol_words(dol_path)
    fns = []
    if provider.startswith('dtk:'):
        import symbols as Y
        for s in Y.load(os.path.join(provider[4:], 'symbols.txt')):
            if s.get('type') == 'function' and s['sec'] == '.text' and s.get('size'): fns.append((s['addr'], s['size'], s['name']))
    elif provider.startswith('map:'):
        fns = [(a, sz, n) for a, sz, n in sigdb.load_map(provider[4:]) if sz]
    names = {a: _base(n) for a, sz, n in fns}
    out = []
    for a, sz, n in sorted(fns):
        n = _base(n); lb = sigdb.lib_of(n)
        if lb not in HLE_LIBS: continue
        t = fine_tokens(W, a, sz, names.get)
        if t: out.append((a, n, lb, t))
    out = RefFns(out); out.W = W; out.sizes = {_base(n): (a, sz) for a, sz, n in fns}
    return out


class RefFns(list):
    W = None
    sizes = None
    hashed = False
    def has(self, n): return bool(self.sizes) and n in self.sizes
    def sda(self, n): return sda_refs(self.W, *self.sizes[n])


def verify(W, pieces, named, refs, rng=None, log=print):
    """pieces [(start,size)], named {start: name}, refs [reference_tokens(...)] -> corrected {start: name}"""
    size_of = dict(pieces)
    # T79: profile references (sdkprofile) carry one hash per function instead of its tokens; the target's are hashed the same way
    hk = bool(refs) and getattr(refs[0], 'hashed', False)
    if hk:
        import sdkprofile
        key = lambda t: sdkprofile.khash(t) if t else t
    else: key = lambda t: t
    # reference classes: (lib, tokens) -> names in link order (first reference that has a name decides its tokens)
    R = {}
    for ref in refs:
        cls = {}
        for a, n, lb, t in ref:
            if n in R: continue
            cls.setdefault((lb, t), []).append(n)
        for k, ns in cls.items():
            for n in ns: R[n] = (k, ns)
    classes = {}
    for n, (k, ns) in R.items(): classes.setdefault(k, ns)
    union = {}   # T99o: every reference name with that code (the first reference may lack some twins)
    for n, (k, ns) in R.items(): union.setdefault(k, set()).add(n)
    out = {s: _base(n) for s, n in named.items()}
    changes = []
    for _round in range(2):   # names found in round 1 resolve calls in round 2
        names_at = dict(out)
        def tk(s):
            return key(fine_tokens(W, s, size_of.get(s, 0), names_at.get))
        # candidate target functions: named SDK functions, plus unnamed ones inside a library's range
        cand = {}
        for s, sz in pieces:
            n = out.get(s)
            lb = sigdb.lib_of(n) if n else None
            libs = [lb] if lb in HLE_LIBS else []
            if not n and rng:
                libs = [l for l, (lo, hi) in rng.items() if l in HLE_LIBS and lo - 0x800 <= s <= hi + 0x800 and sz >= 16]
            if not libs: continue
            t = tk(s)
            if not t: continue
            for l in libs:
                if (l, t) in classes: cand.setdefault((l, t), []).append(s)
        owner = {n: s for s, n in out.items()}
        for k, ss in cand.items():
            ns = classes[k]
            ss = sorted(set(ss))
            wit = twin_roles_witness(W, size_of, out, ss, sorted(union.get(k, ns)), refs) if len(union.get(k, ns)) > 1 and not os.environ.get('GC2PC_NO_TWINWITNESS') else []
            why = ''
            if wit and len(wit) == len(ss):   # T99o: accessors told apart by the global each one touches
                pairs = wit; why = ' (by the global it touches)'
            elif len(ns) == 1 and len(ss) == 1: pairs = [(ss[0], ns[0])]
            elif len(ns) == len(ss): pairs = list(zip(ss, ns))       # identical twins: link order
            elif len(ss) < len(ns): pairs = twin_roles(W, size_of, out, ss, ns, refs)
            else: continue
            for s, m in pairs:
                if out.get(s) == m: continue
                o = owner.get(m)
                if o is not None and o != s:
                    t_o = tk(o)
                    if (sigdb.lib_of(m), t_o) == k and o not in ss: continue   # the other holder is this code too: leave it
                    changes.append(f'{o:08x} {m} -> (unnamed)'); out.pop(o, None)
                changes.append(f'{s:08x} {out.get(s) or "(unnamed)"} -> {m}{why}')
                if out.get(s): owner.pop(out[s], None)
                out[s] = m; owner[m] = s
    # unnamed functions left: the same comparison with every call masked (a callee may itself be unnamed, as Sunshine's
    # __CARDIsPublic under CARDOpen); only a unique match on both sides counts
    if rng:
        def nocall(t): return tuple((0x48000001 if isinstance(x, tuple) else x) for x in t)
        cls2 = {}
        for ref in refs:
            for a_, n, lb, t in ref: cls2.setdefault((lb, t.nc if hk else nocall(t)), set()).add(n)
        used = set(out.values()); hits = {}
        for st, sz in pieces:
            if st in out or sz < 16: continue
            for l, (lo, hi) in rng.items():
                if l not in HLE_LIBS or not (lo - 0x800 <= st <= hi + 0x800): continue
                t = fine_tokens(W, st, sz)
                ns_ = cls2.get((l, key(nocall(t)) if t else None))
                if ns_ and len(ns_) == 1: hits.setdefault(next(iter(ns_)), []).append(st)
        for n, sts in hits.items():
            if len(sts) == 1 and n not in used:
                out[sts[0]] = n; used.add(n); changes.append(f'{sts[0]:08x} (unnamed) -> {n} (calls aside)')
    # a name whose special instructions (cache ops, sync, SPR numbers) differ from every reference copy of it is wrong:
    # the function stays the game's own (translated) code instead of being replaced by the wrong host function
    refspec = {}
    for ref in refs:
        for a_, n, lb, t in ref:
            if n not in refspec and ref.has(n):
                if hk: refspec[n] = ref.spec[n]
                else: ra, rsz = ref.sizes[n]; refspec[n] = special_set(ref.W, ra, rsz)
    for st, n in list(out.items()):
        if sigdb.lib_of(n) not in HLE_LIBS or n not in refspec: continue
        mine = special_set(W, st, size_of.get(st, 0))
        if mine != refspec[n]:
            changes.append(f'{st:08x} {n} -> (unnamed: its {"/".join(sorted(map(str, mine ^ refspec[n])))} differs from {n})'); del out[st]
    # T81: a short function keeps an SDK name only when its code is that function's code in at least one reference
    # (addresses, structure offsets and call targets aside; only functions of a few instructions: longer ones differ
    # between SDK revisions without being another function).  Signature keys and the alignment ignore immediates and work from position, so a
    # few-instruction accessor can take a neighbour's name: Paper Mario TTYD's AIGetDMALength (reads the DSP length
    # register) was named AIResetStreamSampleCount, the host version answered nothing useful and the game stopped in its
    # sound set-up; its GXInitTexObjData was named GXInitTexObjMaxAniso.  Left unnamed, the function stays the game's own
    # (translated) code, which is always right.  Names no reference carries are left alone.
    if os.environ.get('GC2PC_NO_SHORTCHECK') is None:
        allnc = {}
        for ref in refs:
            for a_, n, lb, t in ref: allnc.setdefault(n, set()).add(t.tiny if hk else tiny_key(t))
        for st, n in list(out.items()):
            sz = size_of.get(st, 0)
            if not sz or sz >= SHORT_WORDS * 4 or sigdb.lib_of(n) not in HLE_LIBS or n not in allnc: continue
            t = fine_tokens(W, st, sz)
            if not t: continue
            k = key(tiny_key(t))
            if k not in allnc[n]:
                changes.append(f'{st:08x} {n} -> (unnamed: a {sz // 4}-instruction function whose code is not {n} in any reference)'); del out[st]
    for ch in changes: log('  verify: ' + ch)
    log(f'  verify: {len(changes)} SDK names corrected')
    final = dict(named)
    for s in set(named) | set(out):
        if out.get(s) == _base(named.get(s)): continue
        if s in out: final[s] = out[s]
        else: final.pop(s, None)
    return final


def twin_roles(W, size_of, named, ss, ns, refs):
    r = twin_roles_setters(W, size_of, named, ss, ns, refs)
    return r if r or os.environ.get('GC2PC_NO_TWINWITNESS') else twin_roles_witness(W, size_of, named, ss, ns, refs)


def twin_roles_witness(W, size_of, named, ss, ns, refs):
    """T99o: twins that each touch one global and nothing else (accessors such as GXGetCPUFifo / GXGetGPFifo /
    GXGetCurrentGXThread: "lwz r3,X(r13); blr" each), of which a game links only some.  Another function of the library that
    the game has under the same name and that touches the same number of globals (GXSetCPUFifo reads __gpFifo, then writes
    __cpuFifo) is a witness: the global a twin touches sits at the same place in the witness's list of globals in the
    reference and in the game.  Call of Duty: Finest Hour links GXGetCPUFifo and GXGetGPFifo but not GXGetCurrentGXThread;
    by position its GXGetCPUFifo was named GXGetCurrentGXThread, the host answered with a thread, the game read FIFO pointers
    out of it and set its GPU breakpoint at 0 (hang at its first frames).  A twin is named only when every witness agrees."""
    lib = sigdb.lib_of(ns[0])
    def one(acc):
        d = set(x for _k, x in acc)
        return next(iter(d)) if len(d) == 1 else None
    mine = {}
    for x in ss:
        o = one(sda_refs(W, x, size_of.get(x, 0)))
        if o is None: return []
        mine[x] = o
    if len(set(mine.values())) != len(ss): return []
    votes = {x: set() for x in ss}
    for ref in refs:
        if not any(ref.has(n) for n in ns): continue
        off = {n: one(ref.sda(n)) for n in ns if ref.has(n)}
        if any(v is None for v in off.values()) or len(set(off.values())) != len(off): continue
        for a, h, lb, t in ref:
            if lb != lib or h in ns or not ref.has(h): continue
            rl = list(dict.fromkeys(d for k, d in ref.sda(h)))
            if not any(o in rl for o in off.values()): continue
            hs = [x for x, n in named.items() if n == h]
            if len(hs) != 1: continue
            tl = list(dict.fromkeys(d for k, d in sda_refs(W, hs[0], size_of.get(hs[0], 0))))
            if len(tl) != len(rl): continue   # another revision of the witness: positions say nothing
            for n, o in off.items():
                if o in rl:
                    i = rl.index(o)
                    for x, mo in mine.items():
                        if mo == tl[i]: votes[x].add(n)
    out = []
    for x in ss:
        if len(votes[x]) == 1: out.append((x, next(iter(votes[x]))))
    if len(set(n for _x, n in out)) != len(out): return []
    if len(out) == len(ss) - 1 and len(ss) == len(ns):
        # every twin is present and all but one were placed by a witness: the last one takes the name that is left
        # (Mat Hoffman's Pro BMX 2 / Tony Hawk's Underground: GXGetCurrentGXThread has no witness in the game)
        x = next(x for x in ss if len(votes[x]) != 1)
        left = [n for n in ns if n not in set(n for _x, n in out)]
        if len(left) == 1 and not votes[x]: out.append((x, left[0]))
    return out


def twin_roles_setters(W, size_of, named, ss, ns, refs):
    """fewer target functions than identical reference twins (callback setters that differ only in the global they write,
    e.g. VISetPreRetraceCallback / VISetPostRetraceCallback, of which a game may link just one): tell them apart by the
    order in which another function of the library (the interrupt handler) first reads those globals - the same in every
    revision.  In the target the absent twin's global is still read by the handler, next to the present one's."""
    lib = sigdb.lib_of(ns[0])
    for ref in refs:
        if not all(ref.has(n) for n in ns): continue
        off = {}
        for n in ns:
            st = [d for k, d in ref.sda(n) if k == 's']
            if len(st) != 1: break
            off[n] = st[0]
        if len(off) != len(ns) or len(set(off.values())) != len(ns): continue
        for a, h, lb, t in ref:
            if lb != lib or h in ns: continue
            if not ref.has(h): continue
            rl = list(dict.fromkeys(d for k, d in ref.sda(h) if k == 'l'))
            if not all(o in rl for o in off.values()): continue
            ref_order = sorted(ns, key=lambda n: rl.index(off[n]))          # names in the handler's read order
            span = max(off.values()) - min(off.values())
            hs = [x for x, n in named.items() if n == h]
            if len(hs) != 1: continue
            tl = list(dict.fromkeys(d for k, d in sda_refs(W, hs[0], size_of.get(hs[0], 0)) if k == 'l'))
            mine = {}
            for x in ss:
                st = [d for k, d in sda_refs(W, x, size_of.get(x, 0)) if k == 's']
                if len(st) != 1 or st[0] not in tl: return []
                mine[x] = st[0]
            # the family's globals in the target handler: the setters' ones plus their neighbours within the reference span
            fam = [d for d in tl if any(abs(d - o) <= span for o in mine.values())]
            if len(fam) != len(ns): return []
            return [(x, ref_order[fam.index(o)]) for x, o in mine.items()]
    return []
