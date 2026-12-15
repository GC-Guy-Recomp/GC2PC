/* gc2pc GBA core: CPU modes, I/O registers, lines and frames, timers, DMA, interrupts, keys (T99z72). */
#include "gba.h"
#include <stdio.h>
#include <stdlib.h>

static inline u16 io16(Gba* c, u32 a) { return (u16)(c->io[a] | (c->io[a + 1] << 8)); }
static inline void set_io16(Gba* c, u32 a, u32 v) { c->io[a] = (u8)v; c->io[a + 1] = (u8)(v >> 8); }
static inline u32 io32(Gba* c, u32 a) { return io16(c, a) | ((u32)io16(c, a + 2) << 16); }

/* ---------------------------------------------------------------- CPU modes */
void gba_set_cpsr(Gba* c, u32 v) {
    const u32 old = c->cpsr_rest & 0x1f, nw = v & 0x1f;
    if (old != nw) {
        const int oi = gba_mode_index(old), ni = gba_mode_index(nw);
        /* r8-r12: FIQ has its own */
        if ((old == M_FIQ) != (nw == M_FIQ)) {
            if (nw == M_FIQ) { memcpy(c->bank_usr, &c->r[8], 20); memcpy(&c->r[8], c->bank_fiq, 20); }
            else { memcpy(c->bank_fiq, &c->r[8], 20); memcpy(&c->r[8], c->bank_usr, 20); }
        }
        if (oi != ni) {
            c->bank_sp[oi] = c->r[13]; c->bank_lr[oi] = c->r[14]; c->bank_spsr[oi] = c->spsr;
            c->r[13] = c->bank_sp[ni]; c->r[14] = c->bank_lr[ni]; c->spsr = c->bank_spsr[ni];
        }
    }
    c->fn = v >> 31; c->fz = (v >> 30) & 1; c->fc = (v >> 29) & 1; c->fv = (v >> 28) & 1;
    c->cpsr_rest = v & 0xff;   /* I F T mode (bits 8-27 are unused on the ARM7TDMI) */
}
void gba_ldm_user(Gba* c, int reg, u32 v) {
    const u32 m = c->cpsr_rest & 0x1f;
    if (reg >= 8 && reg <= 12 && m == M_FIQ) c->bank_usr[reg - 8] = v;
    else if ((reg == 13 || reg == 14) && gba_mode_index(m) != 0) { if (reg == 13) c->bank_sp[0] = v; else c->bank_lr[0] = v; }
    else c->r[reg] = v;
}
u32 gba_stm_user(Gba* c, int reg) {
    const u32 m = c->cpsr_rest & 0x1f;
    if (reg >= 8 && reg <= 12 && m == M_FIQ) return c->bank_usr[reg - 8];
    if ((reg == 13 || reg == 14) && gba_mode_index(m) != 0) return reg == 13 ? c->bank_sp[0] : c->bank_lr[0];
    return c->r[reg];
}

static void exception(Gba* c, u32 mode, u32 vector, u32 lr) {
    const u32 old = gba_cpsr(c);
    gba_set_cpsr(c, (old & ~0x3fu) | mode | 0x80);   /* ARM state, IRQs off */
    c->spsr = old; c->r[14] = lr; c->r[15] = vector;
}
void gba_swi(Gba* c, u32 next_pc) { exception(c, M_SVC, 0x08, next_pc); c->bios_latch = 0xe3a02004; }
void gba_undef(Gba* c, u32 next_pc) { exception(c, M_UND, 0x04, next_pc); }
int gba_irq_pending(Gba* c) { return (c->ime & 1) && (c->ie & c->if_ & 0x3fff) && !(c->cpsr_rest & 0x80); }
void gba_take_irq(Gba* c) { exception(c, M_IRQ, 0x18, c->r[15] + 4); c->halted = 0; c->bios_latch = 0xe25ef004; }

static void raise_irq(Gba* c, int bit) { c->if_ |= (u16)(1u << bit); if (c->ie & (1u << bit)) c->halted = 0; }

