"""gc2pc N64 support (T99z75): MIPS (VR4300) code of an N64 ROM -> C for runtime/n64/n64.h.

Static code (code that runs where it was linked) and Zelda-engine overlays (code the game loads into its heap and relocates)
are translated at conversion.  Overlay code is translated at its link address; relocated values get the load offset `d`
added at run time, so one translation serves every load address."""
import struct

R_MIPS_32, R_MIPS_26, R_MIPS_HI16, R_MIPS_LO16 = 2, 4, 5, 6


def sx16(x): return x - 0x10000 if x & 0x8000 else x


class Seg:
    """a piece of N64 code: `data` linked at `vram`; for overlays the text size and relocations (text offset -> type)"""
    def __init__(self, vram, data, kind='static', text_size=None, relocs=None, ovl_id=None, name=''):
        self.vram = vram; self.data = data; self.kind = kind
        self.text_size = text_size if text_size is not None else len(data)
        self.relocs = relocs or {}; self.ovl_id = ovl_id; self.name = name
        self.nw = len(data) // 4
        self.words = struct.unpack_from('>%dI' % self.nw, data, 0)

    def has(self, a): return self.vram <= a < self.vram + self.text_size and not (a & 3)
    def word(self, a):
        o = a - self.vram
        if 0 <= o < self.nw * 4: return self.words[o >> 2]
        return None


# ---------------------------------------------------------------- decoding helpers
def op(w): return w >> 26
def rs(w): return (w >> 21) & 31
def rt(w): return (w >> 16) & 31
def rd(w): return (w >> 11) & 31
def sa(w): return (w >> 6) & 31
def fn(w): return w & 63
def imm(w): return w & 0xFFFF
def simm(w): return sx16(w & 0xFFFF)

def is_branch(w):
    o = op(w)
    if o in (4, 5, 6, 7, 0x14, 0x15, 0x16, 0x17): return True
    if o == 1 and rt(w) in (0, 1, 2, 3, 0x10, 0x11, 0x12, 0x13): return True
    if o == 0x11 and rs(w) == 8: return True     # bc1
    return False

def is_likely(w):
    o = op(w)
    if o in (0x14, 0x15, 0x16, 0x17): return True
    if o == 1 and rt(w) in (2, 3, 0x12, 0x13): return True
    if o == 0x11 and rs(w) == 8 and (rt(w) & 2): return True
    return False

def is_link_branch(w): return op(w) == 1 and rt(w) in (0x10, 0x11, 0x12, 0x13)

def has_delay(w):
    o = op(w)
    if is_branch(w) or o in (2, 3): return True
    if o == 0 and fn(w) in (8, 9): return True
    return False

VALID_SPECIAL = {0, 2, 3, 4, 6, 7, 8, 9, 12, 13, 15, 16, 17, 18, 19, 20, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36,
                 37, 38, 39, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 54, 56, 58, 59, 60, 62, 63}
def valid(w):
    o = op(w)
    if o == 0: return fn(w) in VALID_SPECIAL
    if o == 1: return rt(w) in (0, 1, 2, 3, 8, 9, 10, 11, 12, 14, 0x10, 0x11, 0x12, 0x13)
    if o == 0x10: return rs(w) in (0, 1, 4, 5) or (rs(w) == 16 and fn(w) in (1, 2, 5, 8, 0x18))
    if o == 0x11: return rs(w) in (0, 1, 2, 4, 5, 6, 8, 16, 17, 20, 21)
    if o in (0x12, 0x13, 0x1C, 0x1D, 0x1E, 0x1F, 0x3B, 0x33, 0x36, 0x3E, 0x32, 0x3A): return False
    return True


# ---------------------------------------------------------------- program model
class Program:
    def __init__(self, tag, statics, ovls, entry):
        self.tag = tag; self.statics = statics; self.ovls = ovls; self.entry = entry
        self.sfun = {}        # static function address -> C name
        self.ofun = {}        # (ovl_id, offset) -> C name

    def static_seg(self, a):
        for s in self.statics:
            if s.has(a): return s
        return None

    def static_word(self, a):
        for s in self.statics:
            w = s.word(a)
            if w is not None: return w
        return None


