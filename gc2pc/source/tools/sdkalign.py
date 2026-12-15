"""Name SDK functions of a game that has no symbol map by aligning its SDK block against the SDK of a reference game
whose symbols are known (decomp project or .MAP on the disc).  Nintendo's SDK libraries are linked as whole object
files in a fixed order, and function order inside an object follows the source, so even when the SDK versions differ
(different sizes, a few added/removed functions) a sequence alignment with an instruction-similarity score recovers
most names.  Exact signature hits (sigdb) are used as anchors.

The reference is built locally from the user's own discs; nothing from it is shipped."""
import difflib, os, re, struct, sys, pickle, bisect
HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, HERE)
import ppc, sigdb


def insn_token(w):
    op = w >> 26
    if op == 18: return w & 0xFC000003
    if op == 16: return w & 0xFFFF0003 & ~0xFFFC | (w & 3)   # bc: BO/BI kept, displacement masked
    if op in (14, 15, 24, 25, 28, 29, 26, 27, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 7, 8, 10, 11, 12, 13):
        # keep registers, drop the 16-bit immediate unless it is small (struct offsets / constants survive SDK revisions poorly
        # anyway; only keep the register skeleton)
        return w & 0xFFFF0000
    return w


def tokens(W, start, size):
    return [insn_token(W[start + i]) for i in range(0, size, 4) if start + i in W]


# T74: a short function is only taken for a reference one that takes the same arguments.  Accessors look alike
# (lwz r3,X(r3) ... blr); Gauntlet's TPL lookup (lwz r3,8(r3); slwi r0,r4,3; add r3,r3,r0) was named
# OSGetThreadPriority (lwz r3,0x2d4(r3)) by the alignment, the host version answered a thread priority instead of the
# banner texture, and the game stopped with "Unsupported banner texture format".  Checked on eight games: of ~6,300
# short named functions only that one is rejected, none of Sunshine's or Pikmin's exact names.
def arg_reads(ws):
    """Argument registers (r4..r10) a short function reads before writing them, or None if an instruction is not
    understood.  ws: instruction words (alignment tokens keep every register field)."""
    rd, wr = set(), set()
    def r(x):
        if 4 <= x <= 10 and x not in wr: rd.add(x)
    def w(x): wr.add(x)
    for v in ws:
        op = v >> 26; D = (v >> 21) & 31; A = (v >> 16) & 31; B = (v >> 11) & 31
        if op in (32, 33, 34, 35, 40, 41, 42, 43, 46): r(A); w(D)                    # integer loads (lmw too)
        elif op in (48, 49, 50, 51): r(A)                                               # fp loads
        elif op in (36, 37, 38, 39, 44, 45, 47): r(D); r(A)                            # integer stores
        elif op in (52, 53, 54, 55): r(A)                                               # fp stores
        elif op in (14, 15): (r(A) if A else None); w(D)                                # addi / addis (li / lis)
        elif op in (7, 8, 12, 13): r(A); w(D)                                           # mulli subfic addic addic.
        elif op in (10, 11): r(A)                                                       # cmpli / cmpi
        elif op in (24, 25, 26, 27, 28, 29): r(D); w(A)                                 # ori oris xori xoris andi. andis.
        elif op in (21, 23): r(D); (r(B) if op == 23 else None); w(A)                   # rlwinm rlwnm
        elif op == 20: r(D); r(A); w(A)                                                 # rlwimi
        elif op in (16, 18): pass                                                       # branches
        elif op == 19: pass                                                             # blr, bctr, cr ops
        elif op in (59, 63): pass                                                       # floating point
        elif op == 31:
            xo = (v >> 1) & 0x3ff
            if xo in (0, 32): r(A); r(B)                                                # cmp cmpl
            elif xo in (28, 60, 124, 284, 316, 412, 444, 476, 24, 536, 792, 824):      # logical / shifts: rS, rB -> rA
                r(D); (r(B) if xo != 824 else None); w(A)
            elif xo in (26, 922, 954): r(D); w(A)                                       # cntlzw extsh extsb
            elif xo in (23, 55, 87, 119, 279, 311, 343, 375, 534, 790): r(A); r(B); w(D)   # indexed loads
            elif xo in (151, 183, 215, 247, 407, 439, 662, 918): r(D); r(A); r(B)      # indexed stores
            elif xo in (8, 10, 40, 104, 136, 138, 200, 202, 232, 234, 235, 266, 459, 491, 11, 75):   # arithmetic: rA, rB -> rD
                r(A); (r(B) if xo not in (104, 200, 202, 232, 234) else None); w(D)
            elif xo in (339, 371, 83, 19): w(D)                                         # mfspr mftb mfmsr mfcr
            elif xo in (467, 146, 144): r(D)                                            # mtspr mtmsr mtcrf
            elif xo in (86, 470, 54, 278, 982, 598, 854): (r(A) if A else None); r(B)   # cache ops, sync, eieio
            else: return None
        else: return None
    return rd


