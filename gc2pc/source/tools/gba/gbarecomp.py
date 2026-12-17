#!/usr/bin/env python3
"""gc2pc Game Boy Advance recompiler (T99z72 gc2pc_gba).

Translates a GBA ROM and the user's GBA BIOS (ARM7TDMI: ARM and Thumb code) into C, at convert time.  The C runs on the
gc2pc GBA hardware model (runtime/gba); nothing is interpreted at play time.

Where the code is:
  * entry points: the BIOS vectors, the cartridge entry 0x08000000;
  * every block entry the convert-time discovery run saw (tools/discover: J lines), and every block that ran from RAM with its
    exact bytes (R lines);
  * Thumb function pointers stored in the ROM (odd addresses inside it whose code decodes cleanly);
  * then everything reachable from those by direct branches, calls (and the instruction after a call), conditional branches.

Output: gba_blocks_N.c (one C function per block), gba_table.c (the dispatch table and the RAM block list).

usage: gbarecomp.py bios.bin game.gba trace.txt[,learned.txt] outdir
"""
import os
import struct
import zlib
import sys

MAX_BLOCK = 256


class Image:
    def __init__(self, bios, rom):
        self.bios = bios
        self.rom = rom

    def ok(self, a):
        r = a >> 24
        if r == 0:
            return a < len(self.bios)
        if 8 <= r <= 0xd:
            return (a & 0x1ffffff) < len(self.rom)
        return False

    def h(self, a):
        r = a >> 24
        if r == 0:
            return struct.unpack_from('<H', self.bios, a)[0] if a + 2 <= len(self.bios) else None
        if 8 <= r <= 0xd:
            o = a & 0x1fffffe
            return struct.unpack_from('<H', self.rom, o)[0] if o + 2 <= len(self.rom) else None
        return None

    def w(self, a):
        lo = self.h(a)
        hi = self.h(a + 2)
        if lo is None or hi is None:
            return None
        return lo | (hi << 16)


class Snapshot:
    """code bytes of a block that ran from RAM"""
    def __init__(self, base, data):
        self.base = base
        self.data = data

    def ok(self, a):
        return self.base <= a < self.base + len(self.data)

    def h(self, a):
        o = a - self.base
        if 0 <= o and o + 2 <= len(self.data):
            return self.data[o] | (self.data[o + 1] << 8)
        return None

    def w(self, a):
        lo = self.h(a)
        hi = self.h(a + 2)
        if lo is None or hi is None:
            return None
        return lo | (hi << 16)


def H(v):
    return '0x%08xu' % (v & 0xffffffff)


# T99z101 gc2pc_gbaanyram: code that runs from RAM is translated position-independent.  While PI_BASE is set (the address a
# RAM block was translated at), every value that comes from the instruction's own address (the PC as an operand, return
# addresses, branch targets, literal-pool addresses) is written relative to c->xb, the address the block runs at now; the same
# function then serves those bytes wherever the game put them.  Thumb's word-aligned PC reads (ldr rX,[pc,#n], add rX,pc,#n)
# need the block at the same place within a word: ALIGN[0] records that the block used one.
PI_BASE = None
ALIGN = [False]


def P(v):
    if PI_BASE is None:
        return H(v)
    d = (v - PI_BASE) & 0xffffffff
    if d == 0:
        return 'c->xb'
    if d >= 0x80000000:
        return '(c->xb - 0x%xu)' % (0x100000000 - d)
    return '(c->xb + 0x%xu)' % d


def mark_align():
    ALIGN[0] = True


def ror(v, r):
    r &= 31
    return ((v >> r) | (v << (32 - r))) & 0xffffffff if r else v


# ------------------------------------------------------------------------------------------------ ARM
def arm_insn(i, pc, img):
    """C for one ARM instruction at pc.  Returns (code, ends, succ) where succ = [(addr, thumb)] static successors (entries)."""
    cond = i >> 28
    code, ends, succ = arm_body(i, pc, img)
    if cond == 14:
        return code, ends, succ
    if cond == 15:
        return 'gba_undef(c, %s); c->cycles += 2; return;' % P(pc + 4), True, [(4, 0)]
    return 'if (gba_cond(c, %d)) { %s }' % (cond, code), False, succ


def R(r, pc, extra=0):
    return P(pc + 8 + extra) if r == 15 else 'c->r[%d]' % r


def RD(r, pc):   # direct register read: what the interpreter sees in c->r[15] (the instruction's own address)
    return P(pc) if r == 15 else 'c->r[%d]' % r


def latch(pc):   # leaving the BIOS: the BIOS's last prefetched opcode
    return ''


def pcw(expr, mask_dynamic=False):
    if mask_dynamic:
        return 'c->r[15] = (%s) & (gba_thumb(c) ? ~1u : ~3u); c->cycles += 2; return;' % expr
    return 'c->r[15] = (%s); c->cycles += 2; return;' % expr


