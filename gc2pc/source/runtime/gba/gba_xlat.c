/* gc2pc GBA: running the translated code (T99z72).  Each block is a C function; this finds the block for the CPU's next
 * address, handles interrupts, halts and the hardware events between blocks.  Code that runs from RAM is used only while the
 * RAM still holds the bytes it was translated from (checked again after any write to those RAM pages). */
#include "gba_xlat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static GbaBlock* g_hash; static u32 g_hmask;
/* T99z101 gc2pc_gbaanyram (GC2PC_NO_GBAANYRAM=1: only at the address each block was translated at): code that runs from RAM is
 * found by its bytes.  The game may copy the same routine to another place than the conversion saw (Crash Bandicoot - The Huge
 * Adventure copies one to six different places in its fast RAM): the RAM blocks are position-independent, so a block whose
 * bytes are at the CPU's address now is used wherever it was translated.  The blocks are indexed by their first halfword; a
 * match is remembered per address with the write generations of its RAM pages, so it is checked again only after a write. */
typedef struct { u32 key; int first, n; } RamSlot;      /* the RAM blocks starting with one halfword (and mode) */
static RamSlot* g_ram; static u32 g_rmask; static int* g_ram_order;
typedef struct { u32 key, gen; int idx; } RamCache;     /* address | Thumb -> block, valid while its pages' generations match */
static RamCache g_cache[8192];
static int g_anyram = -1;
static u32 g_missing_pc = 0xffffffff; static int g_missing_thumb;

static u32 hash32(u32 k) { k ^= k >> 16; k *= 0x7feb352d; k ^= k >> 15; k *= 0x846ca68b; k ^= k >> 16; return k; }
static u32 first16(const GbaRamBlock* b) { return (u32)b->code[0] | (u32)(b->len > 1 ? b->code[1] : 0) << 8 | (u32)b->thumb << 16; }
static int cmp_first(const void* x, const void* y) {
    const u32 a = first16(&gba_ram_blocks[*(const int*)x]), b = first16(&gba_ram_blocks[*(const int*)y]);
    return a < b ? -1 : a > b ? 1 : *(const int*)x - *(const int*)y;
}

void gba_xlat_init(void) {
    for (int i = 0; i < 8192; i++) { g_cache[i].key = 0; g_cache[i].idx = -1; }   /* a new start: nothing remembered */
    g_missing_pc = 0xffffffffu;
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
    g_ram_order = calloc((size_t)gba_ram_block_count + 1, sizeof *g_ram_order);
    for (int i = 0; i < gba_ram_block_count; i++) g_ram_order[i] = i;
    qsort(g_ram_order, (size_t)gba_ram_block_count, sizeof *g_ram_order, cmp_first);
    for (int k = 0; k < gba_ram_block_count; k++) {
        const u32 key = first16(&gba_ram_blocks[g_ram_order[k]]);
        u32 h = hash32(key) & g_rmask;
        while (g_ram[h].n && g_ram[h].key != key) h = (h + 1) & g_rmask;
        if (!g_ram[h].n) { g_ram[h].key = key; g_ram[h].first = k; }
        g_ram[h].n++;
    }
    if (g_anyram < 0) { const char* e = getenv("GC2PC_NO_GBAANYRAM"); g_anyram = !(e && *e == '1'); }
}

/* the RAM at [pc, pc + len) (NULL when it is not all in one RAM), and the write generations of its pages */
static const u8* ram_at(Gba* c, u32 pc, u32 len, u32* gen) {
    const int iw = (pc >> 24) == 3;
    const u32 mask = iw ? 0x7fff : 0x3ffff;
    const u32 o = pc & mask;
    if (len == 0 || o + len > mask + 1) return NULL;
    if (gen) {
        const u32* gp = iw ? c->iwram_gen : c->ewram_gen;
        u32 g = 1; for (u32 p = o >> 8; p <= (o + len - 1) >> 8; p++) g = g * 31 + gp[p] + 1;
        *gen = g;
    }
    return (iw ? c->iwram : c->ewram) + o;
}

