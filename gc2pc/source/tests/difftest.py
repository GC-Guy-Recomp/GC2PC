#!/usr/bin/env python3
"""Differential test of the PowerPC->C lifter for integer/condition-register instructions.
Random instruction words + register states are (a) lifted to C by recomp/lift.py and executed natively,
(b) executed by an independent reference model written here straight from the PowerPC architecture book.
Registers deliberately alias (rD==rA==rB etc.) to catch read-after-write ordering bugs.
usage: difftest.py [count-per-family] [seed]"""
import sys, os, random, subprocess, tempfile
HERE = os.path.dirname(os.path.abspath(__file__)); ROOT = os.path.join(HERE, '..')
sys.path.insert(0, os.path.join(ROOT, 'recomp')); sys.path.insert(0, os.path.join(ROOT, 'tools'))
import lift, ppc
M = 0xffffffff
def s32(x): x &= M; return x - (1 << 32) if x & 0x80000000 else x
def mask(mb, me):
    if mb <= me: return (M >> mb) & (M << (31 - me)) & M
    return ((M >> mb) | ((M << (31 - me)) & M)) & M
def rotl(x, n): n &= 31; return ((x << n) | (x >> (32 - n))) & M if n else x & M
EDGE = [0, 1, M, 0x80000000, 0x7fffffff, 2, 0xfffffffe, 31, 32, 33, 63, 64, 0x0000ffff, 0xffff0000, 0x80000001]
def rv(r): return r.choice(EDGE) if r.random() < 0.5 else r.getrandbits(32)

class St:
    def __init__(s, r):
        s.r = [rv(r) for _ in range(32)]; s.cr = [r.getrandbits(4) for _ in range(8)]
        s.ca = r.getrandbits(1); s.ov = r.getrandbits(1); s.so = r.getrandbits(1)
    def copy(s):
        n = St.__new__(St); n.r = s.r[:]; n.cr = s.cr[:]; n.ca, n.ov, n.so = s.ca, s.ov, s.so; return n

def setcr0(st, v):
    v &= M; st.cr[0] = (8 if s32(v) < 0 else (4 if v else 2)) | st.so

