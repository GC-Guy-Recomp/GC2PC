/* gc2pc GBA discovery (T99z72): CONVERT TIME ONLY.  Runs BIOS + ROM in the interpreter for a while with scripted buttons and
 * writes what the translator cannot find by reading the code: the targets of indirect jumps, and code that runs from RAM (with
 * the bytes it had).  usage: gba_discover bios.bin game.gba [game.sav] out.txt [frames] */
#include "../../runtime/gba/gba.h"
#include "../../runtime/gba/gba_interp.h"
#include <stdio.h>
#include <stdlib.h>

struct GbaTrace {
    u32* keys; size_t n, cap;               /* hash set: addr | thumb << 0 (addresses are even) */
    FILE* out; u64 ram_hashes[8192]; int nram;
};
static int set_add(GbaTrace* t, u32 k) {
    if (t->n * 2 >= t->cap) {
        const size_t oc = t->cap; u32* ok = t->keys; t->cap = oc ? oc * 2 : 1 << 16; t->keys = calloc(t->cap, 4); t->n = 0;
        for (size_t i = 0; i < oc; i++) if (ok[i]) set_add(t, ok[i]);
        free(ok);
    }
    size_t h = (k * 2654435761u) & (t->cap - 1);
    while (t->keys[h]) { if (t->keys[h] == k) return 0; h = (h + 1) & (t->cap - 1); }
    t->keys[h] = k; t->n++; return 1;
}
static u64 fnv(const u8* p, int n) { u64 h = 1469598103934665603ull; for (int i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; } return h; }

/* every place execution jumps to (any non-sequential step) is a block entry.  ROM / BIOS entries go to the J list; a block that
 * ran from RAM is written with the bytes it ran (entry .. the last instruction before execution left it), once per content. */
static u32 cur_entry = 0xffffffff, cur_last; static int cur_thumb;
static void flush(GbaTrace* t, Gba* c) {
    if (cur_entry == 0xffffffff) return;
    const int region = cur_entry >> 24;
    const u32 key = cur_entry | (u32)cur_thumb;
    if (region == 2 || region == 3) {
        const u32 len = cur_last + (cur_thumb ? 2 : 4) - cur_entry;
        if (len == 0 || len > 4096) return;
        static u8 buf[4096];
        for (u32 i = 0; i < len; i += 2) { const u32 h = gba_code16(c, cur_entry + i); buf[i] = (u8)h; buf[i + 1] = (u8)(h >> 8); }
        const u64 h = fnv(buf, (int)len) ^ ((u64)key << 20) ^ len;
        for (int i = 0; i < t->nram; i++) if (t->ram_hashes[i] == h) return;
        if (t->nram < 8192) t->ram_hashes[t->nram++] = h; else return;
        fprintf(t->out, "R %c %08x ", cur_thumb ? 'T' : 'A', cur_entry);
        for (u32 i = 0; i < len; i++) fprintf(t->out, "%02x", buf[i]);
        fputc('\n', t->out);
    } else if (set_add(t, key)) fprintf(t->out, "J %c %08x\n", cur_thumb ? 'T' : 'A', cur_entry);
}
void gba_trace_exec(GbaTrace* t, Gba* c, u32 pc, int thumb) {
    if (cur_entry != 0xffffffff && thumb == cur_thumb && pc == cur_last + (thumb ? 2u : 4u)) { cur_last = pc; return; }
    flush(t, c);
    cur_entry = pc; cur_last = pc; cur_thumb = thumb;
}
void gba_trace_jump(GbaTrace* t, Gba* c, u32 to, int thumb) { (void)t; (void)c; (void)to; (void)thumb; }

/* copies from the cartridge into RAM (DMA, the BIOS copy calls, the game's own copy loops): a store to RAM of a value just read
 * from the ROM continues a run when both addresses advance together.  Runs of 32 bytes or more are written as C lines; the
 * translator uses them to convert all the code in a copied region, not only the part that ran here. */
