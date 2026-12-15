/* Software replacement for the GameCube audio DSP running MusyX's "dspSlave" microcode.
 * The game's own (recompiled) MusyX runtime builds a command list + per-voice parameter blocks (PB) in guest
 * memory (see musyx/runtime/hw_dspctrl.c in the decomp); this file interprets them and mixes 5 ms (160 sample)
 * frames at 32 kHz.  Layouts follow the public MusyX source; the mixing itself (ADPCM decode, sample-rate
 * conversion, envelope, volume ramps, aux sends, depop) is written from the documented behaviour.
 *
 * Commands: 0 SETUP(spb) 1 DL_AND_VOL_MIX 2 PB_ADDR 3 PROCESS 4 MIX_AUXA 5 MIX_AUXB 6 UPLOAD_LRS 9 MASTER
 *           13 MORE 14 OUTPUT 15 END 16 MIX_AUXB_LR 17 SET_OPPOSITE_LR */
#include "hle.h"
#include <math.h>

#define NS 160
#define BUS_L 0
#define BUS_R 1
#define BUS_S 2
#define BUS_AL 3
#define BUS_AR 4
#define BUS_AS 5
#define BUS_BL 6
#define BUS_BR 7
#define BUS_BS 8

typedef struct { u32 spb; s32 acc[9][NS]; u32 upload_addr; int used; } Studio;
static Studio g_st[8];
static Studio* g_cur;
static int g_master = -1;

u8* g_aram;            /* 16 MB auxiliary memory (set up in audio.c) */
#define ARAM_SIZE 0x01000000u

/* peak level / activity statistics for the log */
u32 g_dsp_voices_last = 0; float g_dsp_peak = 0;

static inline u16 pw(u32 pb, int idx) { return LD16(pb + (u32)idx * 2); }
static inline void spw(u32 pb, int idx, u32 v) { ST16(pb + (u32)idx * 2, v); }

/* PB word offsets (u16 units) */
enum {
    PB_NEXT_HI = 0, PB_NEXT_LO = 1, PB_SRCSEL = 4, PB_COEFSEL = 5, PB_MIXCTRL = 6, PB_STATE = 7, PB_LOOPTYPE = 8,
    PB_MIX = 9,        /* 18 words: vL dL vR dR vAL dAL vAR dAR vBL dBL vBR dBR vBS dBS vS dS vAS dAS */
    PB_UPD_N = 34,     /* 5 words */ PB_UPD_HI = 39, PB_UPD_LO = 40,
    PB_DPOP = 41,      /* 9 words: aL aAL aBL aR aAR aBR aS aAS aBS */
    PB_VE_VOL = 50, PB_VE_DELTA = 51,
    PB_LOOPFLAG = 55, PB_FORMAT = 56, PB_LOOP_HI = 57, PB_LOOP_LO = 58, PB_END_HI = 59, PB_END_LO = 60, PB_CUR_HI = 61, PB_CUR_LO = 62,
    PB_ADPCM_A = 63,   /* 16 words */ PB_GAIN = 79, PB_PS = 80, PB_YN1 = 81, PB_YN2 = 82,
    PB_RATIO_HI = 83, PB_RATIO_LO = 84, PB_FRAC = 85, PB_LAST = 86, /* 4 words */
    PB_LOOP_PS = 90, PB_LOOP_YN1 = 91, PB_LOOP_YN2 = 92, PB_STREAMLOOPCNT = 93
};

static inline s16 clamp16(s32 v) { return (s16)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v)); }
static inline u8 aram8(u32 a) { return a < ARAM_SIZE ? g_aram[a] : 0; }

typedef struct {
    u32 pb, fmt, cur, end, loop; int loopflag, looptype;
    s32 ps, yn1, yn2; s16 coef[8][2];
    u32 loops; int finished;
} Dec;

/* fetch the next decoded sample, handling block headers and loop/end logic */
static s16 dec_next(Dec* d) {
    if (d->finished) return 0;
    s16 out;
    u32 a = d->cur;
    if (d->fmt == 0) {                       /* DSP-ADPCM: address in nibbles, 16 nibbles (8 bytes) per 14 samples */
        if ((a & 15) < 2) { d->ps = aram8((a & ~15u) >> 1); a = (a & ~15u) + 2; }
        u8 byte = aram8(a >> 1); s32 nib = (a & 1) ? (byte & 15) : (byte >> 4); if (nib >= 8) nib -= 16;
        int idx = (d->ps >> 4) & 7; s32 scale = 1 << (d->ps & 15);
        s32 v = (0x400 + ((nib * scale) << 11) + d->coef[idx][0] * d->yn1 + d->coef[idx][1] * d->yn2) >> 11;
        out = clamp16(v); d->yn2 = d->yn1; d->yn1 = out;
    } else if (d->fmt == 0x19) {             /* 16-bit PCM, address in samples */
        u32 b = a * 2; out = (s16)((aram8(b) << 8) | aram8(b + 1));
    } else if (d->fmt == 0x0A) {             /* 8-bit PCM, address in bytes */
        out = (s16)((s8)aram8(a) << 8);
    } else out = 0;
    int at_end = (a == d->end);
    d->cur = a + 1;
    if (at_end) {
        if (d->loopflag) {
            d->cur = d->loop; d->loops++;
            if (d->fmt == 0) {
                d->ps = pw(d->pb, PB_LOOP_PS);
                if (d->looptype == 0) { d->yn1 = (s16)pw(d->pb, PB_LOOP_YN1); d->yn2 = (s16)pw(d->pb, PB_LOOP_YN2); }
            }
        } else d->finished = 1;
    }
    return out;
}