def arm_body(i, pc, img):
    if (i & 0x0ffffff0) == 0x012fff10:   # BX
        return ('{ const u32 t = %s; if (t & 1) { c->cpsr_rest |= 0x20; c->r[15] = t & ~1u; } else { c->cpsr_rest &= ~0x20u; c->r[15] = t & ~3u; } '
                'c->cycles += 2; return; }' % R(i & 15, pc)), True, []
    if (i & 0x0fc000f0) == 0x00000090:   # MUL MLA
        rd, rn, rs, rm = (i >> 16) & 15, (i >> 12) & 15, (i >> 8) & 15, i & 15
        e = '%s * %s' % (RD(rm, pc), RD(rs, pc))
        if i & (1 << 21):
            e += ' + %s' % RD(rn, pc)
        s = '{ const u32 r = %s; c->cycles += 2; c->r[%d] = r;%s }' % (e, rd, ' gba_set_nz(c, r);' if i & (1 << 20) else '')
        return s, False, []
    if (i & 0x0f8000f0) == 0x00800090:   # long multiplies
        hi, lo, rs, rm = (i >> 16) & 15, (i >> 12) & 15, (i >> 8) & 15, i & 15
        if i & (1 << 22):
            e = '(u64)((s64)(s32)%s * (s64)(s32)%s)' % (RD(rm, pc), RD(rs, pc))
        else:
            e = '(u64)%s * %s' % (RD(rm, pc), RD(rs, pc))
        s = '{ u64 r = %s;' % e
        if i & (1 << 21):
            s += ' r += ((u64)c->r[%d] << 32) | c->r[%d];' % (hi, lo)
        s += ' c->cycles += 3; c->r[%d] = (u32)r; c->r[%d] = (u32)(r >> 32);' % (lo, hi)
        if i & (1 << 20):
            s += ' c->fn = (u32)(r >> 63); c->fz = r == 0;'
        return s + ' }', False, []
    if (i & 0x0fb00ff0) == 0x01000090:   # SWP
        rn, rd, rm = (i >> 16) & 15, (i >> 12) & 15, i & 15
        if i & (1 << 22):
            s = '{ const u32 a = %s; const u32 v = gba_read8(c, a); gba_write8(c, a, %s); c->r[%d] = v; c->cycles += 1; }' % (RD(rn, pc), RD(rm, pc), rd)
        else:
            s = '{ const u32 a = %s; const u32 v = gba_ldr(c, a); gba_write32(c, a, %s); c->r[%d] = v; c->cycles += 1; }' % (RD(rn, pc), RD(rm, pc), rd)
        return s, False, []
    if (i & 0x0e000090) == 0x00000090 and (i & 0x60):
        return arm_halfword(i, pc)
    if (i & 0x0fbf0fff) == 0x010f0000:   # MRS
        return 'c->r[%d] = %s;' % ((i >> 12) & 15, 'gba_spsr(c)' if i & (1 << 22) else 'gba_cpsr(c)'), False, []
    if (i & 0x0fb000f0) == 0x01200000:   # MSR reg
        return 'gba_msr(c, %s, %s);' % (H(i), RD(i & 15, pc)), False, []
    if (i & 0x0fb00000) == 0x03200000:   # MSR imm
        return 'gba_msr(c, %s, %s);' % (H(i), H(ror(i & 0xff, ((i >> 8) & 15) * 2))), False, []
    k = (i >> 25) & 7
    if k in (0, 1):
        return arm_dp(i, pc)
    if k in (2, 3):
        if (i & 0x02000010) == 0x02000010:
            return 'gba_undef(c, %s); c->cycles += 2; return;' % P(pc + 4), True, [(4, 0)]
        return arm_ldr_str(i, pc, img)
    if k == 4:
        return ('c->r[15] = %s; if (gba_block_transfer(c, %s, %s)) { c->cycles += 2; return; }' % (P(pc), H(i), P(pc)),
                False, [])
    if k == 5:
        off = ((i & 0xffffff) ^ 0x800000) - 0x800000
        t = (pc + 8 + off * 4) & 0xffffffff
        s = ''
        if i & (1 << 24):
            s = 'c->r[14] = %s; ' % P(pc + 4)
        succ = [(t, 0)]
        if i & (1 << 24):
            succ.append((pc + 4, 0))
        return s + pcw(P(t)), True, succ
    if k == 7 and (i & 0x0f000000) == 0x0f000000:
        return 'gba_swi(c, %s); c->cycles += 2; return;' % P(pc + 4), True, [(8, 0), (pc + 4, 0)]
    return 'gba_undef(c, %s); c->cycles += 2; return;' % P(pc + 4), True, [(4, 0)]


DP_LOGIC = {0, 1, 8, 9, 12, 13, 14, 15}


def arm_dp(i, pc):
    op, s, rn, rd = (i >> 21) & 15, (i >> 20) & 1, (i >> 16) & 15, (i >> 12) & 15
    pre = ''
    extra = 0
    carry_known = None   # C expression of the shifter's carry (None: unchanged flag)
    if i & 0x02000000:
        rot = ((i >> 8) & 15) * 2
        v = ror(i & 0xff, rot)
        op2 = H(v)
        if rot:
            carry_known = '%du' % (v >> 31)
    else:
        typ, rm = (i >> 5) & 3, i & 15
        if i & 0x10:
            extra = 4
            pre = 'c->cycles += 1; '
            op2 = 'gba_shift_reg(c, %s, %d, %s, &cy)' % (R(rm, pc, 4), typ, RD((i >> 8) & 15, pc))
            carry_known = 'cy'
        else:
            amt = (i >> 7) & 31
            if typ == 0 and amt == 0:
                op2 = R(rm, pc)
            else:
                op2 = 'gba_shift_imm(c, %s, %d, %d, &cy)' % (R(rm, pc), typ, amt)
                carry_known = 'cy'
    a = R(rn, pc, extra)
    body = {
        0: 'r = a & b;', 1: 'r = a ^ b;',
        2: 'r = %s;' % ('gba_sub_f(c, a, b, 1)' if s else 'a - b'),
        3: 'r = %s;' % ('gba_sub_f(c, b, a, 1)' if s else 'b - a'),
        4: 'r = %s;' % ('gba_add_f(c, a, b, 0)' if s else 'a + b'),
        5: 'r = %s;' % ('gba_add_f(c, a, b, c->fc)' if s else 'a + b + c->fc'),
        6: 'r = %s;' % ('gba_sub_f(c, a, b, c->fc)' if s else 'a - b - !c->fc'),
        7: 'r = %s;' % ('gba_sub_f(c, b, a, c->fc)' if s else 'b - a - !c->fc'),
        8: 'r = a & b;', 9: 'r = a ^ b;', 10: 'r = gba_sub_f(c, a, b, 1);', 11: 'r = gba_add_f(c, a, b, 0);',
        12: 'r = a | b;', 13: 'r = b;', 14: 'r = a & ~b;', 15: 'r = ~b;',
    }[op]
    write = op not in (8, 9, 10, 11)
    out = '{ u32 cy = c->fc; (void)cy; %sconst u32 b = %s; ' % (pre, op2)
    if op not in (13, 15):
        out += 'const u32 a = %s; ' % a
    out += 'u32 r; ' + body
    if s and op in DP_LOGIC:
        out += ' gba_set_nz(c, r);'
        if carry_known is not None:
            out += ' c->fc = %s;' % carry_known
    ends = False
    if write:
        if rd == 15:
            if s:
                out += ' gba_set_cpsr(c, c->spsr);'
            out += ' ' + pcw('r', mask_dynamic=True)
            ends = (i >> 28) == 14
        else:
            out += ' c->r[%d] = r;' % rd
    else:
        out += ' (void)r;'
    return out + ' }', ends, []


