/* gc2pc Game Boy / Game Boy Color: the convert-time SM83 interpreter (T99z85).  Used only by the converter's discovery run
 * (tools/gb) to find the code the game runs, and by the rig's checker to compare translated blocks against it.  Never part of a
 * converted game.  Timing convention (the translated code uses the same): an instruction's cycles are added when it starts;
 * a taken conditional jump / call / return adds its extra cycles after. */
#include "gb_interp.h"

static inline u8 imm8(Gb* g) { const u8 v = gb_read(g, g->pc); g->pc = (u16)(g->pc + 1); return v; }
static inline u16 imm16(Gb* g) { const u16 v = gb_read16(g, g->pc); g->pc = (u16)(g->pc + 2); return v; }
static inline u8 getr(Gb* g, int r) {
    switch (r) { case 0: return g->b; case 1: return g->c; case 2: return g->d; case 3: return g->e;
                 case 4: return g->h; case 5: return g->l; case 6: return gb_read(g, gb_hl(g)); default: return g->a; }
}
static inline void setr(Gb* g, int r, u8 v) {
    switch (r) { case 0: g->b = v; break; case 1: g->c = v; break; case 2: g->d = v; break; case 3: g->e = v; break;
                 case 4: g->h = v; break; case 5: g->l = v; break; case 6: gb_write(g, gb_hl(g), v); break; default: g->a = v; break; }
}
static inline u16 getrp(Gb* g, int p) { switch (p) { case 0: return gb_bc(g); case 1: return gb_de(g); case 2: return gb_hl(g); default: return g->sp; } }
static inline void setrp(Gb* g, int p, u16 v) { switch (p) { case 0: gb_set_bc(g, v); break; case 1: gb_set_de(g, v); break; case 2: gb_set_hl(g, v); break; default: g->sp = v; break; } }
static inline void push16(Gb* g, u16 v) { g->sp = (u16)(g->sp - 2); gb_write(g, (u16)(g->sp + 1), (u8)(v >> 8)); gb_write(g, g->sp, (u8)v); }
static inline u16 pop16(Gb* g) { const u16 v = gb_read16(g, g->sp); g->sp = (u16)(g->sp + 2); return v; }
static inline int cond(Gb* g, int cc) { switch (cc) { case 0: return !gb_zf(g); case 1: return gb_zf(g); case 2: return !gb_cf(g); default: return gb_cf(g); } }

/* instruction cycles (M-cycles) without a taken branch */
const u8 gb_op_cycles[256] = {
    1,3,2,2,1,1,2,1,5,2,2,2,1,1,2,1,  1,3,2,2,1,1,2,1,3,2,2,2,1,1,2,1,
    2,3,2,2,1,1,2,1,2,2,2,2,1,1,2,1,  2,3,2,2,3,3,3,1,2,2,2,2,1,1,2,1,
    1,1,1,1,1,1,2,1,1,1,1,1,1,1,2,1,  1,1,1,1,1,1,2,1,1,1,1,1,1,1,2,1,
    1,1,1,1,1,1,2,1,1,1,1,1,1,1,2,1,  2,2,2,2,2,2,1,2,1,1,1,1,1,1,2,1,
    1,1,1,1,1,1,2,1,1,1,1,1,1,1,2,1,  1,1,1,1,1,1,2,1,1,1,1,1,1,1,2,1,
    1,1,1,1,1,1,2,1,1,1,1,1,1,1,2,1,  1,1,1,1,1,1,2,1,1,1,1,1,1,1,2,1,
    2,3,3,4,3,4,2,4,2,4,3,1,3,6,2,4,  2,3,3,1,3,4,2,4,2,4,3,1,3,1,2,4,
    3,3,2,1,1,4,2,4,4,1,4,1,1,1,2,4,  3,3,2,1,1,4,2,4,3,2,4,1,1,1,2,4};
/* the extra cycles of a taken JR / JP / CALL / RET with a condition */
int gb_op_taken_extra(u8 op) {
    if (op == 0x20 || op == 0x28 || op == 0x30 || op == 0x38) return 1;
    if (op == 0xc2 || op == 0xca || op == 0xd2 || op == 0xda) return 1;
    if (op == 0xc4 || op == 0xcc || op == 0xd4 || op == 0xdc) return 3;
    if (op == 0xc0 || op == 0xc8 || op == 0xd0 || op == 0xd8) return 3;
    return 0;
}
int gb_op_valid(u8 op) { return !(op == 0xd3 || op == 0xdb || op == 0xdd || op == 0xe3 || op == 0xe4 || op == 0xeb || op == 0xec || op == 0xed || op == 0xf4 || op == 0xfc || op == 0xfd); }

