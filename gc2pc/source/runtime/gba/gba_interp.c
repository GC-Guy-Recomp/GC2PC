/* gc2pc GBA: the ARM7TDMI interpreter (T99z72).  CONVERT TIME ONLY: tools/gba runs the game in it for a while to find the code
 * (indirect jump targets, code copied into RAM), and the rig uses it as the reference the translated code is checked against.
 * It is never part of a converted game's play-time code. */
#include "gba.h"
#include "gba_interp.h"
#include <stdio.h>


GbaTrace* g_trace;   /* discovery: what ran */

static inline void note_jump(Gba* c, u32 to, int thumb) { if (g_trace) gba_trace_jump(g_trace, c, to, thumb); }

/* ---------------------------------------------------------------- ARM */
static inline u32 reg_pc(Gba* c, int r, u32 pc, int extra) { return r == 15 ? pc + 8 + extra : c->r[r]; }

static int arm_dp(Gba* c, u32 i, u32 pc) {   /* returns 1 if r15 was written */
    const int op = (i >> 21) & 15, s = (i >> 20) & 1, rn = (i >> 16) & 15, rd = (i >> 12) & 15;
    u32 op2, carry = c->fc; int extra = 0;
    if (i & 0x02000000) { const u32 imm = i & 0xff; const int rot = ((i >> 8) & 15) * 2; op2 = gba_ror(imm, rot); if (rot) carry = op2 >> 31; }
    else {
        const int type = (i >> 5) & 3, rm = i & 15;
        if (i & 0x10) { extra = 4; c->cycles += 1; const u32 amt = c->r[(i >> 8) & 15]; op2 = gba_shift_reg(c, reg_pc(c, rm, pc, 4), type, amt, &carry); }
        else op2 = gba_shift_imm(c, reg_pc(c, rm, pc, 0), type, (i >> 7) & 31, &carry);
    }
    const u32 a = reg_pc(c, rn, pc, extra);
    u32 r = 0; int write = 1, logic = 0;
    switch (op) {
    case 0: r = a & op2; logic = 1; break;
    case 1: r = a ^ op2; logic = 1; break;
    case 2: r = s ? gba_sub_f(c, a, op2, 1) : a - op2; break;
    case 3: r = s ? gba_sub_f(c, op2, a, 1) : op2 - a; break;
    case 4: r = s ? gba_add_f(c, a, op2, 0) : a + op2; break;
    case 5: r = s ? gba_add_f(c, a, op2, c->fc) : a + op2 + c->fc; break;
    case 6: r = s ? gba_sub_f(c, a, op2, c->fc) : a - op2 - !c->fc; break;
    case 7: r = s ? gba_sub_f(c, op2, a, c->fc) : op2 - a - !c->fc; break;
    case 8: r = a & op2; logic = 1; write = 0; break;
    case 9: r = a ^ op2; logic = 1; write = 0; break;
    case 10: r = gba_sub_f(c, a, op2, 1); write = 0; break;
    case 11: r = gba_add_f(c, a, op2, 0); write = 0; break;
    case 12: r = a | op2; logic = 1; break;
    case 13: r = op2; logic = 1; break;
    case 14: r = a & ~op2; logic = 1; break;
    case 15: r = ~op2; logic = 1; break;
    }
    if (s && logic) { gba_set_nz(c, r); c->fc = carry; }
    if (!write) return 0;
    if (rd == 15) {
        if (s) gba_set_cpsr(c, c->spsr);   /* return from an exception */
        c->r[15] = r & (gba_thumb(c) ? ~1u : ~3u);
        return 1;
    }
    c->r[rd] = r;
    return 0;
}

