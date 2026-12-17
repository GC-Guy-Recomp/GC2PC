/* gc2pc Game Boy / Game Boy Color (T99z85): a converted GB / GBC game as a library with the same interface as a converted Game
 * Boy Advance game (runtime/gba/gba_api.h), so the Game Boy Player loads it the same way.  As in a real Game Boy Player the
 * game runs on the Game Boy Advance's Game Boy CPU: its 160 x 144 picture sits in the middle of the 240 x 160 screen (black
 * around it), its clock is a quarter of the Game Boy Advance's (4 GBA cycles = 1 dot).
 * bios: the Game Boy Color BIOS (2304 bytes; the Game Boy Player's own start) or, for the original green look, the Game Boy
 * BIOS (256 bytes).  It must be one the game was converted with.  The battery save: the cartridge RAM, and for a clock
 * cartridge (MBC3) the 48 clock bytes other programs (VisualBoyAdvance, mGBA) put after it; while the game is off the clock
 * moves on by the real time that passed, as the cartridge's battery-powered clock does. */
#define GC2PC_GBA_BUILD
#include "../gba/gba_api.h"
#include "gb_xlat.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

extern const char gb_conv_title[];
extern const unsigned gb_conv_rom_size, gb_conv_rom_sum;
extern const unsigned gb_conv_boot_size[2], gb_conv_boot_sum[2];

struct Gc2pcGba { Gb g; u8* boot; u8* rom; u16 shown[240 * 160]; u32 nframes; s64 rem; s64 until; u8 savebuf[0x20000 + 48]; };   /* T99z89: until */
static char g_err[256];

