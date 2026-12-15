/* gc2pc Game Boy / Game Boy Color core: the picture, one line at a time (T99z85).  Background, window and up to 10 sprites per
 * line.  Three ways of colouring:
 *  - Game Boy Color games: the CGB palettes (8 background and 8 sprite palettes of 4 colours) and tile attributes (palette,
 *    VRAM bank, flips, priority);
 *  - Game Boy games on Game Boy Color hardware (as in a Game Boy Player): BGP / OBP0 / OBP1 pick colours from the palettes the
 *    BIOS chose for the game (background palette 0, sprite palettes 0 and 1);
 *  - the original Game Boy (the player chose its BIOS): four shades of green. */
#include "gb.h"

static const u16 kGreen[4] = {   /* the original Game Boy's shades, light to dark (15-bit, red in bits 0-4) */
    (u16)(27 | 31 << 5 | 26 << 10), (u16)(17 | 24 << 5 | 14 << 10), (u16)(6 | 13 << 5 | 10 << 10), (u16)(1 | 3 << 5 | 4 << 10)};

static inline u16 cpal(const u8* pal, int p, int c) { const int i = (p * 4 + c) * 2; return (u16)((pal[i] | pal[i + 1] << 8) & 0x7fff); }

void gb_ppu_line(Gb* g, int ly) {
    u16* out = g->frame + ly * GB_W;
    const u8 lcdc = g->io[0x40];
    const int cgbm = g->cgb && !g->compat;            /* full Game Boy Color mode */
    u8 bgc[GB_W]; u8 bgpri[GB_W];                     /* background colour number (0-3) and CGB priority, for the sprites */
    u16 px[GB_W];
    const int bg_on = cgbm ? 1 : (lcdc & 1);
    /* ---- background and window */
    const int scy = g->io[0x42], scx = g->io[0x43], wy = g->io[0x4a], wx = (int)g->io[0x4b] - 7;
    const int win = (lcdc & 0x20) && (cgbm || (lcdc & 1)) && ly >= wy && wx < GB_W;
    for (int x = 0; x < GB_W; x++) {
        int mapbase, tx, ty;
        if (win && x >= wx) { mapbase = (lcdc & 0x40) ? 0x1c00 : 0x1800; tx = x - wx; ty = g->win_line; }
        else { mapbase = (lcdc & 0x08) ? 0x1c00 : 0x1800; tx = (x + scx) & 255; ty = (ly + scy) & 255; }
        if (!bg_on) { bgc[x] = 0; bgpri[x] = 0; px[x] = cgbm ? 0x7fff : (g->compat ? cpal(g->bgpal, 0, g->io[0x47] & 3) : kGreen[g->io[0x47] & 3]); continue; }
        const int mi = mapbase + (ty >> 3) * 32 + (tx >> 3);
        const u8 tile = g->vram[0][mi];
        const u8 attr = cgbm ? g->vram[1][mi] : 0;
        int row = ty & 7, col = tx & 7;
        if (attr & 0x40) row = 7 - row;
        if (attr & 0x20) col = 7 - col;
        const int addr = (lcdc & 0x10) ? tile * 16 : 0x1000 + (s8)tile * 16;
        const u8* vb = g->vram[(attr >> 3) & 1];
        const u8 lo = vb[(addr + row * 2) & 0x1fff], hi = vb[(addr + row * 2 + 1) & 0x1fff];
        const int c = ((lo >> (7 - col)) & 1) | (((hi >> (7 - col)) & 1) << 1);
        bgc[x] = (u8)c; bgpri[x] = (u8)((attr >> 7) & 1);
        if (cgbm) px[x] = cpal(g->bgpal, attr & 7, c);
        else { const int sh = (g->io[0x47] >> (2 * c)) & 3; px[x] = g->compat ? cpal(g->bgpal, 0, sh) : kGreen[sh]; }
    }
    if (win) g->win_line++;
    /* ---- sprites */
    if (lcdc & 0x02) {
        const int h = (lcdc & 0x04) ? 16 : 8;
        int sel[10], n = 0;
        for (int i = 0; i < 40 && n < 10; i++) { const int y = (int)g->oam[i * 4] - 16; if (ly >= y && ly < y + h) sel[n++] = i; }
        /* who wins where sprites overlap: CGB mode by OAM order; DMG (and compatibility) by X, then OAM order */
        if (!cgbm) for (int a = 1; a < n; a++) for (int b = a; b > 0 && g->oam[sel[b] * 4 + 1] < g->oam[sel[b - 1] * 4 + 1]; b--) { const int t = sel[b]; sel[b] = sel[b - 1]; sel[b - 1] = t; }
        u8 done[GB_W]; memset(done, 0, sizeof done);
        for (int k = 0; k < n; k++) {
            const u8* o = &g->oam[sel[k] * 4];
            const int y = (int)o[0] - 16, x0 = (int)o[1] - 8; u8 tile = o[2]; const u8 at = o[3];
            int row = ly - y; if (at & 0x40) row = h - 1 - row;
            if (h == 16) tile &= 0xfe;
            const u8* vb = g->vram[cgbm ? (at >> 3) & 1 : 0];
            const int addr = tile * 16 + row * 2;
            const u8 lo = vb[addr & 0x1fff], hi = vb[(addr + 1) & 0x1fff];
            for (int col = 0; col < 8; col++) {
                const int x = x0 + col; if (x < 0 || x >= GB_W || done[x]) continue;
                const int bit = (at & 0x20) ? col : 7 - col;
                const int c = ((lo >> bit) & 1) | (((hi >> bit) & 1) << 1);
                if (!c) continue;
                done[x] = 1;
                if (cgbm) {
                    const int master = lcdc & 1;
                    if (master && bgc[x] && (bgpri[x] || (at & 0x80))) continue;
                    px[x] = cpal(g->objpal, at & 7, c);
                } else {
                    if ((at & 0x80) && bgc[x]) continue;
                    const u8 op = (at & 0x10) ? g->io[0x49] : g->io[0x48];
                    const int sh = (op >> (2 * c)) & 3;
                    px[x] = g->compat ? cpal(g->objpal, (at >> 4) & 1, sh) : kGreen[sh];
                }
            }
        }
    }
    memcpy(out, px, sizeof px);
}