/* ---------------------------------------------------------------- timers */
static const int kPresc[4] = {1, 64, 256, 1024};
static void timer_schedule(Gba* c, int i) {
    GbaTimer* t = &c->tm[i];
    if (!(t->ctrl & 0x80) || (i > 0 && (t->ctrl & 4))) { t->overflow_at = INT64_MAX; return; }
    t->overflow_at = t->last + (s64)(0x10000 - t->counter) * kPresc[t->ctrl & 3];
}
static void timer_update(Gba* c, int i) {   /* bring a running (not cascaded) timer's counter up to now */
    GbaTimer* t = &c->tm[i];
    if (!(t->ctrl & 0x80) || (i > 0 && (t->ctrl & 4))) return;
    const int p = kPresc[t->ctrl & 3];
    const s64 ticks = (c->cycles - t->last) / p;
    if (ticks > 0) { t->counter += (u32)ticks; t->last += ticks * p; }
}
static void timer_overflow(Gba* c, int i);
static void timer_tick_cascade(Gba* c, int i) {
    if (i > 3) return;
    GbaTimer* t = &c->tm[i];
    if (!(t->ctrl & 0x80) || !(t->ctrl & 4)) return;
    if (++t->counter >= 0x10000) { t->counter = t->reload; timer_overflow(c, i); }
}
static void timer_overflow(Gba* c, int i) {
    GbaTimer* t = &c->tm[i];
    if (t->ctrl & 0x40) raise_irq(c, 3 + i);
    if (i < 2) gba_fifo_timer(c, i);
    timer_tick_cascade(c, i + 1);
}
static void timers_run(Gba* c) {
    for (int i = 0; i < 4; i++) {
        GbaTimer* t = &c->tm[i];
        while (t->overflow_at <= c->cycles) {
            const int p = kPresc[t->ctrl & 3];
            t->last = t->overflow_at; t->counter = t->reload;
            c->ev_time = t->last;
            timer_overflow(c, i);
            t->overflow_at = t->last + (s64)(0x10000 - t->counter) * p;
        }
    }
}
static u32 timer_read(Gba* c, int i) { timer_update(c, i); return c->tm[i].counter & 0xffff; }
static void timer_write_ctrl(Gba* c, int i, u32 v) {
    GbaTimer* t = &c->tm[i];
    timer_update(c, i);
    const int was = t->ctrl & 0x80;
    t->ctrl = (u16)(v & 0xc7);
    if (!was && (v & 0x80)) { t->counter = t->reload; t->last = c->cycles + 2; }   /* starts 2 cycles later, from the reload value */
    timer_schedule(c, i);
}

/* ---------------------------------------------------------------- DMA */
static void dma_run(Gba* c, int ch) {
    GbaDma* d = &c->dma[ch];
    const u32 base = 0xb0 + 12 * ch;
    u32 cnt = io16(c, base + 10);
    const int w32 = (cnt >> 10) & 1, sm = (cnt >> 7) & 3, dm = (cnt >> 5) & 3, timing = (cnt >> 12) & 3;
    const int fifo = timing == 3 && (ch == 1 || ch == 2);
    u32 n = fifo ? 4 : d->count;
    const int sz = (w32 || fifo) ? 4 : 2;
    const int sstep = sm == 0 ? sz : sm == 1 ? -sz : 0;
    const int dstep = fifo ? 0 : (dm == 0 || dm == 3) ? sz : dm == 1 ? -sz : 0;
    u32 s = d->src, t = d->dst;
    c->cycles += 2;
    for (u32 k = 0; k < n; k++) {
        if (sz == 4) gba_write32(c, t, gba_read32(c, s)); else gba_write16(c, t, gba_read16(c, s));
        s += sstep; t += dstep;
    }
    d->src = s; d->dst = t;
    if (cnt & 0x4000) raise_irq(c, 8 + ch);
    if ((cnt & 0x200) && timing != 0) {   /* repeat: count again; dst reloads in mode 3 */
        u32 count = io16(c, base + 8); if (count == 0) count = ch == 3 ? 0x10000 : 0x4000;
        d->count = count & (ch == 3 ? 0xffff : 0x3fff); if (d->count == 0) d->count = ch == 3 ? 0x10000 : 0x4000;
        if (dm == 3) d->dst = io32(c, base + 4);
    } else { cnt &= ~0x8000u; set_io16(c, base + 10, cnt); d->active = 0; }
}
static void dma_write_ctrl(Gba* c, int ch, u32 v) {
    const u32 base = 0xb0 + 12 * ch;
    const u32 old = io16(c, base + 10);
    set_io16(c, base + 10, v);
    if (!(old & 0x8000) && (v & 0x8000)) {   /* enabled: latch the addresses and count */
        GbaDma* d = &c->dma[ch];
        d->src = io32(c, base) & (ch == 0 ? 0x07ffffff : 0x0fffffff);
        d->dst = io32(c, base + 4) & (ch == 3 ? 0x0fffffff : 0x07ffffff);
        u32 count = io16(c, base + 8) & (ch == 3 ? 0xffff : 0x3fff);
        if (count == 0) count = ch == 3 ? 0x10000 : 0x4000;
        d->count = count; d->active = 1;
        if (((v >> 12) & 3) == 0) dma_run(c, ch);   /* immediately */
    } else if (!(v & 0x8000)) c->dma[ch].active = 0;
}
void gba_dma_check(Gba* c, int timing) {
    for (int ch = 0; ch < 4; ch++)
        if (c->dma[ch].active && ((io16(c, 0xb0 + 12 * ch + 10) >> 12) & 3) == timing) dma_run(c, ch);
}

