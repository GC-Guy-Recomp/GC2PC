/* gc2pc Game Boy / Game Boy Color core: I/O and timing (T99z85).  Everything is brought up to date lazily: before an I/O
 * register is read or written, between translated blocks, and while the CPU is halted.  The picture is drawn a line at a time
 * when the line's drawing (mode 3) starts.  Times are base-clock dots (4.194304 MHz); in double speed the CPU, the divider and
 * the timer run twice as fast, the picture and sound do not. */
#include "gb.h"
#include <stdio.h>

/* ---------------------------------------------------------------- cartridge header */
#include <stdlib.h>
int gb_mbc7_on(void) {   /* T99z88 gc2pc_gbmbc7, off: GC2PC_NO_GBMBC7=1 */
    static int on = -1;
    if (on < 0) { const char* e = getenv("GC2PC_NO_GBMBC7"); on = !(e && *e == '1'); }
    return on;
}
int gb_init(Gb* g, const u8* boot, u32 boot_size, const u8* rom, u32 rom_size) {
    memset(g, 0, sizeof *g);
    if (!rom || rom_size < 0x8000 || (boot_size != 0x100 && boot_size != 0x900)) return -1;
    g->rom = (u8*)rom; g->rom_size = rom_size; g->rom_banks = rom_size / 0x4000;
    memcpy(g->boot, boot, boot_size); g->boot_size = boot_size; g->boot_on = 1;
    g->cgb = boot_size == 0x900;
    const u8 type = rom[0x147];
    switch (type) {
    case 0x01: case 0x02: case 0x03: g->mbc = MBC_1; break;
    case 0x05: case 0x06: g->mbc = MBC_2; break;
    case 0x0f: case 0x10: g->has_rtc = 1; /* fall through */
    case 0x11: case 0x12: case 0x13: g->mbc = MBC_3; break;
    case 0x19: case 0x1a: case 0x1b: g->mbc = MBC_5; break;
    case 0x1c: case 0x1d: case 0x1e: g->mbc = MBC_5; g->has_rumble = 1; break;
    case 0x22: if (gb_mbc7_on()) { g->mbc = MBC_7; break; } /* fall through */
    default:
        /* T99z88 gc2pc_gbmbc7: a cartridge chip this model does not have (MMM01, MBC6, HuC1/HuC3, TAMA5, the Pocket Camera)
         * would run with no bank switching and wander into the wrong code: refuse it, with its type, instead */
        if (gb_mbc7_on() && !(type == 0x00 || type == 0x08 || type == 0x09)) return -2;
        g->mbc = MBC_NONE; break;
    }
    g->has_battery = type == 0x03 || type == 0x06 || type == 0x09 || type == 0x0d || type == 0x0f || type == 0x10 || type == 0x13 || type == 0x1b || type == 0x1e;
    static const u32 kRam[6] = {0, 0x800, 0x2000, 0x8000, 0x20000, 0x10000};
    g->cram_size = rom[0x149] < 6 ? kRam[rom[0x149]] : 0;
    if (g->mbc == MBC_2) g->cram_size = 0x200;
    if (type == 0x08 || type == 0x09) g->cram_size = g->cram_size ? g->cram_size : 0x2000;
    if (g->mbc == MBC_7) { g->cram_size = 0x100; g->has_battery = 1; memset(g->cram, 0xff, 0x100);
                           g->m7.ax = g->m7.ay = 0x8000; g->m7.tilt_x = g->m7.tilt_y = 0x81d0; g->m7.dout = 1; }
    g->rom_bank = 1; g->wbank = 1;
    g->io[0x00] = 0xcf; g->io[0x40] = 0x00; g->io[0x41] = 0x80;
    gb_apu_init(g);
    return 0;
}

/* ---------------------------------------------------------------- STAT interrupt line */
static void stat_update(Gb* g) {
    const u8 s = g->io[0x41];
    const int coinc = g->ly == g->io[0x45];
    const int line = (coinc && (s & 0x40)) || (g->mode == 0 && (s & 0x08)) || (g->mode == 1 && (s & 0x10)) || (g->mode == 2 && (s & 0x20));
    if (line && !g->stat_line) g->if_ |= IRQ_STAT;
    g->stat_line = line;
}
static void hdma_block(Gb* g) {   /* 16 bytes of an HDMA transfer */
    for (int i = 0; i < 16; i++) {
        g->vram[g->vbank][(g->hdma_dst + i) & 0x1fff] = gb_read(g, (u16)(g->hdma_src + i));
    }
    g->hdma_src = (u16)(g->hdma_src + 16); g->hdma_dst = (u16)((g->hdma_dst + 16) & 0x1ff0);
    if (--g->hdma_len < 0 || g->hdma_dst == 0) { g->hdma_active = 0; g->hdma_len = -1; }
}