static void process_voice(u32 pb) {
    if (pw(pb, PB_STATE) == 0 && pw(pb, PB_UPD_N + 0) == 0) {
        /* may still be started by an update later in the frame */
        int any = 0; for (int s = 1; s < 5; s++) if (pw(pb, PB_UPD_N + s)) any = 1;
        if (!any) return;
    }
    Dec d; memset(&d, 0, sizeof d);
    d.pb = pb;
    d.fmt = pw(pb, PB_FORMAT);
    d.cur = ((u32)pw(pb, PB_CUR_HI) << 16) | pw(pb, PB_CUR_LO);
    d.end = ((u32)pw(pb, PB_END_HI) << 16) | pw(pb, PB_END_LO);
    d.loop = ((u32)pw(pb, PB_LOOP_HI) << 16) | pw(pb, PB_LOOP_LO);
    d.loopflag = pw(pb, PB_LOOPFLAG) != 0; d.looptype = pw(pb, PB_LOOPTYPE);
    d.ps = pw(pb, PB_PS); d.yn1 = (s16)pw(pb, PB_YN1); d.yn2 = (s16)pw(pb, PB_YN2);
    for (int i = 0; i < 8; i++) { d.coef[i][0] = (s16)pw(pb, PB_ADPCM_A + i * 2); d.coef[i][1] = (s16)pw(pb, PB_ADPCM_A + i * 2 + 1); }
    s32 h[4]; for (int i = 0; i < 4; i++) h[i] = (s16)pw(pb, PB_LAST + i);
    u32 frac = pw(pb, PB_FRAC);
    u32 upd_ptr = ((u32)pw(pb, PB_UPD_HI) << 16) | pw(pb, PB_UPD_LO);
    u32 loops_start = pw(pb, PB_STREAMLOOPCNT);

    /* current mixer values (Q15 volumes, per-sample deltas) */
    s32 vol[9], dlt[9];
    static const int mixidx[9] = {0, 2, 14, 4, 6, 16, 8, 10, 12};   /* L R S AL AR AS BL BR BS -> index of value word in PBMIX */
    for (int i = 0; i < 9; i++) { vol[i] = pw(pb, PB_MIX + mixidx[i]); dlt[i] = (s16)pw(pb, PB_MIX + mixidx[i] + 1); }
    s32 env = pw(pb, PB_VE_VOL), envd = (s16)pw(pb, PB_VE_DELTA);
    u32 ratio = ((u32)pw(pb, PB_RATIO_HI) << 16) | pw(pb, PB_RATIO_LO);
    u32 srcsel = pw(pb, PB_SRCSEL), ctrl = pw(pb, PB_MIXCTRL), state = pw(pb, PB_STATE);
    int ramp = (ctrl & 8) != 0;
    float last[9] = {0};
    int active_any = 0;

    for (int sf = 0; sf < 5; sf++) {
        u32 n = pw(pb, PB_UPD_N + sf);
        for (u32 k = 0; k < n; k++) {
            u32 off = LD16(upd_ptr), val = LD16(upd_ptr + 2); upd_ptr += 4;
            if (off == PB_STATE) state = val;
            else if (off == PB_VE_VOL) env = val;
            else if (off == PB_VE_DELTA) envd = (s16)val;
            else if (off == PB_RATIO_HI) ratio = (ratio & 0xffffu) | (val << 16);
            else if (off == PB_RATIO_LO) ratio = (ratio & 0xffff0000u) | val;
            else if (off >= PB_MIX && off < PB_MIX + 18) {
                int w = (int)off - PB_MIX;
                for (int i = 0; i < 9; i++) { if (mixidx[i] + 1 == w) dlt[i] = (s16)val; else if (mixidx[i] == w) vol[i] = (s32)val; }
            }
        }
        if (!state || d.finished) {
            if (d.finished) state = 0;
            if (!state) continue;
        }
        active_any = 1;
        for (int i = 0; i < 32; i++) {
            int idx = sf * 32 + i;
            /* sample-rate conversion */
            s32 s_out;
            if (srcsel == 2) {                        /* no resampling */
                h[0] = h[1]; h[1] = h[2]; h[2] = h[3]; h[3] = dec_next(&d); s_out = h[3];
            } else {
                float f = (float)frac * (1.0f / 65536.0f);
                if (srcsel == 1) s_out = (s32)(h[2] + (h[3] - h[2]) * f);
                else {                                /* 4-point Catmull-Rom between h[1] and h[2] */
                    float p0 = (float)h[0], p1 = (float)h[1], p2 = (float)h[2], p3 = (float)h[3];
                    float v = p1 + 0.5f * f * (p2 - p0 + f * (2.f * p0 - 5.f * p1 + 4.f * p2 - p3 + f * (3.f * (p1 - p2) + p3 - p0)));
                    s_out = (s32)v;
                }
                frac += ratio;
                while (frac >= 0x10000u) { frac -= 0x10000u; h[0] = h[1]; h[1] = h[2]; h[2] = h[3]; h[3] = dec_next(&d); }
            }
            /* voice envelope */
            if (env < 0) env = 0; if (env > 0x7fff) env = 0x7fff;
            float x = (float)s_out * (float)env * (1.0f / 32768.0f);
            env += envd;
            if (env < 0) env = 0; if (env > 0x7fff) env = 0x7fff;
            /* mix to the buses */
            for (int b = 0; b < 9; b++) {
                if (b >= BUS_AL && b <= BUS_AS && !(ctrl & 1)) continue;
                if (b >= BUS_BL && !(ctrl & 2)) continue;
                if ((b == BUS_S) && !(ctrl & 4)) continue;
                float y = x * (float)vol[b] * (1.0f / 32768.0f);
                g_cur->acc[b][idx] += (s32)lrintf(y);
                last[b] = y;
                if (ramp) { vol[b] += dlt[b]; if (vol[b] < 0) vol[b] = 0; if (vol[b] > 0x7fff) vol[b] = 0x7fff; }
            }
        }
        if (d.finished) state = 0;
    }
    (void)active_any;
    g_dsp_voices_last++;

    /* write back state the CPU side reads */
    for (int i = 0; i < 9; i++) spw(pb, PB_MIX + mixidx[i], (u32)vol[i]);
    spw(pb, PB_STATE, state);
    spw(pb, PB_VE_VOL, (u32)env); spw(pb, PB_VE_DELTA, (u32)envd);
    spw(pb, PB_CUR_HI, d.cur >> 16); spw(pb, PB_CUR_LO, d.cur & 0xffff);
    spw(pb, PB_FRAC, frac);
    spw(pb, PB_PS, (u32)d.ps); spw(pb, PB_YN1, (u32)d.yn1 & 0xffff); spw(pb, PB_YN2, (u32)d.yn2 & 0xffff);
    for (int i = 0; i < 4; i++) spw(pb, PB_LAST + i, (u32)h[i] & 0xffff);
    spw(pb, PB_STREAMLOOPCNT, loops_start + d.loops);
    /* depop values: last contribution to each bus, in PB order aL aAL aBL aR aAR aBR aS aAS aBS */
    static const int dp[9] = {BUS_L, BUS_AL, BUS_BL, BUS_R, BUS_AR, BUS_BR, BUS_S, BUS_AS, BUS_BS};
    for (int i = 0; i < 9; i++) spw(pb, PB_DPOP + i, (u32)(u16)clamp16((s32)last[dp[i]]));
}

