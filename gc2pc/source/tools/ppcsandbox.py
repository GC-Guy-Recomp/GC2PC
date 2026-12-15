"""T99n: a small PowerPC (Gekko) interpreter used ONLY by the converter, never by a converted game.

Purpose: a game that links code it loads at run time (code modules inside its own files) does so with its own loader routine.
To translate that code ahead of time with no guessing, the converter runs the game's own loader here, on the game's own disc
files, once with the file at address A and once at address B, and compares the results (tools/loaderreplay.py): the words that
differ are exactly the places the loader patched for the load address.

Written from scratch for gc2pc from the PowerPC architecture manuals (no emulator code).  Nothing from a disc is stored in gc2pc;
the code it runs is read from the user's own disc at convert time.

Scope: user-mode integer, branch, condition-register, load/store (incl. update/indexed/multiple/byte-reversed), the FPU loads,
stores and moves loaders use, and paired-single loads/stores as raw data.  Supervisor instructions, cache control and hardware
registers are not needed by a loader: cache instructions do nothing, a hardware access stops the run with an error.
"""
import struct

M32 = 0xffffffff
RAM = 0x01800000


class Stop(Exception):
    pass


def sx16(v): return v - 0x10000 if v & 0x8000 else v


def rotl(v, n): n &= 31; return ((v << n) | (v >> (32 - n))) & M32 if n else v


def mask(mb, me):
    if mb <= me: m = ((M32 >> mb) & (M32 << (31 - me))) & M32
    else: m = ((M32 >> mb) | (M32 << (31 - me))) & M32
    return m


class Sandbox:
    """mem: 24 MB of guest RAM (0x80000000..0x817fffff, also seen at 0xC0000000).  stubs: {address: fn(sb) -> None} called
    instead of the code at that address (stand-ins for system functions: cache flushes, allocation, reports).  writes: the set of
    word addresses written, so a caller can see everything the code changed."""
    def __init__(s):
        s.mem = bytearray(RAM); s.r = [0] * 32; s.f = [0] * 32; s.cr = 0; s.lr = 0; s.ctr = 0; s.xer = 0
        s.stubs = {}; s.steps = 0; s.limit = 50_000_000; s.writes = None; s.gqr = [0] * 8; s.trace = None

    # ---- memory
    def pa(s, a, n):
        a &= M32
        if 0x80000000 <= a and a + n <= 0x80000000 + RAM: return a - 0x80000000
        if 0xc0000000 <= a and a + n <= 0xc0000000 + RAM: return a - 0xc0000000
        raise Stop(f"access to {a:08x} (not main RAM) at {s.pc:08x}")
    def ld8(s, a): return s.mem[s.pa(a, 1)]
    def ld16(s, a): p = s.pa(a, 2); return (s.mem[p] << 8) | s.mem[p + 1]
    def ld32(s, a): p = s.pa(a, 4); return int.from_bytes(s.mem[p:p + 4], 'big')
    def ld64(s, a): p = s.pa(a, 8); return int.from_bytes(s.mem[p:p + 8], 'big')
    def _w(s, a, n):
        if s.writes is not None: s.writes.add(a & ~3 & M32); s.writes.add((a + n - 1) & ~3 & M32)
    def st8(s, a, v): s.mem[s.pa(a, 1)] = v & 0xff; s._w(a, 1)
    def st16(s, a, v): p = s.pa(a, 2); s.mem[p:p + 2] = (v & 0xffff).to_bytes(2, 'big'); s._w(a, 2)
    def st32(s, a, v): p = s.pa(a, 4); s.mem[p:p + 4] = (v & M32).to_bytes(4, 'big'); s._w(a, 4)
    def st64(s, a, v): p = s.pa(a, 8); s.mem[p:p + 8] = (v & 0xffffffffffffffff).to_bytes(8, 'big'); s._w(a, 4); s._w(a + 4, 4)
    def load(s, a, data): p = s.pa(a, len(data)); s.mem[p:p + len(data)] = data

    # ---- condition register
    def setcr(s, field, lt, gt, eq):
        so = (s.xer >> 31) & 1; v = (lt << 3) | (gt << 2) | (eq << 1) | so; sh = 28 - 4 * field
        s.cr = (s.cr & ~(0xf << sh) & M32) | (v << sh)
    def cr0(s, v):
        v &= M32; sv = v - (1 << 32) if v & 0x80000000 else v; s.setcr(0, sv < 0, sv > 0, sv == 0)
    def crbit(s, b): return (s.cr >> (31 - b)) & 1
    def setcrbit(s, b, v): s.cr = (s.cr & ~(1 << (31 - b)) & M32) | ((v & 1) << (31 - b))

    def cond(s, bo, bi):
        if not (bo & 4): s.ctr = (s.ctr - 1) & M32
        ctr_ok = (bo & 4) or ((s.ctr != 0) ^ ((bo >> 1) & 1))
        cond_ok = (bo & 16) or (s.crbit(bi) == ((bo >> 3) & 1))
        return ctr_ok and cond_ok

    # ---- running
    def call(s, addr, args=(), stack_top=0x817f0000, ret=0x80000100):
        """run the function at addr with r3.. = args until it returns; returns r3"""
        for i, v in enumerate(args): s.r[3 + i] = v & M32
        s.r[1] = stack_top; s.lr = ret; s.pc = addr & M32
        while s.pc != ret:
            st = s.stubs.get(s.pc)
            if st:
                st(s); s.pc = s.lr; continue
            s.step()
        return s.r[3]

    def step(s):
        s.steps += 1
        if s.steps > s.limit: raise Stop(f"instruction limit reached at {s.pc:08x}")
        a = s.pc; w = s.ld32(a); s.pc = (a + 4) & M32
        op = w >> 26
        f = OPS.get(op)
        if f is None: raise Stop(f"unsupported instruction {w:08x} at {a:08x}")
        f(s, w, a)