def ref(w, st):
    """returns False if result is architecturally undefined (skip comparison)"""
    op = w >> 26; d = (w >> 21) & 31; a = (w >> 16) & 31; b = (w >> 11) & 31; rc = w & 1
    imm = w & 0xffff; simm = imm - 0x10000 if imm & 0x8000 else imm
    R = st.r
    def A0(): return 0 if a == 0 else R[a]
    if op == 14: R[d] = (A0() + simm) & M; return True
    if op == 15: R[d] = (A0() + ((simm << 16) & M)) & M; return True
    if op in (12, 13):
        t = R[a] + (simm & M); st.ca = int(t > M); R[d] = t & M
        if op == 13: setcr0(st, R[d])
        return True
    if op == 8:
        t = (~R[a] & M) + (simm & M) + 1; st.ca = int(t > M); R[d] = t & M; return True
    if op == 7: R[d] = (s32(R[a]) * simm) & M; return True
    if op == 24: R[a] = R[d] | imm; return True
    if op == 25: R[a] = R[d] | (imm << 16); return True
    if op == 26: R[a] = R[d] ^ imm; return True
    if op == 27: R[a] = R[d] ^ (imm << 16); return True
    if op == 28: R[a] = R[d] & imm; setcr0(st, R[a]); return True
    if op == 29: R[a] = R[d] & (imm << 16); setcr0(st, R[a]); return True
    if op in (10, 11):
        crf = (w >> 23) & 7
        x, y = (s32(R[a]), simm) if op == 11 else (R[a], imm)
        st.cr[crf] = (8 if x < y else (4 if x > y else 2)) | st.so; return True
    if op == 21:   # rlwinm
        sh = (w >> 11) & 31; mb = (w >> 6) & 31; me = (w >> 1) & 31; s = d
        R[a] = rotl(R[s], sh) & mask(mb, me)
        if rc: setcr0(st, R[a])
        return True
    if op == 20:
        sh = (w >> 11) & 31; mb = (w >> 6) & 31; me = (w >> 1) & 31; s = d; m = mask(mb, me)
        R[a] = (rotl(R[s], sh) & m) | (R[a] & ~m & M)
        if rc: setcr0(st, R[a])
        return True
    if op == 23:
        mb = (w >> 6) & 31; me = (w >> 1) & 31; s = d
        R[a] = rotl(R[s], R[b] & 31) & mask(mb, me)
        if rc: setcr0(st, R[a])
        return True
    if op == 19:
        xo = (w >> 1) & 0x3ff
        bt, ba, bb = d, a, b
        def gb(n): return (st.cr[n >> 2] >> (3 - (n & 3))) & 1
        def sb(n, v):
            m = 1 << (3 - (n & 3)); st.cr[n >> 2] = (st.cr[n >> 2] | m) if v else (st.cr[n >> 2] & ~m & 15)
        f = {257: lambda x, y: x & y, 449: lambda x, y: x | y, 193: lambda x, y: x ^ y, 225: lambda x, y: 1 - (x & y),
             33: lambda x, y: 1 - (x | y), 289: lambda x, y: 1 - (x ^ y), 129: lambda x, y: x & (1 - y), 417: lambda x, y: x | (1 - y)}
        if xo in f: sb(bt, f[xo](gb(ba), gb(bb))); return True
        if xo == 0: st.cr[d >> 2] = st.cr[a >> 2]; return True   # mcrf
        return None
    if op == 31:
        xo = (w >> 1) & 0x3ff; oe = (w >> 10) & 1; xo9 = xo & 0x1ff; s = d
        if xo in (0, 32):   # cmp / cmpl
            crf = (w >> 23) & 7
            x, y = (s32(R[a]), s32(R[b])) if xo == 0 else (R[a], R[b])
            st.cr[crf] = (8 if x < y else (4 if x > y else 2)) | st.so; return True
        arith = {266, 10, 138, 234, 202, 40, 8, 136, 232, 200, 104, 235, 75, 11, 491, 459}
        if xo9 in arith and (xo9 in (75, 11) or True) and not (xo & 0x200 and xo9 in (75, 11)):
            x, y = R[a], R[b]; cin = None; ovf = None
            if xo9 in (266, 10, 138, 234, 202, 40, 8, 136, 232, 200, 104):
                if xo9 == 266: p, q, ci = x, y, 0
                elif xo9 == 10: p, q, ci = x, y, 0
                elif xo9 == 138: p, q, ci = x, y, st.ca
                elif xo9 == 234: p, q, ci = x, M, st.ca
                elif xo9 == 202: p, q, ci = x, 0, st.ca
                elif xo9 == 40: p, q, ci = ~x & M, y, 1
                elif xo9 == 8: p, q, ci = ~x & M, y, 1
                elif xo9 == 136: p, q, ci = ~x & M, y, st.ca
                elif xo9 == 232: p, q, ci = ~x & M, M, st.ca
                elif xo9 == 200: p, q, ci = ~x & M, 0, st.ca
                else: p, q, ci = ~x & M, 0, 1   # neg
                t = p + q + ci; res = t & M
                if xo9 not in (266, 40, 104): st.ca = int(t > M)
                tot = s32(p) + s32(q) + ci; ovf = int(not (-(1 << 31) <= tot < (1 << 31)))
            elif xo9 == 235: tot = s32(x) * s32(y); res = tot & M; ovf = int(not (-(1 << 31) <= tot < (1 << 31)))
            elif xo9 == 75: res = ((s32(x) * s32(y)) >> 32) & M; ovf = 0
            elif xo9 == 11: res = ((x * y) >> 32) & M; ovf = 0
            elif xo9 == 491:
                if y == 0 or (x == 0x80000000 and y == M): return None
                q = abs(s32(x)) // abs(s32(y)); q = -q if (s32(x) < 0) != (s32(y) < 0) else q; res = q & M; ovf = 0
            else:
                if y == 0: return None
                res = x // y; ovf = 0
            R[d] = res
            if oe and xo9 not in (75, 11):
                st.ov = ovf
                if ovf: st.so = 1
            elif oe: return None
            if rc: setcr0(st, res)
            return True
        x, y = R[s], R[b]
        if xo == 28: r = x & y
        elif xo == 60: r = x & ~y & M
        elif xo == 444: r = x | y
        elif xo == 412: r = x | (~y & M)
        elif xo == 316: r = x ^ y
        elif xo == 476: r = ~(x & y) & M
        elif xo == 124: r = ~(x | y) & M
        elif xo == 284: r = ~(x ^ y) & M
        elif xo == 24: n = y & 63; r = 0 if n > 31 else (x << n) & M
        elif xo == 536: n = y & 63; r = 0 if n > 31 else x >> n
        elif xo == 792:
            n = y & 63
            if n > 31: r = M if x & 0x80000000 else 0; st.ca = int(bool(x & 0x80000000))
            else: r = (s32(x) >> n) & M; st.ca = int(bool(x & 0x80000000) and (x & ((1 << n) - 1)) != 0)
        elif xo == 824:
            n = b; r = (s32(x) >> n) & M; st.ca = int(bool(x & 0x80000000) and n > 0 and (x & ((1 << n) - 1)) != 0)
        elif xo == 26: r = 32 if x == 0 else 32 - x.bit_length()
        elif xo == 954: r = (x & 0xff) | (M ^ 0xff if x & 0x80 else 0)
        elif xo == 922: r = (x & 0xffff) | (M ^ 0xffff if x & 0x8000 else 0)
        else: return None
        R[a] = r & M
        if rc: setcr0(st, R[a])
        return True
    return None