static void rd_bus(u32 addr, s32 (*dst)[NS], float scale, int mode_main) {
    (void)mode_main;
    for (int ch = 0; ch < 3; ch++) for (int n = 0; n < NS; n++) {
        s32 v = (s32)LD32(addr + (u32)((ch * NS + n) * 4));
        dst[ch][n] += (s32)lrintf((float)v * scale);
    }
}
static void wr_bus(u32 addr, s32 (*src)[NS]) {
    for (int ch = 0; ch < 3; ch++) for (int n = 0; n < NS; n++) ST32(addr + (u32)((ch * NS + n) * 4), (u32)src[ch][n]);
}

static Studio* studio_for(u32 spb) {
    for (int i = 0; i < 8; i++) if (g_st[i].used && g_st[i].spb == spb) return &g_st[i];
    for (int i = 0; i < 8; i++) if (!g_st[i].used) { g_st[i].used = 1; g_st[i].spb = spb; return &g_st[i]; }
    return &g_st[7];
}

static void do_setup(u32 spb) {
    g_cur = studio_for(spb);
    /* depop fade-out: bus starts at the stored 32-bit value and moves by a 16-bit delta per sample */
    static const int off[9] = {0, 6, 12, 18, 24, 30, 36, 42, 48};      /* bytes: L R S AL AR AS BL BR BS (hi,lo,delta) */
    for (int b = 0; b < 9; b++) {
        s32 start = (s32)(((u32)LD16(spb + (u32)off[b] / 1 ) << 16) | LD16(spb + (u32)off[b] + 2));
        s32 delta = (s16)LD16(spb + (u32)off[b] + 4);
        for (int n = 0; n < NS; n++) g_cur->acc[b][n] = start + delta * n;
    }
}