def _args(x):
    """argument registers a function reads: stored with a profile reference (sdkprofile.RT), else from its tokens"""
    if hasattr(x, 'ops'): return x.args
    return arg_reads(getattr(x, 'raw', None) or x)


def _ops(x):
    """opcode shape of a reference function's tokens"""
    if hasattr(x, 'ops'): return x.ops
    return [_optok(t) for t in x]


def sim(a, b):
    if not a or not b: return 0.0
    la, lb = len(a), len(b)
    if la > 3 * lb + 8 or lb > 3 * la + 8: return 0.0
    return difflib.SequenceMatcher(None, a, b, autojunk=False).ratio()


LIB_DIRS = ('base', 'os', 'db', 'mtx', 'dvd', 'vi', 'pad', 'ai', 'ar', 'dsp', 'card', 'gx', 'exi', 'si', 'thp', 'demo', 'ax', 'mix', 'sp', 'perf')


def lib_from_unit(u):
    if not u: return None
    p = u.replace('\\', '/').lower().split('/')
    for x in p[:-1]:
        x = x.split('.')[0]
        if x in LIB_DIRS: return x
    return None


def bl_targets(W, start, size):
    """targets of the relative calls (bl) in a function, in order"""
    out = []
    for i in range(0, size, 4):
        w = W.get(start + i)
        if w is None or (w >> 26) != 18 or (w & 3) != 1: continue
        li = w & 0x03fffffc
        if li & 0x02000000: li -= 0x04000000
        out.append((start + i + li) & 0xffffffff)
    return out



def callees_consistent(W, named, s, size, theirs):
    """any size: every function the target calls that already has an SDK name must be one the reference function calls
    too (Billy Hatcher's interrupt-setup routine, which calls __OSSetInterruptHandler and __OSMaskInterrupts, was named
    OSYieldThread, so the host replaced it and the device's interrupt was never installed)"""
    ts = bl_targets(W, s, size)
    th = set(x for x in theirs if x)
    mine = [named.get(t) for t in ts]
    mine = [a for a in mine if a and sigdb.lib_of(a)]
    # SDK revisions differ in which helpers a function calls (GXBeginDisplayList, CARDFastOpen, CARDOpen lost their
    # names under the strict rule), so it is enough that one named callee is shared; no overlap at all is a wrong match
    if not mine or not th: return True
    return any(a in th for a in mine)


def calls_agree(W, named, s, size, theirs):
    """the functions a short target function calls agree with the reference's: same count, and where a reference callee
    is already named in the target, the target calls exactly that one (Luigi's Mansion's CARDProbe, a one-call wrapper
    around EXIProbe, was named CARDCheckAsync, a one-call wrapper around CARDCheckExAsync)"""
    ts = bl_targets(W, s, size)
    if len(ts) != len(theirs): return False
    have = set(named.values())
    for t, b in zip(ts, theirs):
        a = named.get(t)
        if a and b and a != b: return False
        if a is None and b and b in have: return False
    return True

