/* gc2pc GBA (T99z72): the library interface of a converted game (gba_api.h) over the hardware model and the translated code. */
#define GC2PC_GBA_BUILD
#include "gba_api.h"
#include "gba_xlat.h"
#include <stdio.h>
#include <stdlib.h>

extern const char gba_conv_title[];        /* gba_table.c (generated): the header title */
extern const unsigned gba_conv_rom_size;   /* the ROM the code was translated from: size and checksum */
extern const unsigned gba_conv_rom_sum;

struct Gc2pcGba { Gba c; u8* bios; u8* rom; u16 shown[GBA_W * GBA_H]; u32 nframes; };
static char g_err[256];

static u32 sum32(const u8* p, u32 n) {   /* CRC-32 (the converter writes zlib.crc32 of the ROM) */
    u32 t[256]; for (u32 i = 0; i < 256; i++) { u32 c = i; for (int k = 0; k < 8; k++) c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1; t[i] = c; }
    u32 h = 0xffffffffu; for (u32 i = 0; i < n; i++) h = t[(h ^ p[i]) & 0xff] ^ (h >> 8);
    return h ^ 0xffffffffu;
}
static void on_line(Gba* c, int line) {
    if (line != GBA_H - 1) return;
    Gc2pcGba* g = (Gc2pcGba*)c->user;
    memcpy(g->shown, c->frame, sizeof g->shown); g->nframes++;
}

int gc2pc_gba_version(void) { return GC2PC_GBA_API_VERSION; }
const char* gc2pc_gba_title(void) { return gba_conv_title; }
const char* gc2pc_gba_error(void) { return g_err; }

Gc2pcGba* gc2pc_gba_open(const uint8_t* bios, uint32_t bios_n, const uint8_t* rom, uint32_t rom_n, const uint8_t* save, uint32_t save_n) {
    g_err[0] = 0;
    if (!bios || bios_n != 0x4000) { snprintf(g_err, sizeof g_err, "the GBA BIOS file must be 16384 bytes (got %u)", bios_n); return NULL; }
    if (!rom || rom_n != gba_conv_rom_size || sum32(rom, rom_n) != gba_conv_rom_sum) {
        snprintf(g_err, sizeof g_err, "this is not the cartridge image \"%s\" was converted from", gba_conv_title); return NULL; }
    Gc2pcGba* g = calloc(1, sizeof *g);
    if (!g) { snprintf(g_err, sizeof g_err, "out of memory"); return NULL; }
    g->bios = malloc(bios_n); g->rom = malloc(rom_n);
    memcpy(g->bios, bios, bios_n); memcpy(g->rom, rom, rom_n);
    gba_init(&g->c, g->bios, g->rom, rom_n);
    if (save && save_n) memcpy(g->c.save, save, save_n < sizeof g->c.save ? save_n : sizeof g->c.save);
    gba_reset(&g->c, 0);
    g->c.user = g; g->c.on_line = on_line;
    gba_xlat_init();
    return g;
}
void gc2pc_gba_keys(Gc2pcGba* g, uint32_t pressed) { gba_set_keys(&g->c, pressed & 0x3ff); }
int gc2pc_gba_run(Gc2pcGba* g, int32_t cycles) {
    if (g->c.stopped && gba_xlat_missing(NULL) != 0xffffffffu) return -1;
    return gba_xlat_run(&g->c, g->c.cycles + cycles, 0) < 0 ? -1 : 0;
}
const uint16_t* gc2pc_gba_picture(Gc2pcGba* g, uint32_t* frames) { if (frames) *frames = g->nframes; return g->shown; }
int gc2pc_gba_sound(Gc2pcGba* g, int16_t* out, int max_pairs) { gba_apu_run(&g->c); return gba_apu_take(&g->c, out, max_pairs); }
const uint8_t* gc2pc_gba_save(Gc2pcGba* g, uint32_t* size, int* changed) {
    if (size) *size = g->c.save_size;
    if (changed) { *changed = g->c.save_dirty; g->c.save_dirty = 0; }
    return g->c.save;
}
int gc2pc_gba_learn(Gc2pcGba* g, char* out, int cap) { return g ? gba_xlat_learn(&g->c, out, cap) : 0; }
void gc2pc_gba_close(Gc2pcGba* g) { if (!g) return; free(g->bios); free(g->rom); free(g); }
