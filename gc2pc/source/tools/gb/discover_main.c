/* gc2pc Game Boy / Game Boy Color converter, step 1 (T99z85): discovery.  Runs the game in the convert-time interpreter
 * (runtime/gb/gb_interp.c) for a few minutes of its time with scripted buttons, from the player's BIOS on, and writes down:
 *   E <bank> <addr>          every place execution went that the next instruction would not have been (jumps, calls, returns,
 *                            interrupts): bank = the ROM bank (ffff = the BIOS, 10000 = RAM)
 *   R <addr> <hex bytes>     the bytes of code that ran from RAM (each different content once)
 *   Q <addr> <hex bytes>     T99z88 gc2pc_gbramsweep (GC2PC_NO_GBRAMSWEEP=1: off): the RAM around such code (64 bytes before, 192
 *                            after), so the translator also finds the code next to it that the game jumps into later (Donkey Kong
 *                            Land copies a whole buffer of code from the cartridge and enters it at many places)
 * The translator (gbrecomp.py) finds most code by reading the cartridge; this adds the code that is only reached through
 * pointers or that the game copies into RAM.  This program is never part of a converted game.
 * usage: gb_discover bios.bin game.gb [game.sav] out.txt [frames] */
#include "../../runtime/gb/gb_interp.h"
#include <stdio.h>
#include <stdlib.h>