/* one instruction; returns 0, or -1 on an opcode the CPU locks up on */
int gb_step(Gb* g) {
    const int ei = g->ei_delay; g->ei_delay = 0;
    const u8 op = imm8(g);
    gb_tick(g, gb_op_cycles[op]);
    if (op == 0xcb) {
        const u8 o2 = imm8(g); const int r = o2 & 7, y = (o2 >> 3) & 7;
        gb_tick(g, r == 6 ? ((o2 >> 6) == 1 ? 2 : 3) : 1);
        const u8 v = getr(g, r);
        switch (o2 >> 6) {
        case 0: setr(g, r, gb_cb_shift(g, y, v)); break;
        case 1: gb_bit(g, y, v); break;
        case 2: setr(g, r, (u8)(v & ~(1 << y))); break;
        default: setr(g, r, (u8)(v | (1 << y))); break;
        }
    } else if (op >= 0x40 && op < 0x80) {
        if (op == 0x76) gb_halt(g, g->pc);
        else setr(g, (op >> 3) & 7, getr(g, op & 7));
    } else if (op >= 0x80 && op < 0xc0) {
        const u8 v = getr(g, op & 7);
        switch ((op >> 3) & 7) {
        case 0: gb_add8(g, v, 0); break; case 1: gb_add8(g, v, 1); break;
        case 2: g->a = gb_sub8f(g, v, 0); break; case 3: g->a = gb_sub8f(g, v, 1); break;
        case 4: gb_and8(g, v); break; case 5: gb_xor8(g, v); break; case 6: gb_or8(g, v); break;
        default: (void)gb_sub8f(g, v, 0); break;
        }
    } else switch (op) {
    case 0x00: break;
    case 0x01: case 0x11: case 0x21: case 0x31: setrp(g, op >> 4, imm16(g)); break;
    case 0x02: gb_write(g, gb_bc(g), g->a); break;
    case 0x12: gb_write(g, gb_de(g), g->a); break;
    case 0x22: gb_write(g, gb_hl(g), g->a); gb_set_hl(g, (u16)(gb_hl(g) + 1)); break;
    case 0x32: gb_write(g, gb_hl(g), g->a); gb_set_hl(g, (u16)(gb_hl(g) - 1)); break;
    case 0x0a: g->a = gb_read(g, gb_bc(g)); break;
    case 0x1a: g->a = gb_read(g, gb_de(g)); break;
    case 0x2a: g->a = gb_read(g, gb_hl(g)); gb_set_hl(g, (u16)(gb_hl(g) + 1)); break;
    case 0x3a: g->a = gb_read(g, gb_hl(g)); gb_set_hl(g, (u16)(gb_hl(g) - 1)); break;
    case 0x03: case 0x13: case 0x23: case 0x33: setrp(g, op >> 4, (u16)(getrp(g, op >> 4) + 1)); break;
    case 0x0b: case 0x1b: case 0x2b: case 0x3b: setrp(g, op >> 4, (u16)(getrp(g, op >> 4) - 1)); break;
    case 0x09: case 0x19: case 0x29: case 0x39: gb_addhl(g, getrp(g, op >> 4)); break;
    case 0x04: case 0x0c: case 0x14: case 0x1c: case 0x24: case 0x2c: case 0x34: case 0x3c: { const int r = (op >> 3) & 7; setr(g, r, gb_inc8(g, getr(g, r))); break; }
    case 0x05: case 0x0d: case 0x15: case 0x1d: case 0x25: case 0x2d: case 0x35: case 0x3d: { const int r = (op >> 3) & 7; setr(g, r, gb_dec8(g, getr(g, r))); break; }
    case 0x06: case 0x0e: case 0x16: case 0x1e: case 0x26: case 0x2e: case 0x36: case 0x3e: { const int r = (op >> 3) & 7; setr(g, r, imm8(g)); break; }
    case 0x07: g->a = (u8)(g->a << 1 | g->a >> 7); g->f = (u8)((g->a & 1) ? FL_C : 0); break;
    case 0x0f: g->f = (u8)((g->a & 1) ? FL_C : 0); g->a = (u8)(g->a >> 1 | g->a << 7); break;
    case 0x17: { const int c = g->a >> 7; g->a = (u8)(g->a << 1 | gb_cf(g)); g->f = (u8)(c ? FL_C : 0); break; }
    case 0x1f: { const int c = g->a & 1; g->a = (u8)(g->a >> 1 | gb_cf(g) << 7); g->f = (u8)(c ? FL_C : 0); break; }
    case 0x08: { const u16 a = imm16(g); gb_write(g, a, (u8)g->sp); gb_write(g, (u16)(a + 1), (u8)(g->sp >> 8)); break; }
    case 0x10: imm8(g); gb_stop(g); break;
    case 0x18: { const s8 d = (s8)imm8(g); g->pc = (u16)(g->pc + d); break; }
    case 0x20: case 0x28: case 0x30: case 0x38: { const s8 d = (s8)imm8(g); if (cond(g, (op >> 3) & 3)) { g->pc = (u16)(g->pc + d); gb_tick(g, 1); } break; }
    case 0x27: gb_daa(g); break;
    case 0x2f: g->a = (u8)~g->a; g->f |= FL_N | FL_H; break;
    case 0x37: g->f = (u8)((g->f & FL_Z) | FL_C); break;
    case 0x3f: g->f = (u8)((g->f & FL_Z) | ((g->f & FL_C) ^ FL_C)); break;
    case 0xc0: case 0xc8: case 0xd0: case 0xd8: if (cond(g, (op >> 3) & 3)) { g->pc = pop16(g); gb_tick(g, 3); } break;
    case 0xc9: g->pc = pop16(g); break;
    case 0xd9: g->pc = pop16(g); g->ime = 1; break;
    case 0xc1: case 0xd1: case 0xe1: setrp(g, (op >> 4) & 3, pop16(g)); break;
    case 0xf1: gb_set_af(g, pop16(g)); break;
    case 0xc5: case 0xd5: case 0xe5: push16(g, getrp(g, (op >> 4) & 3)); break;
    case 0xf5: push16(g, gb_af(g)); break;
    case 0xc2: case 0xca: case 0xd2: case 0xda: { const u16 a = imm16(g); if (cond(g, (op >> 3) & 3)) { g->pc = a; gb_tick(g, 1); } break; }
    case 0xc3: g->pc = imm16(g); break;
    case 0xe9: g->pc = gb_hl(g); break;
    case 0xc4: case 0xcc: case 0xd4: case 0xdc: { const u16 a = imm16(g); if (cond(g, (op >> 3) & 3)) { push16(g, g->pc); g->pc = a; gb_tick(g, 3); } break; }
    case 0xcd: { const u16 a = imm16(g); push16(g, g->pc); g->pc = a; break; }
    case 0xc7: case 0xcf: case 0xd7: case 0xdf: case 0xe7: case 0xef: case 0xf7: case 0xff: push16(g, g->pc); g->pc = (u16)(op & 0x38); break;
    case 0xc6: gb_add8(g, imm8(g), 0); break;
    case 0xce: gb_add8(g, imm8(g), 1); break;
    case 0xd6: g->a = gb_sub8f(g, imm8(g), 0); break;
    case 0xde: g->a = gb_sub8f(g, imm8(g), 1); break;
    case 0xe6: gb_and8(g, imm8(g)); break;
    case 0xee: gb_xor8(g, imm8(g)); break;
    case 0xf6: gb_or8(g, imm8(g)); break;
    case 0xfe: (void)gb_sub8f(g, imm8(g), 0); break;
    case 0xe0: gb_write(g, (u16)(0xff00 | imm8(g)), g->a); break;
    case 0xf0: g->a = gb_read(g, (u16)(0xff00 | imm8(g))); break;
    case 0xe2: gb_write(g, (u16)(0xff00 | g->c), g->a); break;
    case 0xf2: g->a = gb_read(g, (u16)(0xff00 | g->c)); break;
    case 0xea: gb_write(g, imm16(g), g->a); break;
    case 0xfa: g->a = gb_read(g, imm16(g)); break;
    case 0xe8: g->sp = gb_addsp(g, (s8)imm8(g)); break;
    case 0xf8: gb_set_hl(g, gb_addsp(g, (s8)imm8(g))); break;
    case 0xf9: g->sp = gb_hl(g); break;
    case 0xf3: g->ime = 0; break;
    case 0xfb: g->ei_delay = 1; break;
    default: g->pc = (u16)(g->pc - 1); g->halted = 1; return -1;   /* locks the CPU up */
    }
    if (ei && op != 0xf3) g->ime = 1;   /* (DI right after EI cancels it) */
    return 0;
}

/* interrupts, halts and events around one instruction (the discovery loop) */
int gb_interp_step(Gb* g) {
    gb_events(g);
    if (!g->ei_delay) gb_irq(g);
    if (g->halted) { gb_halt_skip(g); gb_events(g); if (!g->ei_delay) gb_irq(g); if (g->halted) return 0; }
    return gb_step(g);
}
