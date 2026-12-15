/* gc2pc Game Boy / Game Boy Color core: memory map and cartridge chips (T99z85).  MBC1 (with its two modes), MBC2 (512 x 4-bit
 * RAM), MBC3 (with the real-time clock of Pokemon Gold / Silver / Crystal), MBC5; the BIOS mapped over the start of the ROM
 * until the game turns it off (FF50).  T99z88: MBC7 (tilt sensor + EEPROM).  Writes to WRAM / HRAM bump a per-64-byte generation, so translated code that runs from
 * RAM knows when to check its bytes again. */
#include "gb.h"

static inline u32 rom_off(Gb* g, u32 bank, u16 a) { return (bank * 0x4000u + (a & 0x3fffu)) % (g->rom_size ? g->rom_size : 1); }
static inline int in_boot(const Gb* g, u16 a) { return g->boot_on && (a < 0x100 || (g->boot_size > 0x100 && a >= 0x200 && a < 0x900)); }
static inline u32 bank0(const Gb* g) { return (g->mbc == MBC_1 && g->mbc1_mode && g->rom_banks > 32) ? ((g->ram_bank & 3) << 5) : 0; }
static inline u32 bankx(const Gb* g) {
    u32 b = g->rom_bank;
    if (g->mbc == MBC_1) { b &= 31; if (!b) b = 1; b |= (g->ram_bank & 3) << 5; }
    return g->rom_banks ? b % g->rom_banks : b;
}

/* ---------------------------------------------------------------- the MBC3 clock: runs on the game's own time (dots) */
void gb_rtc_advance(Gb* g) {
    if (!g->has_rtc) return;
    const s64 d = g->cycles - g->rtc_last_dot; g->rtc_last_dot = g->cycles;
    if (d <= 0 || (g->rtc[4] & 0x40)) return;   /* halted */
    u64 sub = g->rtc_sub + (u64)d;
    u32 secs = (u32)(sub / GB_CLOCK); g->rtc_sub = (u32)(sub % GB_CLOCK);
    while (secs--) {
        if (++g->rtc[0] < 60) continue; g->rtc[0] = 0;
        if (++g->rtc[1] < 60) continue; g->rtc[1] = 0;
        if (++g->rtc[2] < 24) continue; g->rtc[2] = 0;
        u32 day = (u32)g->rtc[3] | ((u32)(g->rtc[4] & 1) << 8);
        if (++day > 511) { day = 0; g->rtc[4] |= 0x80; }
        g->rtc[3] = (u8)day; g->rtc[4] = (u8)((g->rtc[4] & 0xfe) | (day >> 8));
    }
}

u32 gb_code_bank(Gb* g, u16 a) {   /* the BIOS: ffff = the Game Boy Color's, fffe = the original Game Boy's */
    if (a < 0x4000) return in_boot(g, a) ? (g->boot_size == 0x900 ? 0xffffu : 0xfffeu) : bank0(g);
    if (a < 0x8000) return bankx(g);
    return 0x10000u;
}
u8 gb_code(Gb* g, u16 a) {
    if (a < 0x4000) return in_boot(g, a) ? g->boot[a] : g->rom[rom_off(g, bank0(g), a)];
    if (a < 0x8000) return g->rom[rom_off(g, bankx(g), a)];
    if (a >= 0xff00 && a < 0xff80) return g->io[a & 0x7f];
    return gb_read(g, a);
}

/* ---------------------------------------------------------------- T99z88 gc2pc_gbmbc7: the MBC7's registers (A000-AFFF, when both
 * RAM enables are on; address bits 4-7 pick the register).  The 93LC56 EEPROM speaks a serial protocol: the game sets chip select
 * (bit 7), clock (bit 6) and data in (bit 1), and reads data out in bit 0.  Every command starts with a 1 bit, then 2 opcode bits
 * and 8 address bits (the top one unused): 10 = READ (a 0, then 16 bits), 01 = WRITE + 16 bits, 11 = ERASE, 00 11 = write enable,
 * 00 00 = write disable, 00 10 = erase all, 00 01 = write all + 16 bits.  Writes finish at once (data out reads 1 = ready). */
