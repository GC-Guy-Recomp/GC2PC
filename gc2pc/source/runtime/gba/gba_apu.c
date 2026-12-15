/* gc2pc GBA core: sound (T99z72).  The four Game Boy channels (two squares, wave, noise) and the two FIFO channels (Direct
 * Sound A/B), mixed like the hardware's 10-bit output with SOUNDBIAS, sampled at 32768 Hz (one sample every 512 cycles).
 * Sound runs lazily: it is brought up to date before any sound register changes, at FIFO ticks and at line events. */
#include "gba.h"

#define SAMPLE_CYCLES 512
#define SEQ_CYCLES 32768   /* the 512 Hz frame sequencer: lengths 256 Hz, sweep 128 Hz, envelopes 64 Hz */

static inline u32 r16(Gba* c, u32 a) { return (u32)c->io[a] | ((u32)c->io[a + 1] << 8); }
static inline void w16(Gba* c, u32 a, u32 v) { c->io[a] = (u8)v; c->io[a + 1] = (u8)(v >> 8); }

static const u8 kDuty[4] = {0x80, 0x81, 0xe1, 0x7e};   /* 12.5%, 25%, 50%, 75%: bit (7 - pos) */

static void status(Gba* c) {
    GbaApu* a = &c->apu;
    c->io[0x84] = (u8)((c->io[0x84] & 0x80) | (a->sq[0].on ? 1 : 0) | (a->sq[1].on ? 2 : 0) | (a->wv.on ? 4 : 0) | (a->nz.on ? 8 : 0));
}

void gba_apu_init(Gba* c) {
    GbaApu* a = &c->apu;
    memset(a, 0, sizeof *a);
    a->next_sample = SAMPLE_CYCLES; a->next_seq = SEQ_CYCLES;
    a->nz.lfsr = 0x7fff; a->nz.per = 16;
    for (int i = 0; i < 2; i++) a->sq[i].t = 2048 * 16;
    a->wv.t = 2048 * 8; a->nz.t = 16;
}

/* ---------------------------------------------------------------- the frame sequencer */
static void env_clock(int* vol, int up, int per, int* t) {
    if (!per) return;
    if (--*t > 0) return;
    *t = per;
    if (up && *vol < 15) (*vol)++; else if (!up && *vol > 0) (*vol)--;
}
static int sweep_calc(GbaSquare* q) {
    const int d = q->shadow >> q->sw_shift;
    return q->sw_neg ? q->shadow - d : q->shadow + d;
}
static void seq_step(Gba* c) {
    GbaApu* a = &c->apu;
    const int s = a->seq; a->seq = (a->seq + 1) & 7;
    if (!(s & 1)) {   /* lengths */
        for (int i = 0; i < 2; i++) { GbaSquare* q = &a->sq[i]; if (q->len_en && q->len > 0 && --q->len == 0) q->on = 0; }
        if (a->wv.len_en && a->wv.len > 0 && --a->wv.len == 0) a->wv.on = 0;
        if (a->nz.len_en && a->nz.len > 0 && --a->nz.len == 0) a->nz.on = 0;
    }
    if (s == 2 || s == 6) {   /* sweep (square 1) */
        GbaSquare* q = &a->sq[0];
        if (--q->sw_t <= 0) {
            q->sw_t = q->sw_per ? q->sw_per : 8;
            if (q->sw_on && q->sw_per) {
                const int nf = sweep_calc(q);
                if (nf > 2047) q->on = 0;
                else if (q->sw_shift) {
                    q->shadow = nf; q->freq = nf;
                    w16(c, 0x64, (r16(c, 0x64) & ~0x7ffu) | (u32)nf);
                    if (sweep_calc(q) > 2047) q->on = 0;
                }
            }
        }
    }
    if (s == 7) {   /* envelopes */
        for (int i = 0; i < 2; i++) env_clock(&a->sq[i].vol, a->sq[i].env_up, a->sq[i].env_per, &a->sq[i].env_t);
        env_clock(&a->nz.vol, a->nz.env_up, a->nz.env_per, &a->nz.env_t);
    }
    status(c);
}

/* ---------------------------------------------------------------- channel timers */
static inline void advance(s32* t, s32 per, s32 d, int* pos, int mask) {
    *t -= d;
    if (*t > 0) return;
    const s32 n = (-*t) / per + 1;
    *t += n * per;
    *pos = (*pos + n) & mask;
}
static void noise_steps(GbaApu* a, s32 d) {
    a->nz.t -= d;
    while (a->nz.t <= 0) {
        a->nz.t += a->nz.per;
        const u32 bit = (a->nz.lfsr ^ (a->nz.lfsr >> 1)) & 1;
        a->nz.lfsr = (a->nz.lfsr >> 1) | (bit << 14);
        if (a->nz.narrow) a->nz.lfsr = (a->nz.lfsr & ~0x40u) | (bit << 6);
    }
}
static void channels_run(Gba* c, s32 d) {
    GbaApu* a = &c->apu;
    for (int i = 0; i < 2; i++) { GbaSquare* q = &a->sq[i]; advance(&q->t, (2048 - q->freq) * 16, d, &q->pos, 7); }
    advance(&a->wv.t, (2048 - a->wv.freq) * 8, d, &a->wv.pos, 63);
    noise_steps(a, d);
}