def prologue_starts(seg):
    """function starts that look like one: `addiu sp,sp,-N` right after another function's `jr ra` and its delay slot"""
    out = []
    w = seg.words; end = seg.text_size >> 2
    for i in range(2, min(end, seg.nw)):
        if (w[i] & 0xFFFF8000) == 0x27BD8000 and w[i - 2] == 0x03E00008: out.append(seg.vram + i * 4)
    return out


def lui_pairs(seg, lo=None, hi=None):
    """addresses built with lui + addiu/ori in the same register (function pointers handed to the OS, tables)"""
    res = set(); w = seg.words; end = min(seg.text_size >> 2, seg.nw)
    for i in range(end):
        x = w[i]
        if op(x) != 0x0F: continue
        r = rt(x); h = imm(x) << 16
        for j in range(i + 1, min(i + 12, end)):
            y = w[j]
            if op(y) == 9 and rs(y) == r:
                res.add((h + simm(y)) & 0xFFFFFFFF)
                if rt(y) == r: break
            elif op(y) == 0x0D and rs(y) == r:
                res.add(h | imm(y))
                if rt(y) == r: break
            elif op(y) == 0x0F and rt(y) == r: break
    return res


def body(prog, seg, entry, fstarts, maxn=30000):
    """the instructions of the function at `entry` (its branches inside it), the labels branches use and the jump tables"""
    seen = set(); work = [entry]; labels = set(); tables = {}; back = set()
    while work:
        a = work.pop()
        while True:
            if a in seen or not seg.has(a): break
            if len(seen) > maxn: return None
            w = seg.word(a)
            seen.add(a)
            if not valid(w):
                break
            if has_delay(w):
                seen.add(a + 4)
            o = op(w)
            if is_branch(w):
                t = (a + 4 + simm(w) * 4) & 0xFFFFFFFF
                if is_link_branch(w):   # bltzal/bgezal: a call
                    a += 8; continue
                if seg.has(t):
                    labels.add(t); work.append(t)
                    if t <= a: back.add(t)
                uncond = (o == 4 and rs(w) == 0 and rt(w) == 0) or (o == 1 and rt(w) == 1 and rs(w) == 0)
                if uncond: break
                a += 8; continue
            if o == 2:   # j
                t = (a & 0xF0000000) | ((w & 0x3FFFFFF) << 2)
                if seg.kind == 'ovl' and (a - seg.vram) in seg.relocs: pass
                if seg.has(t) and t not in fstarts:
                    labels.add(t); work.append(t)
                    if t <= a: back.add(t)
                break
            if o == 3: a += 8; continue
            if o == 0 and fn(w) == 9: a += 8; continue   # jalr
            if o == 0 and fn(w) == 8:   # jr
                if rs(w) != 31:
                    tb = jump_table(prog, seg, a, w)
                    if tb:
                        tables[a] = tb
                        for t in tb:
                            if seg.has(t): labels.add(t); work.append(t)
                break
            if o == 0x10 and rs(w) == 16 and fn(w) == 0x18: break   # eret
            if o == 0 and fn(w) == 13: break   # break
            a += 4
    return seen, labels, tables, back