/* Runs a full command list; returns the output frame (interleaved stereo s16, host order) in `out`. */
u32 g_dsp_last_dest;
int dsp_run_list(u32 cmd, s16* out_host) {
    int produced = 0; u32 pbaddr = 0; u32 guard = 0;
    g_dsp_voices_last = 0;
    for (;;) {
        if (++guard > 4096) break;
        u32 op = LD16(cmd);
        { static int tr = -1, n; if (tr < 0) tr = getenv("GC2PC_AXTRACE") != NULL; if (tr && n < 400) { n++; fprintf(stderr, "[ax] op %u @%08x\n", op, cmd); } }
        switch (op) {
        case 0: do_setup(((u32)LD16(cmd + 2) << 16) | LD16(cmd + 4)); cmd += 6; break;
        case 1: {
            u32 a = ((u32)LD16(cmd + 2) << 16) | LD16(cmd + 4);
            float v = LD16(cmd + 6) / 32768.f, va = LD16(cmd + 8) / 32768.f, vb = LD16(cmd + 10) / 32768.f;
            if (g_cur) {
                rd_bus(a, &g_cur->acc[0], v, 1); rd_bus(a, &g_cur->acc[3], va, 0); rd_bus(a, &g_cur->acc[6], vb, 0);
            }
            cmd += 12; break;
        }
        case 2: pbaddr = ((u32)LD16(cmd + 2) << 16) | LD16(cmd + 4); cmd += 6; break;
        case 3: {
            int guard2 = 0;
            for (u32 pb = pbaddr; pb && guard2 < 256; guard2++) {
                if (g_cur) process_voice(pb);
                pb = ((u32)pw(pb, PB_NEXT_HI) << 16) | pw(pb, PB_NEXT_LO);
            }
            cmd += 2; break;
        }
        case 4: case 5: {
            u32 wr = ((u32)LD16(cmd + 2) << 16) | LD16(cmd + 4), rd = ((u32)LD16(cmd + 6) << 16) | LD16(cmd + 8);
            if (g_cur) {
                s32 (*bus)[NS] = op == 4 ? &g_cur->acc[3] : &g_cur->acc[6];
                wr_bus(wr, bus);
                rd_bus(rd, &g_cur->acc[0], 1.0f, 1);
            }
            cmd += 10; break;
        }
        case 6: if (g_cur) { u32 a = ((u32)LD16(cmd + 2) << 16) | LD16(cmd + 4); wr_bus(a, &g_cur->acc[0]); g_cur->upload_addr = a; } cmd += 6; break;
        case 9: {
            u32 a = ((u32)LD16(cmd + 2) << 16) | LD16(cmd + 4);
            for (int i = 0; i < 8; i++) if (g_st[i].used && g_st[i].upload_addr == a) g_master = i;
            cmd += 6; break;
        }
        case 13: cmd = ((u32)LD16(cmd + 2) << 16) | LD16(cmd + 4); break;
        case 14: {
            u32 dest = ((u32)LD16(cmd + 6) << 16) | LD16(cmd + 8); g_dsp_last_dest = dest;   /* 5-word command: op, w1, w2, dest hi, dest lo */
            Studio* m = (g_master >= 0 && g_st[g_master].used) ? &g_st[g_master] : &g_st[0];
            for (int n = 0; n < NS; n++) {
                s32 l = m->acc[BUS_L][n] + m->acc[BUS_S][n], r = m->acc[BUS_R][n] - m->acc[BUS_S][n];
                s16 sl = clamp16(l), sr = clamp16(r);
                if ((dest & 0x3fffffffu) < 0x017ffb00u) { ST16(dest + (u32)n * 4, (u32)(u16)sr); ST16(dest + (u32)n * 4 + 2, (u32)(u16)sl); }   /* hardware order: R, L */
                if (out_host) { out_host[n * 2] = sl; out_host[n * 2 + 1] = sr; }
                float p = fabsf((float)sl) / 32768.f; if (p > g_dsp_peak) g_dsp_peak = p;
            }
            produced = 1; cmd += 10; break;
        }
        case 15: return produced;
        case 16: cmd += 10; break;
        case 17: cmd += 6; break;
        default: return produced;
        }
    }
    return produced;
}
