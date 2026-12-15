/* gc2pc GBA: running the translated code (T99z72).  Each block is a C function; this finds the block for the CPU's next
 * address, handles interrupts, halts and the hardware events between blocks.  Code that runs from RAM is used only while the
 * RAM still holds the bytes it was translated from (checked again after any write to those RAM pages). */
#include "gba_xlat.h"
#include <stdio.h>
#include <stdlib.h>

static GbaBlock* g_hash; static u32 g_hmask;
typedef struct { u32 key; int first, n; } RamSlot;   /* the RAM blocks of one address (several contents possible) */
static RamSlot* g_ram; static u32 g_rmask;
static u32* g_ram_gen;                                  /* per RAM block: page generations when last checked (0 = unchecked) */
static u32 g_missing_pc = 0xffffffff; static int g_missing_thumb;

static u32 hash32(u32 k) { k ^= k >> 16; k *= 0x7feb352d; k ^= k >> 15; k *= 0x846ca68b; k ^= k >> 16; return k; }

void gba_xlat_init(void) {
    if (g_hash) return;
    u32 n = 1; while (n < (u32)gba_block_count * 2 + 16) n <<= 1;
    g_hash = calloc(n, sizeof *g_hash); g_hmask = n - 1;
    for (int i = 0; i < gba_block_count; i++) {
        u32 h = hash32(gba_blocks[i].key) & g_hmask;
        while (g_hash[h].fn) h = (h + 1) & g_hmask;
        g_hash[h] = gba_blocks[i];
    }
    n = 1; while (n < (u32)gba_ram_block_count * 2 + 16) n <<= 1;
    g_ram = calloc(n, sizeof *g_ram); g_rmask = n - 1;
    g_ram_gen = calloc((size_t)gba_ram_block_count + 1, sizeof *g_ram_gen);
    for (int i = 0; i < gba_ram_block_count; i++) {   /* the list is grouped by address in generation order; group here */
        const u32 key = gba_ram_blocks[i].addr | (u32)gba_ram_blocks[i].thumb;
        u32 h = hash32(key) & g_rmask;
        while (g_ram[h].n && g_ram[h].key != key) h = (h + 1) & g_rmask;
        if (!g_ram[h].n) { g_ram[h].key = key; g_ram[h].first = i; }
        g_ram[h].n++;
    }
}

static int ram_matches(Gba* c, int i) {
    const GbaRamBlock* b = &gba_ram_blocks[i];
    const int iw = (b->addr >> 24) == 3;
    const u32 mask = iw ? 0x7fff : 0x3ffff;
    const u32 o = b->addr & mask;
    if (o + (u32)b->len > mask + 1) return 0;
    const u32* gen = iw ? c->iwram_gen : c->ewram_gen;
    u32 g = 1; for (u32 p = o >> 8; p <= (o + b->len - 1) >> 8; p++) g = g * 31 + gen[p] + 1;
    if (g_ram_gen[i] == g) return 1;
    const u8* mem = (iw ? c->iwram : c->ewram) + o;
    if (memcmp(mem, b->code, (size_t)b->len) != 0) return 0;
    g_ram_gen[i] = g;
    return 1;
}

GbaBlockFn gba_xlat_lookup(Gba* c, u32 pc, int thumb) {
    const u32 key = pc | (u32)(thumb & 1);
    const u32 r = pc >> 24;
    if (r == 2 || r == 3) {
        u32 h = hash32(key) & g_rmask;
        while (g_ram[h].n) {
            if (g_ram[h].key == key) {
                /* the same address may have several contents: the first whose bytes are in RAM now (longest first) */
                int best = -1;
                for (int k = 0, i = g_ram[h].first; k < g_ram[h].n; i++) {
                    if ((gba_ram_blocks[i].addr | (u32)gba_ram_blocks[i].thumb) != key) continue;
                    k++;
                    if ((best < 0 || gba_ram_blocks[i].len > gba_ram_blocks[best].len) && ram_matches(c, i)) best = i;
                }
                return best >= 0 ? gba_ram_blocks[best].fn : NULL;
            }
            h = (h + 1) & g_rmask;
        }
        return NULL;
    }
    u32 h = hash32(key) & g_hmask;
    while (g_hash[h].fn) { if (g_hash[h].key == key) return g_hash[h].fn; h = (h + 1) & g_hmask; }
    return NULL;
}

u32 gba_xlat_missing(int* thumb) { if (thumb) *thumb = g_missing_thumb; return g_missing_pc; }

int gba_xlat_run(Gba* c, s64 until, int stop_at_frame) {
    while (c->cycles < until) {
        if (c->cycles >= c->next_event) gba_events(c);
        if (stop_at_frame && c->frame_done) { c->frame_done = 0; return 0; }
        if (c->stopped) return 0;
        if (c->halted) {
            if (c->ie & c->if_ & 0x3fff) c->halted = 0;
            else { gba_skip_halt(c); continue; }
        }
        if (gba_irq_pending(c)) gba_take_irq(c);
        const u32 pc = c->r[15]; const int th = gba_thumb(c);
        const GbaBlockFn fn = gba_xlat_lookup(c, pc, th);
        if (!fn) {
            g_missing_pc = pc; g_missing_thumb = th;
            fprintf(stderr, "[gba] T99z72: the game reached code that was not converted: %08x (%s)\n", pc, th ? "Thumb" : "ARM");
            c->stopped = 1;
            return -1;
        }
        c->in_bios = pc < 0x4000;
        fn(c);
    }
    return 0;
}