typedef struct { u32 a, v; int n; } Ld;
static Ld ring[16]; static int rpos;
static u32 run_dst, run_src, run_len;
typedef struct { u32 dst, src, len; } Copy;
static Copy copies[8192]; static int ncopies;
static void run_flush(void) {
    if (run_len >= 32) {
        int i; for (i = 0; i < ncopies; i++) if (copies[i].dst == run_dst && copies[i].src == run_src) { if (copies[i].len < run_len) copies[i].len = run_len; break; }
        if (i == ncopies && ncopies < 8192) copies[ncopies++] = (Copy){run_dst, run_src, run_len};
    }
    run_len = 0;
}
void gba_disc_load(Gba* c, u32 a, u32 v, int n) {
    (void)c; const u32 r = a >> 24;
    if (r < 8 || r > 0xd) return;
    ring[rpos & 15] = (Ld){0x08000000u | (a & 0x01ffffffu), v, n}; rpos++;
}
void gba_disc_store(Gba* c, u32 a, u32 v, int n) {
    (void)c; const u32 r = a >> 24;
    if (r != 2 && r != 3) return;
    a = r == 2 ? 0x02000000u | (a & 0x3ffffu) : 0x03000000u | (a & 0x7fffu);
    const int cont = run_len && a == run_dst + run_len;
    int best = -1;
    for (int k = 1; k <= 16 && k <= rpos; k++) {
        Ld* l = &ring[(rpos - k) & 15];
        if (!l->a || l->n != n || l->v != v) continue;
        if (cont && l->a == run_src + run_len) { best = (rpos - k) & 15; break; }
        if (best < 0) best = (rpos - k) & 15;
    }
    if (best < 0) return;
    const u32 src = ring[best].a; ring[best].a = 0;
    if (cont && src == run_src + run_len) run_len += (u32)n;
    else { run_flush(); run_dst = a; run_src = src; run_len = (u32)n; }
}

/* T99z101: code kept compressed in the cartridge.  Every place that holds a valid LZ77 stream (the BIOS's format, type 0x10)
 * whose unpacked bytes look like code (several ARM or Thumb function starts and returns) is written as a Z line; the translator
 * unpacks it and converts the code in it as RAM code (it runs wherever the game unpacks it). */
static u8 lzbuf[0x40000];
static int lz_unpack(const u8* rom, u32 rn, u32 o, u32* outn) {
    if (o + 4 > rn || rom[o] != 0x10) return 0;
    const u32 size = rom[o + 1] | rom[o + 2] << 8 | (u32)rom[o + 3] << 16;
    if (size < 0x80 || size > sizeof lzbuf) return 0;
    u32 p = o + 4, n = 0;
    while (n < size) {
        if (p >= rn) return 0;
        const u8 fl = rom[p++];
        for (int k = 0; k < 8 && n < size; k++) {
            if (fl & (0x80 >> k)) {
                if (p + 1 >= rn) return 0;
                const u32 ln = (rom[p] >> 4) + 3u, d = (((rom[p] & 15u) << 8) | rom[p + 1]) + 1u; p += 2;
                if (d > n) return 0;
                for (u32 i = 0; i < ln && n < size; i++, n++) lzbuf[n] = lzbuf[n - d];
            } else { if (p >= rn) return 0; lzbuf[n++] = rom[p++]; }
        }
    }
    *outn = size; return 1;
}
static void lz_scan(const u8* rom, u32 rn, FILE* out) {
    int found = 0;
    for (u32 o = 0; o + 4 <= rn; o += 4) {
        u32 n;
        if (rom[o] != 0x10 || !lz_unpack(rom, rn, o, &n)) continue;
        int arm_in = 0, arm_out = 0, th_in = 0, th_out = 0;
        for (u32 i = 0; i + 4 <= n; i += 4) {
            const u32 w = lzbuf[i] | lzbuf[i + 1] << 8 | lzbuf[i + 2] << 16 | (u32)lzbuf[i + 3] << 24;
            if ((w & 0xffff4000u) == 0xe92d4000u) arm_in++;
            if (w == 0xe12fff1eu || (w & 0xffff8000u) == 0xe8bd8000u) arm_out++;
        }
        for (u32 i = 0; i + 2 <= n; i += 2) {
            if (lzbuf[i + 1] == 0xb5) th_in++;
            if (lzbuf[i + 1] == 0xbd || (lzbuf[i] == 0x70 && lzbuf[i + 1] == 0x47)) th_out++;
        }
        if ((arm_in >= 2 && arm_out >= 2) || (th_in >= 4 && th_out >= 4 && th_in * 64 >= (int)n / 8)) {
            fprintf(out, "Z %08x %x\n", 0x08000000u + o, n); found++;
        }
    }
    fprintf(stderr, "gba_discover: %d packed blocks of code in the cartridge\n", found);
}