def jump_table(prog, seg, a, w):
    """IDO's switch: lui at,%hi(T); addu at,at,idx; lw r,%lo(T)(at); jr r (bound from an sltiu before it)"""
    r = rs(w); i = a - 4; lwi = None
    for k in range(16):
        x = seg.word(i - 4 * k)
        if x is None: return None
        if op(x) == 0x23 and rt(x) == r: lwi = (i - 4 * k, x); break
        if has_delay(x) and k > 0: return None
    if not lwi: return None
    la, lx = lwi; base = rs(lx); off = simm(lx)
    hi = None; idxr = None
    for k in range(1, 24):
        x = seg.word(la - 4 * k)
        if x is None: break
        if op(x) == 0 and fn(x) == 0x21 and rd(x) == base and hi is None:
            # addu base, A, B: one of them comes from a lui
            cand = (rs(x), rt(x))
            for kk in range(1, 24):
                y = seg.word(la - 4 * k - 4 * kk)
                if y is None: break
                if op(y) == 0x0F and rt(y) in cand:
                    hi = imm(y) << 16; idxr = cand[1] if rt(y) == cand[0] else cand[0]; break
            break
        if op(x) == 0x0F and rt(x) == base: hi = imm(x) << 16; break
    if hi is None: return None
    tab = (hi + off) & 0xFFFFFFFF
    n = None
    for k in range(1, 40):
        x = seg.word(la - 4 * k)
        if x is None: break
        if op(x) == 0x0B and (idxr is None or True): n = imm(x); break   # sltiu
    out = []
    lim = n if n and n < 2048 else 512
    for k in range(lim):
        v = seg.word(tab + 4 * k) if seg.kind == 'ovl' else prog.static_word(tab + 4 * k)
        if v is None or (v & 3) or not seg.has(v):
            if n: return None
            break
        out.append(v)
    return out or None