/* ---------------------------------------------------------------- the picture's timing */
static void ppu_run(Gb* g) {
    if (!(g->io[0x40] & 0x80)) { g->line_start = g->cycles; return; }
    for (;;) {
        const s64 t = g->cycles - g->line_start;
        if (g->ly < 144) {
            if (g->mode == 2 && t >= 80) { g->mode = 3; if (!g->no_render) gb_ppu_line(g, g->ly); stat_update(g); continue; }
            if (g->mode == 3 && t >= 252) { g->mode = 0; stat_update(g); if (g->hdma_active) hdma_block(g); continue; }
        }
        if (t < GB_LINE_DOTS) break;
        g->line_start += GB_LINE_DOTS;
        g->ly++;
        if (g->ly == 144) {
            g->mode = 1; g->if_ |= IRQ_VBLANK;
            if (g->lcd_on_frame) { g->lcd_on_frame = 0; for (int i = 0; i < GB_W * GB_H; i++) g->frame[i] = 0x7fff; }
            g->frames++;
            if (g->on_frame) g->on_frame(g);
        } else if (g->ly == 154) { g->ly = 0; g->mode = 2; g->win_line = 0; }
        else if (g->ly < 144) g->mode = 2;
        stat_update(g);
    }
}

/* ---------------------------------------------------------------- divider and timer */
static const int kTimerBit[4] = {9, 3, 5, 7};
static void timer_run(Gb* g) {
    const s64 d = g->cycles - g->timer_last; if (d <= 0) return;
    g->timer_last = g->cycles;
    const u32 clocks = g->dspeed ? (u32)d * 2 : (u32)d;   /* CPU clocks: one per dot (normal speed), two (double speed) */
    const u32 old = g->div, now = old + clocks;
    g->div = (u16)now;
    if (g->io[0x07] & 4) {
        const int b = kTimerBit[g->io[0x07] & 3];
        u32 inc = (now >> (b + 1)) - (old >> (b + 1));
        while (inc) {
            const u32 room = 256u - g->io[0x05];
            if (inc < room) { g->io[0x05] = (u8)(g->io[0x05] + inc); break; }
            inc -= room; g->io[0x05] = g->io[0x06]; g->if_ |= IRQ_TIMER;
            if (g->io[0x06] == 0xff && inc > 256) inc %= 256;
        }
    }
}

void gb_events(Gb* g) {
    timer_run(g);
    ppu_run(g);
    if (g->serial_done && g->cycles >= g->serial_done) { g->serial_done = 0; g->io[0x01] = 0xff; g->io[0x02] &= 0x7f; g->if_ |= IRQ_SERIAL; }
}

/* the dots until something may raise an interrupt (a halted CPU skips to it) */
static s64 next_event(Gb* g) {
    s64 n = 456;
    if (g->io[0x40] & 0x80) {
        const s64 t = g->cycles - g->line_start;
        s64 to = GB_LINE_DOTS - t;
        if (g->ly < 144) { if (g->mode == 2) to = 80 - t; else if (g->mode == 3) to = 252 - t; }
        if (to < n) n = to;
    }
    if (g->io[0x07] & 4) {
        const int b = kTimerBit[g->io[0x07] & 3];
        const u32 per = 1u << (b + 1), left = per - (g->div & (per - 1));
        const s64 clocks = (s64)(256u - g->io[0x05] - 1) * per + left;
        const s64 dots = g->dspeed ? (clocks + 1) / 2 : clocks;
        if (dots < n) n = dots;
    }
    if (g->serial_done) { const s64 s = g->serial_done - g->cycles; if (s < n) n = s; }
    return n < 1 ? 1 : n;
}
void gb_halt_skip(Gb* g) {
    int guard = 0;
    while (g->halted && !(g->ie & g->if_ & 0x1f) && guard++ < 4096) { g->cycles += next_event(g); gb_events(g); }
    if (g->ie & g->if_ & 0x1f) g->halted = 0;
}
/* T99z89 gc2pc_gbpace: the same, but never past `until` (the end of the time the caller was given) */
void gb_halt_skip_to(Gb* g, s64 until) {
    while (g->halted && !(g->ie & g->if_ & 0x1f) && g->cycles < until) {
        s64 n = next_event(g); if (g->cycles + n > until) n = until - g->cycles;
        g->cycles += n; gb_events(g);
    }
    if (g->ie & g->if_ & 0x1f) g->halted = 0;
}
void gb_halt(Gb* g, u16 next_pc) {
    g->pc = next_pc;
    if (!g->ime && (g->ie & g->if_ & 0x1f)) { g->halt_bug = 1; return; }   /* (the byte after HALT is read twice; not modelled) */
    g->halted = 1;
}
void gb_stop(Gb* g) {
    if (g->cgb && !g->compat && (g->io[0x4d] & 1)) {   /* KEY1: switch speed */
        gb_events(g);
        g->dspeed = !g->dspeed; g->io[0x4d] = 0; g->div = 0; g->brk = 1;
        return;
    }
    g->stopped = 1;   /* (STOP without a speed switch: treated as a short HALT until a button) */
    g->halted = 1;
}