enum { M7_IDLE, M7_CMD, M7_READ, M7_WDATA, M7_DONE };
static void m7_word_set(Gb* g, u32 w, u16 v) { g->cram[w * 2] = (u8)v; g->cram[w * 2 + 1] = (u8)(v >> 8); g->cram_dirty = 1; }
static u16 m7_word(const Gb* g, u32 w) { return (u16)(g->cram[w * 2] | g->cram[w * 2 + 1] << 8); }
static void m7_eeprom(Gb* g, u8 v) {
    const u8 old = g->m7.pins; const int cs = v & 0x80, clk = v & 0x40, di = (v >> 1) & 1;
    g->m7.pins = v & 0xc2;
    if (!cs) { g->m7.state = M7_IDLE; if (!(old & 0x80)) return; g->m7.dout = 1; return; }
    if (!(old & 0x80)) { g->m7.state = M7_IDLE; g->m7.bits = 0; }
    if (!clk || (old & 0x40)) return;   /* acts on the clock's rising edge */
    switch (g->m7.state) {
    case M7_IDLE: if (di) { g->m7.state = M7_CMD; g->m7.sr = 0; g->m7.bits = 0; } break;
    case M7_CMD:
        g->m7.sr = g->m7.sr << 1 | (u32)di;
        if (++g->m7.bits < 10) break;
        g->m7.addr = (u8)(g->m7.sr & 0x7f); g->m7.bits = 0;
        switch ((g->m7.sr >> 8) & 3) {
        case 2: g->m7.state = M7_READ; g->m7.out = m7_word(g, g->m7.addr); g->m7.dout = 0; break;
        case 1: g->m7.state = M7_WDATA; g->m7.sr = 0; break;
        case 3: if (g->m7.wen) m7_word_set(g, g->m7.addr, 0xffff); g->m7.state = M7_DONE; g->m7.dout = 1; break;
        default:
            switch ((g->m7.sr >> 6) & 3) {
            case 0: g->m7.wen = 0; break;
            case 3: g->m7.wen = 1; break;
            case 2: if (g->m7.wen) for (u32 w = 0; w < 128; w++) m7_word_set(g, w, 0xffff); break;
            case 1: g->m7.state = M7_WDATA; g->m7.sr = 0; g->m7.addr = 0xff; return;   /* write all */
            }
            g->m7.state = M7_DONE; g->m7.dout = 1;
        }
        break;
    case M7_WDATA:
        g->m7.sr = g->m7.sr << 1 | (u32)di;
        if (++g->m7.bits < 16) break;
        if (g->m7.wen) {
            if (g->m7.addr == 0xff) for (u32 w = 0; w < 128; w++) m7_word_set(g, w, (u16)g->m7.sr);
            else m7_word_set(g, g->m7.addr, (u16)g->m7.sr);
        }
        g->m7.state = M7_DONE; g->m7.dout = 1; break;
    case M7_READ:   /* the next bit, most significant first; then the next word */
        g->m7.dout = (u8)(g->m7.out >> 15 & 1); g->m7.out = (u16)(g->m7.out << 1);
        if (++g->m7.bits == 16) { g->m7.bits = 0; g->m7.addr = (u8)((g->m7.addr + 1) & 0x7f); }
        if (g->m7.bits == 0) g->m7.out = m7_word(g, g->m7.addr);
        break;
    default: break;
    }
}
static u8 m7_read(Gb* g, u16 a) {
    if (!g->ram_on || !g->m7.ram_on2 || a >= 0xb000) return 0xff;
    switch ((a >> 4) & 15) {
    case 2: return (u8)g->m7.ax; case 3: return (u8)(g->m7.ax >> 8);
    case 4: return (u8)g->m7.ay; case 5: return (u8)(g->m7.ay >> 8);
    case 6: return 0x00;
    case 8: return (u8)(g->m7.pins | g->m7.dout);
    default: return 0xff;
    }
}
static void m7_write(Gb* g, u16 a, u8 v) {
    if (!g->ram_on || !g->m7.ram_on2 || a >= 0xb000) return;
    switch ((a >> 4) & 15) {
    case 0: if (v == 0x55) { g->m7.ax = g->m7.ay = 0x8000; g->m7.latch_ok = 1; } break;   /* erase the latched values */
    case 1: if (v == 0xaa && g->m7.latch_ok) { g->m7.ax = g->m7.tilt_x; g->m7.ay = g->m7.tilt_y; g->m7.latch_ok = 0; } break;   /* latch */
    case 8: m7_eeprom(g, v); break;
    default: break;
    }
}
static u8 cram_read(Gb* g, u16 a) {
    if (g->mbc == MBC_7) return m7_read(g, a);
    if (!g->ram_on) return 0xff;
    if (g->mbc == MBC_2) return (u8)(g->cram[a & 0x1ff] | 0xf0);
    if (g->mbc == MBC_3 && g->ram_bank >= 8) { const int r = (int)g->ram_bank - 8; return r < 5 ? g->rtc_latched[r] : 0xff; }
    if (!g->cram_size) return 0xff;
    const u32 bank = (g->mbc == MBC_1 && !g->mbc1_mode) ? 0 : g->ram_bank;
    return g->cram[(bank * 0x2000u + (a & 0x1fffu)) % g->cram_size];
}
static void cram_write(Gb* g, u16 a, u8 v) {
    if (g->mbc == MBC_7) { m7_write(g, a, v); return; }
    if (!g->ram_on) return;
    if (g->mbc == MBC_2) { g->cram[a & 0x1ff] = v & 15; g->cram_dirty = 1; return; }
    if (g->mbc == MBC_3 && g->ram_bank >= 8) {
        const int r = (int)g->ram_bank - 8; if (r >= 5) return;
        gb_rtc_advance(g);
        static const u8 kMaskR[5] = {0x3f, 0x3f, 0x1f, 0xff, 0xc1};
        g->rtc[r] = v & kMaskR[r]; if (r == 0) g->rtc_sub = 0;
        g->cram_dirty = 1;
        return;
    }
    if (!g->cram_size) return;
    const u32 bank = (g->mbc == MBC_1 && !g->mbc1_mode) ? 0 : g->ram_bank;
    g->cram[(bank * 0x2000u + (a & 0x1fffu)) % g->cram_size] = v; g->cram_dirty = 1;
}
static void mbc_write(Gb* g, u16 a, u8 v) {
    g->brk = 1;
    switch (g->mbc) {
    case MBC_1:
        if (a < 0x2000) g->ram_on = (v & 15) == 10;
        else if (a < 0x4000) g->rom_bank = v & 31;
        else if (a < 0x6000) g->ram_bank = v & 3;
        else g->mbc1_mode = v & 1;
        break;
    case MBC_2:
        if (a < 0x4000) { if (a & 0x100) { g->rom_bank = v & 15; if (!g->rom_bank) g->rom_bank = 1; } else g->ram_on = (v & 15) == 10; }
        break;
    case MBC_3:
        if (a < 0x2000) g->ram_on = (v & 15) == 10;
        else if (a < 0x4000) { g->rom_bank = v & 0x7f; if (!g->rom_bank) g->rom_bank = 1; }
        else if (a < 0x6000) g->ram_bank = v;
        else { if (g->rtc_latch_prev == 0 && v == 1) { gb_rtc_advance(g); memcpy(g->rtc_latched, g->rtc, 5); } g->rtc_latch_prev = v; }
        break;
    case MBC_5:
        if (a < 0x2000) g->ram_on = (v & 15) == 10;
        else if (a < 0x3000) g->rom_bank = (g->rom_bank & 0x100) | v;
        else if (a < 0x4000) g->rom_bank = (g->rom_bank & 0xff) | ((u32)(v & 1) << 8);
        else if (a < 0x6000) g->ram_bank = g->has_rumble ? (v & 7) : (v & 15);
        break;
    case MBC_7:   /* T99z88: ROM bank 0-127 (0 is bank 0), RAM enable 0x0A, then 0x40 at 4000-5FFF */
        if (a < 0x2000) g->ram_on = (v & 15) == 10;
        else if (a < 0x4000) g->rom_bank = v & 0x7f;
        else if (a < 0x6000) g->m7.ram_on2 = v == 0x40;
        break;
    default: g->brk = 0; break;
    }
}