static u8* load(const char* p, u32* n) {
    FILE* f = fopen(p, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    u8* b = malloc(sz ? sz : 1); if (fread(b, 1, sz, f) != (size_t)sz) { fclose(f); return NULL; } fclose(f); *n = (u32)sz; return b;
}

/* buttons: three passes through menus and a little play.  Start and A move through title screens and menus; the D-pad and B
 * wander; every few seconds a different mix. */
static u32 script_keys(int pass, int fr) {
    const int t = fr % 600;
    if (pass == 0) { if (t >= 300 && t < 306) return 8; if (t >= 450 && t < 456) return 1; return 0; }          /* Start, A */
    if (pass == 1) { if ((fr / 30) % 7 == 0) return 1; if ((fr / 45) % 5 == 1) return 0x10; if ((fr / 60) % 6 == 2) return 0x40;
                     if (t >= 500 && t < 506) return 8; if ((fr / 90) % 4 == 3) return 0x20; return (fr / 20) % 9 == 4 ? 2 : 0; }
    /* pass 2: hold right with A taps, Start now and then (platformers, maps) */
    if (t >= 580) return 8;
    return 0x10 | (((fr / 15) & 3) == 0 ? 1 : 0) | (((fr / 200) & 1) ? 0x80 : 0);
}

int main(int argc, char** argv) {
    if (argc < 4) { fprintf(stderr, "usage: gba_discover bios.bin game.gba [game.sav] out.txt [frames]\n"); return 1; }
    u32 bn = 0, rn = 0, sn = 0;
    u8* bios = load(argv[1], &bn); u8* rom = load(argv[2], &rn);
    if (!bios || bn != 0x4000 || !rom) { fprintf(stderr, "gba_discover: cannot read the BIOS or the ROM\n"); return 2; }
    const int has_sav = argc >= 5 && strstr(argv[3], ".sav");
    const char* outp = has_sav ? argv[4] : argv[3];
    const int frames = argc > (has_sav ? 5 : 4) ? atoi(argv[has_sav ? 5 : 4]) : 7200;
    u8* sav = has_sav ? load(argv[3], &sn) : NULL;
    static GbaTrace tr; tr.out = fopen(outp, "w"); if (!tr.out) { perror(outp); return 3; }
    g_trace = &tr;
    static Gba g;
    /* with a save file the game takes other paths than with an empty one (first-time setup): run the scripts both ways */
    const int passes = sav && sn ? 6 : 3;
    for (int pass = 0; pass < passes; pass++) {
        gba_init(&g, bios, rom, rn);
        if (pass < 3 && sav && sn) memcpy(g.save, sav, sn > sizeof g.save ? sizeof g.save : sn);
        gba_reset(&g, 0); g.no_render = 1;
        for (int fr = 0; fr < frames; fr++) { gba_set_keys(&g, script_keys(pass % 3, fr)); gba_interp_run(&g, INT64_MAX, 1); }
        flush(&tr, &g); cur_entry = 0xffffffff; run_flush();
        fprintf(stderr, "gba_discover: pass %d%s: %d frames, %zu jump targets, %d RAM code entries, %d copies\n", pass + 1,
                pass >= 3 ? " (empty save)" : "", frames, tr.n, tr.nram, ncopies);
    }
    for (int i = 0; i < ncopies; i++) fprintf(tr.out, "C %08x %08x %x\n", copies[i].dst, copies[i].src, copies[i].len);
    { const char* e = getenv("GC2PC_NO_GBAANYRAM"); if (!(e && *e == '1')) lz_scan(rom, rn, tr.out); }
    fclose(tr.out);
    return 0;
}