FAM = []
def X(xo, rc=0, oe=0, **kw): return lambda r: (31 << 26) | (r.randrange(3, 6) << 21) | (r.randrange(3, 6) << 16) | (r.randrange(3, 6) << 11) | (oe << 10) | (xo << 1) | rc
def build(r):
    k = r.randrange(0, 30)
    rg = lambda: r.randrange(3, 6)
    rc = r.getrandbits(1)
    if k == 0: return (r.choice([14, 15, 12, 13, 8, 7, 24, 25, 26, 27, 28, 29]) << 26) | (rg() << 21) | (rg() << 16) | r.choice([r.getrandbits(16), 0x7fff, 0x8000, 0xffff, 0])
    if k == 1: return (r.choice([10, 11]) << 26) | (r.randrange(8) << 23) | (rg() << 16) | r.getrandbits(16)
    if k == 2: return (r.choice([21, 20]) << 26) | (rg() << 21) | (rg() << 16) | (r.randrange(32) << 11) | (r.randrange(32) << 6) | (r.randrange(32) << 1) | rc
    if k == 3: return (23 << 26) | (rg() << 21) | (rg() << 16) | (rg() << 11) | (r.randrange(32) << 6) | (r.randrange(32) << 1) | rc
    if k in (4, 5, 6, 7, 8, 9, 10, 11, 12):
        xo = r.choice([266, 10, 138, 234, 202, 40, 8, 136, 232, 200, 104, 235, 75, 11, 491, 459]); oe = r.getrandbits(1) if xo not in (75, 11) else 0
        b = rg() if xo not in (234, 202, 232, 200, 104) else 0
        return (31 << 26) | (rg() << 21) | (rg() << 16) | (b << 11) | (oe << 10) | (xo << 1) | rc
    if k in (13, 14, 15, 16, 17):
        xo = r.choice([28, 60, 444, 412, 316, 476, 124, 284, 24, 536, 792, 824, 26, 954, 922])
        b = rg() if xo not in (824, 26, 954, 922) else (r.randrange(32) if xo == 824 else 0)
        return (31 << 26) | (rg() << 21) | (rg() << 16) | (b << 11) | (xo << 1) | rc
    if k in (18, 19): return (31 << 26) | (r.randrange(8) << 23) | (rg() << 16) | (rg() << 11) | (r.choice([0, 32]) << 1)
    if k in (20, 21, 22, 23): return (19 << 26) | (r.randrange(32) << 21) | (r.randrange(32) << 16) | (r.randrange(32) << 11) | (r.choice([257, 449, 193, 225, 33, 289, 129, 417]) << 1)
    return (19 << 26) | (r.randrange(8) << 23) | (r.randrange(8) << 18) | (0 << 1)   # mcrf