static int arm_ldr_str(Gba* c, u32 i, u32 pc) {
    const int pre = (i >> 24) & 1, up = (i >> 23) & 1, byte = (i >> 22) & 1, wb = (i >> 21) & 1, load = (i >> 20) & 1;
    const int rn = (i >> 16) & 15, rd = (i >> 12) & 15;
    u32 off;
    if (i & 0x02000000) { u32 cy; off = gba_shift_imm(c, reg_pc(c, i & 15, pc, 0), (i >> 5) & 3, (i >> 7) & 31, &cy); }
    else off = i & 0xfff;
    const u32 base = reg_pc(c, rn, pc, 0);
    const u32 addr = pre ? (up ? base + off : base - off) : base;
    const u32 nb = up ? base + off : base - off;
    if (load) {
        const u32 v = byte ? gba_read8(c, addr) : gba_ldr(c, addr);
        c->cycles += 1;
        if (!pre || wb) { if (rn != 15) c->r[rn] = nb; }
        if (rd == 15) { c->r[15] = v & ~3u; return 1; }
        c->r[rd] = v;
    } else {
        const u32 v = rd == 15 ? pc + 12 : c->r[rd];
        if (byte) gba_write8(c, addr, v); else gba_write32(c, addr, v);
        if (!pre || wb) { if (rn != 15) c->r[rn] = nb; }
    }
    return 0;
}

static int arm_halfword(Gba* c, u32 i, u32 pc) {
    const int pre = (i >> 24) & 1, up = (i >> 23) & 1, imm = (i >> 22) & 1, wb = (i >> 21) & 1, load = (i >> 20) & 1;
    const int rn = (i >> 16) & 15, rd = (i >> 12) & 15, sh = (i >> 5) & 3;
    const u32 off = imm ? (((i >> 4) & 0xf0) | (i & 15)) : c->r[i & 15];
    const u32 base = reg_pc(c, rn, pc, 0);
    const u32 addr = pre ? (up ? base + off : base - off) : base;
    const u32 nb = up ? base + off : base - off;
    if (load) {
        u32 v = sh == 1 ? gba_ldrh(c, addr) : sh == 2 ? gba_ldrsb(c, addr) : gba_ldrsh(c, addr);
        c->cycles += 1;
        if (!pre || wb) { if (rn != 15) c->r[rn] = nb; }
        if (rd == 15) { c->r[15] = v & ~3u; return 1; }
        c->r[rd] = v;
    } else {
        gba_write16(c, addr, rd == 15 ? pc + 12 : c->r[rd]);
        if (!pre || wb) { if (rn != 15) c->r[rn] = nb; }
    }
    return 0;
}