/* ---------------------------------------------------------------- mixing one sample */
static void mix(Gba* c) {
    GbaApu* a = &c->apu;
    const u32 cl = r16(c, 0x80), ch = r16(c, 0x82), bias = r16(c, 0x88) & 0x3fe;
    s32 L = 0, R = 0;
    if (c->io[0x84] & 0x80) {
        s32 v[4] = {0, 0, 0, 0};
        for (int i = 0; i < 2; i++) { const GbaSquare* q = &a->sq[i]; if (q->on) v[i] = ((kDuty[q->duty] >> (7 - q->pos)) & 1) ? q->vol : -q->vol; }
        if (a->wv.on && (c->io[0x70] & 0x80)) {
            const int dim = (c->io[0x70] >> 5) & 1, sel = (c->io[0x70] >> 6) & 1;
            const int p = dim ? a->wv.pos : (a->wv.pos & 31);
            const int bank = dim ? ((p >> 5) ^ sel) : sel;
            const u8 b = a->wv.ram[bank][(p & 31) >> 1];
            const s32 s = (s32)((p & 1) ? (b & 15) : (b >> 4)) * 2 - 15;
            const u32 h = r16(c, 0x72);
            v[2] = (h & 0x8000) ? s * 3 / 4 : ((h >> 13) & 3) == 1 ? s : ((h >> 13) & 3) == 2 ? s / 2 : ((h >> 13) & 3) == 3 ? s / 4 : 0;
        }
        if (a->nz.on) v[3] = (a->nz.lfsr & 1) ? -a->nz.vol : a->nz.vol;
        for (int i = 0; i < 4; i++) { if ((cl >> (12 + i)) & 1) L += v[i]; if ((cl >> (8 + i)) & 1) R += v[i]; }
        L *= (s32)((cl >> 4) & 7) + 1; R *= (s32)(cl & 7) + 1;   /* up to +-480 */
        const int shift = (ch & 3) == 0 ? 2 : (ch & 3) == 1 ? 1 : 0;
        L >>= shift; R >>= shift;   /* >> of a negative value: arithmetic on the compilers used */
        for (int f = 0; f < 2; f++) {
            const s32 s = (s32)c->fifo_cur[f] * (((ch >> (2 + f)) & 1) ? 2 : 1);
            if ((ch >> (8 + 4 * f)) & 1) R += s;
            if ((ch >> (9 + 4 * f)) & 1) L += s;
        }
    }
    L += (s32)bias; R += (s32)bias;
    L = L < 0 ? 0 : L > 0x3ff ? 0x3ff : L; R = R < 0 ? 0 : R > 0x3ff ? 0x3ff : R;
    if (a->out_n >= 8192) a->out_n = 0;
    a->out[2 * a->out_n] = (s16)((L - 0x200) * 64); a->out[2 * a->out_n + 1] = (s16)((R - 0x200) * 64);
    a->out_n++;
}

void gba_apu_run_to(Gba* c, s64 t) {
    GbaApu* a = &c->apu;
    while (a->t < t) {
        s64 nx = t;
        if (a->next_sample < nx) nx = a->next_sample;
        if (a->next_seq < nx) nx = a->next_seq;
        if (nx > a->t) channels_run(c, (s32)(nx - a->t));
        a->t = nx;
        if (nx == a->next_seq) { seq_step(c); a->next_seq += SEQ_CYCLES; }
        if (nx == a->next_sample) { mix(c); a->next_sample += SAMPLE_CYCLES; }
    }
}
void gba_apu_run(Gba* c) { gba_apu_run_to(c, c->cycles); }

int gba_apu_take(Gba* c, s16* out, int max) {
    GbaApu* a = &c->apu;
    const int n = a->out_n < max ? a->out_n : max;
    memcpy(out, a->out, (size_t)n * 4);
    if (n < a->out_n) memmove(a->out, a->out + 2 * n, (size_t)(a->out_n - n) * 4);
    a->out_n -= n;
    return n;
}

