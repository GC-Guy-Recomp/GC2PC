/* gc2pc GBA core: the picture, one line at a time (T99z72).  Modes 0-5, text and affine backgrounds, bitmaps, sprites
 * (normal and affine), windows, blending, mosaic. */
#include "gba.h"

#define TRANSP 0x80000000u
static inline u16 io16(const Gba* c, u32 a) { return (u16)(c->io[a] | (c->io[a + 1] << 8)); }
static inline u16 vr16(const Gba* c, u32 o) { return (u16)(c->vram[o] | (c->vram[o + 1] << 8)); }
static inline u16 pal16(const Gba* c, u32 i) { return (u16)((c->pal[i * 2] | (c->pal[i * 2 + 1] << 8)) & 0x7fff); }

/* one background line: colour or TRANSP */
static void text_bg(Gba* c, int bg, int line, u32* out) {
    const u16 cnt = io16(c, 8 + 2 * bg);
    const u32 cbase = ((cnt >> 2) & 3) * 0x4000, sbase = ((cnt >> 8) & 31) * 0x800;
    const int c256 = (cnt >> 7) & 1, size = cnt >> 14;
    const int wmask = (size & 1) ? 511 : 255, hmask = (size & 2) ? 511 : 255;
    const int hofs = io16(c, 0x10 + 4 * bg) & 511, vofs = io16(c, 0x12 + 4 * bg) & 511;
    int y = line;
    if (cnt & 0x40) { const int my = ((io16(c, 0x4c) >> 4) & 15) + 1; y -= y % my; }
    y = (y + vofs) & hmask;
    const int mx = (cnt & 0x40) ? (io16(c, 0x4c) & 15) + 1 : 1;
    for (int x = 0; x < GBA_W; x++) {
        const int sx = (((x - x % mx) + hofs) & wmask);
        u32 blk = 0;   /* 256x256 screen blocks */
        if (size == 1) blk = sx >> 8; else if (size == 2) blk = y >> 8; else if (size == 3) blk = (sx >> 8) + 2 * (y >> 8);
        const u32 se = vr16(c, (sbase + blk * 0x800 + (((y & 255) >> 3) * 32 + ((sx & 255) >> 3)) * 2) & 0xffff);
        int tx = sx & 7, ty = y & 7;
        if (se & 0x400) tx = 7 - tx;
        if (se & 0x800) ty = 7 - ty;
        const u32 tile = se & 0x3ff;
        u32 col;
        if (c256) {
            const u32 o = cbase + tile * 64 + ty * 8 + tx; if (o >= 0x10000) { out[x] = TRANSP; continue; }
            const u32 p = c->vram[o]; col = p ? pal16(c, p) : TRANSP;
        } else {
            const u32 o = cbase + tile * 32 + ty * 4 + (tx >> 1); if (o >= 0x10000) { out[x] = TRANSP; continue; }
            u32 p = c->vram[o]; p = (tx & 1) ? p >> 4 : p & 15;
            col = p ? pal16(c, ((se >> 12) << 4) | p) : TRANSP;
        }
        out[x] = col;
    }
}
static void affine_bg(Gba* c, int bg, u32* out) {
    const u16 cnt = io16(c, 8 + 2 * bg);
    const u32 cbase = ((cnt >> 2) & 3) * 0x4000, sbase = ((cnt >> 8) & 31) * 0x800;
    const int size = 128 << (cnt >> 14), wrap = (cnt >> 13) & 1;
    const int b = bg - 2;
    const s32 pa = (s16)io16(c, 0x20 + 16 * b), pc = (s16)io16(c, 0x24 + 16 * b);
    s32 X = c->bgx[b], Y = c->bgy[b];
    for (int x = 0; x < GBA_W; x++, X += pa, Y += pc) {
        int tx = X >> 8, ty = Y >> 8;
        if (wrap) { tx &= size - 1; ty &= size - 1; }
        else if (tx < 0 || ty < 0 || tx >= size || ty >= size) { out[x] = TRANSP; continue; }
        const u32 tile = c->vram[(sbase + (ty >> 3) * (size >> 3) + (tx >> 3)) & 0xffff];
        const u32 p = c->vram[(cbase + tile * 64 + (ty & 7) * 8 + (tx & 7)) & 0xffff];
        out[x] = p ? pal16(c, p) : TRANSP;
    }
}
static void bitmap_bg(Gba* c, int mode, u32* out) {
    const s32 pa = (s16)io16(c, 0x20), pc = (s16)io16(c, 0x24);
    s32 X = c->bgx[0], Y = c->bgy[0];
    const int w = mode == 5 ? 160 : 240, h = mode == 5 ? 128 : 160;
    const u32 page = (mode != 3 && (io16(c, 0) & 0x10)) ? 0xa000 : 0;
    for (int x = 0; x < GBA_W; x++, X += pa, Y += pc) {
        const int tx = X >> 8, ty = Y >> 8;
        if (tx < 0 || ty < 0 || tx >= w || ty >= h) { out[x] = TRANSP; continue; }
        if (mode == 4) { const u32 p = c->vram[page + ty * 240 + tx]; out[x] = p ? pal16(c, p) : TRANSP; }
        else out[x] = vr16(c, page + (ty * w + tx) * 2) & 0x7fff;
    }
}