/* ---------------------------------------------------------------- sound FIFOs (the mixer reads them at timer overflows) */
void gba_fifo_timer(Gba* c, int timer) {
    const u32 sc = io16(c, 0x82);
    gba_apu_run_to(c, c->ev_time);   /* the samples before this tick still hear the old value */
    for (int f = 0; f < 2; f++) {
        if ((int)((sc >> (10 + f * 4)) & 1) != timer) continue;
        if (c->fifo_n[f] > 0) { c->fifo_cur[f] = c->fifo[f][c->fifo_r[f]]; c->fifo_r[f] = (c->fifo_r[f] + 1) & 31; c->fifo_n[f]--; }
        if (c->fifo_n[f] <= 16) {   /* ask its DMA (1 for A, 2 for B: whichever points at the FIFO) for 16 more bytes */
            for (int ch = 1; ch <= 2; ch++) {
                const u32 cnt = io16(c, 0xb0 + 12 * ch + 10);
                if (!(cnt & 0x8000) || ((cnt >> 12) & 3) != 3) continue;
                if ((c->dma[ch].dst & 0x0fffffff) == 0x040000a0u + 4u * (u32)f) dma_run(c, ch);
            }
        }
    }
}
static void fifo_push(Gba* c, int f, u32 v32) {
    for (int k = 0; k < 4; k++) {
        if (c->fifo_n[f] >= 32) break;
        c->fifo[f][c->fifo_w[f]] = (s8)(v32 >> (8 * k)); c->fifo_w[f] = (c->fifo_w[f] + 1) & 31; c->fifo_n[f]++;
    }
}

/* ---------------------------------------------------------------- lines and frames */
static void schedule(Gba* c) {
    s64 nx = c->line_start + (c->hblank ? GBA_LINE_CYCLES : GBA_HDRAW_CYCLES);
    for (int i = 0; i < 4; i++) if (c->tm[i].overflow_at < nx) nx = c->tm[i].overflow_at;
    c->next_event = nx;
}
static void vcount_check(Gba* c) {
    u16 st = io16(c, 4);
    if ((u32)c->vcount == (u32)(st >> 8)) { st |= 4; if (st & 0x20) raise_irq(c, 2); } else st &= ~4;
    set_io16(c, 4, st);
}
void gba_events(Gba* c) {
    for (;;) {
        timers_run(c);
        if (!c->hblank && c->cycles >= c->line_start + GBA_HDRAW_CYCLES) {
            c->hblank = 1;
            u16 st = io16(c, 4); st |= 2; set_io16(c, 4, st);
            if (c->vcount < GBA_H) { if (!c->no_render) gba_ppu_line(c, c->vcount); if (c->on_line) c->on_line(c, c->vcount); }
            if (st & 0x10) raise_irq(c, 1);
            if (c->vcount < GBA_H) gba_dma_check(c, 2);
            continue;
        }
        if (c->hblank && c->cycles >= c->line_start + GBA_LINE_CYCLES) {
            c->hblank = 0; c->line_start += GBA_LINE_CYCLES;
            u16 st = io16(c, 4); st &= ~2;
            if (++c->vcount >= GBA_LINES) c->vcount = 0;
            if (c->vcount == GBA_H) {
                st |= 1; set_io16(c, 4, st);
                if (st & 8) raise_irq(c, 0);
                gba_dma_check(c, 1);
                c->frame_done = 1; c->frames++;
                /* the affine BGs restart from their reference points */
                for (int b = 0; b < 2; b++) { c->bgx[b] = (s32)(io32(c, 0x28 + 16 * b) << 4) >> 4; c->bgy[b] = (s32)(io32(c, 0x2c + 16 * b) << 4) >> 4; }
            } else { if (c->vcount == GBA_LINES - 1) st &= ~1; set_io16(c, 4, st); }
            vcount_check(c);
            continue;
        }
        break;
    }
    gba_apu_run(c);
    schedule(c);
}
void gba_halt(Gba* c) { c->halted = 1; }
void gba_skip_halt(Gba* c) {   /* jump to the next event while halted */
    if (c->next_event > c->cycles) c->cycles = c->next_event;
}

