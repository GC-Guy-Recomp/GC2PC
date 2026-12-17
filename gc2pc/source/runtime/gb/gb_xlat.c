/* gc2pc Game Boy / Game Boy Color: running the translated code (T99z85).  Each block is a C function; this finds the block for
 * the CPU's next address in the code that is mapped (BIOS, ROM bank 0, the switched-in bank, or RAM), and handles interrupts,
 * halts and the hardware's events between blocks.  Code that runs from RAM is used only while RAM still holds the bytes it was
 * translated from (checked again after a write to its 64-byte pages): its instruction bytes; the operands are read as it runs.
 * T99z88 gc2pc_gbramany (GC2PC_NO_GBRAMANY=1: off): RAM code is translated position-independent (gbrecomp.py), so when no block
 * was found at this address, a block found at another address is used when the same instruction bytes are here now (Donkey Kong
 * Land builds code at changing places in a RAM buffer). */
#include "gb_xlat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static GbBlock* g_hash; static u32 g_hmask;
static u32* g_ram_gen;                  /* per RAM block: the generations of its pages when it last matched (0 = unchecked) */
static u32 g_missing = 0xffffffffu, g_missing_bank;
static int g_ramany = -1;

static u32 hash32(u32 k) { k ^= k >> 16; k *= 0x7feb352d; k ^= k >> 15; k *= 0x846ca68b; k ^= k >> 16; return k; }

void gb_xlat_init(void) {
    g_missing = 0xffffffffu;   /* T99z101: a new start (the Game Boy was switched off and on again) runs again */
    if (g_hash) { memset(g_ram_gen, 0, ((size_t)gb_ram_block_count + 1) * sizeof *g_ram_gen); return; }
    u32 n = 1; while (n < (u32)gb_block_count * 2 + 16) n <<= 1;
    g_hash = calloc(n, sizeof *g_hash); g_hmask = n - 1;
    for (int i = 0; i < gb_block_count; i++) {
        u32 h = hash32(gb_blocks[i].key) & g_hmask;
        while (g_hash[h].fn) h = (h + 1) & g_hmask;
        g_hash[h] = gb_blocks[i];
    }
    g_ram_gen = calloc((size_t)gb_ram_block_count + 1, sizeof *g_ram_gen);
}

static u32 page_gen(Gb* g, u16 a, u16 len) {
    u32 v = 1;
    for (u32 x = a; x < (u32)a + len; x += 64) {
        const u32 p = (x >= 0xc000 && x < 0xe000) ? (x - 0xc000) >> 6 : 0x2000 / 64;
        v = v * 31 + g->ram_gen[p] + 1;
    }
    return v + (u32)g->wbank * 7919u;
}
static int ram_matches(Gb* g, int i) {
    const GbRamBlock* b = &gb_ram_blocks[i];
    const u32 gen = page_gen(g, b->addr, b->len);
    if (g_ram_gen[i] == gen) return 1;
    for (u32 k = 0; k < b->len; k++) if ((gb_code(g, (u16)(b->addr + k)) & b->mask[k]) != b->code[k]) return 0;
    g_ram_gen[i] = gen;
    return 1;
}

GbBlockFn gb_xlat_lookup(Gb* g) {
    const u32 bank = gb_code_bank(g, g->pc);
    if (bank == 0x10000u) {   /* RAM: the longest block whose bytes are there now */
        int best = -1;
        for (int i = 0; i < gb_ram_block_count; i++)
            if (gb_ram_blocks[i].addr == g->pc && (best < 0 || gb_ram_blocks[i].len > gb_ram_blocks[best].len) && ram_matches(g, i)) best = i;
        if (best >= 0) return gb_ram_blocks[best].fn;
        if (g_ramany < 0) { const char* e = getenv("GC2PC_NO_GBRAMANY"); g_ramany = !(e && *e == '1'); }
        if (!g_ramany) return NULL;
        const u8 op0 = gb_code(g, g->pc);   /* T99z88: the same instruction bytes found at another address */
        for (int i = 0; i < gb_ram_block_count; i++) {
            const GbRamBlock* b = &gb_ram_blocks[i];
            if (b->code[0] != op0 || (best >= 0 && b->len <= gb_ram_blocks[best].len) || (u32)g->pc + b->len > 0x10000u) continue;
            u32 k = 1; while (k < b->len && (gb_code(g, (u16)(g->pc + k)) & b->mask[k]) == b->code[k]) k++;
            if (k == b->len) best = i;
        }
        return best >= 0 ? gb_ram_blocks[best].fn : NULL;
    }
    const u32 key = bank << 16 | g->pc;
    u32 h = hash32(key) & g_hmask;
    while (g_hash[h].fn) { if (g_hash[h].key == key) return g_hash[h].fn; h = (h + 1) & g_hmask; }
    return NULL;
}
u32 gb_xlat_missing(void) { return g_missing; }