def arm_ldr_str(i, pc, img):
    pre, up, byte, wb, load = (i >> 24) & 1, (i >> 23) & 1, (i >> 22) & 1, (i >> 21) & 1, (i >> 20) & 1
    rn, rd = (i >> 16) & 15, (i >> 12) & 15
    if i & 0x02000000:
        off = 'gba_shift_imm(c, %s, %d, %d, &cy)' % (R(i & 15, pc), (i >> 5) & 3, (i >> 7) & 31)
    else:
        off = H(i & 0xfff)
    sign = '+' if up else '-'
    s = '{ u32 cy; (void)cy; const u32 off = %s; const u32 base = %s; ' % (off, R(rn, pc))
    s += 'const u32 addr = %s; const u32 nb = base %s off; ' % (('base %s off' % sign) if pre else 'base', sign)
    wbs = 'c->r[%d] = nb; ' % rn if ((not pre) or wb) and rn != 15 else ''
    ends = False
    if load:
        s += 'const u32 v = %s; c->cycles += 1; ' % ('gba_read8(c, addr)' if byte else 'gba_ldr(c, addr)')
        s += wbs
        if rd == 15:
            s += pcw('v & ~3u')
            ends = (i >> 28) == 14
        else:
            s += 'c->r[%d] = v;' % rd
    else:
        v = P(pc + 12) if rd == 15 else 'c->r[%d]' % rd
        s += 'const u32 v = %s; %s(c, addr, v); %s' % (v, 'gba_write8' if byte else 'gba_write32', wbs)
    return s + ' }', ends, []


def arm_halfword(i, pc):
    pre, up, imm, wb, load = (i >> 24) & 1, (i >> 23) & 1, (i >> 22) & 1, (i >> 21) & 1, (i >> 20) & 1
    rn, rd, sh = (i >> 16) & 15, (i >> 12) & 15, (i >> 5) & 3
    off = H(((i >> 4) & 0xf0) | (i & 15)) if imm else RD(i & 15, pc)
    sign = '+' if up else '-'
    s = '{ const u32 off = %s; const u32 base = %s; ' % (off, R(rn, pc))
    s += 'const u32 addr = %s; const u32 nb = base %s off; ' % (('base %s off' % sign) if pre else 'base', sign)
    wbs = 'c->r[%d] = nb; ' % rn if ((not pre) or wb) and rn != 15 else ''
    ends = False
    if load:
        f = {1: 'gba_ldrh', 2: 'gba_ldrsb', 3: 'gba_ldrsh'}[sh]
        s += 'const u32 v = %s(c, addr); c->cycles += 1; %s' % (f, wbs)
        if rd == 15:
            s += pcw('v & ~3u')
            ends = (i >> 28) == 14
        else:
            s += 'c->r[%d] = v;' % rd
    else:
        v = P(pc + 12) if rd == 15 else 'c->r[%d]' % rd
        s += 'gba_write16(c, addr, %s); %s' % (v, wbs)
    return s + ' }', ends, []