/* ---------------------------------------------------------------- registers */
u32 gba_io_read16(Gba* c, u32 a) {
    a &= 0x3fe;
    switch (a) {
    case 0x006: return (u32)c->vcount;
    case 0x100: case 0x104: case 0x108: case 0x10c: return timer_read(c, (a - 0x100) >> 2);
    case 0x130: return c->keys;
    case 0x084: case 0x090: case 0x092: case 0x094: case 0x096: case 0x098: case 0x09a: case 0x09c: case 0x09e: return gba_apu_read(c, a);
    case 0x200: return c->ie;
    case 0x202: return c->if_;
    case 0x208: return c->ime;
    case 0x010: case 0x012: case 0x014: case 0x016: case 0x018: case 0x01a: case 0x01c: case 0x01e:   /* write-only */
    case 0x020: case 0x022: case 0x024: case 0x026: case 0x028: case 0x02a: case 0x02c: case 0x02e:
    case 0x030: case 0x032: case 0x034: case 0x036: case 0x038: case 0x03a: case 0x03c: case 0x03e:
    case 0x040: case 0x042: case 0x044: case 0x046: case 0x04c: case 0x054:
    case 0x0a0: case 0x0a2: case 0x0a4: case 0x0a6:
        return 0;
    case 0x0b0: case 0x0b2: case 0x0b4: case 0x0b6: case 0x0b8: case 0x0bc: case 0x0be: case 0x0c0: case 0x0c2: case 0x0c4:
    case 0x0c8: case 0x0ca: case 0x0cc: case 0x0ce: case 0x0d0: case 0x0d4: case 0x0d6: case 0x0d8: case 0x0da: case 0x0dc:
        return 0;   /* DMA addresses and counts are write-only */
    default: return io16(c, a);
    }
}
void gba_io_write16(Gba* c, u32 a, u32 v) {
    a &= 0x3fe; v &= 0xffff;
    switch (a) {
    case 0x004: set_io16(c, 4, (io16(c, 4) & 7) | (v & 0xfff8)); vcount_check(c); return;
    case 0x006: return;
    case 0x028: case 0x02a: case 0x02c: case 0x02e: case 0x038: case 0x03a: case 0x03c: case 0x03e:
        set_io16(c, a, v);   /* writing a reference point also sets the internal one */
        { const int b = a >= 0x38; c->bgx[b] = (s32)(io32(c, 0x28 + 16 * b) << 4) >> 4; c->bgy[b] = (s32)(io32(c, 0x2c + 16 * b) << 4) >> 4; }
        return;
    case 0x0a0: case 0x0a2: case 0x0a4: case 0x0a6:
        set_io16(c, a, v);
        if (a & 2) fifo_push(c, a >= 0xa4, io32(c, a - 2));
        return;
    case 0x0ba: dma_write_ctrl(c, 0, v); return;
    case 0x0c6: dma_write_ctrl(c, 1, v); return;
    case 0x0d2: dma_write_ctrl(c, 2, v); return;
    case 0x0de: dma_write_ctrl(c, 3, v); return;
    case 0x100: case 0x104: case 0x108: case 0x10c: { const int i = (a - 0x100) >> 2; timer_update(c, i); c->tm[i].reload = (u16)v; set_io16(c, a, v); timer_schedule(c, i); schedule(c); return; }
    case 0x102: case 0x106: case 0x10a: case 0x10e: timer_write_ctrl(c, (a - 0x102) >> 2, v); set_io16(c, a, v & 0xc7); schedule(c); return;
    case 0x130: return;
    case 0x200: c->ie = (u16)(v & 0x3fff); return;
    case 0x202: c->if_ &= (u16)~v; return;
    case 0x204: set_io16(c, a, v & 0x5fff); c->prefetch = (v >> 14) & 1; gba_update_fc(c); return;
    case 0x208: c->ime = (u16)(v & 1); return;
    case 0x300: c->io[0x300] = (u8)v; if (v & 0x8000) c->stopped = 1; else c->halted = 1; return;   /* POSTFLG + HALTCNT */
    default:
        set_io16(c, a, v);
        if (a >= 0x60 && a < 0xa0) { gba_apu_run(c); gba_apu_write(c, a, v); }
        return;
    }
}
void gba_io_write8(Gba* c, u32 a, u32 v) {
    a &= 0x3ff; v &= 0xff;
    if (a == 0x301) { if (v & 0x80) c->stopped = 1; else c->halted = 1; return; }
    if (a == 0x300) { c->io[0x300] = (u8)v; return; }
    if (a == 0x202 || a == 0x203) { c->if_ &= (u16)~(v << ((a & 1) * 8)); return; }
    if (a >= 0xa0 && a < 0xa8) { c->io[a] = (u8)v; if ((a & 3) == 3) fifo_push(c, a >= 0xa4, io32(c, a & ~3u)); return; }
    const u32 h = a & ~1u;
    u32 cur = (h == 0x200) ? c->ie : (h == 0x208) ? c->ime : io16(c, h);
    if (a & 1) cur = (cur & 0x00ff) | (v << 8); else cur = (cur & 0xff00) | v;
    gba_io_write16(c, h, cur);
}