static u32 sum32(const u8* p, u32 n) {
    u32 t[256]; for (u32 i = 0; i < 256; i++) { u32 c = i; for (int k = 0; k < 8; k++) c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1; t[i] = c; }
    u32 h = 0xffffffffu; for (u32 i = 0; i < n; i++) h = t[(h ^ p[i]) & 0xff] ^ (h >> 8);
    return h ^ 0xffffffffu;
}
static void on_frame(Gb* g) {
    Gc2pcGba* x = (Gc2pcGba*)g->user;
    for (int y = 0; y < GB_H; y++) memcpy(x->shown + (y + 8) * 240 + 40, g->frame + y * GB_W, GB_W * 2);
    x->nframes++;
}
static u32 rd32(const u8* p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static void wr32(u8* p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }

int gc2pc_gba_version(void) { return GC2PC_GBA_API_VERSION; }
const char* gc2pc_gba_title(void) { return gb_conv_title; }
const char* gc2pc_gba_error(void) { return g_err; }

Gc2pcGba* gc2pc_gba_open(const uint8_t* bios, uint32_t bios_n, const uint8_t* rom, uint32_t rom_n, const uint8_t* save, uint32_t save_n) {
    g_err[0] = 0;
    int ok_boot = 0; const u32 bs = bios ? sum32(bios, bios_n) : 0;
    for (int i = 0; i < 2; i++) if (gb_conv_boot_size[i] && bios_n == gb_conv_boot_size[i] && bs == gb_conv_boot_sum[i]) ok_boot = 1;
    if (!ok_boot) { snprintf(g_err, sizeof g_err, "this BIOS file (%u bytes) is not one \"%s\" was converted with: convert it again", bios_n, gb_conv_title); return NULL; }
    if (!rom || rom_n != gb_conv_rom_size || sum32(rom, rom_n) != gb_conv_rom_sum) {
        snprintf(g_err, sizeof g_err, "this is not the cartridge image \"%s\" was converted from", gb_conv_title); return NULL; }
    Gc2pcGba* x = calloc(1, sizeof *x);
    if (!x) { snprintf(g_err, sizeof g_err, "out of memory"); return NULL; }
    x->boot = malloc(bios_n); x->rom = malloc(rom_n);
    memcpy(x->boot, bios, bios_n); memcpy(x->rom, rom, rom_n);
    { const int ir = gb_init(&x->g, x->boot, bios_n, x->rom, rom_n);   /* T99z88: -2 = a cartridge chip not modelled */
      if (ir) { if (ir == -2) snprintf(g_err, sizeof g_err, "this cartridge's chip is not supported (type %02x)", rom_n > 0x147 ? rom[0x147] : 0);
                else snprintf(g_err, sizeof g_err, "not a Game Boy cartridge");
                free(x->boot); free(x->rom); free(x); return NULL; } }
    Gb* g = &x->g;
    if (save && save_n) {
        memcpy(g->cram, save, save_n < g->cram_size ? save_n : g->cram_size);
        if (g->has_rtc && save_n >= g->cram_size + 44) {   /* the clock bytes: now (5), latched (5), then the time they were saved */
            const u8* t = save + g->cram_size;
            for (int i = 0; i < 5; i++) { g->rtc[i] = (u8)rd32(t + 4 * i); g->rtc_latched[i] = (u8)rd32(t + 20 + 4 * i); }
            u64 then = rd32(t + 40); if (save_n >= g->cram_size + 48) then |= (u64)rd32(t + 44) << 32;
            const u64 now = (u64)time(NULL);
            if (then && now > then && now - then < 100ull * 365 * 86400) { g->rtc_sub = 0; g->rtc_last_dot = 0; g->cycles = 0;
                g->cycles = (s64)(now - then) * GB_CLOCK; gb_rtc_advance(g); g->cycles = 0; g->rtc_last_dot = 0; }
        }
    }
    g->user = x; g->on_frame = on_frame;
    x->until = g->cycles;   /* T99z89 */
    gb_xlat_init();
    return x;
}
void gc2pc_gba_keys(Gc2pcGba* x, uint32_t pressed) { gb_set_keys(&x->g, pressed & 0xff); }
int gc2pc_gba_run(Gc2pcGba* x, int32_t cycles) {   /* cycles of the Game Boy Advance's clock: 4 per dot */
    if (gb_xlat_missing() != 0xffffffffu) return -1;
    x->rem += cycles;
    const s64 dots = x->rem / 4; x->rem -= dots * 4;
    /* T99z89 gc2pc_gbpace: the game's own clock is given time on one running total, so a step that ran past the end of its time
     * (a block can't stop half-way) is taken off the next step instead of being added to the game's speed */
    const char* np = getenv("GC2PC_NO_GBPACE");
    if (np && *np == '1') return gb_xlat_run(&x->g, x->g.cycles + dots) < 0 ? -1 : 0;
    if (x->until < x->g.cycles - 4194304) x->until = x->g.cycles - 4194304;   /* never more than a second behind */
    x->until += dots;
    return x->g.cycles >= x->until ? 0 : (gb_xlat_run(&x->g, x->until) < 0 ? -1 : 0);
}
const uint16_t* gc2pc_gba_picture(Gc2pcGba* x, uint32_t* frames) { if (frames) *frames = x->nframes; return x->shown; }
int gc2pc_gba_sound(Gc2pcGba* x, int16_t* out, int max_pairs) { return gb_apu_take(&x->g, out, max_pairs); }
const uint8_t* gc2pc_gba_save(Gc2pcGba* x, uint32_t* size, int* changed) {
    Gb* g = &x->g;
    if (!g->has_battery) { if (size) *size = 0; if (changed) *changed = 0; return x->savebuf; }
    memcpy(x->savebuf, g->cram, g->cram_size);
    u32 n = g->cram_size;
    if (g->has_rtc) {
        gb_rtc_advance(g);
        u8* t = x->savebuf + n;
        for (int i = 0; i < 5; i++) { wr32(t + 4 * i, g->rtc[i]); wr32(t + 20 + 4 * i, g->rtc_latched[i]); }
        const u64 now = (u64)time(NULL); wr32(t + 40, (u32)now); wr32(t + 44, (u32)(now >> 32));
        n += 48;
    }
    if (size) *size = n;
    if (changed) { *changed = g->cram_dirty; g->cram_dirty = 0; }
    return x->savebuf;
}
int gc2pc_gba_learn(Gc2pcGba* x, char* out, int cap) { return x ? gb_xlat_learn(&x->g, out, cap) : 0; }
void gc2pc_gba_close(Gc2pcGba* x) { if (!x) return; free(x->boot); free(x->rom); free(x); }