# ---------------------------------------------------------------- C emission
class Emit:
    def __init__(self, prog, seg, fname):
        self.p = prog; self.s = seg; self.ovl = seg.kind == 'ovl'; self.out = []; self.fname = fname

    def pcv(self, a): return f'(0x{a:08x}u + d)' if self.ovl else f'0x{a:08x}u'
    def r(self, n): return '0ull' if n == 0 else f'RD(c, {n})'
    def rl(self, n): return '0u' if n == 0 else f'RL(c, {n})'
    def wl(self, n, e):
        return f'WL(c, {n}, {e});' if n else f'(void)({e});'
    def wd(self, n, e):
        return f'WD(c, {n}, {e});' if n else f'(void)({e});'

    def callee(self, t, a):
        """C call for a jal/j target from address a"""
        if self.ovl and (a - self.s.vram) in self.s.relocs and self.s.relocs[a - self.s.vram] == R_MIPS_26:
            off = t - self.s.vram
            nm = self.p.ofun.get((self.s.ovl_id, off))
            if nm: return f'{nm}(c, d)'
            return f'n64_call(c, 0x{t:08x}u + d)'
        nm = self.p.sfun.get(t)
        if nm: return f'{nm}(c, 0)'
        return f'n64_call(c, 0x{t:08x}u)'

    def ins(self, a, w):
        """one non-control instruction"""
        o = op(w); s_, t_, d_ = rs(w), rt(w), rd(w); P = self.pcv(a)
        if w == 0: return ''
        if o == 0:
            f = fn(w)
            if f == 0: return self.wl(d_, f'{self.rl(t_)} << {sa(w)}')
            if f == 2: return self.wl(d_, f'{self.rl(t_)} >> {sa(w)}')
            if f == 3: return self.wl(d_, f'(n32)((s32n){self.rl(t_)} >> {sa(w)})')
            if f == 4: return self.wl(d_, f'{self.rl(t_)} << ({self.rl(s_)} & 31)')
            if f == 6: return self.wl(d_, f'{self.rl(t_)} >> ({self.rl(s_)} & 31)')
            if f == 7: return self.wl(d_, f'(n32)((s32n){self.rl(t_)} >> ({self.rl(s_)} & 31))')
            if f == 12: return f'n64_trap(c, 0x{w:08x}u, {P});'
            if f == 13: return f'n64_trap(c, 0x{w:08x}u, {P});'
            if f == 15: return ''
            if f == 16: return self.wd(d_, 'HI(c)')
            if f == 17: return f'SHI(c, {self.r(s_)});'
            if f == 18: return self.wd(d_, 'LO(c)')
            if f == 19: return f'SLO(c, {self.r(s_)});'
            if f == 20: return self.wd(d_, f'{self.r(t_)} << ({self.rl(s_)} & 63)')
            if f == 22: return self.wd(d_, f'{self.r(t_)} >> ({self.rl(s_)} & 63)')
            if f == 23: return self.wd(d_, f'(n64u)((s64n){self.r(t_)} >> ({self.rl(s_)} & 63))')
            if f == 24: return f'N_MULT(c, {self.rl(s_)}, {self.rl(t_)});'
            if f == 25: return f'N_MULTU(c, {self.rl(s_)}, {self.rl(t_)});'
            if f == 26: return f'N_DIV(c, {self.rl(s_)}, {self.rl(t_)});'
            if f == 27: return f'N_DIVU(c, {self.rl(s_)}, {self.rl(t_)});'
            if f == 28: return f'N_DMULT(c, {self.r(s_)}, {self.r(t_)});'
            if f == 29: return f'N_DMULTU(c, {self.r(s_)}, {self.r(t_)});'
            if f == 30: return f'N_DDIV(c, {self.r(s_)}, {self.r(t_)});'
            if f == 31: return f'N_DDIVU(c, {self.r(s_)}, {self.r(t_)});'
            if f in (32, 33): return self.wl(d_, f'{self.rl(s_)} + {self.rl(t_)}')
            if f in (34, 35): return self.wl(d_, f'{self.rl(s_)} - {self.rl(t_)}')
            if f == 36: return self.wd(d_, f'{self.r(s_)} & {self.r(t_)}')
            if f == 37: return self.wd(d_, f'{self.r(s_)} | {self.r(t_)}')
            if f == 38: return self.wd(d_, f'{self.r(s_)} ^ {self.r(t_)}')
            if f == 39: return self.wd(d_, f'~({self.r(s_)} | {self.r(t_)})')
            if f == 42: return self.wd(d_, f'(n64u)((s64n){self.r(s_)} < (s64n){self.r(t_)})')
            if f == 43: return self.wd(d_, f'(n64u)({self.r(s_)} < {self.r(t_)})')
            if f in (44, 45): return self.wd(d_, f'{self.r(s_)} + {self.r(t_)}')
            if f in (46, 47): return self.wd(d_, f'{self.r(s_)} - {self.r(t_)}')
            if f in (48, 49, 50, 51, 52, 54): return ''   # traps: never taken in shipped code
            if f == 56: return self.wd(d_, f'{self.r(t_)} << {sa(w)}')
            if f == 58: return self.wd(d_, f'{self.r(t_)} >> {sa(w)}')
            if f == 59: return self.wd(d_, f'(n64u)((s64n){self.r(t_)} >> {sa(w)})')
            if f == 60: return self.wd(d_, f'{self.r(t_)} << {sa(w) + 32}')
            if f == 62: return self.wd(d_, f'{self.r(t_)} >> {sa(w) + 32}')
            if f == 63: return self.wd(d_, f'(n64u)((s64n){self.r(t_)} >> {sa(w) + 32})')
            return f'n64_trap(c, 0x{w:08x}u, {P});'
        I = simm(w); U = imm(w)
        if w == 0x2402FFFF and not self.ovl: return self.wl(2, f'N64_LIV0(c, {P})')
        if o in (8, 9): return self.wl(t_, f'{self.rl(s_)} + 0x{I & 0xFFFFFFFF:x}u')
        if o == 10: return self.wd(t_, f'(n64u)((s64n){self.r(s_)} < (s64n){I})')
        if o == 11: return self.wd(t_, f'(n64u)({self.r(s_)} < (n64u)(s64n){I})')
        if o == 12: return self.wd(t_, f'{self.r(s_)} & 0x{U:x}u')
        if o == 13: return self.wd(t_, f'{self.r(s_)} | 0x{U:x}u')
        if o == 14: return self.wd(t_, f'{self.r(s_)} ^ 0x{U:x}u')
        if o == 15:
            if self.ovl and self.s.relocs.get(a - self.s.vram) == R_MIPS_HI16:
                return self.wl(t_, f'0x{U << 16:08x}u + d')
            return self.wl(t_, f'0x{U << 16:08x}u')
        if o in (0x18, 0x19): return self.wd(t_, f'{self.r(s_)} + (n64u)(s64n){I}')
        EA = f'({self.rl(s_)} + 0x{I & 0xFFFFFFFF:x}u)' if s_ else f'0x{I & 0xFFFFFFFF:x}u'
        if o == 0x20: return self.wl(t_, f'(n32)(s32n)(int8_t)LB(c, {EA}, {P})')
        if o == 0x21: return self.wl(t_, f'(n32)(s32n)(int16_t)LH(c, {EA}, {P})')
        if o == 0x22: return self.wl(t_, f'LWL(c, {EA}, {self.rl(t_)}, {P})')
        if o == 0x23: return self.wl(t_, f'LW(c, {EA}, {P})')
        if o == 0x24: return self.wd(t_, f'(n64u)LB(c, {EA}, {P})')
        if o == 0x25: return self.wd(t_, f'(n64u)LH(c, {EA}, {P})')
        if o == 0x26: return self.wl(t_, f'LWR(c, {EA}, {self.rl(t_)}, {P})')
        if o == 0x27: return self.wd(t_, f'(n64u)LW(c, {EA}, {P})')
        if o == 0x28: return f'SB(c, {EA}, {self.rl(t_)}, {P});'
        if o == 0x29: return f'SH(c, {EA}, {self.rl(t_)}, {P});'
        if o == 0x2A: return f'SWL(c, {EA}, {self.rl(t_)}, {P});'
        if o == 0x2B: return f'SW(c, {EA}, {self.rl(t_)}, {P});'
        if o == 0x2C: return f'SDL(c, {EA}, {self.r(t_)}, {P});'
        if o == 0x2D: return f'SDR(c, {EA}, {self.r(t_)}, {P});'
        if o == 0x2E: return f'SWR(c, {EA}, {self.rl(t_)}, {P});'
        if o == 0x2F: return f'n64_cache(c, 0x{w:08x}u, {EA});'
        if o == 0x1A: return self.wd(t_, f'LDL(c, {EA}, {self.r(t_)}, {P})')
        if o == 0x1B: return self.wd(t_, f'LDR(c, {EA}, {self.r(t_)}, {P})')
        if o == 0x30: return self.wl(t_, f'LW(c, {EA}, {P})')                       # ll
        if o == 0x34: return self.wd(t_, f'LDW(c, {EA}, {P})')                      # lld
        if o == 0x37: return self.wd(t_, f'LDW(c, {EA}, {P})')                      # ld
        if o == 0x38: return f'SW(c, {EA}, {self.rl(t_)}, {P}); ' + self.wd(t_, '1')   # sc
        if o == 0x3C: return f'SDW(c, {EA}, {self.r(t_)}, {P}); ' + self.wd(t_, '1')   # scd
        if o == 0x3F: return f'SDW(c, {EA}, {self.r(t_)}, {P});'
        if o == 0x31: return f'FSW(c, {t_}, LW(c, {EA}, {P}));'
        if o == 0x35: return f'FSD(c, {t_}, LDW(c, {EA}, {P}));'
        if o == 0x39: return f'SW(c, {EA}, FGW(c, {t_}), {P});'
        if o == 0x3D: return f'SDW(c, {EA}, FGD(c, {t_}), {P});'
        if o == 0x10: return self.cop0(a, w)
        if o == 0x11: return self.cop1(a, w)
        return f'n64_trap(c, 0x{w:08x}u, {P});'

    def cop0(self, a, w):
        P = self.pcv(a); s_ = rs(w)
        if s_ == 0: return self.wl(rt(w), f'n64_mfc0(c, {rd(w)})')
        if s_ == 1: return self.wd(rt(w), f'n64_dmfc0(c, {rd(w)})')
        if s_ == 4: return f'n64_mtc0(c, {rd(w)}, (n64u)(s64n)(s32n){self.rl(rt(w))}, {P});'
        if s_ == 5: return f'n64_mtc0(c, {rd(w)}, {self.r(rt(w))}, {P});'
        return f'n64_cop0op(c, 0x{w:08x}u, {P});'

    def cop1(self, a, w):
        s_ = rs(w); t_ = rt(w); fs = rd(w); fd = sa(w); f = fn(w); P = self.pcv(a)
        if s_ == 0: return self.wl(t_, f'FGW(c, {fs})')                  # mfc1
        if s_ == 1: return self.wd(t_, f'FGD(c, {fs})')                  # dmfc1
        if s_ == 2: return self.wl(t_, 'FCR31(c)' if fs == 31 else '0x00000a00u')   # cfc1 (fcr0: implementation)
        if s_ == 4: return f'FSW(c, {fs}, {self.rl(t_)});'
        if s_ == 5: return f'FSD(c, {fs}, {self.r(t_)});'
        if s_ == 6: return f'SFCR31(c, {self.rl(t_)});' if fs == 31 else ''
        if s_ in (16, 17):
            S = s_ == 16
            g = (lambda n: f'FS(c, {n})') if S else (lambda n: f'FD(c, {n})')
            st = (lambda n, e: f'FSS(c, {n}, {e});') if S else (lambda n, e: f'FSDD(c, {n}, {e});')
            ty = 'float' if S else 'double'
            if f == 0: return st(fd, f'{g(fs)} + {g(t_)}')
            if f == 1: return st(fd, f'{g(fs)} - {g(t_)}')
            if f == 2: return st(fd, f'{g(fs)} * {g(t_)}')
            if f == 3: return st(fd, f'{g(fs)} / {g(t_)}')
            if f == 4: return st(fd, f'({ty})sqrt({g(fs)})')
            if f == 5: return st(fd, f'({ty})fabs({g(fs)})')
            if f == 6: return (f'FSW(c, {fd}, FGW(c, {fs}));' if S else f'FSD(c, {fd}, FGD(c, {fs}));')
            if f == 7: return st(fd, f'-{g(fs)}')
            if f == 8: return f'FSD(c, {fd}, N_CVTL(nearbyint({g(fs)})));'
            if f == 9: return f'FSD(c, {fd}, N_CVTL(trunc({g(fs)})));'
            if f == 10: return f'FSD(c, {fd}, N_CVTL(ceil({g(fs)})));'
            if f == 11: return f'FSD(c, {fd}, N_CVTL(floor({g(fs)})));'
            if f == 12: return f'FSW(c, {fd}, N_CVTW(nearbyint({g(fs)})));'
            if f == 13: return f'FSW(c, {fd}, N_CVTW(trunc({g(fs)})));'
            if f == 14: return f'FSW(c, {fd}, N_CVTW(ceil({g(fs)})));'
            if f == 15: return f'FSW(c, {fd}, N_CVTW(floor({g(fs)})));'
            if f == 32: return f'FSS(c, {fd}, (float){g(fs)});'
            if f == 33: return f'FSDD(c, {fd}, (double){g(fs)});'
            if f == 36: return f'FSW(c, {fd}, N_CVTW(N_RND(c, {g(fs)})));'
            if f == 37: return f'FSD(c, {fd}, N_CVTL(N_RND(c, {g(fs)})));'
            if f >= 48:
                cond = f & 15
                x, y = g(fs), g(t_)
                parts = []
                un = f'({x} != {x} || {y} != {y})'
                if cond & 1: parts.append(un)
                if cond & 2: parts.append(f'{x} == {y}')
                if cond & 4: parts.append(f'{x} < {y}')
                e = ' || '.join(parts) if parts else '0'
                return f'FCOND(c, {e});'
            return f'n64_trap(c, 0x{w:08x}u, {P});'
        if s_ in (20, 21):   # W / L sources
            src = f'(double)(s32n)FGW(c, {fs})' if s_ == 20 else f'(double)(s64n)FGD(c, {fs})'
            if f == 32: return f'FSS(c, {fd}, (float){src});'
            if f == 33: return f'FSDD(c, {fd}, {src});'
        return f'n64_trap(c, 0x{w:08x}u, {P});'

    def cond(self, w):
        o = op(w); s_, t_ = rs(w), rt(w)
        if o in (4, 0x14): return f'{self.r(s_)} == {self.r(t_)}' if not (s_ == 0 and t_ == 0) else '1'
        if o in (5, 0x15): return f'{self.r(s_)} != {self.r(t_)}'
        if o in (6, 0x16): return f'(s64n){self.r(s_)} <= 0'
        if o in (7, 0x17): return f'(s64n){self.r(s_)} > 0'
        if o == 1:
            k = rt(w) & 3
            return f'(s64n){self.r(s_)} < 0' if k in (0, 2) else f'(s64n){self.r(s_)} >= 0'
        if o == 0x11: return 'FCC(c)' if (rt(w) & 1) else '!FCC(c)'
        raise ValueError