class RefList(list):
    """reference SDK functions, plus for each name the names of the functions it calls (None where unnamed)"""
    calls = None


def build_reference(dol_path, provider):
    """-> list of (start, name, lib, tokens) for SDK functions of a reference game, in address order (.calls: callees)"""
    D, W = sigdb.dol_words(dol_path)
    out = RefList(); allnames = {}; sizes = {}
    if provider.startswith('dtk:'):
        cfgdir = provider[4:]
        import splits as S, symbols as Y
        units = []
        for u, secs in S.load(os.path.join(cfgdir, 'splits.txt')):
            if '.text' in secs: units.append((secs['.text'][0], secs['.text'][1], u))
        units.sort()
        def unit_of(a):
            for lo, hi, u in units:
                if lo <= a < hi: return u
        for s in Y.load(os.path.join(cfgdir, 'symbols.txt')):
            if s.get('type') != 'function' or s['sec'] != '.text': continue
            allnames[s['addr']] = s['name']; sizes[s['name']] = (s['addr'], s.get('size', 0))
            lb = lib_from_unit(unit_of(s['addr'])) or sigdb.lib_of(s['name'])
            if lb and lb != 'mtx': out.append((s['addr'], s['name'], lb, tokens(W, s['addr'], s.get('size', 0))))
    elif provider.startswith('map:'):
        for addr, size, name in sigdb.load_map(provider[4:]):
            allnames[addr] = name; sizes[name] = (addr, size)
            lb = sigdb.lib_of(name)
            if lb: out.append((addr, name, lb, tokens(W, addr, size)))
    out.sort()
    out.calls = {r[1]: [allnames.get(t) for t in bl_targets(W, *sizes[r[1]])] for r in out if r[1] in sizes}
    return out


def align_lib(ref, tgt, anchors, min_sim=0.62):
    """ref: [(name, toks)], tgt: [(start, toks)], anchors: {start: name} -> {start: (name, score)}"""
    n, m = len(ref), len(tgt)
    if not n or not m: return {}
    rname = [r[0] for r in ref]
    NEG = -1e9
    # score matrix lazily, banded by relative position
    band = max(40, int(0.25 * max(n, m)))
    S = {}
    def score(i, j):
        k = (i, j)
        if k in S: return S[k]
        st = tgt[j][0]
        if st in anchors:
            v = 3.0 if anchors[st] == rname[i] else NEG
        elif rname[i] in anchor_names:
            v = NEG
        else:
            if abs(i * m / n - j) > band: v = NEG
            else:
                a, b = ref[i][1], tgt[j][1]; s = sim(a, b)
                # short functions (wrappers, accessors) look alike across libraries: only one of about the
                # same length counts (Billy Hatcher's 9-word AXInit was named ARQFlushQueue, so AX never started)
                if min(len(a), len(b)) < 16 and abs(len(a) - len(b)) > 2: s = 0.0
                if min(len(a), len(b)) < 16 and s >= min_sim:   # T74: the target reads an argument the reference has no use for
                    ra, rb = _args(a), _args(b)
                    if ra is not None and rb is not None and rb - ra: s = 0.0
                v = s if s >= min_sim else NEG
        S[k] = v; return v
    anchor_names = set(anchors.values())
    dp = [[0.0] * (m + 1) for _ in range(n + 1)]
    bk = [[0] * (m + 1) for _ in range(n + 1)]
    for i in range(n + 1):
        jlo = max(0, int(i * m / n) - band - 2); jhi = min(m, int(i * m / n) + band + 2)
        for j in range(m + 1):
            if i == 0 and j == 0: continue
            best = NEG; b = 0
            if i > 0 and dp[i - 1][j] > best: best = dp[i - 1][j]; b = 1
            if j > 0 and dp[i][j - 1] > best: best = dp[i][j - 1]; b = 2
            if i > 0 and j > 0 and jlo <= j <= jhi + 1:
                sc = score(i - 1, j - 1)
                if sc > NEG / 2 and dp[i - 1][j - 1] + sc > best: best = dp[i - 1][j - 1] + sc; b = 3
            dp[i][j] = best; bk[i][j] = b
    out = {}; i, j = n, m
    while i > 0 or j > 0:
        b = bk[i][j]
        if b == 3: out[tgt[j - 1][0]] = (rname[i - 1], S[(i - 1, j - 1)]); i -= 1; j -= 1
        elif b == 1: i -= 1
        elif b == 2: j -= 1
        else: break
    return out