# ------------------------------------------------------------------------------------------------ Thumb
def thumb_insn(i, pc, img):
    """C for one Thumb instruction.  Returns (code, ends, succ)."""
    top = i >> 13
    if top == 0:
        rd, rs = i & 7, (i >> 3) & 7
        if ((i >> 11) & 3) == 3:
            v = H((i >> 6) & 7) if i & 0x400 else 'c->r[%d]' % ((i >> 6) & 7)
            f = 'gba_sub_f(c, c->r[%d], %s, 1)' % (rs, v) if i & 0x200 else 'gba_add_f(c, c->r[%d], %s, 0)' % (rs, v)
            return 'c->r[%d] = %s;' % (rd, f), False, []
        return ('{ u32 cy; const u32 r = gba_shift_imm(c, c->r[%d], %d, %d, &cy); c->r[%d] = r; gba_set_nz(c, r); c->fc = cy; }'
                % (rs, (i >> 11) & 3, (i >> 6) & 31, rd)), False, []
    if top == 1:
        rd, imm, op = (i >> 8) & 7, i & 0xff, (i >> 11) & 3
        return ['c->r[%d] = %s; gba_set_nz(c, %s);' % (rd, H(imm), H(imm)),
                'gba_sub_f(c, c->r[%d], %s, 1);' % (rd, H(imm)),
                'c->r[%d] = gba_add_f(c, c->r[%d], %s, 0);' % (rd, rd, H(imm)),
                'c->r[%d] = gba_sub_f(c, c->r[%d], %s, 1);' % (rd, rd, H(imm))][op], False, []
    if top == 2:
        if (i & 0xfc00) == 0x4000:
            rd, rs, op = i & 7, (i >> 3) & 7, (i >> 6) & 15
            a, b = 'c->r[%d]' % rd, 'c->r[%d]' % rs
            sh = lambda t: ('{ u32 cy; c->cycles += 1; const u32 r = gba_shift_reg(c, %s, %d, %s, &cy); gba_set_nz(c, r); c->fc = cy; c->r[%d] = r; }'
                            % (a, t, b, rd))
            return {
                0: '{ const u32 r = %s & %s; gba_set_nz(c, r); c->r[%d] = r; }' % (a, b, rd),
                1: '{ const u32 r = %s ^ %s; gba_set_nz(c, r); c->r[%d] = r; }' % (a, b, rd),
                2: sh(0), 3: sh(1), 4: sh(2),
                5: 'c->r[%d] = gba_add_f(c, %s, %s, c->fc);' % (rd, a, b),
                6: 'c->r[%d] = gba_sub_f(c, %s, %s, c->fc);' % (rd, a, b),
                7: sh(3),
                8: 'gba_set_nz(c, %s & %s);' % (a, b),
                9: 'c->r[%d] = gba_sub_f(c, 0, %s, 1);' % (rd, b),
                10: 'gba_sub_f(c, %s, %s, 1);' % (a, b),
                11: 'gba_add_f(c, %s, %s, 0);' % (a, b),
                12: '{ const u32 r = %s | %s; gba_set_nz(c, r); c->r[%d] = r; }' % (a, b, rd),
                13: '{ c->cycles += 2; const u32 r = %s * %s; gba_set_nz(c, r); c->r[%d] = r; }' % (a, b, rd),
                14: '{ const u32 r = %s & ~%s; gba_set_nz(c, r); c->r[%d] = r; }' % (a, b, rd),
                15: '{ const u32 r = ~%s; gba_set_nz(c, r); c->r[%d] = r; }' % (b, rd),
            }[op], False, []
        if (i & 0xfc00) == 0x4400:
            op, rd, rs = (i >> 8) & 3, (i & 7) | ((i >> 4) & 8), (i >> 3) & 15
            b = P(pc + 4) if rs == 15 else 'c->r[%d]' % rs
            if op == 0:
                if rd == 15:
                    return pcw('(%s + %s) & ~1u' % (P(pc + 4), b)), True, []
                return 'c->r[%d] += %s;' % (rd, b), False, []
            if op == 1:
                return 'gba_sub_f(c, %s, %s, 1);' % (P(pc + 4) if rd == 15 else 'c->r[%d]' % rd, b), False, []
            if op == 2:
                if rd == 15:
                    return pcw('%s & ~1u' % b), True, []
                return 'c->r[%d] = %s;' % (rd, b), False, []
            return ('{ const u32 t = %s; if (t & 1) c->r[15] = t & ~1u; else { c->cpsr_rest &= ~0x20u; c->r[15] = t & ~3u; } c->cycles += 2; return; }'
                    % b), True, []
        if (i & 0xf800) == 0x4800:
            a = ((pc + 4) & ~3) + (i & 0xff) * 4
            mark_align()
            return 'c->r[%d] = gba_read32(c, %s); c->cycles += 1;' % ((i >> 8) & 7, P(a)), False, []
        rd = i & 7
        addr = 'c->r[%d] + c->r[%d]' % ((i >> 3) & 7, (i >> 6) & 7)
        return {
            0: 'gba_write32(c, %s, c->r[%d]);' % (addr, rd),
            1: 'gba_write16(c, %s, c->r[%d]);' % (addr, rd),
            2: 'gba_write8(c, %s, c->r[%d]);' % (addr, rd),
            3: 'c->r[%d] = gba_ldrsb(c, %s); c->cycles += 1;' % (rd, addr),
            4: 'c->r[%d] = gba_ldr(c, %s); c->cycles += 1;' % (rd, addr),
            5: 'c->r[%d] = gba_ldrh(c, %s); c->cycles += 1;' % (rd, addr),
            6: 'c->r[%d] = gba_read8(c, %s); c->cycles += 1;' % (rd, addr),
            7: 'c->r[%d] = gba_ldrsh(c, %s); c->cycles += 1;' % (rd, addr),
        }[(i >> 9) & 7], False, []
    if top == 3:
        rd, rb, off = i & 7, (i >> 3) & 7, (i >> 6) & 31
        return {
            0: 'gba_write32(c, c->r[%d] + %d, c->r[%d]);' % (rb, off * 4, rd),
            1: 'c->r[%d] = gba_ldr(c, c->r[%d] + %d); c->cycles += 1;' % (rd, rb, off * 4),
            2: 'gba_write8(c, c->r[%d] + %d, c->r[%d]);' % (rb, off, rd),
            3: 'c->r[%d] = gba_read8(c, c->r[%d] + %d); c->cycles += 1;' % (rd, rb, off),
        }[(i >> 11) & 3], False, []
    if top == 4:
        if not (i & 0x1000):
            rd, a = i & 7, 'c->r[%d] + %d' % ((i >> 3) & 7, ((i >> 6) & 31) * 2)
            if i & 0x800:
                return 'c->r[%d] = gba_ldrh(c, %s); c->cycles += 1;' % (rd, a), False, []
            return 'gba_write16(c, %s, c->r[%d]);' % (a, rd), False, []
        rd, a = (i >> 8) & 7, 'c->r[13] + %d' % ((i & 0xff) * 4)
        if i & 0x800:
            return 'c->r[%d] = gba_ldr(c, %s); c->cycles += 1;' % (rd, a), False, []
        return 'gba_write32(c, %s, c->r[%d]);' % (a, rd), False, []
    if top == 5:
        if not (i & 0x1000):
            rd = (i >> 8) & 7
            if not i & 0x800:
                mark_align()
            base = 'c->r[13]' if i & 0x800 else P((pc + 4) & ~3)
            return 'c->r[%d] = %s + %d;' % (rd, base, (i & 0xff) * 4), False, []
        if (i & 0xff00) == 0xb000:
            o = (i & 0x7f) * 4
            return 'c->r[13] %s= %d;' % ('-' if i & 0x80 else '+', o), False, []
        if (i & 0xf600) == 0xb400:
            lst, r = i & 0xff, (i >> 8) & 1
            n = r + bin(lst).count('1')
            if i & 0x800:   # POP
                s = '{ u32 a = c->r[13]; c->cycles += 1; '
                for k in range(8):
                    if (lst >> k) & 1:
                        s += 'c->r[%d] = gba_read32(c, a); a += 4; ' % k
                if r:
                    s += 'const u32 v = gba_read32(c, a); a += 4; c->r[13] = a; ' + pcw('v & ~1u') + ' }'
                    return s, True, []
                if n == 0:
                    s += 'a += 0x40; '
                return s + 'c->r[13] = a; }', False, []
            s = '{ u32 a = c->r[13] - %d; c->r[13] = a; ' % (n * 4 if n else 0x40)
            for k in range(8):
                if (lst >> k) & 1:
                    s += 'gba_write32(c, a, c->r[%d]); a += 4; ' % k
            if r:
                s += 'gba_write32(c, a, c->r[14]); '
            return s + '}', False, []
        return 'gba_undef(c, %s); return;' % P(pc + 2), True, [(4, 0)]
    if top == 6:
        if not (i & 0x1000):
            rb, lst = (i >> 8) & 7, i & 0xff
            n = bin(lst).count('1')
            if lst == 0:
                if i & 0x800:
                    return ('{ const u32 a = c->r[%d]; const u32 v = gba_read32(c, a); c->r[%d] = a + 0x40; %s }'
                            % (rb, rb, pcw('v & ~1u'))), True, []
                return '{ const u32 a = c->r[%d]; gba_write32(c, a, %s); c->r[%d] = a + 0x40; }' % (rb, P(pc + 6), rb), False, []
            if i & 0x800:
                s = '{ u32 a = c->r[%d]; c->cycles += 1; ' % rb
                for k in range(8):
                    if (lst >> k) & 1:
                        s += 'c->r[%d] = gba_read32(c, a); a += 4; ' % k
                if not (lst >> rb) & 1:
                    s += 'c->r[%d] = a; ' % rb
                return s + '}', False, []
            s = '{ u32 a = c->r[%d]; const u32 nb = a + %d; ' % (rb, n * 4)
            first = True
            for k in range(8):
                if (lst >> k) & 1:
                    v = 'nb' if (k == rb and not first) else 'c->r[%d]' % k
                    s += 'gba_write32(c, a, %s); a += 4; ' % v
                    first = False
            return s + 'c->r[%d] = nb; }' % rb, False, []
        cc = (i >> 8) & 15
        if cc == 15:
            return 'gba_swi(c, %s); c->cycles += 2; return;' % P(pc + 2), True, [(8, 0), (pc + 2, 1)]
        if cc == 14:
            return 'gba_undef(c, %s); return;' % P(pc + 2), True, [(4, 0)]
        off = ((i & 0xff) ^ 0x80) - 0x80
        t = (pc + 4 + off * 2) & 0xffffffff
        return 'if (gba_cond(c, %d)) { %s }' % (cc, pcw(P(t))), False, [(t, 1)]
    op = (i >> 11) & 3
    if op == 0:
        off = ((i & 0x7ff) ^ 0x400) - 0x400
        t = (pc + 4 + off * 2) & 0xffffffff
        return pcw(P(t)), True, [(t, 1)]
    if op == 2:
        off = ((i & 0x7ff) ^ 0x400) - 0x400
        return 'c->r[14] = %s;' % P(pc + 4 + (off << 12)), False, []
    if op == 3:
        succ = [(pc + 2, 1)]
        hi = img.h(pc - 2) if img.ok(pc - 2) else None
        if hi is not None and (hi >> 11) == 0x1e:   # the BL pair: the target is known
            off = ((hi & 0x7ff) ^ 0x400) - 0x400
            t = (pc - 2 + 4 + (off << 12) + ((i & 0x7ff) << 1)) & 0xffffffff
            succ.append((t & ~1, 1))
        return ('{ const u32 t = c->r[14] + %d; c->r[14] = %s; %s }' % ((i & 0x7ff) << 1, P((pc + 2) | 1), pcw('t & ~1u'))), True, succ
    return 'gba_undef(c, %s); return;' % P(pc + 2), True, [(4, 0)]