void gba_set_keys(Gba* c, u32 pressed) {
    c->keys = (u16)(0x3ff & ~pressed);
    const u32 kc = io16(c, 0x132);
    if (kc & 0x4000) {
        const u32 want = kc & 0x3ff, down = pressed & 0x3ff;
        if ((kc & 0x8000) ? ((down & want) == want) : (down & want)) raise_irq(c, 12);
    }
}

/* ---------------------------------------------------------------- start */
int gba_init(Gba* c, const u8* bios, const u8* rom, u32 rom_size) {
    memset(c, 0, sizeof *c);
    if (bios) memcpy(c->bios, bios, sizeof c->bios);
    c->rom = (u8*)rom; c->rom_size = rom_size;
    gba_save_detect(c);
    gba_apu_init(c);
    return 0;
}
void gba_reset(Gba* c, int skip_bios) {
    memset(c->r, 0, sizeof c->r);
    c->cpsr_rest = M_SVC | 0xc0; c->spsr = 0;
    memset(c->bank_sp, 0, sizeof c->bank_sp); memset(c->bank_lr, 0, sizeof c->bank_lr);
    c->keys = 0x3ff; c->vcount = 0; c->line_start = 0; c->hblank = 0; c->cycles = 0;
    for (int i = 0; i < 4; i++) { c->tm[i].overflow_at = INT64_MAX; c->tm[i].ctrl = 0; }
    set_io16(c, 0x88, 0x200);   /* SOUNDBIAS */
    c->bios_latch = 0;
    if (skip_bios) {   /* the state the BIOS leaves before jumping to the cartridge */
        c->r[13] = 0x03007fe0; c->bank_sp[2] = 0x03007fa0;   /* SVC's stack (current mode), IRQ's */
        gba_set_cpsr(c, M_SYS); c->r[13] = 0x03007f00; c->r[15] = 0x08000000; c->bios_latch = 0xe129f000;
        set_io16(c, 0x0, 0x80);
    } else c->r[15] = 0;
    c->prefetch = (io16(c, 0x204) >> 14) & 1; gba_update_fc(c);
    schedule(c);
}