def D(w): return (w >> 21) & 31, (w >> 16) & 31, w & 0xffff


# ---- primary opcodes
def _addi(s, w, a): d, ra, i = D(w); s.r[d] = ((s.r[ra] if ra else 0) + sx16(i)) & M32
def _addis(s, w, a): d, ra, i = D(w); s.r[d] = ((s.r[ra] if ra else 0) + (sx16(i) << 16)) & M32
def _addic(s, w, a, rc=False):
    d, ra, i = D(w); r = s.r[ra] + (sx16(i) & M32); s.xer = (s.xer & ~0x20000000 & M32) | ((r >> 32) << 29); s.r[d] = r & M32
    if rc: s.cr0(s.r[d])
def _subfic(s, w, a):
    d, ra, i = D(w); r = (sx16(i) & M32) + ((~s.r[ra]) & M32) + 1
    s.xer = (s.xer & ~0x20000000 & M32) | (((r >> 32) & 1) << 29); s.r[d] = r & M32
def _mulli(s, w, a):
    d, ra, i = D(w); v = s.r[ra]; v = v - (1 << 32) if v & 0x80000000 else v; s.r[d] = (v * sx16(i)) & M32
def _cmpi(s, w, a):
    bf = (w >> 23) & 7; ra = (w >> 16) & 31; v = s.r[ra]; v = v - (1 << 32) if v & 0x80000000 else v; i = sx16(w & 0xffff)
    s.setcr(bf, v < i, v > i, v == i)
def _cmpli(s, w, a):
    bf = (w >> 23) & 7; ra = (w >> 16) & 31; v = s.r[ra]; i = w & 0xffff; s.setcr(bf, v < i, v > i, v == i)