# ------------------------------------------------------------------------------------------------ blocks
def decode_block(img, start, thumb, stop_at):
    """instructions of the block at start: [(pc, insn, code, ends, succ)]; stops at an unconditional flow change, a known
    entry (another block starts there), the end of the image, or MAX_BLOCK instructions."""
    out = []
    pc = start
    size = 2 if thumb else 4
    for _ in range(MAX_BLOCK):
        if pc != start and (pc, thumb) in stop_at:
            break
        i = img.h(pc) if thumb else img.w(pc)
        if i is None:
            break
        code, ends, succ = (thumb_insn if thumb else arm_insn)(i, pc, img)
        out.append((pc, i, code, ends, succ))
        if ends:
            break
        pc += size
    return out


def block_successors(blk, thumb, img=None):
    s = []
    for (pc, i, code, ends, succ) in blk:
        s += succ
    if blk and not blk[-1][3]:
        s.append((blk[-1][0] + (2 if thumb else 4), thumb))
    if img is not None and blk:
        s += jump_table(img, blk, thumb)
    return s


def jump_table(img, blk, thumb):
    """a switch: the block ends by jumping through a register loaded from a table of code addresses (Thumb "mov pc, rX",
    ARM "ldr pc, [...]" / "add pc, ..." / "mov pc, rX").  The table follows the jump, or sits at an address the block loaded
    from its literal pool.  Its entries are taken while they are near addresses that decode as code."""
    pc, i = blk[-1][0], blk[-1][1]
    if thumb:
        if (i & 0xff87) != 0x4687 or ((i >> 3) & 15) == 14:   # mov pc, rX (not lr)
            return []
    else:
        if (i >> 28) == 0xf:
            return []
        ldr_pc = (i & 0x0c10f000) == 0x0410f000
        dp_pc = (i & 0x0c00f000) == 0x0000f000 and ((i >> 21) & 15) in (4, 13) and (i & 15) != 14
        if not (ldr_pc or dp_pc):
            return []
    # T99z101: a table of offsets: "ldr rX, [pc, rY, lsl #2]" then "add pc, pc, rX" (Crash Bandicoot - The Huge Adventure's
    # sound mixer, in RAM): the entries are distances from the add's PC + 8
    if not thumb and (i & 0x0ffff000) == 0x008ff000 and (i & 0xff0) == 0:
        rx = i & 15
        for (p, ii, code, ends, succ) in blk[-3:-1]:
            if (ii & 0x0fff0ff0) == 0x079f0100 and ((ii >> 12) & 15) == rx:
                out = []
                for k in range(256):
                    v = img.w(p + 8 + 4 * k)
                    if v is None or v & 3 or not (v < 0x8000 or v >= 0xffff8000):
                        break
                    t = (pc + 8 + v) & 0xffffffff
                    if not img.ok(t):
                        break
                    out.append((t, 0))
                return out
    starts = [(pc + (2 if thumb else 4) + 3) & ~3]
    for (p, ii, code, ends, succ) in blk:   # tables named in the literal pool: "ldr rX, [pc, #n]"
        if thumb and (ii >> 11) == 9:
            v = img.w(((p + 4) & ~3) + (ii & 0xff) * 4)
            if v is not None and (v & 3) == 0 and img.ok(v) and abs(v - pc) < 0x10000:
                starts.append(v)
    # T99z85: the switch's bound, when the block compares the index with a constant first ("cmp rX, #n" then a branch past the
    # table): n + 1 entries, each taken without the code-likeness test (they are case labels)
    count = None
    for (p, ii, code, ends, succ) in blk:
        if thumb and (ii >> 11) == 5:
            count = (ii & 0xff) + 1
        elif not thumb and (ii & 0x0ff0f000) == 0x03500000:
            count = ror(ii & 0xff, ((ii >> 8) & 15) * 2) + 1
    out = []
    lo, hi = blk[0][0] - 0x10000, pc + 0x10000
    for t0 in starts:
        a = t0
        for k in range(min(count, 1024) if count else 1024):
            v = img.w(a)
            if v is None or v & (1 if thumb else 3) or not (lo <= v < hi) or not img.ok(v):
                break
            if thumb and not count and not plausible_thumb(img, v):
                break
            out.append((v, thumb))
            a += 4
    return out