/* executes one ARM instruction at pc; returns 1 if it changed the program flow (r[15] set) */
static int arm_step(Gba* c, u32 pc) {
    const u32 i = gba_code32(c, pc);
    c->cycles += gba_fetch_cost(c, pc, 0);
    if (!gba_cond(c, i >> 28)) return 0;
    if ((i & 0x0ffffff0) == 0x012fff10) {   /* BX */
        const u32 t = reg_pc(c, i & 15, pc, 0);
        if (t & 1) { c->cpsr_rest |= 0x20; c->r[15] = t & ~1u; } else { c->cpsr_rest &= ~0x20u; c->r[15] = t & ~3u; }
        note_jump(c, c->r[15], (int)(t & 1)); c->cycles += 2; return 1;
    }
    if ((i & 0x0fc000f0) == 0x00000090) {   /* MUL, MLA */
        const int rd = (i >> 16) & 15, rn = (i >> 12) & 15, rs = (i >> 8) & 15, rm = i & 15;
        u32 r = c->r[rm] * c->r[rs]; if (i & (1 << 21)) r += c->r[rn];
        c->cycles += 2;
        c->r[rd] = r; if (i & (1 << 20)) gba_set_nz(c, r);
        return 0;
    }
    if ((i & 0x0f8000f0) == 0x00800090) {   /* UMULL, UMLAL, SMULL, SMLAL */
        const int hi = (i >> 16) & 15, lo = (i >> 12) & 15, rs = (i >> 8) & 15, rm = i & 15;
        u64 r = (i & (1 << 22)) ? (u64)((s64)(s32)c->r[rm] * (s64)(s32)c->r[rs]) : (u64)c->r[rm] * c->r[rs];
        if (i & (1 << 21)) r += ((u64)c->r[hi] << 32) | c->r[lo];
        c->cycles += 3;
        c->r[lo] = (u32)r; c->r[hi] = (u32)(r >> 32);
        if (i & (1 << 20)) { c->fn = (u32)(r >> 63); c->fz = r == 0; }
        return 0;
    }
    if ((i & 0x0fb00ff0) == 0x01000090) {   /* SWP, SWPB */
        const int rn = (i >> 16) & 15, rd = (i >> 12) & 15, rm = i & 15;
        const u32 a = c->r[rn];
        if (i & (1 << 22)) { const u32 v = gba_read8(c, a); gba_write8(c, a, c->r[rm]); c->r[rd] = v; }
        else { const u32 v = gba_ldr(c, a); gba_write32(c, a, c->r[rm]); c->r[rd] = v; }
        c->cycles += 1; return 0;
    }
    if ((i & 0x0e000090) == 0x00000090 && (i & 0x60)) {
        const int r = arm_halfword(c, i, pc); if (r) { note_jump(c, c->r[15], 0); c->cycles += 2; } return r;
    }
    if ((i & 0x0fbf0fff) == 0x010f0000) { c->r[(i >> 12) & 15] = (i & (1 << 22)) ? gba_spsr(c) : gba_cpsr(c); return 0; }   /* MRS */
    if ((i & 0x0fb000f0) == 0x01200000) { gba_msr(c, i, c->r[i & 15]); return 0; }                                    /* MSR reg */
    if ((i & 0x0fb00000) == 0x03200000) { gba_msr(c, i, gba_ror(i & 0xff, ((i >> 8) & 15) * 2)); return 0; }        /* MSR imm */
    switch ((i >> 25) & 7) {
    case 0: case 1: {
        const int r = arm_dp(c, i, pc);
        if (r) { note_jump(c, c->r[15], gba_thumb(c)); c->cycles += 2; }
        return r;
    }
    case 2: case 3: {
        if ((i & 0x02000010) == 0x02000010) { gba_undef(c, pc + 4); c->cycles += 2; return 1; }
        const int r = arm_ldr_str(c, i, pc); if (r) { note_jump(c, c->r[15], 0); c->cycles += 2; } return r;
    }
    case 4: { const int r = gba_block_transfer(c, i, pc); if (r) { note_jump(c, c->r[15], gba_thumb(c)); c->cycles += 2; } return r; }
    case 5: {
        const s32 off = ((s32)(i << 8)) >> 6;
        if (i & (1 << 24)) c->r[14] = pc + 4;
        c->r[15] = pc + 8 + (u32)off; c->cycles += 2;
        return 1;
    }
    case 7:
        if ((i & 0x0f000000) == 0x0f000000) { gba_swi(c, pc + 4); c->cycles += 2; return 1; }
        /* fallthrough: coprocessor */
    default: gba_undef(c, pc + 4); c->cycles += 2; return 1;
    }
}