/* sprites: colour, priority, semi-transparent, OBJ window */
typedef struct { u32 col; u8 prio, semi, win; } ObjPx;
static const u8 kObjW[3][4] = {{8, 16, 32, 64}, {16, 32, 32, 64}, {8, 8, 16, 32}};
static const u8 kObjH[3][4] = {{8, 16, 32, 64}, {8, 8, 16, 32}, {16, 32, 32, 64}};
static void objects(Gba* c, int line, ObjPx* o) {
    for (int x = 0; x < GBA_W; x++) { o[x].col = TRANSP; o[x].prio = 4; o[x].semi = 0; o[x].win = 0; }
    const u16 dc = io16(c, 0);
    if (!(dc & 0x1000)) return;
    const int map1d = (dc >> 6) & 1, bitmap = (dc & 7) >= 3;
    const int mosy = ((io16(c, 0x4c) >> 12) & 15) + 1;
    for (int i = 0; i < 128; i++) {
        const u8* e = c->oam + i * 8;
        const u16 a0 = (u16)(e[0] | (e[1] << 8)), a1 = (u16)(e[2] | (e[3] << 8)), a2 = (u16)(e[4] | (e[5] << 8));
        const int aff = (a0 >> 8) & 1;
        if (!aff && (a0 & 0x200)) continue;               /* hidden */
        const int shape = a0 >> 14, sz = a1 >> 14; if (shape == 3) continue;
        const int w = kObjW[shape][sz], h = kObjH[shape][sz];
        const int dbl = aff && (a0 & 0x200);
        const int bw = dbl ? w * 2 : w, bh = dbl ? h * 2 : h;
        int y = a0 & 0xff; if (y >= 160) y -= 256;
        int ly = line - y; if (ly < 0 || ly >= bh) continue;
        if (a0 & 0x1000) ly -= ly % mosy;
        int x0 = a1 & 0x1ff; if (x0 >= 240) x0 -= 512;
        const int mode = (a0 >> 10) & 3; if (mode == 3) continue;
        const int c256 = (a0 >> 13) & 1;
        u32 tile = a2 & 0x3ff; if (bitmap && tile < 512) continue;
        const int prio = (a2 >> 10) & 3, palb = a2 >> 12;
        s32 pa = 256, pb = 0, pc = 0, pd = 256;
        if (aff) { const u8* p = c->oam + ((a1 >> 9) & 31) * 32;
                   pa = (s16)(p[6] | (p[7] << 8)); pb = (s16)(p[14] | (p[15] << 8)); pc = (s16)(p[22] | (p[23] << 8)); pd = (s16)(p[30] | (p[31] << 8)); }
        const int rowstride = map1d ? (c256 ? w / 8 * 2 : w / 8) : 32;   /* in 32-byte tile units */
        for (int lx = 0; lx < bw; lx++) {
            const int sx = x0 + lx; if (sx < 0 || sx >= GBA_W) continue;
            int tx, ty;
            if (aff) {
                const int cx = lx - bw / 2, cy = ly - bh / 2;
                tx = ((pa * cx + pb * cy) >> 8) + w / 2; ty = ((pc * cx + pd * cy) >> 8) + h / 2;
                if (tx < 0 || ty < 0 || tx >= w || ty >= h) continue;
            } else {
                tx = (a1 & 0x1000) ? w - 1 - lx : lx; ty = (a1 & 0x2000) ? h - 1 - ly : ly;
            }
            u32 t = tile, pix;
            if (c256) {
                t = (t & ~1u) + (u32)((ty >> 3) * rowstride) + (u32)((tx >> 3) * 2);
                const u32 off = 0x10000 + ((t * 32) & 0x7fff) + (ty & 7) * 8 + (tx & 7);
                pix = c->vram[off]; if (!pix) continue;
                pix = 256 + pix;
            } else {
                t = t + (u32)((ty >> 3) * rowstride) + (u32)(tx >> 3);
                const u32 off = 0x10000 + ((t * 32) & 0x7fff) + (ty & 7) * 4 + ((tx & 7) >> 1);
                pix = c->vram[off]; pix = (tx & 1) ? pix >> 4 : pix & 15; if (!pix) continue;
                pix = 256 + palb * 16 + pix;
            }
            if (mode == 2) { o[sx].win = 1; continue; }
            if (prio < o[sx].prio || o[sx].col == TRANSP) {
                if (o[sx].col != TRANSP && prio >= o[sx].prio) continue;
                o[sx].col = pal16(c, pix); o[sx].prio = (u8)prio; o[sx].semi = mode == 1;
            }
        }
    }
}