def emit_function(prog, seg, entry, cname, fstarts, out, stats):
    b = body(prog, seg, entry, fstarts)
    if b is None:
        stats['toolong'] += 1
        out.append(f'void {cname}(N64* c, n32 d) {{ (void)d; n64_trap(c, 0xFFFFFFFFu, 0x{entry:08x}u); }}\n')
        return
    seen, labels, tables, back = b
    E = Emit(prog, seg, cname)
    addrs = sorted(seen)
    # labels needed: branch targets, the instruction after a branch whose delay slot is itself a target, entry+4
    need = set(labels)
    if entry + 4 in seen: need.add(entry + 4)
    for a in addrs:
        w = seg.word(a)
        if has_delay(w) and (a + 4) in need: need.add(a + 8)
    L = []
    L.append(f'void {cname}(N64* c, n32 d) {{\n    (void)d;\n')
    if seg.kind == 'static': L.append(f'    N64_FIRST(0x{entry:08x}u);\n')
    L.append(f'    N64_ENTRY({E.pcv(entry)}, L_{entry + 4:08x}, 0);\n' if (entry + 4) in seen else f'    N64_ENTRY({E.pcv(entry)}, L_end, 0);\n')
    skip = set(); used_end = (entry + 4) not in seen
    prev_fall = True
    for idx, a in enumerate(addrs):
        w = seg.word(a)
        if idx and a != addrs[idx - 1] + 4 and prev_fall:
            # gap: the previous instruction would fall through to an address outside the function
            L.append(f'    n64_jump(c, {E.pcv(addrs[idx - 1] + 4)}); return;\n')
        if a in need:
            L.append(f'L_{a:08x}:;\n')
            if a in back:
                L.append(f'    N64_LOOP({E.pcv(a)});\n')
        if a in skip and a not in need:
            continue
        prev_fall = True
        if not valid(w):
            L.append(f'    n64_trap(c, 0x{w:08x}u, {E.pcv(a)}); return;\n'); prev_fall = False; continue
        if not has_delay(w) and not (op(w) == 0x10 and rs(w) == 16 and fn(w) == 0x18) and not (op(w) == 0 and fn(w) == 13):
            s = E.ins(a, w)
            if s: L.append('    ' + s + '\n')
            continue
        P = E.pcv(a)
        if op(w) == 0x10:   # eret
            L.append(f'    n64_eret(c, {P}); return;\n'); prev_fall = False; continue
        if op(w) == 0 and fn(w) == 13:   # break
            L.append(f'    n64_trap(c, 0x{w:08x}u, {P}); return;\n'); prev_fall = False; continue
        ds = seg.word(a + 4)
        dss = E.ins(a + 4, ds) if (ds is not None and valid(ds) and not has_delay(ds)) else ''
        skip.add(a + 4)
        tail_goto = (a + 4) in need
        o = op(w)
        if is_branch(w):
            t = (a + 4 + simm(w) * 4) & 0xFFFFFFFF
            cnd = E.cond(w)
            if is_link_branch(w):
                ra = f'(0x{a + 8:08x}u + d)' if E.ovl else f'0x{a + 8:08x}u'
                tgt = E.callee(t, a) if seg.has(t) else f'n64_call(c, {E.pcv(t)})'
                if seg.has(t) and not E.ovl: tgt = (f'{prog.sfun[t]}(c, 0)' if t in prog.sfun else f'n64_call(c, 0x{t:08x}u)')
                elif seg.has(t): tgt = (f'{prog.ofun[(seg.ovl_id, t - seg.vram)]}(c, d)' if (seg.ovl_id, t - seg.vram) in prog.ofun else f'n64_call(c, {E.pcv(t)})')
                if is_likely(w):
                    L.append(f'    if ({cnd}) {{ WL(c, 31, {ra}); {dss} {tgt}; }}\n')
                else:
                    L.append(f'    {{ int k_ = {cnd}; WL(c, 31, {ra}); {dss} if (k_) {tgt}; }}\n')
            else:
                dest = f'goto L_{t:08x};' if seg.has(t) and t in need else f'{{ n64_jump(c, {E.pcv(t)}); return; }}'
                if cnd == '1' and t == a and t in need:   # branch to itself: the CPU idles (the emulator then runs the RSP)
                    L.append(f'    {{ {dss} n64_idle(c, {P}); goto L_{t:08x}; }}\n'); prev_fall = False
                    continue
                if cnd == '1':
                    L.append(f'    {{ {dss} {dest} }}\n'); prev_fall = False
                    if tail_goto: pass
                    continue
                if is_likely(w):
                    L.append(f'    if ({cnd}) {{ {dss} {dest} }}\n')
                else:
                    L.append(f'    {{ int k_ = {cnd}; {dss} if (k_) {dest} }}\n')
            if tail_goto: L.append(f'    goto L_{a + 8:08x};\n')
            continue
        if o == 2:   # j
            t = (a & 0xF0000000) | ((w & 0x3FFFFFF) << 2)
            rel = E.ovl and seg.relocs.get(a - seg.vram) == R_MIPS_26
            if t == a and t in need:
                L.append(f'    {{ {dss} n64_idle(c, {E.pcv(a)}); goto L_{t:08x}; }}\n')
            elif rel and seg.has(t) and t not in fstarts and t in need:
                L.append(f'    {{ {dss} goto L_{t:08x}; }}\n')
            elif (not E.ovl) and seg.has(t) and t not in fstarts and t in need:
                L.append(f'    {{ {dss} goto L_{t:08x}; }}\n')
            else:
                L.append(f'    {{ {dss} {E.callee(t, a)}; return; }}\n')
            prev_fall = False; continue
        if o == 3:   # jal
            t = (a & 0xF0000000) | ((w & 0x3FFFFFF) << 2)
            ra = f'(0x{a + 8:08x}u + d)' if E.ovl else f'0x{a + 8:08x}u'
            L.append(f'    WL(c, 31, {ra}); {dss} {E.callee(t, a)};\n')
            if tail_goto: L.append(f'    goto L_{a + 8:08x};\n')
            continue
        if o == 0 and fn(w) == 9:   # jalr
            ra = f'(0x{a + 8:08x}u + d)' if E.ovl else f'0x{a + 8:08x}u'
            L.append(f'    {{ n32 t_ = {E.rl(rs(w))}; {"WL(c, %d, %s);" % (rd(w), ra) if rd(w) else ""} {dss} n64_call(c, t_); }}\n')
            if tail_goto: L.append(f'    goto L_{a + 8:08x};\n')
            continue
        if o == 0 and fn(w) == 8:   # jr
            if rs(w) == 31:
                L.append(f'    {{ {dss} return; }}\n'); prev_fall = False; continue
            tb = tables.get(a)
            if tb:
                cases = ''.join(f'case 0x{t:08x}u: goto L_{t:08x}; ' for t in sorted(set(tb)))
                sub = ' - d' if E.ovl else ''
                L.append(f'    {{ n32 t_ = {E.rl(rs(w))}{sub}; {dss} switch (t_) {{ {cases}default: n64_jump(c, t_{" + d" if E.ovl else ""}); return; }} }}\n')
            else:
                L.append(f'    {{ n32 t_ = {E.rl(rs(w))}; {dss} n64_jump(c, t_); return; }}\n')
            prev_fall = False; continue
        L.append(f'    n64_trap(c, 0x{w:08x}u, {P}); return;\n'); prev_fall = False
    if prev_fall and addrs:
        L.append(f'    n64_jump(c, {E.pcv(addrs[-1] + 4)});\n')
    if used_end: L.append('L_end:;\n')
    L.append('}\n')
    out.append(''.join(L))
    stats['ins'] += len(addrs); stats['fun'] += 1
