/* gc2pc GBA core: the memory map (T99z72).  Every access adds its wait cycles. */
#include "gba.h"
#ifdef GBA_DISCOVER   /* convert-time discovery build: every access also goes to the copy tracker (see the end of this file) */
#define gba_read8 disc_inner_read8
#define gba_read16 disc_inner_read16
#define gba_read32 disc_inner_read32
#define gba_write8 disc_inner_write8
#define gba_write16 disc_inner_write16
#define gba_write32 disc_inner_write32
#endif

static int g_ws_n[4] = {4, 3, 2, 8};
static inline u16 rd16(const u8* p) { return (u16)(p[0] | (p[1] << 8)); }
static inline u32 rd32(const u8* p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
static inline void wr16(u8* p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static inline void wr32(u8* p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }

static inline u32 vram_off(u32 a) { a &= 0x1ffff; if (a >= 0x18000) a -= 0x8000; return a; }

/* ROM wait cycles for one access (first access of a run; the sequential cost is fetch_rom_s) */
static inline int rom_wait(Gba* c, u32 a) {
    const u32 w = (u32)c->io[0x204] | ((u32)c->io[0x205] << 8);
    switch ((a >> 25) & 3) {
    case 0: return g_ws_n[(w >> 2) & 3];
    case 1: return g_ws_n[(w >> 5) & 3];
    default: return g_ws_n[(w >> 8) & 3];
    }
}
static inline int rom_wait_s(Gba* c, u32 a) {
    const u32 w = (u32)c->io[0x204] | ((u32)c->io[0x205] << 8);
    switch ((a >> 25) & 3) {
    case 0: return (w & 0x10) ? 1 : 2;
    case 1: return (w & 0x80) ? 1 : 4;
    default: return (w & 0x400) ? 1 : 8;
    }
}
static inline u32 rom16(Gba* c, u32 a) {
    const u32 o = a & 0x1fffffe;
    if (o + 1 < c->rom_size) return rd16(c->rom + o);
    return (a >> 1) & 0xffff;   /* past the end: the address bus */
}
static inline int is_eeprom(Gba* c, u32 a) {
    return c->save_type == SAVE_EEPROM && (a >> 24) == 0xd && (c->rom_size <= 0x1000000 || (a & 0xffffff) >= 0xffff00);
}

u32 gba_read8(Gba* c, u32 a) {
    switch (a >> 24) {
    case 0: c->cycles += 1; if (a < 0x4000) return c->in_bios ? c->bios[a] : (c->bios_latch >> ((a & 3) * 8)) & 0xff; return 0;
    case 2: c->cycles += 3; return c->ewram[a & 0x3ffff];
    case 3: c->cycles += 1; return c->iwram[a & 0x7fff];
    case 4: c->cycles += 1; if ((a & 0xffffff) < 0x400) { const u32 h = gba_io_read16(c, a & ~1u); return (a & 1) ? h >> 8 : h & 0xff; } return 0;
    case 5: c->cycles += 1; return c->pal[a & 0x3ff];
    case 6: c->cycles += 1; return c->vram[vram_off(a)];
    case 7: c->cycles += 1; return c->oam[a & 0x3ff];
    case 8: case 9: case 0xa: case 0xb: case 0xc: case 0xd:
        c->cycles += 1 + rom_wait(c, a);
        if (is_eeprom(c, a)) return gba_eeprom_read(c);
        { u32 g; if (c->rtc_on && (a & 0x1ffffff) - 0xc4 < 6 && gba_gpio_read(c, a & ~1u, &g)) return (a & 1) ? g >> 8 : g & 0xff; }   /* T99z85 */
        { const u32 h = rom16(c, a); return (a & 1) ? h >> 8 : h & 0xff; }
    case 0xe: case 0xf: c->cycles += 1 + g_ws_n[c->io[0x204] & 3]; return gba_save_read8(c, a);
    default: return 0;
    }
}

u32 gba_read16(Gba* c, u32 a) {
    a &= ~1u;
    switch (a >> 24) {
    case 0: c->cycles += 1; if (a < 0x4000) return c->in_bios ? rd16(c->bios + a) : (c->bios_latch >> ((a & 2) * 8)) & 0xffff; return 0;
    case 2: c->cycles += 3; return rd16(c->ewram + (a & 0x3ffff));
    case 3: c->cycles += 1; return rd16(c->iwram + (a & 0x7fff));
    case 4: c->cycles += 1; if ((a & 0xffffff) < 0x400) return gba_io_read16(c, a); return 0;
    case 5: c->cycles += 1; return rd16(c->pal + (a & 0x3ff));
    case 6: c->cycles += 1; return rd16(c->vram + vram_off(a));
    case 7: c->cycles += 1; return rd16(c->oam + (a & 0x3ff));
    case 8: case 9: case 0xa: case 0xb: case 0xc: case 0xd:
        c->cycles += 1 + rom_wait(c, a);
        if (is_eeprom(c, a)) return gba_eeprom_read(c);
        { u32 g; if (c->rtc_on && (a & 0x1ffffff) - 0xc4 < 6 && gba_gpio_read(c, a, &g)) return g; }   /* T99z85 */
        return rom16(c, a);
    case 0xe: case 0xf: { c->cycles += 1 + g_ws_n[c->io[0x204] & 3]; const u32 b = gba_save_read8(c, a); return b * 0x0101u; }
    default: return 0;
    }
}

u32 gba_read32(Gba* c, u32 a) {
    a &= ~3u;
    switch (a >> 24) {
    case 0: c->cycles += 1; if (a < 0x4000) return c->in_bios ? rd32(c->bios + a) : c->bios_latch; return 0;
    case 2: c->cycles += 6; return rd32(c->ewram + (a & 0x3ffff));
    case 3: c->cycles += 1; return rd32(c->iwram + (a & 0x7fff));
    case 4: c->cycles += 1; if ((a & 0xffffff) < 0x400) return gba_io_read16(c, a) | (gba_io_read16(c, a + 2) << 16); return 0;
    case 5: c->cycles += 2; return rd32(c->pal + (a & 0x3ff));
    case 6: c->cycles += 2; return rd32(c->vram + vram_off(a));
    case 7: c->cycles += 1; return rd32(c->oam + (a & 0x3ff));
    case 8: case 9: case 0xa: case 0xb: case 0xc: case 0xd:
        c->cycles += 2 + rom_wait(c, a) + rom_wait_s(c, a);
        if (is_eeprom(c, a)) return gba_eeprom_read(c);
        if (c->rtc_on && (a & 0x1ffffff) - 0xc4 < 6) { u32 g0 = rom16(c, a), g1 = rom16(c, a + 2); gba_gpio_read(c, a, &g0); gba_gpio_read(c, a + 2, &g1); return g0 | (g1 << 16); }   /* T99z85 */
        return rom16(c, a) | (rom16(c, a + 2) << 16);
    case 0xe: case 0xf: { c->cycles += 1 + g_ws_n[c->io[0x204] & 3]; const u32 b = gba_save_read8(c, a); return b * 0x01010101u; }
    default: return 0;
    }
}

void gba_write8(Gba* c, u32 a, u32 v) {
    v &= 0xff;
    switch (a >> 24) {
    case 2: c->cycles += 3; c->ewram[a & 0x3ffff] = (u8)v; c->ewram_gen[(a & 0x3ffff) >> 8]++; return;
    case 3: c->cycles += 1; c->iwram[a & 0x7fff] = (u8)v; c->iwram_gen[(a & 0x7fff) >> 8]++; return;
    case 4: c->cycles += 1; if ((a & 0xffffff) < 0x400) gba_io_write8(c, a & 0x3ff, v); return;
    case 5: c->cycles += 1; wr16(c->pal + (a & 0x3fe), v * 0x101u); return;   /* a byte write fills the halfword */
    case 6: { c->cycles += 1; const u32 o = vram_off(a); const u32 bg_end = (c->io[0] & 7) >= 3 ? 0x14000 : 0x10000;
              if (o < bg_end) wr16(c->vram + (o & ~1u), v * 0x101u); return; }   /* OBJ area: ignored */
    case 7: c->cycles += 1; return;                                               /* ignored */
    case 8: case 9: case 0xa: case 0xb: case 0xc: case 0xd:
        c->cycles += 1 + rom_wait(c, a); if (is_eeprom(c, a)) gba_eeprom_write(c, v & 1); else if (c->rtc_on && !(a & 1)) gba_gpio_write(c, a, v); return;   /* T99z85 */
    case 0xe: case 0xf: c->cycles += 1 + g_ws_n[c->io[0x204] & 3]; gba_save_write8(c, a, v); return;
    default: c->cycles += 1; return;
    }
}

void gba_write16(Gba* c, u32 a, u32 v) {
    a &= ~1u; v &= 0xffff;
    switch (a >> 24) {
    case 2: c->cycles += 3; wr16(c->ewram + (a & 0x3ffff), v); c->ewram_gen[(a & 0x3ffff) >> 8]++; return;
    case 3: c->cycles += 1; wr16(c->iwram + (a & 0x7fff), v); c->iwram_gen[(a & 0x7fff) >> 8]++; return;
    case 4: c->cycles += 1; if ((a & 0xffffff) < 0x400) gba_io_write16(c, a & 0x3ff, v); return;
    case 5: c->cycles += 1; wr16(c->pal + (a & 0x3ff), v); return;
    case 6: c->cycles += 1; wr16(c->vram + vram_off(a), v); return;
    case 7: c->cycles += 1; wr16(c->oam + (a & 0x3ff), v); return;
    case 8: case 9: case 0xa: case 0xb: case 0xc: case 0xd:
        c->cycles += 1 + rom_wait(c, a); if (is_eeprom(c, a)) gba_eeprom_write(c, v & 1); else if (c->rtc_on) gba_gpio_write(c, a, v); return;   /* T99z85 */
    case 0xe: case 0xf: c->cycles += 1 + g_ws_n[c->io[0x204] & 3]; gba_save_write8(c, a, (a & 1) ? v >> 8 : v); return;
    default: c->cycles += 1; return;
    }
}

void gba_write32(Gba* c, u32 a, u32 v) {
    a &= ~3u;
    switch (a >> 24) {
    case 2: c->cycles += 6; wr32(c->ewram + (a & 0x3ffff), v); c->ewram_gen[(a & 0x3ffff) >> 8]++; return;
    case 3: c->cycles += 1; wr32(c->iwram + (a & 0x7fff), v); c->iwram_gen[(a & 0x7fff) >> 8]++; return;
    case 4: c->cycles += 1; if ((a & 0xffffff) < 0x400) { gba_io_write16(c, a & 0x3ff, v & 0xffff); gba_io_write16(c, (a & 0x3ff) + 2, v >> 16); } return;
    case 5: c->cycles += 2; wr32(c->pal + (a & 0x3ff), v); return;
    case 6: c->cycles += 2; wr32(c->vram + vram_off(a), v); return;
    case 7: c->cycles += 1; wr32(c->oam + (a & 0x3ff), v); return;
    case 8: case 9: case 0xa: case 0xb: case 0xc: case 0xd:
        c->cycles += 2 + rom_wait(c, a) + rom_wait_s(c, a); if (is_eeprom(c, a)) gba_eeprom_write(c, v & 1); else if (c->rtc_on) { gba_gpio_write(c, a, v & 0xffff); gba_gpio_write(c, a + 2, v >> 16); } return;   /* T99z85 */
    case 0xe: case 0xf: c->cycles += 1 + g_ws_n[c->io[0x204] & 3]; gba_save_write8(c, a, v >> ((a & 3) * 8)); return;
    default: c->cycles += 1; return;
    }
}

/* instruction fetch: no wait cycles (code cost is counted per instruction by the caller) */
u32 gba_code16(Gba* c, u32 a) {
    a &= ~1u;
    switch (a >> 24) {
    case 0: return a < 0x4000 ? rd16(c->bios + a) : 0;
    case 2: return rd16(c->ewram + (a & 0x3ffff));
    case 3: return rd16(c->iwram + (a & 0x7fff));
    case 5: return rd16(c->pal + (a & 0x3ff));
    case 6: return rd16(c->vram + vram_off(a));
    case 7: return rd16(c->oam + (a & 0x3ff));
    case 8: case 9: case 0xa: case 0xb: case 0xc: case 0xd: return rom16(c, a);
    default: return 0;
    }
}
u32 gba_code32(Gba* c, u32 a) { a &= ~3u; return gba_code16(c, a) | (gba_code16(c, a + 2) << 16); }

/* cost of fetching one instruction from each region (sequential), for the instruction counts */
static int fetch_cost_calc(Gba* c, u32 a, int thumb) {
    switch (a >> 24) {
    case 2: return thumb ? 3 : 6;
    case 8: case 9: case 0xa: case 0xb: case 0xc: case 0xd:
        if (c->prefetch) return 1;   /* the prefetch buffer hides most ROM waits in straight-line code */
        return thumb ? 1 + rom_wait_s(c, a) : 2 + 2 * rom_wait_s(c, a);
    default: return 1;
    }
}
void gba_update_fc(Gba* c) {
    for (u32 r = 0; r < 16; r++) for (int t = 0; t < 2; t++) c->fcost[r][t] = (u8)fetch_cost_calc(c, r << 24, t);
}

#ifdef GBA_DISCOVER
#undef gba_read8
#undef gba_read16
#undef gba_read32
#undef gba_write8
#undef gba_write16
#undef gba_write32
void gba_disc_load(Gba* c, u32 a, u32 v, int n);
void gba_disc_store(Gba* c, u32 a, u32 v, int n);
u32 gba_read8(Gba* c, u32 a) { const u32 v = disc_inner_read8(c, a); gba_disc_load(c, a, v, 1); return v; }
u32 gba_read16(Gba* c, u32 a) { const u32 v = disc_inner_read16(c, a); gba_disc_load(c, a, v, 2); return v; }
u32 gba_read32(Gba* c, u32 a) { const u32 v = disc_inner_read32(c, a); gba_disc_load(c, a, v, 4); return v; }
void gba_write8(Gba* c, u32 a, u32 v) { gba_disc_store(c, a, v & 0xff, 1); disc_inner_write8(c, a, v); }
void gba_write16(Gba* c, u32 a, u32 v) { gba_disc_store(c, a, v & 0xffff, 2); disc_inner_write16(c, a, v); }
void gba_write32(Gba* c, u32 a, u32 v) { gba_disc_store(c, a, v, 4); disc_inner_write32(c, a, v); }
#endif