/* ---------------------------------------------------------------- registers */
static void square_trigger(Gba* c, int i, u32 env) {
    GbaSquare* q = &c->apu.sq[i];
    q->on = (env & 0xf800) != 0;   /* the DAC is off with volume 0 and a falling envelope */
    if (q->len == 0) q->len = 64;
    q->t = (2048 - q->freq) * 16;
    q->vol = (int)(env >> 12); q->env_up = (env >> 11) & 1; q->env_per = (env >> 8) & 7; q->env_t = q->env_per;
    if (i == 0) {
        const u32 sw = r16(c, 0x60);
        q->shadow = q->freq; q->sw_per = (sw >> 4) & 7; q->sw_neg = (sw >> 3) & 1; q->sw_shift = sw & 7;
        q->sw_t = q->sw_per ? q->sw_per : 8; q->sw_on = q->sw_per || q->sw_shift;
        if (q->sw_shift && sweep_calc(q) > 2047) q->on = 0;
    }
}
void gba_apu_write(Gba* c, u32 a, u32 v) {
    GbaApu* p = &c->apu;
    const int master = (c->io[0x84] & 0x80) != 0;
    if (!master && a >= 0x60 && a < 0x82) { w16(c, a, 0); return; }   /* with sound off, the Game Boy registers ignore writes */
    switch (a) {
    case 0x60: { GbaSquare* q = &p->sq[0]; q->sw_per = (v >> 4) & 7; q->sw_neg = (v >> 3) & 1; q->sw_shift = v & 7; break; }
    case 0x62: case 0x68: {
        GbaSquare* q = &p->sq[a == 0x68]; q->len = 64 - (int)(v & 63); q->duty = (v >> 6) & 3;
        if (!(v & 0xf800)) q->on = 0;
        break;
    }
    case 0x64: case 0x6c: {
        const int i = a == 0x6c; GbaSquare* q = &p->sq[i];
        q->freq = (int)(v & 0x7ff); q->len_en = (v >> 14) & 1;
        if (v & 0x8000) { square_trigger(c, i, r16(c, i ? 0x68 : 0x62)); w16(c, a, v & 0x47ff); }
        break;
    }
    case 0x70: if (!(v & 0x80)) p->wv.on = 0; break;
    case 0x72: p->wv.len = 256 - (int)(v & 0xff); break;
    case 0x74:
        p->wv.freq = (int)(v & 0x7ff); p->wv.len_en = (v >> 14) & 1;
        if (v & 0x8000) {
            p->wv.on = (c->io[0x70] & 0x80) != 0; if (p->wv.len == 0) p->wv.len = 256;
            p->wv.t = (2048 - p->wv.freq) * 8; p->wv.pos = 0; w16(c, a, v & 0x47ff);
        }
        break;
    case 0x78: p->nz.len = 64 - (int)(v & 63); if (!(v & 0xf800)) p->nz.on = 0; break;
    case 0x7c: {
        const u32 r = v & 7, s = (v >> 4) & 15;
        p->nz.per = (s32)((r ? 32 * r : 16) << (s + 1)); p->nz.narrow = (v >> 3) & 1; p->nz.len_en = (v >> 14) & 1;
        if (v & 0x8000) {
            const u32 env = r16(c, 0x78);
            p->nz.on = (env & 0xf800) != 0; if (p->nz.len == 0) p->nz.len = 64;
            p->nz.vol = (int)(env >> 12); p->nz.env_up = (env >> 11) & 1; p->nz.env_per = (env >> 8) & 7; p->nz.env_t = p->nz.env_per;
            p->nz.lfsr = p->nz.narrow ? 0x7f : 0x7fff; p->nz.t = p->nz.per;
            w16(c, a, v & 0x40ff);
        }
        break;
    }
    case 0x82:
        for (int f = 0; f < 2; f++) if (v & (0x800u << (4 * f))) { c->fifo_n[f] = 0; c->fifo_r[f] = c->fifo_w[f] = 0; c->fifo_cur[f] = 0; }
        w16(c, 0x82, v & 0x770f);
        break;
    case 0x84:
        if (!(v & 0x80)) {   /* sound off: the Game Boy channels stop and their registers clear */
            for (u32 r = 0x60; r < 0x82; r++) c->io[r] = 0;
            p->sq[0].on = p->sq[1].on = p->wv.on = p->nz.on = 0;
        }
        c->io[0x84] = (u8)(v & 0x80); c->io[0x85] = 0;
        break;
    default:
        if (a >= 0x90 && a < 0xa0) {   /* wave RAM: writes go to the bank that is not playing */
            const int bank = !((c->io[0x70] >> 6) & 1);
            p->wv.ram[bank][a - 0x90] = (u8)v; p->wv.ram[bank][a - 0x90 + 1] = (u8)(v >> 8);
        }
        break;
    }
    status(c);
}
u32 gba_apu_read(Gba* c, u32 a) {
    gba_apu_run(c);
    if (a == 0x84) return (u32)c->io[0x84];
    const int bank = !((c->io[0x70] >> 6) & 1);
    return (u32)c->apu.wv.ram[bank][a - 0x90] | ((u32)c->apu.wv.ram[bank][a - 0x90 + 1] << 8);
}