static GbaBlockFn ram_lookup(Gba* c, u32 pc, int thumb) {
    const u32 key = pc | (u32)(thumb & 1);
    RamCache* slot = &g_cache[hash32(key) & 8191];
    u32 g;
    if (slot->key == key && slot->idx >= 0) {
        const GbaRamBlock* b = &gba_ram_blocks[slot->idx];
        const u8* p = ram_at(c, pc, (u32)b->len, &g);
        if (p && g == slot->gen && p[0] == b->code[0] && p[b->len - 1] == b->code[b->len - 1]) return b->fn;
    }
    const u8* m = ram_at(c, pc, 2, NULL);
    if (!m) return NULL;
    const u32 k16 = (u32)m[0] | (u32)m[1] << 8 | (u32)(thumb & 1) << 16;
    u32 h = hash32(k16) & g_rmask;
    while (g_ram[h].n && g_ram[h].key != k16) h = (h + 1) & g_rmask;
    if (!g_ram[h].n) return NULL;
    /* the longest block whose bytes are here now */
    int best = -1;
    for (int k = g_ram[h].first; k < g_ram[h].first + g_ram[h].n; k++) {
        const int i = g_ram_order[k];
        const GbaRamBlock* b = &gba_ram_blocks[i];
        if (best >= 0 && b->len <= gba_ram_blocks[best].len) continue;
        if (!g_anyram && b->addr != pc) continue;
        if (b->align4 && ((pc - b->addr) & 3)) continue;
        const u8* p = ram_at(c, pc, (u32)b->len, NULL);
        if (p && memcmp(p, b->code, (size_t)b->len) == 0) best = i;
    }
    if (best < 0) return NULL;
    ram_at(c, pc, (u32)gba_ram_blocks[best].len, &g);
    slot->key = key; slot->gen = g; slot->idx = best;
    return gba_ram_blocks[best].fn;
}

GbaBlockFn gba_xlat_lookup(Gba* c, u32 pc, int thumb) {
    const u32 r = pc >> 24;
    if (r == 2 || r == 3) return ram_lookup(c, pc, thumb);
    const u32 key = pc | (u32)(thumb & 1);
    u32 h = hash32(key) & g_hmask;
    while (g_hash[h].fn) { if (g_hash[h].key == key) return g_hash[h].fn; h = (h + 1) & g_hmask; }
    return NULL;
}

/* T99z101 gc2pc_gbalearn: where the game stopped, for the next conversion (Installer.ps1 reads learned.txt in the cartridge's
 * folder with the discovery trace).  Code in the cartridge or the BIOS: its address ("J").  Code in RAM: its address and the
 * RAM around it ("L mode entry base bytes"), so the converter can translate it and what it branches to there. */
int gba_xlat_learn(Gba* c, char* out, int cap) {
    if (g_missing_pc == 0xffffffffu || cap < 64) return 0;
    const u32 pc = g_missing_pc; const char md = g_missing_thumb ? 'T' : 'A';
    const u32 r = pc >> 24;
    if (r != 2 && r != 3) return snprintf(out, (size_t)cap, "J %c %08x\n", md, pc);
    const u32 lo = r == 3 ? 0x03000000u : 0x02000000u, size = r == 3 ? 0x8000u : 0x40000u;
    const u32 at = lo + (pc & (size - 1));
    u32 base = at >= lo + 0x800 ? at - 0x800 : lo; base &= ~3u;
    u32 end = at + 0x1800 < lo + size ? at + 0x1800 : lo + size;
    if ((int)((end - base) * 2 + 64) > cap) end = base + (u32)(cap - 64) / 2;
    int n = snprintf(out, (size_t)cap, "L %c %08x %08x ", md, at, base);
    const u8* m = (r == 3 ? c->iwram : c->ewram) + (base - lo);
    static const char hx[] = "0123456789abcdef";
    for (u32 i = 0; i < end - base && n + 3 < cap; i++) { out[n++] = hx[m[i] >> 4]; out[n++] = hx[m[i] & 15]; }
    out[n++] = '\n'; out[n] = 0;
    return n;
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
        c->xb = pc;
        fn(c);
    }
    return 0;
}
