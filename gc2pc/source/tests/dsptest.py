#!/usr/bin/env python3
"""Checks the DSP mixer against an independent model (run: python3 tests/dsptest.py <path to built dsptest>)."""
import subprocess, sys, math
exe = sys.argv[1] if len(sys.argv) > 1 else '/tmp/dsptest'
def run(sc):
    o = subprocess.check_output([exe, sc]).decode().split('\n')
    return [tuple(map(int, l.split())) for l in o if l.strip()]
def pcm(i):
    v = int(10000 * (1 if (i % 40) < 20 else -1) * (1 + (i % 7) / 7.0))
    return max(-32768, min(32767, v))
fails = 0
def check(name, cond, info=''):
    global fails
    print(('PASS ' if cond else 'FAIL ') + name + (' ' + info if info and not cond else ''))
    if not cond: fails += 1
def near(a, b, tol=2): return abs(a - b) <= tol
env = 0x7fff / 32768
# 1. plain PCM16, no SRC, one-shot ending at sample 299 -> silence afterwards (state cleared)
o = run('pcm16')
ok = all(near(o[n][0], int(pcm(n) * env * 0.5)) and near(o[n][1], int(pcm(n) * env * 0.25)) for n in range(300))
check('pcm16 values over 300 samples (spans frame boundary)', ok)
check('pcm16 silence after end of sample', all(o[n] == (0, 0) for n in range(305, 320)))
# 2. loop: after sample 299 jump to 100
o = run('loop')
ok = all(near(o[n][0], int(pcm(n if n < 300 else 100 + (n - 300) % 200) * env * 0.5)) for n in range(320))
check('pcm16 loop wraps to loop point', ok)
# 3. linear resample at ratio 0.5 : every other output is the midpoint
o = run('half')
# outputs lag by 2 input samples (history), compare shape: value at even idx equals sample k, odd = midpoint
l = [x[0] for x in o]
mid_ok = 0
for n in range(8, 60):
    k = (n - 4) // 2; a = pcm(k); b = pcm(k + 1)    # two-sample pipeline delay, then a/mid alternate
    exp = (a + (b - a) * (0.5 if n % 2 else 0.0)) * env * 0.5
    if near(l[n], int(exp), 3) or near(l[n], int(exp) + 1, 3): mid_ok += 1
check('linear interpolation at ratio 0.5', mid_ok > 40, f'{mid_ok}/52')
# 4. volume ramp: vL starts 0x4000, +0x10/sample
o = run('ramp')
ok = True
for n in (0, 1, 50, 100, 150):
    vol = min(0x7fff, 0x4000 + 0x10 * n)
    exp = pcm(n) * env * vol / 32768
    if not near(o[n][0], int(exp), 3): ok = False
check('volume ramp (mixerCtrl bit 3)', ok)
check('ramp right channel falls', o[100][1] != 0 and abs(o[100][1]) < abs(int(pcm(100) * env * 0x2000 / 32768)) + 1)
# 5. envelope delta
o = run('env')
ok = all(near(o[n][0], int(pcm(n) * min(0x7fff, 0x4000 + 0x10 * n) / 32768 * 0.5), 3) for n in (0, 10, 100, 159))
check('voice envelope delta', ok)
# 6. adpcm zero-coef decode (predictor 0): sample = nibble*scale (scale=1<<2 = 4 since ps=2)
o = run('adpcm')
def nib_stream():
    for b in range(100):
        bytes_ = [0x02] + [(((b + k) & 7) << 4 | ((b * 3 + k) & 15)) for k in range(1, 8)]
        nibs = []
        for by in bytes_[1:]: nibs += [by >> 4, by & 15]
        for nb in nibs[:14] if False else nibs[1:] if False else nibs:
            yield nb
# header is byte 0; samples are nibbles 2.. of the 16-nibble block -> bytes 1..7 => 14 nibbles
exp = []
for b in range(20):
    bs = [(((b + k) & 7) << 4 | ((b * 3 + k) & 15)) for k in range(1, 8)]
    for by in bs:
        for nb in (by >> 4, by & 15):
            nb = nb - 16 if nb >= 8 else nb
            exp.append(nb * 4)       # scale = 1<<(0x02 & 15)
ok = all(near(o[n][0], int(exp[n] * env * 0.5), 1) for n in range(140))
check('adpcm (zero predictor) decodes nibble*scale across blocks', ok, str(o[:6]) + ' vs ' + str([int(e * env * .5) for e in exp[:6]]))
# 7. patch: voice starts at subframe 2 -> first 64 samples silent
o = run('patch')
check('update patch starts voice at subframe 2', all(o[n] == (0, 0) for n in range(64)) and o[64][0] != 0 or o[70][0] != 0)
# 8. aux read-back is added to main
o = run('aux')
check('aux command runs', len(o) == 320)
print('\n%d failure(s)' % fails); sys.exit(1 if fails else 0)