int gb_irq(Gb* g) {
    const u8 p = g->ie & g->if_ & 0x1f;
    if (!p) return 0;
    g->halted = 0; g->stopped = 0;
    if (!g->ime) return 0;
    int b = 0; while (!((p >> b) & 1)) b++;
    g->ime = 0; g->if_ &= (u8)~(1 << b);
    g->sp = (u16)(g->sp - 2); gb_write(g, (u16)(g->sp + 1), (u8)(g->pc >> 8)); gb_write(g, g->sp, (u8)g->pc);
    g->pc = (u16)(0x40 + 8 * b);
    gb_tick(g, 5);
    return 1;
}

void gb_set_keys(Gb* g, u32 k) {
    const u8 now = (u8)(k & 0xff);
    if (now & ~g->keys) g->if_ |= IRQ_JOYPAD;
    g->keys = now;
    if (g->stopped && now) { g->stopped = 0; g->halted = 0; }
}

/* ---------------------------------------------------------------- registers */
static u8 dmg_shade(u8 pal, int c) { return (u8)((pal >> (2 * c)) & 3); }
u8 gb_io_read(Gb* g, u8 r) {
    switch (r) {
    case 0x00: {
        u8 v = (u8)(0xc0 | (g->io[0x00] & 0x30) | 0x0f);
        if (!(g->io[0x00] & 0x10)) v &= (u8)~(g->keys >> 4 & 15);   /* directions: Right Left Up Down */
        if (!(g->io[0x00] & 0x20)) v &= (u8)~(g->keys & 15);        /* buttons: A B Select Start */
        return v;
    }
    case 0x01: case 0x02: gb_events(g); return r == 2 ? (u8)(g->io[2] | 0x7e) : g->io[1];
    case 0x04: timer_run(g); return (u8)(g->div >> 8);
    case 0x05: timer_run(g); return g->io[0x05];
    case 0x06: return g->io[0x06];
    case 0x07: return (u8)(g->io[0x07] | 0xf8);
    case 0x0f: gb_events(g); return (u8)(g->if_ | 0xe0);
    case 0x41: gb_events(g); return (u8)(0x80 | (g->io[0x41] & 0x78) | (g->ly == g->io[0x45] ? 4 : 0) | ((g->io[0x40] & 0x80) ? g->mode : 0));
    case 0x44: gb_events(g); return (g->io[0x40] & 0x80) ? (u8)g->ly : 0;
    case 0x4d: return g->cgb && !g->compat ? (u8)(0x7e | (g->dspeed ? 0x80 : 0) | (g->io[0x4d] & 1)) : 0xff;
    case 0x4f: return g->cgb ? (u8)(0xfe | g->vbank) : 0xff;
    case 0x55: return g->cgb ? (u8)(g->hdma_active ? (g->hdma_len & 0x7f) : 0xff) : 0xff;
    case 0x68: case 0x6a: return g->cgb ? (u8)(g->io[r] | 0x40) : 0xff;
    case 0x69: return g->cgb ? g->bgpal[g->io[0x68] & 0x3f] : 0xff;
    case 0x6b: return g->cgb ? g->objpal[g->io[0x6a] & 0x3f] : 0xff;
    case 0x70: return g->cgb && !g->compat ? (u8)(0xf8 | g->wbank) : 0xff;
    default:
        if (r >= 0x10 && r < 0x40) return gb_apu_read(g, r);
        if (r == 0x40 || r == 0x42 || r == 0x43 || r == 0x45 || r == 0x47 || r == 0x48 || r == 0x49 || r == 0x4a || r == 0x4b) return g->io[r];
        if (r == 0x4c || r == 0x6c) return g->io[r];
        return 0xff;
    }
    (void)dmg_shade;
}
void gb_io_write(Gb* g, u8 r, u8 v) {
    if (r >= 0x10 && r < 0x40) { gb_apu_write(g, r, v); return; }
    gb_events(g);
    switch (r) {
    case 0x00: g->io[0x00] = v & 0x30; return;
    case 0x01: g->io[0x01] = v; return;
    case 0x02: g->io[0x02] = v; if ((v & 0x81) == 0x81) g->serial_done = g->cycles + 4096; return;   /* internal clock: 8 bits at 8192 Hz */
    case 0x04: g->div = 0; return;
    case 0x05: g->io[0x05] = v; return;
    case 0x06: g->io[0x06] = v; return;
    case 0x07: g->io[0x07] = v & 7; return;
    case 0x0f: g->if_ = v & 0x1f; g->brk = 1; return;
    case 0x40:
        if ((v & 0x80) && !(g->io[0x40] & 0x80)) { g->ly = 0; g->mode = 2; g->line_start = g->cycles; g->win_line = 0; g->lcd_on_frame = 1; }
        if (!(v & 0x80) && (g->io[0x40] & 0x80)) { g->ly = 0; g->mode = 0; }
        g->io[0x40] = v; stat_update(g); return;
    case 0x41: g->io[0x41] = v & 0x78; stat_update(g); return;
    case 0x44: return;
    case 0x45: g->io[0x45] = v; stat_update(g); return;
    case 0x46: {   /* OAM DMA (immediate) */
        const u16 src = (u16)(v << 8);
        for (int i = 0; i < 0xa0; i++) g->oam[i] = gb_read(g, (u16)(src + i));
        g->io[0x46] = v; return;
    }
    case 0x4c: if (g->boot_on && g->cgb) { g->io[0x4c] = v; g->compat = (v & 0x04) != 0; } return;   /* KEY0: the BIOS chooses DMG compatibility */
    case 0x4d: if (g->cgb && !g->compat) { g->io[0x4d] = v & 1; } return;
    case 0x4f: if (g->cgb && !g->compat) g->vbank = v & 1; return;
    case 0x50:
        if (g->boot_on && (v & 1)) {
            g->boot_on = 0; g->brk = 1;
            if (g->cgb) g->b = (u8)(g->b + 1);   /* the Game Boy Advance's BIOS (the Player's) leaves B = 1: games can tell they run on one */
        }
        return;
    case 0x51: if (g->cgb) g->hdma_src = (u16)((g->hdma_src & 0x00f0) | (v << 8)); return;
    case 0x52: if (g->cgb) g->hdma_src = (u16)((g->hdma_src & 0xff00) | (v & 0xf0)); return;
    case 0x53: if (g->cgb) g->hdma_dst = (u16)((g->hdma_dst & 0x00f0) | ((v & 0x1f) << 8)); return;
    case 0x54: if (g->cgb) g->hdma_dst = (u16)((g->hdma_dst & 0x1f00) | (v & 0xf0)); return;
    case 0x55:
        if (!g->cgb || g->compat) return;
        if (g->hdma_active && !(v & 0x80)) { g->hdma_active = 0; g->hdma_len = v & 0x7f; return; }   /* stop an HBlank transfer */
        g->hdma_len = v & 0x7f;
        g->hdma_active = 1;
        if (!(v & 0x80)) { while (g->hdma_active) hdma_block(g); gb_tick(g, 8 * ((v & 0x7f) + 1)); }   /* general transfer: all at once */
        return;
    case 0x68: case 0x6a: if (g->cgb) g->io[r] = v & 0xbf; return;
    case 0x69: case 0x6b: {
        if (!g->cgb) return;
        const u8 sel = r == 0x69 ? 0x68 : 0x6a; u8* pal = r == 0x69 ? g->bgpal : g->objpal;
        pal[g->io[sel] & 0x3f] = v;
        if (g->io[sel] & 0x80) g->io[sel] = (u8)(0x80 | ((g->io[sel] + 1) & 0x3f));
        return;
    }
    case 0x6c: if (g->boot_on) g->io[0x6c] = v & 1; return;
    case 0x70: if (g->cgb && !g->compat) { g->wbank = v & 7; if (!g->wbank) g->wbank = 1; g->brk = 1; } return;
    default: g->io[r] = v; return;
    }
}