/* ---------------------------------------------------------------- Thumb */
static int thumb_step(Gba* c, u32 pc) {
    const u32 i = gba_code16(c, pc);
    c->cycles += gba_fetch_cost(c, pc, 1);
    switch (i >> 13) {
    case 0: {
        const int rd = i & 7, rs = (i >> 3) & 7;
        if (((i >> 11) & 3) == 3) {   /* add/sub */
            const u32 v = (i & 0x400) ? ((i >> 6) & 7) : c->r[(i >> 6) & 7];
            c->r[rd] = (i & 0x200) ? gba_sub_f(c, c->r[rs], v, 1) : gba_add_f(c, c->r[rs], v, 0);
        } else {
            u32 cy; const u32 r = gba_shift_imm(c, c->r[rs], (i >> 11) & 3, (i >> 6) & 31, &cy);
            c->r[rd] = r; gba_set_nz(c, r); c->fc = cy;
        }
        return 0;
    }
    case 1: {
        const int rd = (i >> 8) & 7; const u32 imm = i & 0xff;
        switch ((i >> 11) & 3) {
        case 0: c->r[rd] = imm; gba_set_nz(c, imm); break;
        case 1: gba_sub_f(c, c->r[rd], imm, 1); break;
        case 2: c->r[rd] = gba_add_f(c, c->r[rd], imm, 0); break;
        case 3: c->r[rd] = gba_sub_f(c, c->r[rd], imm, 1); break;
        }
        return 0;
    }
    case 2:
        if ((i & 0xfc00) == 0x4000) {   /* ALU */
            const int rd = i & 7, rs = (i >> 3) & 7; const u32 a = c->r[rd], b = c->r[rs]; u32 r = 0, cy;
            switch ((i >> 6) & 15) {
            case 0: r = a & b; gba_set_nz(c, r); c->r[rd] = r; break;
            case 1: r = a ^ b; gba_set_nz(c, r); c->r[rd] = r; break;
            case 2: c->cycles += 1; r = gba_shift_reg(c, a, 0, b, &cy); gba_set_nz(c, r); c->fc = cy; c->r[rd] = r; break;
            case 3: c->cycles += 1; r = gba_shift_reg(c, a, 1, b, &cy); gba_set_nz(c, r); c->fc = cy; c->r[rd] = r; break;
            case 4: c->cycles += 1; r = gba_shift_reg(c, a, 2, b, &cy); gba_set_nz(c, r); c->fc = cy; c->r[rd] = r; break;
            case 5: c->r[rd] = gba_add_f(c, a, b, c->fc); break;
            case 6: c->r[rd] = gba_sub_f(c, a, b, c->fc); break;
            case 7: c->cycles += 1; r = gba_shift_reg(c, a, 3, b, &cy); gba_set_nz(c, r); c->fc = cy; c->r[rd] = r; break;
            case 8: gba_set_nz(c, a & b); break;
            case 9: c->r[rd] = gba_sub_f(c, 0, b, 1); break;
            case 10: gba_sub_f(c, a, b, 1); break;
            case 11: gba_add_f(c, a, b, 0); break;
            case 12: r = a | b; gba_set_nz(c, r); c->r[rd] = r; break;
            case 13: c->cycles += 2; r = a * b; gba_set_nz(c, r); c->r[rd] = r; break;
            case 14: r = a & ~b; gba_set_nz(c, r); c->r[rd] = r; break;
            case 15: r = ~b; gba_set_nz(c, r); c->r[rd] = r; break;
            }
            return 0;
        }
        if ((i & 0xfc00) == 0x4400) {   /* hi registers, BX */
            const int op = (i >> 8) & 3, rd = (i & 7) | ((i >> 4) & 8), rs = (i >> 3) & 15;
            const u32 b = rs == 15 ? pc + 4 : c->r[rs];
            switch (op) {
            case 0: if (rd == 15) { c->r[15] = (pc + 4 + b) & ~1u; note_jump(c, c->r[15], 1); c->cycles += 2; return 1; } c->r[rd] += b; return 0;
            case 1: gba_sub_f(c, rd == 15 ? pc + 4 : c->r[rd], b, 1); return 0;
            case 2: if (rd == 15) { c->r[15] = b & ~1u; note_jump(c, c->r[15], 1); c->cycles += 2; return 1; } c->r[rd] = b; return 0;
            default:
                if (b & 1) c->r[15] = b & ~1u; else { c->cpsr_rest &= ~0x20u; c->r[15] = b & ~3u; }
                note_jump(c, c->r[15], (int)(b & 1)); c->cycles += 2; return 1;
            }
        }
        if ((i & 0xf800) == 0x4800) { c->r[(i >> 8) & 7] = gba_read32(c, ((pc + 4) & ~3u) + (i & 0xff) * 4); c->cycles += 1; return 0; }
        {   /* load/store register offset, sign-extended */
            const int rd = i & 7; const u32 a = c->r[(i >> 3) & 7] + c->r[(i >> 6) & 7];
            switch ((i >> 9) & 7) {
            case 0: gba_write32(c, a, c->r[rd]); break;
            case 1: gba_write16(c, a, c->r[rd]); break;
            case 2: gba_write8(c, a, c->r[rd]); break;
            case 3: c->r[rd] = gba_ldrsb(c, a); c->cycles += 1; break;
            case 4: c->r[rd] = gba_ldr(c, a); c->cycles += 1; break;
            case 5: c->r[rd] = gba_ldrh(c, a); c->cycles += 1; break;
            case 6: c->r[rd] = gba_read8(c, a); c->cycles += 1; break;
            case 7: c->r[rd] = gba_ldrsh(c, a); c->cycles += 1; break;
            }
            return 0;
        }
    case 3: {   /* load/store immediate offset */
        const int rd = i & 7, rb = (i >> 3) & 7, off = (i >> 6) & 31;
        switch ((i >> 11) & 3) {
        case 0: gba_write32(c, c->r[rb] + off * 4, c->r[rd]); break;
        case 1: c->r[rd] = gba_ldr(c, c->r[rb] + off * 4); c->cycles += 1; break;
        case 2: gba_write8(c, c->r[rb] + off, c->r[rd]); break;
        case 3: c->r[rd] = gba_read8(c, c->r[rb] + off); c->cycles += 1; break;
        }
        return 0;
    }
    case 4: {
        if (!(i & 0x1000)) {   /* halfword */
            const int rd = i & 7; const u32 a = c->r[(i >> 3) & 7] + ((i >> 6) & 31) * 2;
            if (i & 0x800) { c->r[rd] = gba_ldrh(c, a); c->cycles += 1; } else gba_write16(c, a, c->r[rd]);
        } else {   /* SP-relative */
            const int rd = (i >> 8) & 7; const u32 a = c->r[13] + (i & 0xff) * 4;
            if (i & 0x800) { c->r[rd] = gba_ldr(c, a); c->cycles += 1; } else gba_write32(c, a, c->r[rd]);
        }
        return 0;
    }
    case 5: {
        if (!(i & 0x1000)) { const int rd = (i >> 8) & 7; c->r[rd] = ((i & 0x800) ? c->r[13] : ((pc + 4) & ~3u)) + (i & 0xff) * 4; return 0; }
        if ((i & 0xff00) == 0xb000) { const u32 o = (i & 0x7f) * 4; c->r[13] = (i & 0x80) ? c->r[13] - o : c->r[13] + o; return 0; }
        if ((i & 0xf600) == 0xb400) {   /* PUSH / POP */
            const u32 list = i & 0xff; const int r = (i >> 8) & 1;
            int n = r; for (int k = 0; k < 8; k++) n += (list >> k) & 1;
            if (i & 0x800) {   /* POP */
                u32 a = c->r[13]; c->cycles += 1;
                for (int k = 0; k < 8; k++) if ((list >> k) & 1) { c->r[k] = gba_read32(c, a); a += 4; }
                if (r) { const u32 v = gba_read32(c, a); a += 4; c->r[13] = a; c->r[15] = v & ~1u; note_jump(c, c->r[15], 1); c->cycles += 2; return 1; }
                if (n == 0) { a += 0x40; }   /* empty list quirk */
                c->r[13] = a; return 0;
            } else {
                u32 a = c->r[13] - n * 4; if (n == 0) a = c->r[13] - 0x40;
                c->r[13] = a;
                for (int k = 0; k < 8; k++) if ((list >> k) & 1) { gba_write32(c, a, c->r[k]); a += 4; }
                if (r) gba_write32(c, a, c->r[14]);
                return 0;
            }
        }
        gba_undef(c, pc + 2); return 1;
    }
    case 6: {
        if (!(i & 0x1000)) {   /* LDMIA / STMIA */
            const int rb = (i >> 8) & 7; const u32 list = i & 0xff;
            u32 a = c->r[rb]; int n = 0; for (int k = 0; k < 8; k++) n += (list >> k) & 1;
            if (list == 0) {   /* empty: r15, base moves by 0x40 */
                if (i & 0x800) { c->r[15] = gba_read32(c, a) & ~1u; c->r[rb] = a + 0x40; note_jump(c, c->r[15], 1); c->cycles += 2; return 1; }
                gba_write32(c, a, pc + 6); c->r[rb] = a + 0x40; return 0;
            }
            if (i & 0x800) {
                c->cycles += 1;
                for (int k = 0; k < 8; k++) if ((list >> k) & 1) { c->r[k] = gba_read32(c, a); a += 4; }
                if (!((list >> rb) & 1)) c->r[rb] = a;
            } else {
                int first = 1; const u32 nb = a + n * 4;
                for (int k = 0; k < 8; k++) if ((list >> k) & 1) { gba_write32(c, a, (k == rb && !first) ? nb : c->r[k]); a += 4; first = 0; }
                c->r[rb] = nb;
            }
            return 0;
        }
        const u32 cc = (i >> 8) & 15;
        if (cc == 15) { gba_swi(c, pc + 2); c->cycles += 2; return 1; }
        if (cc == 14) { gba_undef(c, pc + 2); return 1; }
        if (!gba_cond(c, cc)) return 0;
        c->r[15] = pc + 4 + (u32)((s32)(s8)(i & 0xff) * 2); c->cycles += 2; return 1;
    }
    default: {   /* 111: B, BL halves */
        const u32 op = (i >> 11) & 3;
        if (op == 0) { c->r[15] = pc + 4 + (u32)(((s32)(i << 21)) >> 20); c->cycles += 2; return 1; }
        if (op == 2) { c->r[14] = pc + 4 + (u32)(((s32)(i << 21)) >> 9); return 0; }
        if (op == 3) { const u32 t = c->r[14] + ((i & 0x7ff) << 1); c->r[14] = (pc + 2) | 1; c->r[15] = t & ~1u; c->cycles += 2; return 1; }
        gba_undef(c, pc + 2); return 1;   /* BLX: not on the ARM7 */
    }
    }
}