u8 gb_read(Gb* g, u16 a) {
    switch (a >> 12) {
    case 0: case 1: case 2: case 3: return in_boot(g, a) ? g->boot[a] : g->rom[rom_off(g, bank0(g), a)];
    case 4: case 5: case 6: case 7: return g->rom[rom_off(g, bankx(g), a)];
    case 8: case 9: return g->vram[g->vbank][a & 0x1fff];
    case 0xa: case 0xb: return cram_read(g, a);
    case 0xc: case 0xe: return g->wram[0][a & 0xfff];
    case 0xd: return g->wram[g->wbank][a & 0xfff];
    default:
        if (a < 0xfe00) return g->wram[g->wbank][a & 0xfff];   /* F000-FDFF: echo of D000-DDFF */
        if (a < 0xfea0) return g->oam[a - 0xfe00];
        if (a < 0xff00) return 0xff;
        if (a < 0xff80) return gb_io_read(g, (u8)(a & 0x7f));
        if (a < 0xffff) return g->hram[a & 0x7f];
        return g->ie;
    }
}
static inline void gen_bump(Gb* g, u16 a) {
    if (a >= 0xc000 && a < 0xe000) g->ram_gen[(a - 0xc000) >> 6]++;
    else if (a >= 0xff80) g->ram_gen[0x2000 / 64]++;
}
void gb_write(Gb* g, u16 a, u8 v) {
    switch (a >> 12) {
    case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7: mbc_write(g, a, v); return;
    case 8: case 9: g->vram[g->vbank][a & 0x1fff] = v; return;
    case 0xa: case 0xb: cram_write(g, a, v); return;
    case 0xc: case 0xe: g->wram[0][a & 0xfff] = v; gen_bump(g, (u16)(0xc000 | (a & 0xfff))); return;
    case 0xd: g->wram[g->wbank][a & 0xfff] = v; gen_bump(g, a); return;
    default:
        if (a < 0xfe00) { g->wram[g->wbank][a & 0xfff] = v; gen_bump(g, (u16)(0xd000 | (a & 0xfff))); return; }
        if (a < 0xfea0) { g->oam[a - 0xfe00] = v; return; }
        if (a < 0xff00) return;
        if (a < 0xff80) { gb_io_write(g, (u8)(a & 0x7f), v); return; }
        if (a < 0xffff) { g->hram[a & 0x7f] = v; gen_bump(g, a); return; }
        g->ie = v; g->brk = 1;
    }
}