def _ori(s, w, a): rs, ra, i = D(w); s.r[ra] = s.r[rs] | i
def _oris(s, w, a): rs, ra, i = D(w); s.r[ra] = s.r[rs] | (i << 16)
def _xori(s, w, a): rs, ra, i = D(w); s.r[ra] = s.r[rs] ^ i
def _xoris(s, w, a): rs, ra, i = D(w); s.r[ra] = s.r[rs] ^ (i << 16)
def _andi(s, w, a): rs, ra, i = D(w); s.r[ra] = s.r[rs] & i; s.cr0(s.r[ra])
def _andis(s, w, a): rs, ra, i = D(w); s.r[ra] = s.r[rs] & (i << 16); s.cr0(s.r[ra])
def _rlwimi(s, w, a):
    rs, ra = (w >> 21) & 31, (w >> 16) & 31; sh, mb, me = (w >> 11) & 31, (w >> 6) & 31, (w >> 1) & 31; m = mask(mb, me)
    s.r[ra] = (rotl(s.r[rs], sh) & m) | (s.r[ra] & ~m & M32)
    if w & 1: s.cr0(s.r[ra])
def _rlwinm(s, w, a):
    rs, ra = (w >> 21) & 31, (w >> 16) & 31; sh, mb, me = (w >> 11) & 31, (w >> 6) & 31, (w >> 1) & 31
    s.r[ra] = rotl(s.r[rs], sh) & mask(mb, me)
    if w & 1: s.cr0(s.r[ra])
def _rlwnm(s, w, a):
    rs, ra, rb = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31; mb, me = (w >> 6) & 31, (w >> 1) & 31
    s.r[ra] = rotl(s.r[rs], s.r[rb] & 31) & mask(mb, me)
    if w & 1: s.cr0(s.r[ra])
def _b(s, w, a):
    li = w & 0x3fffffc; li = li - 0x4000000 if li & 0x2000000 else li
    t = (li if w & 2 else a + li) & M32
    if w & 1: s.lr = (a + 4) & M32
    s.pc = t
def _bc(s, w, a):
    bo, bi = (w >> 21) & 31, (w >> 16) & 31; bd = sx16(w & 0xfffc)
    if w & 1: s.lr = (a + 4) & M32
    if s.cond(bo, bi): s.pc = (bd if w & 2 else a + bd) & M32
def _sc(s, w, a): pass   # the console's system-call handler only synchronises the caches (DCFlushRange ends with one)


def _mem(kind, size, upd, fp=False, single=False):
    def f(s, w, a):
        rt, ra, i = D(w); ea = ((s.r[ra] if ra else 0) + sx16(i)) & M32
        if kind == 'l':
            if fp:
                if single: s.f[rt] = ('s', s.ld32(ea))
                else: s.f[rt] = ('d', s.ld64(ea))
            else:
                v = s.ld8(ea) if size == 1 else s.ld16(ea) if size == 2 else s.ld32(ea)
                if size == -2: v = sx16(s.ld16(ea)) & M32
                s.r[rt] = v
        else:
            if fp: s.st_f(rt, ea, single)
            elif size == 1: s.st8(ea, s.r[rt])
            elif size in (2, -2): s.st16(ea, s.r[rt])
            else: s.st32(ea, s.r[rt])
        if upd: s.r[ra] = ea
    return f


def st_f(s, rt, ea, single):
    k, v = s.f[rt] if isinstance(s.f[rt], tuple) else ('d', s.f[rt])
    if single:
        if k == 's': s.st32(ea, v)
        else: s.st32(ea, struct.unpack('>I', struct.pack('>f', struct.unpack('>d', v.to_bytes(8, 'big'))[0]))[0])
    else:
        if k == 'd': s.st64(ea, v)
        else: s.st64(ea, struct.unpack('>Q', struct.pack('>d', struct.unpack('>f', v.to_bytes(4, 'big'))[0]))[0])
Sandbox.st_f = st_f


def _lmw(s, w, a):
    rt, ra, i = D(w); ea = ((s.r[ra] if ra else 0) + sx16(i)) & M32
    for r in range(rt, 32): s.r[r] = s.ld32(ea); ea += 4
def _stmw(s, w, a):
    rs, ra, i = D(w); ea = ((s.r[ra] if ra else 0) + sx16(i)) & M32
    for r in range(rs, 32): s.st32(ea, s.r[r]); ea += 4