/* one instruction, no events or interrupts (the rig's block checker) */
void gba_interp_step(Gba* c) {
    const u32 pc = c->r[15];
    c->in_bios = pc < 0x4000;
    int br;
    if (gba_thumb(c)) { br = thumb_step(c, pc); if (!br) c->r[15] = pc + 2; }
    else { br = arm_step(c, pc); if (!br) c->r[15] = pc + 4; }
    if (c->in_bios && c->r[15] >= 0x4000) c->bios_latch = gba_code32(c, (pc + 8) & 0x3ffc);
}

/* runs until cycle `until` (or a frame was finished if stop_at_frame) */
void gba_interp_run(Gba* c, s64 until, int stop_at_frame) {
    while (c->cycles < until) {
        if (c->cycles >= c->next_event) gba_events(c);
        if (stop_at_frame && c->frame_done) { c->frame_done = 0; return; }
        if (c->halted) {
            if (c->ie & c->if_ & 0x3fff) c->halted = 0;
            else { gba_skip_halt(c); continue; }
        }
        if (gba_irq_pending(c)) { gba_take_irq(c); note_jump(c, 0x18, 0); }
        const u32 pc = c->r[15];
        c->in_bios = pc < 0x4000;
        if (g_trace) gba_trace_exec(g_trace, c, pc, gba_thumb(c));
        int br;
        if (gba_thumb(c)) { br = thumb_step(c, pc); if (!br) c->r[15] = pc + 2; }
        else { br = arm_step(c, pc); if (!br) c->r[15] = pc + 4; }
        if (c->in_bios && c->r[15] >= 0x4000) c->bios_latch = gba_code32(c, (pc + 8) & 0x3ffc);   /* the BIOS's last prefetched opcode */
    }
}