def name_sdk(W, pieces, exact, refs, log=print):
    """pieces: [(start,size)] sorted; exact: {start:name} from sigdb; refs: list of reference lists.
    Returns {start: name} (exact names plus aligned ones)."""
    starts = [p[0] for p in pieces]; size_of = dict(pieces)
    named = dict(exact)
    # address ranges each library's exact matches already cover: the window searched for one library must not hand out
    # names inside another's (SDK libraries are linked contiguously).  Colosseum's DSPHalt/DSPReset were named
    # ARQFlushQueue and Melee's __OSLockSram DVDGetCommandBlockStatus by windows that spilled over.  DB/base matches are
    # scattered short helpers and do not define a range.
    # (a library's range is its densest run of matches: a few stray matches elsewhere must not stretch it over the SDK)
    by = {}
    for st, n in exact.items():
        lb = sigdb.lib_of(n)
        if lb and lb not in ('db', 'base'): by.setdefault(lb, []).append(st)
    own = {}
    for lb, xs in by.items():
        xs.sort(); best = cur = [xs[0]]
        for a, b in zip(xs, xs[1:]):
            cur = cur + [b] if b - a <= 0x2000 else [b]
            if len(cur) > len(best): best = cur
        if len(best) >= 3: own[lb] = (best[0], best[-1])
    def foreign(s, lb):
        mine = own.get(lb)
        if mine and mine[0] <= s <= mine[1]: return False   # where ranges overlap, the library's own wins
        return any(o != lb and lo <= s <= hi for o, (lo, hi) in own.items())
    for ref in refs:
        libs = sorted(set(r[2] for r in ref))
        for lb in libs:
            rl = [(r[1], r[3]) for r in ref if r[2] == lb]
            anc = {s: n for s, n in named.items() if sigdb.lib_of(n) == lb or n in set(x[0] for x in rl)}
            anc = {s: n for s, n in anc.items() if n in set(x[0] for x in rl)}
            if len(anc) < 2: continue
            lo, hi = min(anc), max(anc)
            # extend the window to cover functions before the first / after the last anchor of this library
            pad = 0x1800 if lb == 'gx' else 0x1000
            # ... but not past a function already identified as another SDK library's (Super Mario Sunshine's
            # VISetPostRetraceCallback, right after __VIRetraceHandler, was named DVDResume by the DVD window)
            wlo, whi = lo - pad, hi + pad
            for st, n in exact.items():
                o = sigdb.lib_of(n)
                if not o or o == lb or o in ('db', 'base'): continue
                if wlo < st < lo: wlo = st
                if hi < st < whi: whi = st
            i0 = bisect.bisect_right(starts, wlo) if wlo > lo - pad else bisect.bisect_left(starts, wlo)
            i1 = bisect.bisect_left(starts, whi) if whi < hi + pad else bisect.bisect_right(starts, whi)
            tl = [(s, tokens(W, s, size_of[s])) for s in starts[i0:i1] if (s not in named and not foreign(s, lb)) or s in anc]
            if rl and hasattr(rl[0][1], 'ops'):   # profile reference: its tokens are hashes, compare like with like
                import sdkprofile
                tl = [(s, sdkprofile.hashed(t)) for s, t in tl]
            res = align_lib(rl, tl, anc)
            new = 0
            calls = getattr(ref, 'calls', None) or {}
            rpos = {x[0]: k for k, x in enumerate(rl)}
            got = dict(named); got.update({s_: v[0] for s_, v in res.items()})
            def neighbours_agree(s, nm):
                """a 1-3 instruction getter/setter looks like every other one: it is taken only when the function before or
                after it is the reference's function before or after it (OSGetArenaHi/Lo, OSSetArenaHi/Lo run)"""
                k = bisect.bisect_left(starts, s); i = rpos.get(nm)
                if i is None: return False
                prev = got.get(starts[k - 1]) if k > 0 else None
                nxt = got.get(starts[k + 1]) if k + 1 < len(starts) else None
                return (prev is not None and rpos.get(prev) == i - 1) or (nxt is not None and rpos.get(nxt) == i + 1)
            def same_calls(s, nm):
                """a short function is only taken for a reference one that calls the same functions: wrappers look
                alike (Dragon Ball Z's __init_user, which runs the C++ constructors via __init_cpp, was named OSLink)"""
                if size_of[s] <= 12: return neighbours_agree(s, nm) and (nm not in calls or not calls[nm] or calls_agree(W, named, s, size_of[s], calls[nm]))
                if nm not in calls: return True
                if not callees_consistent(W, named, s, size_of[s], calls[nm]): return False
                if size_of[s] >= 64: return True
                return calls_agree(W, named, s, size_of[s], calls[nm])
            for s, (nm, sc) in res.items():
                if s not in named and nm not in named.values() and same_calls(s, nm):
                    named[s] = nm; new += 1
            log(f'  align {lb:5s}: ref {len(rl):4d} target {len(tl):4d} anchors {len(anc):4d} -> +{new}')
    return named