static inline u16 blend_alpha(u16 a, u16 b, int ea, int eb) {
    int r = ((a & 31) * ea + (b & 31) * eb) >> 4, g = (((a >> 5) & 31) * ea + ((b >> 5) & 31) * eb) >> 4, bl = (((a >> 10) & 31) * ea + ((b >> 10) & 31) * eb) >> 4;
    if (r > 31) r = 31; if (g > 31) g = 31; if (bl > 31) bl = 31;
    return (u16)(r | (g << 5) | (bl << 10));
}
static inline u16 brighten(u16 a, int ey) {
    int r = a & 31, g = (a >> 5) & 31, b = (a >> 10) & 31;
    r += ((31 - r) * ey) >> 4; g += ((31 - g) * ey) >> 4; b += ((31 - b) * ey) >> 4;
    return (u16)(r | (g << 5) | (b << 10));
}
static inline u16 darken(u16 a, int ey) {
    int r = a & 31, g = (a >> 5) & 31, b = (a >> 10) & 31;
    r -= (r * ey) >> 4; g -= (g * ey) >> 4; b -= (b * ey) >> 4;
    return (u16)(r | (g << 5) | (b << 10));
}

void gba_ppu_line(Gba* c, int line) {
    u16* dst = c->frame + line * GBA_W;
    const u16 dc = io16(c, 0);
    if (dc & 0x80) { for (int x = 0; x < GBA_W; x++) dst[x] = 0x7fff; goto affine_step; }   /* forced blank: white */
    {
        const int mode = dc & 7;
        static u32 bgl[4][GBA_W]; static ObjPx ob[GBA_W];
        int on[4] = {0, 0, 0, 0};
        for (int b = 0; b < 4; b++) {
            if (!(dc & (0x100 << b))) continue;
            if (mode == 0 || (mode == 1 && b < 2)) { text_bg(c, b, line, bgl[b]); on[b] = 1; }
            else if ((mode == 1 && b == 2) || (mode == 2 && b >= 2)) { affine_bg(c, b, bgl[b]); on[b] = 1; }
            else if (mode >= 3 && mode <= 5 && b == 2) { bitmap_bg(c, mode, bgl[b]); on[b] = 1; }
        }
        objects(c, line, ob);
        const int prio[4] = {io16(c, 8) & 3, io16(c, 10) & 3, io16(c, 12) & 3, io16(c, 14) & 3};
        /* windows */
        const int win0 = (dc >> 13) & 1, win1 = (dc >> 14) & 1, winobj = (dc >> 15) & 1, anywin = win0 | win1 | winobj;
        const u16 winin = io16(c, 0x48), winout = io16(c, 0x4a);
        int w0x1 = 0, w0x2 = 0, w1x1 = 0, w1x2 = 0, in0 = 0, in1 = 0;
        if (win0) { const u16 h = io16(c, 0x40), v = io16(c, 0x44); w0x1 = h >> 8; w0x2 = h & 0xff; int y1 = v >> 8, y2 = v & 0xff;
                    in0 = y1 <= y2 ? (line >= y1 && line < y2) : (line >= y1 || line < y2); }
        if (win1) { const u16 h = io16(c, 0x42), v = io16(c, 0x46); w1x1 = h >> 8; w1x2 = h & 0xff; int y1 = v >> 8, y2 = v & 0xff;
                    in1 = y1 <= y2 ? (line >= y1 && line < y2) : (line >= y1 || line < y2); }
        const u16 bld = io16(c, 0x50), ba = io16(c, 0x52);
        int eva = ba & 31, evb = (ba >> 8) & 31, ey = io16(c, 0x54) & 31;
        if (eva > 16) eva = 16; if (evb > 16) evb = 16; if (ey > 16) ey = 16;
        const int bmode = (bld >> 6) & 3;
        const u16 backdrop = pal16(c, 0);
        for (int x = 0; x < GBA_W; x++) {
            int mask = 0x3f;   /* layers 0-3 BG, 4 OBJ, 5 effects */
            if (anywin) {
                if (win0 && in0 && (w0x1 <= w0x2 ? (x >= w0x1 && x < w0x2) : (x >= w0x1 || x < w0x2))) mask = winin & 0x3f;
                else if (win1 && in1 && (w1x1 <= w1x2 ? (x >= w1x1 && x < w1x2) : (x >= w1x1 || x < w1x2))) mask = (winin >> 8) & 0x3f;
                else if (winobj && ob[x].win) mask = (winout >> 8) & 0x3f;
                else mask = winout & 0x3f;
            }
            /* the two topmost layers */
            u32 c1 = backdrop, c2 = backdrop; int l1 = 5, l2 = 5, semi = 0;
#define PUSH(col, layer) do { if (l1 == 5) { c1 = (col); l1 = (layer); } else if (l2 == 5) { c2 = (col); l2 = (layer); } } while (0)
            for (int p = 0; p < 4 && l2 == 5; p++) {
                if ((mask & 16) && ob[x].col != TRANSP && ob[x].prio == p) { if (l1 == 5) semi = ob[x].semi; PUSH(ob[x].col, 4); }
                for (int b = 0; b < 4; b++)
                    if (on[b] && prio[b] == p && (mask & (1 << b)) && bgl[b][x] != TRANSP) PUSH(bgl[b][x], b);
            }
#undef PUSH
            u16 out = (u16)c1;
            const int t1 = (bld >> l1) & 1, t2 = (bld >> (8 + l2)) & 1;
            if (semi && t2 && (mask & 32)) out = blend_alpha((u16)c1, (u16)c2, eva, evb);
            else if (mask & 32) {
                if (bmode == 1 && t1 && t2) out = blend_alpha((u16)c1, (u16)c2, eva, evb);
                else if (bmode == 2 && t1) out = brighten((u16)c1, ey);
                else if (bmode == 3 && t1) out = darken((u16)c1, ey);
            }
            dst[x] = out;
        }
    }
affine_step:
    for (int b = 0; b < 2; b++) { c->bgx[b] += (s16)io16(c, 0x22 + 16 * b); c->bgy[b] += (s16)io16(c, 0x26 + 16 * b); }
}