def main():
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 20000; seed = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    r = random.Random(seed)
    L = lift.Lifter({}, {}, {}, {})
    class FC: hw = False
    cases = []
    tries = 0
    while len(cases) < n and tries < n * 5:
        tries += 1
        w = build(r); st = St(r); exp = st.copy()
        if ppc.decode(w) is None: continue
        ok = ref(w, exp)
        if ok is not True: continue
        cases.append((w, st, exp))
    src = ['#include "rt.h"\n#include <stdio.h>\n', 'static void run(int k, Ctx* c) { switch (k) {\n']
    for i, (w, st, exp) in enumerate(cases):
        lines = L.insn(0x1000, w, FC, {}, {})
        src.append(f' case {i}: {{ ' + ' '.join(lines) + ' } break;\n')
    src.append(' } }\nint main(void){ Ctx c; static const unsigned init[][37] = {\n')
    for w, st, exp in cases:
        src.append('{' + ','.join(str(x) for x in st.r[:8]) + ',' + ','.join(str(x) for x in st.cr) + f',{st.ca},{st.ov},{st.so}' + ',0' * (37 - 19) + '},\n')
    src.append('};\n')
    src.append(f'for (int i = 0; i < {len(cases)}; i++) {{ memset(&c, 0, sizeof c); for (int k = 0; k < 8; k++) c.r[k] = init[i][k]; for (int k = 0; k < 8; k++) c.cr[k] = init[i][8 + k]; c.ca = init[i][16]; c.ov = init[i][17]; c.so = init[i][18]; run(i, &c);\n')
    src.append(' printf("%d", i); for (int k = 0; k < 8; k++) printf(" %u", c.r[k]); for (int k = 0; k < 8; k++) printf(" %u", c.cr[k] & 15); printf(" %u %u %u\\n", c.ca, c.ov, c.so); } return 0; }\n')
    d = tempfile.mkdtemp(); cf = os.path.join(d, 't.c'); open(cf, 'w').write(''.join(src))
    subprocess.check_call(['gcc', '-O1', '-w', '-I', os.path.join(ROOT, 'recomp'), cf, '-o', os.path.join(d, 't'), '-lm'])
    out = subprocess.check_output([os.path.join(d, 't')]).decode().split('\n')
    bad = 0
    import collections; byop = collections.Counter()
    for line in out:
        if not line.strip(): continue
        t = list(map(int, line.split())); i = t[0]; w, st, exp = cases[i]
        got = t[1:9] + t[9:17] + t[17:20]; want = exp.r[:8] + exp.cr + [exp.ca, exp.ov, exp.so]
        if got != want:
            bad += 1; byop[ppc.decode(w)] += 1
            if bad <= 12:
                print(f'MISMATCH {ppc.decode(w)} w={w:08x}\n  in  r={[hex(x) for x in st.r[:8]]} cr={st.cr} ca/ov/so={st.ca}{st.ov}{st.so}\n  got  {[hex(x) for x in got[:8]]} cr={got[8:16]} {got[16:]}\n  want {[hex(x) for x in want[:8]]} cr={want[8:16]} {want[16:]}')
    print(f'{len(cases)} cases, {bad} mismatches', dict(byop))
    sys.exit(1 if bad else 0)
main()