def _psq(st, upd):
    def f(s, w, a):   # paired-single load/store as raw words (a loader only copies them); scale/type from GQR are ignored
        rt, ra = (w >> 21) & 31, (w >> 16) & 31; d = w & 0xfff; d = d - 0x1000 if d & 0x800 else d
        ea = ((s.r[ra] if ra else 0) + d) & M32; one = (w >> 15) & 1
        if st:
            v = s.f[rt][1] if isinstance(s.f[rt], tuple) else s.f[rt]
            if one: s.st32(ea, v & M32)
            else: s.st64(ea, v)
        else: s.f[rt] = ('s', s.ld32(ea)) if one else ('d', s.ld64(ea))
        if upd: s.r[ra] = ea
    return f


# ---- opcode 19 (branch to LR/CTR, CR logic)
def _op19(s, w, a):
    xo = (w >> 1) & 0x3ff; bo, bi = (w >> 21) & 31, (w >> 16) & 31
    if xo == 16:   # bclr
        t = s.lr & ~3 & M32
        if w & 1: s.lr = (a + 4) & M32
        if s.cond(bo, bi): s.pc = t
    elif xo == 528:   # bcctr
        t = s.ctr & ~3 & M32
        if w & 1: s.lr = (a + 4) & M32
        if (bo & 16) or (s.crbit(bi) == ((bo >> 3) & 1)): s.pc = t
    elif xo in (150, 18, 50):   # isync, rfi (no), rfid
        if xo != 150: raise Stop(f"return from interrupt at {a:08x}")
    elif xo == 0:   # mcrf
        bf, bfa = (w >> 23) & 7, (w >> 18) & 7; v = (s.cr >> (28 - 4 * bfa)) & 0xf; sh = 28 - 4 * bf
        s.cr = (s.cr & ~(0xf << sh) & M32) | (v << sh)
    else:
        bt, ba, bb = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31; x, y = s.crbit(ba), s.crbit(bb)
        r = {257: x & y, 449: x | y, 193: x ^ y, 225: 1 - (x & y), 33: 1 - (x | y), 289: 1 - (x ^ y), 129: x & (1 - y), 417: x | (1 - y)}.get(xo)
        if r is None: raise Stop(f"unsupported instruction {w:08x} at {a:08x}")
        s.setcrbit(bt, r)


def _sv(v): return v - (1 << 32) if v & 0x80000000 else v