/* T99z101 gc2pc_gbalearn: where the game stopped, for the next conversion (learned.txt in the cartridge's folder, read by
 * Installer.ps1 with the discovery trace, in the trace's own lines): code in the cartridge or the BIOS: "E bank address"; code
 * in RAM: "R address bytes" (from there) and "Q start bytes" (the RAM around it, which the converter searches for more code). */
int gb_xlat_learn(Gb* g, char* out, int cap) {
    if (g_missing == 0xffffffffu || cap < 2048) return 0;
    const u32 bank = g_missing_bank, pc = g_missing & 0xffff;
    if (bank < 0x10000u) return snprintf(out, (size_t)cap, "E %x %04x\n", bank, pc);
    u32 lo = 0x8000, hi = 0xa000;
    if (pc >= 0xff80) { lo = 0xff80; hi = 0xffff; } else if (pc >= 0xc000 && pc < 0xe000) { lo = 0xc000; hi = 0xe000; }
    else if (pc >= 0xa000 && pc < 0xc000) { lo = 0xa000; hi = 0xc000; }
    static const char hx[] = "0123456789abcdef";
    int n = snprintf(out, (size_t)cap, "R %04x ", pc);
    for (u32 a = pc; a < hi && a < pc + 96 && n + 4 < cap; a++) { const u8 b = gb_code(g, (u16)a); out[n++] = hx[b >> 4]; out[n++] = hx[b & 15]; }
    out[n++] = '\n';
    const u32 q0 = pc >= lo + 512 ? pc - 512 : lo, q1 = pc + 1024 < hi ? pc + 1024 : hi;
    n += snprintf(out + n, (size_t)(cap - n), "Q %04x ", q0);
    for (u32 a = q0; a < q1 && n + 4 < cap; a++) { const u8 b = gb_code(g, (u16)a); out[n++] = hx[b >> 4]; out[n++] = hx[b & 15]; }
    out[n++] = '\n'; out[n] = 0;
    return n;
}

/* T99z89 gc2pc_gbpace (GC2PC_NO_GBPACE=1: off): a halted CPU skips ahead only to the end of the time it was given.  gb_halt_skip
 * skipped up to 4096 events (up to about 0.4 s of the game's time) in one go, and gc2pc_gba_run counted its time from where the
 * game had got to, so the time skipped past the end was never given back: Pokemon Blue's intro and title screen (the CPU halted
 * while it waits) ran about three times too fast in the Game Boy Player. */
static int pace_on(void) { static int v = -1; if (v < 0) { const char* e = getenv("GC2PC_NO_GBPACE"); v = !(e && *e == '1'); } return v; }
int gb_xlat_run(Gb* g, s64 until) {
    while (g->cycles < until) {
        gb_events(g);
        gb_irq(g);
        if (g->halted) {
            if (pace_on()) gb_halt_skip_to(g, until); else gb_halt_skip(g);
            if (g->halted) { if (g->cycles < until) continue; break; }
            gb_irq(g);
        }
        const GbBlockFn fn = gb_xlat_lookup(g);
        if (!fn) {
            g_missing_bank = gb_code_bank(g, g->pc);   /* T99z101: kept apart (RAM is 0x10000: it does not fit above the address) */
            g_missing = g_missing_bank << 16 | g->pc;
            if (g_missing_bank >= 0x10000u) fprintf(stderr, "[gbp] T99z85: the Game Boy game reached code the conversion did not find (RAM, address %04x)\n", g->pc);
            else fprintf(stderr, "[gbp] T99z85: the Game Boy game reached code the conversion did not find (bank %x, address %04x)\n", g_missing_bank, g->pc);
            return -1;
        }
        g->brk = 0;
        fn(g);
    }
    return 0;
}