def clean_function(img, a, t):
    """a function found only through a pointer: everything it branches to nearby (not its calls) must decode without
    undefined instructions and stay in the cartridge; data that happens to look like a pointer fails this quickly"""
    work = [a]
    seen = {a}
    n = 0
    while work:
        x = work.pop()
        blk = decode_block(img, x, t, ())
        if not blk:
            return False
        for (pc, i, code, ends, succ) in blk:
            n += 1
            if 'gba_undef' in code:
                return False
        for sa, st in block_successors(blk, t):
            sa &= ~(1 if st else 3)
            if not img.ok(sa):
                return False
            if st == t and abs(sa - a) < 0x4000 and sa not in seen:
                seen.add(sa)
                work.append(sa)
        if n > 4000:
            return False
    return True


def plausible_thumb(img, a):
    """a Thumb function pointer found in the ROM: its first instructions must decode to something code-like"""
    n = 0
    pc = a
    prev = None
    for _ in range(6):
        i = img.h(pc)
        if i is None:
            return False
        bl_low = prev is not None and (prev >> 11) == 0x1e   # T99z85: the second half of a BL (0xffff is a valid one: Pokemon Emerald)
        if not bl_low and ((i >> 8) == 0xde or (i >> 11) == 0x1d or i == 0 and n == 0 or i == 0xffff):
            return False
        prev = i
        code, ends, succ = thumb_insn(i, pc, img)
        if 'gba_undef' in code:
            return False
        n += 1
        if ends:
            return True
        pc += 2
    return True


def prologues(ov, base, n, t):
    """function starts in a region: Thumb "push {.., lr}", ARM "stmfd sp!, {.., lr}" """
    if t:
        return [base + i for i in range(0, n - 1, 2) if ((ov.h(base + i) or 0) & 0xff00) == 0xb500]
    return [base + i for i in range(0, n - 3, 4) if ((ov.w(base + i) or 0) & 0xffff4000) == 0xe92d4000]


def clean_in(ov, base, n, a, t, span=0x2000):
    """the function at a decodes as code inside the region: no undefined instruction, no block running off the region's end
    (branches leaving the region are allowed: calls to code elsewhere)"""
    work = [a]
    seen = {a}
    k = 0
    ret = False
    while work:
        x = work.pop()
        blk = decode_block(ov, x, t, ())
        if not blk:
            return False
        for (pc, i, code, ends, succ) in blk:
            k += 1
            if 'gba_undef' in code:
                return False
        if not blk[-1][3] and len(blk) < MAX_BLOCK:
            return False
        e = blk[-1][1]   # a return: Thumb "pop {.., pc}" / "bx rX"; ARM "bx rX" / "ldmfd sp!, {.., pc}" / "mov pc, lr"
        if (t and ((e & 0xff00) == 0xbd00 or (e & 0xff87) == 0x4700)) or \
                (not t and (e == 0xe1a0f00e or (e & 0xfffffff0) == 0xe12fff10 or (e & 0xffff8000) == 0xe8bd8000)):
            ret = True
        for sa, st in block_successors(blk, t):
            sa &= ~(1 if st else 3)
            if st == t and base <= sa < base + n and abs(sa - a) < span and sa not in seen:
                seen.add(sa)
                work.append(sa)
        if k > 3000:
            return False
    return ret   # T99z101: a function returns somewhere (data that decodes cleanly rarely does)


def region_blocks(base, data, starts, t):
    """the blocks of code in a region (base: its address, data: its bytes) from the starts and what they branch to inside it:
    [(address, thumb, the block's bytes)]"""
    ov = Snapshot(base, data)
    out = []
    seen = set()
    work = list(starts)
    lo, hi = base, base + len(data)
    while work and len(seen) < 20000:
        a = work.pop()
        if a in seen or not (lo <= a < hi):
            continue
        seen.add(a)
        blk = decode_block(ov, a, t, ())
        if not blk:
            continue
        used = blk[-1][0] + (2 if t else 4) - a
        out.append((a, t, bytes(data[a - base:a - base + used])))
        for sa, st in block_successors(blk, t, ov):
            sa &= ~(1 if st else 3)
            if st == t and lo <= sa < hi:
                work.append(sa)
    return out


def copied_code(rom, ram, copies):
    """code the game copies from the cartridge into RAM.  T99z101: every copied region, also where nothing in it ran while
    discovering: the functions in it (a prologue and clean code) in either mode, and in the mode seen running, everything
    reachable from what ran.  The blocks are position-independent, so they serve the same bytes at any address."""
    out = []
    done = set()
    for (dst, src, ln) in copies:
        o = src - 0x08000000
        key = (dst, src, ln)
        if o < 0 or o + ln > len(rom) or key in done:
            continue
        done.add(key)
        data = rom[o:o + ln]
        ov = Snapshot(dst, data)
        for t in (0, 1):
            ran = [a for (a, tt, d) in ram if tt == t and dst <= a < dst + ln and data[a - dst:a - dst + len(d)] == d]
            starts = [p for p in prologues(ov, dst, ln, t) if clean_in(ov, dst, ln, p, t)]
            if starts and not ran and dst not in starts and clean_in(ov, dst, ln, dst, t):
                starts.append(dst)   # the region's first function (it may have no prologue)
            starts = ran + starts
            if starts:
                out += region_blocks(dst, data, starts, t)
    return out


def rom_arm_code(rom):
    """T99z101: ARM functions in the cartridge (a "stmfd sp!, {.., lr}" prologue and clean code).  ARM code in a cartridge is
    mostly copied into the fast RAM before it runs (the cartridge's 16-bit bus makes ARM slow there); converted as RAM code it
    is ready wherever and whenever the game copies it, also where discovery never saw the copy."""
    img = Snapshot(0x08000000, rom)
    out = []
    n = len(rom)
    for o in range(0, n - 3, 4):
        if (rom[o + 3], rom[o + 2]) != (0xe9, 0x2d) or not (rom[o + 1] & 0x40):
            continue
        a = 0x08000000 + o
        if not clean_in(img, 0x08000000, n, a, 0, 0x1000):
            continue
        w0 = max(0, o - 0x1000)
        w1 = min(n, o + 0x1000)
        out += region_blocks(0x08000000 + w0, rom[w0:w1], [a], 0)
    return out