def _op31(s, w, a):
    xo = (w >> 1) & 0x3ff; d, ra, rb = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31; rc = w & 1
    R = s.r; A = R[ra]; B = R[rb]; ea = ((R[ra] if ra else 0) + R[rb]) & M32; eau = (R[ra] + R[rb]) & M32
    xo9 = xo & 0x1ff
    def setd(v): R[d] = v & M32; rc and s.cr0(R[d])
    def seta(v): R[ra] = v & M32; rc and s.cr0(R[ra])
    def ca(c): s.xer = (s.xer & ~0x20000000 & M32) | ((c & 1) << 29)
    CA = (s.xer >> 29) & 1
    if xo == 0 or xo == 32:   # cmp / cmpl
        bf = (w >> 23) & 7; x, y = (_sv(A), _sv(B)) if xo == 0 else (A, B); s.setcr(bf, x < y, x > y, x == y); return
    if xo9 == 266: return setd(A + B)
    if xo9 == 40: return setd(B - A)
    if xo9 == 10: r = A + B; ca(r >> 32); return setd(r)
    if xo9 == 8: r = B + ((~A) & M32) + 1; ca(r >> 32); return setd(r)
    if xo9 == 138: r = A + B + CA; ca(r >> 32); return setd(r)
    if xo9 == 136: r = ((~A) & M32) + B + CA; ca(r >> 32); return setd(r)
    if xo9 == 234: r = A + M32 + CA; ca(r >> 32); return setd(r)   # addme
    if xo9 == 202: r = A + CA; ca(r >> 32); return setd(r)   # addze
    if xo9 == 232: r = ((~A) & M32) + M32 + CA; ca(r >> 32); return setd(r)   # subfme
    if xo9 == 200: r = ((~A) & M32) + CA; ca(r >> 32); return setd(r)   # subfze
    if xo9 == 104: return setd(-A)
    if xo9 == 235: return setd(_sv(A) * _sv(B))
    if xo9 == 75: return setd((_sv(A) * _sv(B)) >> 32)
    if xo9 == 11: return setd((A * B) >> 32)
    if xo9 == 491:
        x, y = _sv(A), _sv(B)
        if y == 0 or (x == -0x80000000 and y == -1): return setd(0)
        q = abs(x) // abs(y); return setd(q if (x < 0) == (y < 0) else -q)
    if xo9 == 459: return setd(A // B if B else 0)
    rs = d; S = R[rs]
    if xo == 28: return seta(S & B)
    if xo == 60: return seta(S & ~B)
    if xo == 444: return seta(S | B)
    if xo == 412: return seta(S | (~B & M32))
    if xo == 316: return seta(S ^ B)
    if xo == 476: return seta(~(S & B))
    if xo == 124: return seta(~(S | B))
    if xo == 284: return seta(~(S ^ B))
    if xo == 24: n = B & 63; return seta((S << n) & M32 if n < 32 else 0)
    if xo == 536: n = B & 63; return seta(S >> n if n < 32 else 0)
    if xo == 792:
        n = B & 63; v = _sv(S)
        r = v >> n if n < 32 else (-1 if v < 0 else 0); ca(1 if v < 0 and (n >= 32 or (S & ((1 << n) - 1))) else 0); return seta(r)
    if xo == 824:
        n = (w >> 11) & 31; v = _sv(S); ca(1 if v < 0 and (S & ((1 << n) - 1)) else 0); return seta(v >> n)
    if xo == 26: n = 0; v = S
    if xo == 26:
        while n < 32 and not (v & 0x80000000): v = (v << 1) & M32; n += 1
        return seta(n)
    if xo == 922: return seta(sx16(S & 0xffff))
    if xo == 954: v = S & 0xff; return seta(v - 0x100 if v & 0x80 else v)
    # loads / stores, indexed
    L = {23: (4, 0), 55: (4, 1), 87: (1, 0), 119: (1, 1), 279: (2, 0), 311: (2, 1), 343: (-2, 0), 375: (-2, 1)}
    if xo in L:
        n, u = L[xo]; e = eau if u else ea
        R[d] = s.ld8(e) if n == 1 else s.ld32(e) if n == 4 else (sx16(s.ld16(e)) & M32 if n == -2 else s.ld16(e))
        if u: R[ra] = e
        return
    S_ = {151: (4, 0), 183: (4, 1), 215: (1, 0), 247: (1, 1), 407: (2, 0), 439: (2, 1)}
    if xo in S_:
        n, u = S_[xo]; e = eau if u else ea
        (s.st8 if n == 1 else s.st16 if n == 2 else s.st32)(e, S)
        if u: R[ra] = e
        return
    if xo == 534: v = s.ld32(ea); R[d] = int.from_bytes(v.to_bytes(4, 'big'), 'little'); return   # lwbrx
    if xo == 790: v = s.ld16(ea); R[d] = ((v & 0xff) << 8) | (v >> 8); return   # lhbrx
    if xo == 662: s.st32(ea, int.from_bytes(S.to_bytes(4, 'big'), 'little')); return   # stwbrx
    if xo == 918: s.st16(ea, ((S & 0xff) << 8) | ((S >> 8) & 0xff)); return   # sthbrx
    FX = {535: ('l', 1, 0), 567: ('l', 1, 1), 599: ('l', 0, 0), 631: ('l', 0, 1), 663: ('s', 1, 0), 695: ('s', 1, 1), 727: ('s', 0, 0), 759: ('s', 0, 1), 983: ('i', 0, 0)}
    if xo in FX:
        k, single, u = FX[xo]; e = eau if u else ea
        if k == 'l': s.f[d] = ('s', s.ld32(e)) if single else ('d', s.ld64(e))
        elif k == 's': s.st_f(d, e, single)
        else: v = s.f[d][1] if isinstance(s.f[d], tuple) else s.f[d]; s.st32(e, v & M32)   # stfiwx
        if u: R[ra] = e
        return
    if xo == 339:   # mfspr
        spr = ((w >> 16) & 31) | (((w >> 11) & 31) << 5)
        R[d] = {8: s.lr, 9: s.ctr, 1: s.xer}.get(spr, s.gqr[spr - 912] if 912 <= spr < 920 else 0); return
    if xo == 467:   # mtspr
        spr = ((w >> 16) & 31) | (((w >> 11) & 31) << 5)
        if spr == 8: s.lr = S
        elif spr == 9: s.ctr = S
        elif spr == 1: s.xer = S
        elif 912 <= spr < 920: s.gqr[spr - 912] = S
        return
    if xo == 19: R[d] = s.cr; return   # mfcr
    if xo == 144:   # mtcrf
        fxm = (w >> 12) & 0xff; m = 0
        for i in range(8):
            if fxm & (0x80 >> i): m |= 0xf << (28 - 4 * i)
        s.cr = (S & m) | (s.cr & ~m & M32); return
    if xo == 371: R[d] = 0; return   # mftb
    if xo in (86, 54, 278, 246, 470, 982, 1014, 598, 854, 83, 146, 595, 210, 242, 659, 306, 566, 339 + 1000):   # caches, sync, msr, sr
        if xo == 83: R[d] = 0x00008000
        return
    raise Stop(f"unsupported instruction {w:08x} at {a:08x}")


def _op63(s, w, a):   # the FPU moves a loader needs; real arithmetic is not supported here
    xo = (w >> 1) & 0x3ff; d, b = (w >> 21) & 31, (w >> 11) & 31
    if xo in (72,): s.f[d] = s.f[b]; return   # fmr
    if xo in (583, 711, 38, 70, 64, 134): return   # mffs, mtfsf, mtfsb1/0, mcrfs, mtfsfi
    raise Stop(f"floating-point instruction {w:08x} at {a:08x} (not supported by the converter's sandbox)")


OPS = {14: _addi, 15: _addis, 12: _addic, 13: lambda s, w, a: _addic(s, w, a, True), 8: _subfic, 7: _mulli, 11: _cmpi, 10: _cmpli,
       24: _ori, 25: _oris, 26: _xori, 27: _xoris, 28: _andi, 29: _andis, 20: _rlwimi, 21: _rlwinm, 23: _rlwnm,
       18: _b, 16: _bc, 17: _sc, 19: _op19, 31: _op31, 63: _op63,
       32: _mem('l', 4, 0), 33: _mem('l', 4, 1), 34: _mem('l', 1, 0), 35: _mem('l', 1, 1), 40: _mem('l', 2, 0), 41: _mem('l', 2, 1),
       42: _mem('l', -2, 0), 43: _mem('l', -2, 1), 36: _mem('s', 4, 0), 37: _mem('s', 4, 1), 38: _mem('s', 1, 0), 39: _mem('s', 1, 1),
       44: _mem('s', 2, 0), 45: _mem('s', 2, 1), 46: _lmw, 47: _stmw,
       48: _mem('l', 4, 0, True, True), 49: _mem('l', 4, 1, True, True), 50: _mem('l', 8, 0, True), 51: _mem('l', 8, 1, True),
       52: _mem('s', 4, 0, True, True), 53: _mem('s', 4, 1, True, True), 54: _mem('s', 8, 0, True), 55: _mem('s', 8, 1, True),
       56: _psq(False, False), 57: _psq(False, True), 60: _psq(True, False), 61: _psq(True, True)}


def load_dol(sb, dol):
    """the game's main program into the sandbox's RAM, as the console's loader puts it (text and data sections; bss zeroed)"""
    offs = struct.unpack('>18I', dol[0:72]); addrs = struct.unpack('>18I', dol[0x48:0x90]); sizes = struct.unpack('>18I', dol[0x90:0xd8])
    for i in range(18):
        if sizes[i]: sb.load(addrs[i], dol[offs[i]:offs[i] + sizes[i]])
    return struct.unpack('>I', dol[0xe0:0xe4])[0]