static u8* load(const char* p, u32* n) {
    FILE* f = fopen(p, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    u8* b = malloc(sz ? sz : 1); if (fread(b, 1, sz, f) != (size_t)sz) { fclose(f); return NULL; } fclose(f); *n = (u32)sz; return b;
}
/* instruction lengths */
static int op_len(u8 op) {
    static const u8 k[256] = {
        1,3,1,1,1,1,2,1,3,1,1,1,1,1,2,1, 2,3,1,1,1,1,2,1,2,1,1,1,1,1,2,1, 2,3,1,1,1,1,2,1,2,1,1,1,1,1,2,1, 2,3,1,1,1,1,2,1,2,1,1,1,1,1,2,1,
        1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,
        1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,
        1,1,3,3,3,1,2,1,1,1,3,2,3,3,2,1, 1,1,3,1,3,1,2,1,1,1,3,1,3,1,2,1, 2,1,1,1,1,1,2,1,2,1,3,1,1,1,2,1, 2,1,1,1,1,1,2,1,2,1,3,1,1,1,2,1};
    return k[op];
}

/* the places seen: an open hash set of (bank << 16 | addr) */
static u64* g_set; static u32 g_mask, g_n;
static int seen_add(u64 k) {
    u32 h = (u32)((k * 0x9e3779b97f4a7c15ull) >> 40) & g_mask;
    while (g_set[h]) { if (g_set[h] == k + 1) return 0; h = (h + 1) & g_mask; }
    g_set[h] = k + 1; g_n++;
    return 1;
}
/* RAM code contents seen: (addr, 32-bit hash of 96 bytes) */
static u64* g_rset; static u32 g_rmask;
static int ram_add(u16 a, u32 hh) {
    const u64 k = ((u64)a << 32 | hh) + 1;
    u32 h = (u32)((k * 0x9e3779b97f4a7c15ull) >> 40) & g_rmask;
    while (g_rset[h]) { if (g_rset[h] == k) return 0; h = (h + 1) & g_rmask; }
    g_rset[h] = k; return 1;
}

static u32 script_keys(int pass, int fr) {   /* the same three scripts as the Game Boy Advance discovery */
    const int t = fr % 600;
    if (pass == 0) { if (t >= 300 && t < 306) return 8; if (t >= 450 && t < 456) return 1; return 0; }
    if (pass == 1) { if ((fr / 30) % 7 == 0) return 1; if ((fr / 45) % 5 == 1) return 0x10; if ((fr / 60) % 6 == 2) return 0x40;
                     if (t >= 500 && t < 506) return 8; if ((fr / 90) % 4 == 3) return 0x20; return (fr / 20) % 9 == 4 ? 2 : 0; }
    if (t >= 580) return 8;
    return 0x10 | (((fr / 15) & 3) == 0 ? 1 : 0) | (((fr / 200) & 1) ? 0x80 : 0);
}

static FILE* g_out;
static void note(Gb* g) {
    const u32 bank = gb_code_bank(g, g->pc);
    const u64 key = (u64)bank << 16 | g->pc;
    if (!seen_add(key)) {
        if (bank != 0x10000) return;
    } else if (bank != 0x10000) { fprintf(g_out, "E %x %04x\n", bank, g->pc); return; }
    /* RAM: the bytes of the block that starts here (as the translator cuts blocks), at most 96 */
    u8 b[96]; int n = 0, ei = 0, insns = 0;
    for (;;) {
        const u32 a = (u32)g->pc + (u32)n; if (a > 0xfffe || (a >= 0xe000 && a < 0xff80)) break;
        const u8 op = gb_code(g, (u16)a); const int len = op_len(op);
        if (n + len > 96 || !gb_op_valid(op)) break;
        for (int k = 0; k < len; k++) b[n + k] = gb_code(g, (u16)(a + (u32)k));
        n += len; insns++;
        if (ei || insns >= 160) break;
        if (op == 0x18 || op == 0xc3 || op == 0xe9 || op == 0xc9 || op == 0xd9 || op == 0xcd || op == 0x76 || op == 0x10 || (op & 0xc7) == 0xc7) break;
        if (op == 0xfb) ei = 1;
    }
    if (!n) return;
    u32 hh = 2166136261u; for (int i = 0; i < n; i++) hh = (hh ^ b[i]) * 16777619u;
    if (!ram_add(g->pc, hh)) return;
    fprintf(g_out, "R %04x ", g->pc); for (int i = 0; i < n; i++) fprintf(g_out, "%02x", b[i]); fputc('\n', g_out);
    /* T99z88: the RAM around it (WRAM C000-DFFF or HRAM FF80-FFFE), each different content at most 8 times per place */
    static int sweep = -1; if (sweep < 0) { const char* e = getenv("GC2PC_NO_GBRAMSWEEP"); sweep = !(e && *e == '1'); }
    static int nq = 0; static u8 perpc[0x10000];
    if (!sweep || nq >= 4000 || perpc[g->pc] >= 8) return;
    const u32 lo = g->pc >= 0xff80 ? 0xff80u : 0xc000u, hi = g->pc >= 0xff80 ? 0xffffu : 0xe000u;
    const u32 q0 = (u32)g->pc >= lo + 64 ? (u32)g->pc - 64 : lo, q1 = (u32)g->pc + 192 < hi ? (u32)g->pc + 192 : hi;
    u8 w[256]; u32 wh = 2166136261u;
    for (u32 x = q0; x < q1; x++) { w[x - q0] = gb_code(g, (u16)x); wh = (wh ^ w[x - q0]) * 16777619u; }
    if (!ram_add((u16)q0, wh ^ 0x51u)) return;
    perpc[g->pc]++; nq++;
    fprintf(g_out, "Q %04x ", q0); for (u32 x = q0; x < q1; x++) fprintf(g_out, "%02x", w[x - q0]); fputc('\n', g_out);
}

int main(int argc, char** argv) {
    if (argc < 4) { fprintf(stderr, "usage: gb_discover bios.bin game.gb [game.sav] out.txt [frames]\n"); return 1; }
    u32 bn = 0, rn = 0, sn = 0;
    u8* bios = load(argv[1], &bn); u8* rom = load(argv[2], &rn);
    if (!bios || (bn != 0x100 && bn != 0x900) || !rom) { fprintf(stderr, "gb_discover: cannot read the BIOS or the ROM\n"); return 2; }
    const int has_sav = argc >= 5 && strstr(argv[3], ".sav");
    const char* outp = has_sav ? argv[4] : argv[3];
    const int frames = argc > (has_sav ? 5 : 4) ? atoi(argv[has_sav ? 5 : 4]) : 7200;
    u8* sav = has_sav ? load(argv[3], &sn) : NULL;
    g_out = fopen(outp, "w"); if (!g_out) { perror(outp); return 3; }
    g_mask = (1u << 22) - 1; g_set = calloc((size_t)g_mask + 1, 8);
    g_rmask = (1u << 16) - 1; g_rset = calloc((size_t)g_rmask + 1, 8);
    static Gb g;
    const int passes = sav && sn ? 6 : 3;
    for (int pass = 0; pass < passes; pass++) {
        const int ir = gb_init(&g, bios, bn, rom, rn);
        if (ir == -2) {   /* T99z88 gc2pc_gbmbc7 */
            fprintf(stderr, "gb_discover: this cartridge uses a chip gc2pc cannot convert yet (cartridge type %02x)\n", rom[0x147]); return 5; }
        if (ir) { fprintf(stderr, "gb_discover: not a Game Boy cartridge\n"); return 4; }
        if (pass < 3 && sav && sn) memcpy(g.cram, sav, sn < g.cram_size ? sn : g.cram_size);
        g.no_render = 1;
        note(&g);
        u64 fr = 0; int locked = 0;
        /* T99z88 gc2pc_gbstuck (off: GC2PC_NO_GBSTUCK=1): frames are only counted while the screen is on, so a game that turns
         * the screen off and stops (or waits for something that never comes) never ended the pass.  A pass also ends after
         * twice its frames' worth of the game's own time. */
        const char* ns = getenv("GC2PC_NO_GBSTUCK");
        const s64 tmax = (ns && *ns == '1') ? -1 : (s64)frames * GB_FRAME_DOTS * 2;
        int timed_out = 0;
        while ((int)g.frames < frames && !locked) {
            if (tmax > 0 && g.cycles > tmax) { timed_out = 1; break; }
            if (g.frames != fr) { fr = g.frames; gb_set_keys(&g, script_keys(pass % 3, (int)fr)); }
            gb_events(&g);
            const u16 pc0 = g.pc;
            if (!g.ei_delay && gb_irq(&g)) note(&g);
            if (g.halted) { gb_halt_skip(&g); if (g.halted) continue; if (!g.ei_delay && gb_irq(&g)) note(&g); }
            const u16 at = g.pc; const u8 op = gb_code(&g, at); (void)pc0;
            if (gb_step(&g) < 0) { fprintf(stderr, "gb_discover: pass %d: the CPU locked up at %04x (bank %x)\n", pass + 1, at, gb_code_bank(&g, at)); locked = 1; break; }
            if (g.pc != (u16)(at + op_len(op)) || op == 0xcd || (op & 0xc7) == 0xc4 || (op & 0xc7) == 0xc7) note(&g);
            if (op == 0xcd || (op & 0xc7) == 0xc4 || (op & 0xc7) == 0xc7) {   /* a call: the return address is a block start too */
                const u16 ret = (u16)(at + op_len(op)); const u32 bank = gb_code_bank(&g, at);
                if (seen_add((u64)bank << 16 | ret) && bank != 0x10000) fprintf(g_out, "E %x %04x\n", bank, ret);
            }
        }
        if (timed_out) fprintf(stderr, "gb_discover: pass %d: T99z88: the game's time ran out after %d frames (screen off or stopped at %04x, bank %x)\n",
                               pass + 1, (int)g.frames, g.pc, gb_code_bank(&g, g.pc));
        fprintf(stderr, "gb_discover: pass %d%s: %d frames, %u places\n", pass + 1, pass >= 3 ? " (empty save)" : "", (int)g.frames, g_n);
    }
    fclose(g_out);
    return 0;
}