def lz77(src, o):
    """the BIOS's LZ77 format (type 0x10) at offset o: the bytes, or None when it is not a valid stream"""
    if o + 4 > len(src) or src[o] != 0x10:
        return None
    size = src[o + 1] | src[o + 2] << 8 | src[o + 3] << 16
    out = bytearray()
    p = o + 4
    while len(out) < size:
        if p >= len(src):
            return None
        flags = src[p]
        p += 1
        for k in range(8):
            if len(out) >= size:
                break
            if flags & (0x80 >> k):
                if p + 1 >= len(src):
                    return None
                b0, b1 = src[p], src[p + 1]
                p += 2
                ln = (b0 >> 4) + 3
                d = ((b0 & 15) << 8 | b1) + 1
                if d > len(out):
                    return None
                for _ in range(ln):
                    out.append(out[-d])
            else:
                if p >= len(src):
                    return None
                out.append(src[p])
                p += 1
    return bytes(out[:size])


def packed_code(rom, streams):
    """T99z101: code kept compressed in the cartridge (LZ77 streams the discovery program found holding code: Z lines),
    unpacked here and converted as RAM code: the functions in it, in either mode"""
    out = []
    for o in sorted(set(streams)):
        data = lz77(rom, o)
        if not data:
            continue
        base = 0x02000000
        ov = Snapshot(base, data)
        for t in (0, 1):
            starts = [p for p in prologues(ov, base, len(data), t) if clean_in(ov, base, len(data), p, t)]
            if starts:
                out += region_blocks(base, data, starts, t)
    return out


def learned_code(learned):
    """T99z101 gc2pc_gbalearn: code in RAM the game reached while playing that was not converted (L lines from learned.txt):
    the code from there and what it branches to inside the RAM saved with it, and the functions around it in that mode"""
    out = []
    for (t, at, base, data) in learned:
        ov = Snapshot(base, data)
        starts = [at] + [p for p in prologues(ov, base, len(data), t) if clean_in(ov, base, len(data), p, t)]
        out += region_blocks(base, data, starts, t)
    return out


