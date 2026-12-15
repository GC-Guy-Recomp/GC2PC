/* Unit test for the audio-DSP replacement: builds a command list + parameter block in guest memory, runs two
 * 160-sample frames and prints "L R" per sample.  tests/dsptest.py compares against an independent model. */
#include "hle.h"
#include <stdio.h>
u8* g_mem; extern u8* g_aram; int dsp_run_list(u32, s16*);
void rt_hw_st8(u32 a, u32 v){(void)a;(void)v;} void rt_hw_st16(u32 a, u32 v){(void)a;(void)v;} void rt_hw_st32(u32 a, u32 v){(void)a;(void)v;}
void rt_hw_st64(u32 a, u64 v){(void)a;(void)v;} u32 rt_hw_ld32(u32 a){(void)a;return 0;}
static void w16(u32 a, u32 v) { ST16(a, v); }
static void pbw(u32 pb, int idx, u32 v) { ST16(pb + idx * 2, v); }
int main(int argc, char** argv) {
    const char* sc = argc > 1 ? argv[1] : "pcm16";
    g_mem = calloc(1, 0x04000000); g_aram = calloc(1, 0x01000000);
    u32 spb = 0x11000, pb = 0x12000, cmd = 0x10000, up = 0x20000, dest = 0x40000, patch = 0x13000;
    /* sample data in ARAM */
    for (int i = 0; i < 2000; i++) { s16 v = (s16)(10000 * ((i % 40) < 20 ? 1 : -1) * (1 + (i % 7) / 7.0)); g_aram[0x8000 + i * 2] = (u8)((u16)v >> 8); g_aram[0x8000 + i * 2 + 1] = (u8)v; }
    /* ADPCM block data: header ps=0x00 (predictor 0, scale 1), then 14 nibbles ; coefficients zero */
    for (int b = 0; b < 100; b++) { g_aram[0x20000 + b * 8] = 0x02; for (int k = 1; k < 8; k++) g_aram[0x20000 + b * 8 + k] = (u8)(((b + k) & 7) << 4 | ((b * 3 + k) & 15)); }
    int real = strcmp(sc, "real") == 0;
    if (real) {                       /* real game stream: $STM = path, data begins at 0x100, channel-0 header at 0x40 */
        FILE* f = fopen(getenv("STM"), "rb"); if (!f) return 2; fseek(f, getenv("STM_OFF") ? atoi(getenv("STM_OFF")) : 0x100, SEEK_SET);
        static u8 buf[0x20000]; size_t n = fread(buf, 1, sizeof buf, f); fclose(f);
        memcpy(g_aram + 0x20000, buf, n);
        f = fopen(getenv("STM"), "rb"); u8 hd[0x80]; fread(hd, 1, 0x80, f); fclose(f);
        for (int i = 0; i < 16; i++) { pbw(pb, 63 + i, (hd[0x5c + i * 2] << 8) | hd[0x5c + i * 2 + 1]); }
    }
    int pcm = strcmp(sc, "adpcm") != 0 && !real;
    pbw(pb, 4, strcmp(sc, "linear") == 0 ? 1 : (strcmp(sc, "half") == 0 ? 1 : 2));       /* srcSelect */
    pbw(pb, 6, strcmp(sc, "aux") == 0 ? 1 : 0);                                           /* mixerCtrl (bit0 aux A) */
    pbw(pb, 7, 1);                                                                       /* state */
    pbw(pb, 9, real ? 0x7fff : 0x4000); pbw(pb, 11, real ? 0x7fff : 0x2000);                                            /* vL vR */
    if (strcmp(sc, "ramp") == 0) { pbw(pb, 6, 8); pbw(pb, 10, 0x0010); pbw(pb, 12, 0xfff0); } /* deltas */
    if (strcmp(sc, "aux") == 0) { pbw(pb, 13, 0x1000); pbw(pb, 15, 0x1000); }
    pbw(pb, 50, 0x7fff); pbw(pb, 51, 0);
    pbw(pb, 39, patch >> 16); pbw(pb, 40, patch & 0xffff);
    if (strcmp(sc, "env") == 0) { pbw(pb, 50, 0x4000); pbw(pb, 51, 0x0010); }
    if (pcm) {
        pbw(pb, 55, strcmp(sc, "loop") == 0); pbw(pb, 56, 0x19);
        u32 base = 0x4000; /* samples */ u32 loop = base + 100, end = base + 299;
        pbw(pb, 57, loop >> 16); pbw(pb, 58, loop & 0xffff); pbw(pb, 59, end >> 16); pbw(pb, 60, end & 0xffff);
        pbw(pb, 61, base >> 16); pbw(pb, 62, base & 0xffff);
    } else {
        pbw(pb, 55, 0); pbw(pb, 56, 0);
        if (real) { u32 cur = 0x20000 * 2, end = 0x20000 * 2 + 0x20000; pbw(pb, 61, cur >> 16); pbw(pb, 62, cur & 0xffff); pbw(pb, 59, end >> 16); pbw(pb, 60, end & 0xffff); pbw(pb, 80, 0); } else {
        u32 cur = 0x20000 * 2 + 2, end = 0x20000 * 2 + 2 + 14 * 20 / 14 * 16 - 1;
        pbw(pb, 61, cur >> 16); pbw(pb, 62, cur & 0xffff); pbw(pb, 59, end >> 16); pbw(pb, 60, end & 0xffff);
        pbw(pb, 80, 0x02); }
    }
    u32 ratio = strcmp(sc, "half") == 0 ? 0x8000 : 0x10000;
    pbw(pb, 83, ratio >> 16); pbw(pb, 84, ratio & 0xffff);
    if (strcmp(sc, "patch") == 0) { pbw(pb, 7, 0); pbw(pb, 34 + 2, 1); /* start voice at subframe 2 */ w16(patch, 7); w16(patch + 2, 1); }
    u32 p = cmd;
    w16(p, 0); w16(p + 2, spb >> 16); w16(p + 4, spb); p += 6;
    w16(p, 2); w16(p + 2, pb >> 16); w16(p + 4, pb); p += 6;
    w16(p, 3); p += 2;
    if (strcmp(sc, "aux") == 0) { w16(p, 4); w16(p + 2, 0); w16(p + 4, 0x50000); w16(p + 6, 0); w16(p + 8, 0x60000); p += 10; }
    w16(p, 6); w16(p + 2, up >> 16); w16(p + 4, up); p += 6;
    w16(p, 9); w16(p + 2, up >> 16); w16(p + 4, up); p += 6;
    w16(p, 14); w16(p + 2, 0); w16(p + 4, 0x70000); w16(p + 6, 0); w16(p + 8, dest >> 16); w16(p + 10, dest); p += 10 + 2;
    p -= 2; w16(p, 15);
    for (int f = 0; f < 2; f++) {
        s16 out[320]; memset(out, 0, sizeof out);
        dsp_run_list(cmd, out);
        for (int i = 0; i < 160; i++) printf("%d %d\n", out[i * 2], out[i * 2 + 1]);
        /* the parameter block's update counts are consumed per frame by the CPU side; clear for the 2nd frame */
        for (int s = 0; s < 5; s++) pbw(pb, 34 + s, 0);
        if (strcmp(sc, "patch") == 0 && f == 0) pbw(pb, 7, 1);
    }
    return 0;
}