def op_tokens(W, start, size):
    """primary + extended opcode only: survives register allocation changes between SDK revisions"""
    out = []
    for i in range(0, size, 4):
        w = W.get(start + i)
        if w is None: continue
        op = w >> 26
        out.append(op << 10 | ((w >> 1) & 0x3ff) if op in (19, 31, 59, 63) else op << 10)
    return out



def _optok(t):
    op = t >> 26
    return op << 10 | ((t >> 1) & 0x3ff) if op in (19, 31, 59, 63) else op << 10


def gap_align(W, gap, size_of, rg, min_sim=0.7):
    """order-preserving best matching of target functions (gap) to reference functions (rg) by opcode shape"""
    n, m = len(rg), len(gap)
    T = [op_tokens(W, s, size_of[s]) for s in gap]; R = [_ops(r[3]) for r in rg]
    def sc(i, j):
        a, b = R[i], T[j]
        if not a or not b or len(b) < 4: return -1
        if not (abs(len(a) - len(b)) <= 3 or 0.75 <= len(b) / len(a) <= 1.33): return -1
        v = sim(a, b); return v if v >= min_sim else -1
    dp = [[0.0] * (m + 1) for _ in range(n + 1)]; bk = [[0] * (m + 1) for _ in range(n + 1)]
    for i in range(n + 1):
        for j in range(m + 1):
            if not i and not j: continue
            best, b = -1e9, 0
            if i and dp[i - 1][j] > best: best, b = dp[i - 1][j], 1
            if j and dp[i][j - 1] > best: best, b = dp[i][j - 1], 2
            if i and j:
                v = sc(i - 1, j - 1)
                if v > 0 and dp[i - 1][j - 1] + v > best: best, b = dp[i - 1][j - 1] + v, 3
            dp[i][j], bk[i][j] = best, b
    out = {}; i, j = n, m
    while i or j:
        b = bk[i][j]
        if b == 3: out[gap[j - 1]] = rg[i - 1][1]; i -= 1; j -= 1
        elif b == 1: i -= 1
        elif b == 2: j -= 1
        else: break
    return out

_ASM_VECTORS = ('OSExceptionVector', '__OSDBIntegrator', '__OSDBJump', 'SystemCallVector', '__OSSystemCallVectorStart', '__OSSystemCallVectorEnd')