def main():
    if len(sys.argv) < 5:
        print(__doc__)
        return 1
    bios = open(sys.argv[1], 'rb').read()
    rom = open(sys.argv[2], 'rb').read()
    trace = sys.argv[3]
    outdir = sys.argv[4]
    os.makedirs(outdir, exist_ok=True)
    img = Image(bios, rom)
    entries = set([(0x00, 0), (0x04, 0), (0x08, 0), (0x18, 0), (0x08000000, 0)])
    ram = []
    copies = []
    streams = []
    learned = []
    nlearn = 0
    for tr in [x for x in trace.split(',') if x]:   # T99z101: the discovery trace, then learned.txt (code reached while playing)
        if not os.path.exists(tr):
            continue
        for line in open(tr):
            p = line.split()
            if len(p) >= 3 and p[0] == 'J':
                a = int(p[2], 16)
                if img.ok(a):
                    if (a, 1 if p[1] == 'T' else 0) not in entries and tr != trace.split(',')[0]:
                        nlearn += 1
                    entries.add((a, 1 if p[1] == 'T' else 0))
            elif len(p) >= 4 and p[0] == 'R':
                ram.append((int(p[2], 16), 1 if p[1] == 'T' else 0, bytes.fromhex(p[3])))
            elif len(p) >= 4 and p[0] == 'C':
                copies.append((int(p[1], 16), int(p[2], 16), int(p[3], 16)))
            elif len(p) >= 3 and p[0] == 'Z':
                streams.append(int(p[1], 16) - 0x08000000)
            elif len(p) >= 5 and p[0] == 'L':
                try:
                    learned.append((1 if p[1] == 'T' else 0, int(p[2], 16), int(p[3], 16), bytes.fromhex(p[4])))
                    nlearn += 1
                except ValueError:
                    pass
    traced = len(entries)
    # Thumb function pointers in the ROM
    ptrs = 0
    end = 0x08000000 + len(rom)
    for o in range(0, len(rom) - 3, 4):
        v = struct.unpack_from('<I', rom, o)[0]
        if (v & 1) and 0x08000000 <= v < end and (v & ~1, 1) not in entries and plausible_thumb(img, v & ~1) \
                and clean_function(img, v & ~1, 1):
            entries.add((v & ~1, 1))
            ptrs += 1
    # T99z101 gc2pc_gbabiosscan (GC2PC_NO_GBABIOSSCAN=1: off): the BIOS's functions (its calls are reached through a table, so
    # reading from the vectors missed some: Kirby - Nightmare in Dream Land stopped in the BIOS's ArcTan2 at 0x4fc): every Thumb
    # "push {.., lr}" and ARM "stmfd sp!, {.., lr}", and every BIOS address stored in the BIOS, where the code is clean
    nbios = 0
    if os.environ.get('GC2PC_NO_GBABIOSSCAN') != '1':
        for o in range(0, len(bios) - 3, 2):
            h = struct.unpack_from('<H', bios, o)[0]
            if (h & 0xff00) == 0xb500 and (o, 1) not in entries and plausible_thumb(img, o) and clean_function(img, o, 1):
                entries.add((o, 1))
                nbios += 1
            if o & 2:
                continue
            w = struct.unpack_from('<I', bios, o)[0]
            k = None
            if (w & 0xffff4000) == 0xe92d4000:
                k = (o, 0)
            elif 0x100 <= w < len(bios) and (w & 1) and plausible_thumb(img, w & ~1):
                k = (w & ~1, 1)
            elif 0x100 <= w < len(bios) and not (w & 3):
                k = (w, 0)
            if k and k not in entries and clean_function(img, k[0], k[1]):
                entries.add(k)
                nbios += 1
    # everything reachable
    work = list(entries)
    seen = set(entries)
    while work:
        a, t = work.pop()
        blk = decode_block(img, a, t, ())
        for s in block_successors(blk, t, img):
            s = (s[0] & ~(1 if s[1] else 3), s[1])
            if s not in seen and img.ok(s[0]):
                seen.add(s)
                work.append(s)
    entries = seen
    nran = len(ram)
    ram += copied_code(rom, ram, copies)
    ncopied = len(ram) - nran
    anyram = os.environ.get('GC2PC_NO_GBAANYRAM') != '1'
    nrom = npacked = 0
    if anyram:
        x = rom_arm_code(rom)
        nrom = len(x)
        ram += x
        x = packed_code(rom, streams)
        npacked = len(x)
        ram += x
    ram += learned_code(learned)
    print('gbarecomp: %d entries (%d from the discovery run, %d ROM pointers, %d BIOS functions), %d RAM blocks (%d ran, %d from '
          'copied code, %d from ARM code in the cartridge, %d from packed code, %d places learned while playing)'
          % (len(entries), traced, ptrs, nbios, len(ram), nran, ncopied, nrom, npacked, nlearn))
    # emit
    blocks = sorted(entries)
    per_file = 1500
    files = []
    names = []
    for fi in range(0, len(blocks), per_file):
        fn = 'gba_blocks_%d.c' % (fi // per_file)
        files.append(fn)
        with open(os.path.join(outdir, fn), 'w') as f:
            f.write('/* generated by tools/gba/gbarecomp.py (gc2pc T99z72) */\n#include "gba_xlat.h"\n\n')
            for (a, t) in blocks[fi:fi + per_file]:
                blk = decode_block(img, a, t, entries)
                name = 'B%s_%08x' % ('T' if t else 'A', a)
                names.append((a, t, name))
                emit_block(f, name, blk, a, t, img)
    # RAM blocks
    # T99z101: RAM blocks are position-independent (P): one function per mode and bytes (and place in a word, for Thumb code
    # that reads the PC word-aligned)
    global PI_BASE
    ramnames = []
    rfiles = []
    seen = {}
    f = None
    for (a, t, data) in ram:
        snap = Snapshot(a, data)
        PI_BASE = a
        ALIGN[0] = False
        blk = decode_block(snap, a, t, ())
        PI_BASE = None
        if not blk:
            continue
        used = blk[-1][0] + (2 if t else 4) - a
        code = bytes(data[:used])
        al = ALIGN[0]
        key = (t, code, (a & 3) if al else -1) if anyram else (a, t, code)   # GC2PC_NO_GBAANYRAM: one per address, as before
        if key in seen:
            continue
        if f is None or len(ramnames) % per_file == 0:
            if f is not None:
                f.close()
            fn = 'gba_ram_%d.c' % len(rfiles)
            rfiles.append(fn)
            f = open(os.path.join(outdir, fn), 'w')
            f.write('/* generated by tools/gba/gbarecomp.py (gc2pc T99z101): code that runs from RAM, position-independent */\n'
                    '#include "gba_xlat.h"\n\n')
        name = 'R%s_%08x_%d' % ('T' if t else 'A', a, len(ramnames))
        seen[key] = name
        PI_BASE = a
        blk = decode_block(snap, a, t, ())
        emit_block(f, name, blk, a, t)
        PI_BASE = None
        f.write('const u8 %s_code[%d] = {%s};\n' % (name, used, ','.join('0x%02x' % b for b in code)))
        ramnames.append((a, t, used, name, al))
    if f is not None:
        f.close()
    with open(os.path.join(outdir, 'gba_ram.c'), 'w') as f:
        f.write('/* generated by tools/gba/gbarecomp.py (gc2pc T99z72): the list of code that runs from RAM, with its bytes */\n'
                '#include "gba_xlat.h"\n\n')
        for (a, t, used, name, al) in ramnames:
            f.write('void %s(Gba* c);\nextern const u8 %s_code[%d];\n' % (name, name, used))
        f.write('const GbaRamBlock gba_ram_blocks[] = {\n')
        for (a, t, used, name, al) in ramnames:
            f.write('  {0x%08xu, %d, %d, %s, %s_code, %d},\n' % (a, t, used, name, name, 1 if al else 0))
        f.write('  {0, 0, 0, 0, 0, 0}};\nconst int gba_ram_block_count = %d;\n' % len(ramnames))
    with open(os.path.join(outdir, 'gba_table.c'), 'w') as f:
        f.write('/* generated by tools/gba/gbarecomp.py (gc2pc T99z72): the dispatch table */\n#include "gba_xlat.h"\n\n')
        for (a, t, name) in names:
            f.write('void %s(Gba* c);\n' % name)
        f.write('const GbaBlock gba_blocks[] = {\n')
        for (a, t, name) in sorted(names):
            f.write('  {0x%08xu, %s},\n' % (a | t, name))
        f.write('  {0, 0}};\nconst int gba_block_count = %d;\n' % len(names))
        # the cartridge this was translated from (the library refuses another one)
        title = ''.join(ch if 32 <= ord(ch) < 127 and ch not in '"\\' else '' for ch in rom[0xa0:0xac].decode('latin-1')).strip()
        code = ''.join(ch if ch.isalnum() else '' for ch in rom[0xac:0xb0].decode('latin-1'))
        h = zlib.crc32(rom) & 0xffffffff
        f.write('const char gba_conv_title[] = "%s (%s)";\nconst unsigned gba_conv_rom_size = %du;\nconst unsigned gba_conv_rom_sum = 0x%08xu;\n'
                % (title, code, len(rom), h))
    with open(os.path.join(outdir, 'gba_files.txt'), 'w') as f:
        f.write('\n'.join(files + rfiles + ['gba_ram.c', 'gba_table.c']) + '\n')
    return 0


def emit_block(f, name, blk, start, thumb, img=None):
    f.write('void %s(Gba* c) {\n' % name)
    fc = 'c->fcost[%d][%d]' % ((start >> 24) & 15, thumb)   # WAITCNT can change inside a block: read the table each time
    if PI_BASE is not None:   # T99z101: RAM code runs wherever its bytes are: the fetch cost of the RAM it runs in now
        fc = 'c->fcost[(c->xb >> 24) & 15][%d]' % thumb
    for (pc, i, code, ends, succ) in blk:
        if pc < 0x4000 and img is not None and 'return;' in code:   # leaving the BIOS: its last prefetched opcode stays readable
            code = code.replace('return;', '{ if (c->r[15] >= 0x4000) c->bios_latch = 0x%08xu; return; }' % (img.w((pc + 8) & 0x3ffc) or 0))
        f.write('  /* %08x: %0*x */ c->cycles += %s; %s\n' % (pc, 4 if thumb else 8, i, fc, code))
    if blk and blk[-1][3]:
        f.write('}\n')
        return
    nxt = (blk[-1][0] + (2 if thumb else 4)) if blk else start
    f.write('  c->r[15] = %s;\n}\n' % P(nxt))


if __name__ == '__main__':
    sys.exit(main())
