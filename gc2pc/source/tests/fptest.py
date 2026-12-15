#!/usr/bin/env python3
"""Differential test of lifted floating-point arithmetic against a Python reference (IEEE double/single).
usage: fptest.py [count] [seed]"""
import sys, os, random, struct, subprocess, tempfile, math
HERE = os.path.dirname(os.path.abspath(__file__)); ROOT = os.path.join(HERE, '..')
sys.path.insert(0, os.path.join(ROOT, 'recomp')); sys.path.insert(0, os.path.join(ROOT, 'tools'))
import lift, ppc
def f2b(d): return struct.unpack('>Q', struct.pack('>d', d))[0]
def b2f(b): return struct.unpack('>d', struct.pack('>Q', b))[0]
def single(d):
    try: return struct.unpack('>f', struct.pack('>f', d))[0]
    except OverflowError: return math.copysign(math.inf, d)
def force25(d):
    i = f2b(d); e = i & 0x7ff0000000000000; fr = i & 0x000fffffffffffff
    if e == 0 and fr != 0: return d   # denormals: skip (inputs avoid them)
    return b2f(((i & 0xfffffffff8000000) + (i & 0x8000000)) & 0xffffffffffffffff)
def rnd(r, sing):
    k = r.random()
    if k < 0.15: v = r.choice([0.0, -0.0, 1.0, -1.0, 0.5, 2.0, 1e10, -1e-10, 3.5, 100.0])
    else: v = r.uniform(-1, 1) * 10 ** r.uniform(-8, 8)
    return single(v) if sing else v
def ref(op, xo, sing, a, b, c):
    try:
        if op in (59, 63) and xo in (21, 20, 18, 25):
            if xo == 21: v = a + b
            elif xo == 20: v = a - b
            elif xo == 18:
                if b == 0: return None
                v = a / b
            else: v = a * (force25(c) if sing else c)
            return single(v) if sing else v
    except OverflowError: return None
    return None
def main():
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 20000; r = random.Random(int(sys.argv[2]) if len(sys.argv) > 2 else 1)
    L = lift.Lifter({}, {}, {}, {})
    class FC: hw = False
    cases = []
    while len(cases) < n:
        sing = r.getrandbits(1); op = 59 if sing else 63
        xo = r.choice([21, 20, 18, 25]); d, a, b, c = [r.randrange(1, 5) for _ in range(4)]
        w = (op << 26) | (d << 21) | (a << 16) | (b << 11) | ((c if xo == 25 else 0) << 6) | (xo << 1)
        if ppc.decode(w) is None: continue
        vals = [rnd(r, sing) for _ in range(5)]
        e = ref(op, xo, sing, vals[a], vals[b], vals[c])
        if e is None or math.isinf(e) or math.isnan(e) or (e != 0 and abs(e) < 1e-300): continue
        cases.append((w, vals, d, e))
    src = ['#include "rt.h"\n#include <stdio.h>\nstatic void run(int k, Ctx* c) { switch (k) {\n']
    for i, (w, v, d, e) in enumerate(cases): src.append(f' case {i}: {{ ' + ' '.join(L.insn(0x1000, w, FC, {}, {})) + ' } break;\n')
    src.append(' } }\nint main(void){ Ctx c; static const double init[][5] = {\n')
    for w, v, d, e in cases: src.append('{' + ','.join(float.hex(x) if x == x else '0' for x in v) + '},\n')
    src.append('};\nfor (int i = 0; i < %d; i++) { memset(&c, 0, sizeof c); for (int k = 0; k < 5; k++) c.f[k] = init[i][k]; run(i, &c); printf("%%d", i); for (int k = 0; k < 5; k++) { unsigned long long b; memcpy(&b, &c.f[k], 8); printf(" %%llx", b); } printf("\\n"); } return 0; }\n' % len(cases))
    dd = tempfile.mkdtemp(); cf = os.path.join(dd, 't.c'); open(cf, 'w').write(''.join(src))
    subprocess.check_call(['gcc', '-O1', '-w', '-ffp-contract=off', '-I', os.path.join(ROOT, 'recomp'), cf, '-o', os.path.join(dd, 't'), '-lm'])
    bad = 0
    for line in subprocess.check_output([os.path.join(dd, 't')]).decode().split('\n'):
        if not line.strip(): continue
        t = line.split(); i = int(t[0]); w, v, d, e = cases[i]; got = int(t[1 + d], 16)
        if got != f2b(e):
            bad += 1
            if bad <= 8: print(f'MISMATCH w={w:08x} {ppc.decode(w)} in={v[1:]} got={b2f(got)!r} want={e!r}')
    print(f'{len(cases)} cases, {bad} mismatches'); sys.exit(1 if bad else 0)
main()