def fill_gaps(W, pieces, named, refs, log=print):
    """Between two functions of one library that are already named, the reference has the same functions in the same
    order (object files are linked whole, functions follow the source).  When the number of unnamed functions in the
    gap equals the number of reference functions not yet named there, and each pair is about the same size and shape,
    they are the same functions.  Fills what the similarity alignment missed when the SDK revision was compiled
    differently (Digimon Rumble Arena 2: GXCopyDisp, GXSetVtxDesc, GXInit... were all left unnamed, so the game drove
    the GPU with raw register writes and nothing was shown)."""
    starts = [p[0] for p in pieces]; size_of = dict(pieces)
    named = dict(named); total = 0; filled = []
    for ref in refs:
        calls = getattr(ref, 'calls', None) or {}
        for lb in sorted(set(r[2] for r in ref)):
            rl = [r for r in ref if r[2] == lb]
            pos = {r[1]: k for k, r in enumerate(rl)}
            for _ in range(4):
                used = set(named.values()); new = 0
                anc = sorted((s, pos[n]) for s, n in named.items() if n in pos)
                for (a1, i1), (a2, i2) in zip(anc, anc[1:]):
                    if i2 <= i1 + 1: continue
                    j1, j2 = bisect.bisect_right(starts, a1), bisect.bisect_left(starts, a2)
                    gap = starts[j1:j2]
                    if any(named.get(s) in pos for s in gap): continue
                    # functions named as something this reference does not have (another SDK revision's) are skipped
                    gap = [s for s in gap if s not in named]
                    if not gap: continue
                    rg = rl[i1 + 1:i2]
                    if any(r[1] in used for r in rg): continue
                    if len(rg) != len(gap):
                        # different counts (one SDK revision has a function the other lacks, or the linker dropped an
                        # unused one): align inside the gap, a pair only when size and opcode shape agree closely
                        if len(rg) > 16 or len(gap) > 16: continue
                        for s, nm in gap_align(W, gap, size_of, rg).items():
                            if size_of[s] <= 12: continue
                            if nm in calls and not callees_consistent(W, named, s, size_of[s], calls[nm]): continue
                            if size_of[s] < 64 and nm in calls and not calls_agree(W, named, s, size_of[s], calls[nm]): continue
                            if nm not in used and nm not in _ASM_VECTORS:
                                named[s] = nm; used.add(nm); new += 1; filled.append(f'{nm}@{s:08x}~')
                        continue
                    if len(gap) > 8: continue
                    if any(r[1] in _ASM_VECTORS for r in rg): continue   # assembly vectors: their piece boundaries are not function starts
                    ok = True
                    for s, r in zip(gap, rg):
                        mine, theirs = size_of[s] // 4, len(r[3])
                        if not theirs or not (abs(mine - theirs) <= 3 or 0.7 <= mine / theirs <= 1.43): ok = False; break
                        if sim(op_tokens(W, s, size_of[s]), _ops(r[3])) < 0.5: ok = False; break
                        if r[1] in calls and not callees_consistent(W, named, s, size_of[s], calls[r[1]]): ok = False; break
                        if mine < 16 and r[1] in calls and not calls_agree(W, named, s, size_of[s], calls[r[1]]): ok = False; break
                        if mine < 16:   # T74: same arguments (see arg_reads)
                            ra, rb = _args(r[3]), arg_reads([W.get(s + 4 * k, 0) for k in range(mine)])
                            if ra is not None and rb is not None and rb - ra: ok = False; break
                    if not ok: continue
                    for s, r in zip(gap, rg): named[s] = r[1]; new += 1; filled.append(f'{r[1]}@{s:08x}')
                total += new
                if not new: break
    log(f'  gap fill: +{total}' + (': ' + ' '.join(filled) if filled else ''))
    return named

if __name__ == '__main__':
    # self-test: sdkalign.py <target functions.pkl> <ref dol> <ref provider> [<ref dol> <ref provider>...]
    db = pickle.load(open(sys.argv[1], 'rb'))
