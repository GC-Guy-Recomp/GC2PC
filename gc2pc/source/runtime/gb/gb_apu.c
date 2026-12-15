/* gc2pc Game Boy / Game Boy Color core: sound (T99z85).  The four channels (two squares, wave, noise) as in the Game Boy Advance
 * model (gba_apu.c), at the Game Boy's own register addresses (FF10-FF26, wave RAM FF30-FF3F), mixed with NR50/NR51 and sampled
 * at 32768 Hz (one sample every 128 dots).  Sound runs lazily: it is brought up to date before a sound register is read or
 * written, and when the samples are taken. */
#include "gb.h"

#define SAMPLE_DOTS 128
#define SEQ_DOTS 8192   /* the 512 Hz frame sequencer: lengths 256 Hz, sweep 128 Hz, envelopes 64 Hz */

static const u8 kDuty[4] = {0x01, 0x81, 0x87, 0x7e};   /* 12.5%, 25%, 50%, 75%: bit (7 - pos) is high */
static const u8 kMask[0x30] = {   /* bits that read back as 1 (FF10-FF3F) */
    0x80, 0x3f, 0x00, 0xff, 0xbf, 0xff, 0x3f, 0x00, 0xff, 0xbf, 0x7f, 0xff, 0x9f, 0xff, 0xbf, 0xff,
    0xff, 0x00, 0x00, 0xbf, 0x00, 0x00, 0x70, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

void gb_apu_init(Gb* g) {
    GbApu* a = &g->apu;
    memset(a, 0, sizeof *a);
    a->t = g->cycles; a->next_sample = g->cycles + SAMPLE_DOTS;
    a->nz.lfsr = 0x7fff; a->nz.per = 8;
    for (int i = 0; i < 2; i++) a->sq[i].t = 2048 * 4;
    a->wv.t = 2048 * 2; a->nz.t = 8;
}

static void env_clock(int* vol, int up, int per, int* t) {
    if (!per) return;
    if (--*t > 0) return;
    *t = per;
    if (up && *vol < 15) (*vol)++; else if (!up && *vol > 0) (*vol)--;
}
static int sweep_calc(GbSquare* q) { const int d = q->shadow >> q->sw_shift; return q->sw_neg ? q->shadow - d : q->shadow + d; }
static void seq_step(Gb* g) {
    GbApu* a = &g->apu;
    const int s = a->seq; a->seq = (a->seq + 1) & 7;
    if (!(s & 1)) {
        for (int i = 0; i < 2; i++) { GbSquare* q = &a->sq[i]; if (q->len_en && q->len > 0 && --q->len == 0) q->on = 0; }
        if (a->wv.len_en && a->wv.len > 0 && --a->wv.len == 0) a->wv.on = 0;
        if (a->nz.len_en && a->nz.len > 0 && --a->nz.len == 0) a->nz.on = 0;
    }
    if (s == 2 || s == 6) {
        GbSquare* q = &a->sq[0];
        if (--q->sw_t <= 0) {
            q->sw_t = q->sw_per ? q->sw_per : 8;
            if (q->sw_on && q->sw_per) {
                const int nf = sweep_calc(q);
                if (nf > 2047) q->on = 0;
                else if (q->sw_shift) {
                    q->shadow = nf; q->freq = nf;
                    g->io[0x13] = (u8)nf; g->io[0x14] = (u8)((g->io[0x14] & 0xf8) | (nf >> 8));
                    if (sweep_calc(q) > 2047) q->on = 0;
                }
            }
        }
    }
    if (s == 7) {
        for (int i = 0; i < 2; i++) env_clock(&a->sq[i].vol, a->sq[i].env_up, a->sq[i].env_per, &a->sq[i].env_t);
        env_clock(&a->nz.vol, a->nz.env_up, a->nz.env_per, &a->nz.env_t);
    }
}
static inline void advance(s32* t, s32 per, s32 d, int* pos, int mask) {
    *t -= d;
    if (*t > 0) return;
    const s32 n = (-*t) / per + 1;
    *t += n * per;
    *pos = (*pos + n) & mask;
}
static void noise_steps(GbApu* a, s32 d) {
    a->nz.t -= d;
    while (a->nz.t <= 0) {
        a->nz.t += a->nz.per;
        const u32 bit = (a->nz.lfsr ^ (a->nz.lfsr >> 1)) & 1;
        a->nz.lfsr = (a->nz.lfsr >> 1) | (bit << 14);
        if (a->nz.narrow) a->nz.lfsr = (a->nz.lfsr & ~0x40u) | (bit << 6);
    }
}
static void mix(Gb* g) {
    GbApu* a = &g->apu;
    s32 L = 0, R = 0;
    if (a->on) {
        s32 v[4] = {0, 0, 0, 0};
        for (int i = 0; i < 2; i++) { const GbSquare* q = &a->sq[i]; if (q->on && q->dac) v[i] = ((kDuty[q->duty] >> (7 - q->pos)) & 1) ? q->vol : -q->vol; }
        if (a->wv.on && a->wv.dac) {
            const u8 b = g->io[0x30 + (a->wv.pos >> 1)];
            const s32 s = (s32)((a->wv.pos & 1) ? (b & 15) : (b >> 4));
            const int sh = a->wv.vol == 0 ? 4 : a->wv.vol - 1;
            v[2] = ((s >> sh) * 2) - (a->wv.vol == 0 ? 0 : (15 >> sh));
        }
        if (a->nz.on && a->nz.dac) v[3] = (a->nz.lfsr & 1) ? -a->nz.vol : a->nz.vol;
        const u8 pan = g->io[0x25], vol = g->io[0x24];
        for (int i = 0; i < 4; i++) { if ((pan >> (4 + i)) & 1) L += v[i]; if ((pan >> i) & 1) R += v[i]; }
        L *= ((vol >> 4) & 7) + 1; R *= (vol & 7) + 1;   /* up to +-480 */
    }
    if (a->out_n >= 8192) a->out_n = 0;
    a->out[2 * a->out_n] = (s16)(L * 56); a->out[2 * a->out_n + 1] = (s16)(R * 56);
    a->out_n++;
}
static void run_to(Gb* g, s64 t) {
    GbApu* a = &g->apu;
    while (a->t < t) {
        s64 nx = t;
        if (a->next_sample < nx) nx = a->next_sample;
        const s64 next_seq = (a->t / SEQ_DOTS + 1) * SEQ_DOTS;
        if (next_seq < nx) nx = next_seq;
        const s32 d = (s32)(nx - a->t);
        if (d > 0) {
            for (int i = 0; i < 2; i++) { GbSquare* q = &a->sq[i]; advance(&q->t, (2048 - q->freq) * 4, d, &q->pos, 7); }
            advance(&a->wv.t, (2048 - a->wv.freq) * 2, d, &a->wv.pos, 31);
            noise_steps(a, d);
        }
        a->t = nx;
        if (nx == next_seq && a->on) seq_step(g);
        if (nx == a->next_sample) { mix(g); a->next_sample += SAMPLE_DOTS; }
    }
}
void gb_apu_run(Gb* g) { run_to(g, g->cycles); }
void gb_apu_div_tick(Gb* g) { (void)g; }   /* (the sequencer runs on its own 512 Hz count) */
int gb_apu_take(Gb* g, s16* out, int max) {
    GbApu* a = &g->apu;
    gb_apu_run(g);
    const int n = a->out_n < max ? a->out_n : max;
    memcpy(out, a->out, (size_t)n * 4);
    if (n < a->out_n) memmove(a->out, a->out + 2 * n, (size_t)(a->out_n - n) * 4);
    a->out_n -= n;
    return n;
}

static void square_trigger(Gb* g, int i) {
    GbSquare* q = &g->apu.sq[i];
    const u8 env = g->io[i ? 0x17 : 0x12];
    q->on = q->dac; if (q->len == 0) q->len = 64;
    q->t = (2048 - q->freq) * 4;
    q->vol = env >> 4; q->env_up = (env >> 3) & 1; q->env_per = env & 7; q->env_t = q->env_per;
    if (i == 0) {
        const u8 sw = g->io[0x10];
        q->shadow = q->freq; q->sw_per = (sw >> 4) & 7; q->sw_neg = (sw >> 3) & 1; q->sw_shift = sw & 7;
        q->sw_t = q->sw_per ? q->sw_per : 8; q->sw_on = q->sw_per || q->sw_shift;
        if (q->sw_shift && sweep_calc(q) > 2047) q->on = 0;
    }
}
void gb_apu_write(Gb* g, u8 r, u8 v) {
    GbApu* p = &g->apu;
    gb_apu_run(g);
    if (r >= 0x30 && r < 0x40) { g->io[r] = v; return; }   /* wave RAM */
    if (!p->on && r != 0x26) {   /* with sound off only the length counters can be written (on the Game Boy) */
        if (r == 0x11) p->sq[0].len = 64 - (v & 63); else if (r == 0x16) p->sq[1].len = 64 - (v & 63);
        else if (r == 0x1b) p->wv.len = 256 - v; else if (r == 0x20) p->nz.len = 64 - (v & 63);
        return;
    }
    g->io[r] = v;
    switch (r) {
    case 0x10: { GbSquare* q = &p->sq[0]; q->sw_per = (v >> 4) & 7; q->sw_neg = (v >> 3) & 1; q->sw_shift = v & 7; break; }
    case 0x11: case 0x16: { GbSquare* q = &p->sq[r == 0x16]; q->len = 64 - (v & 63); q->duty = (v >> 6) & 3; break; }
    case 0x12: case 0x17: { GbSquare* q = &p->sq[r == 0x17]; q->dac = (v & 0xf8) != 0; if (!q->dac) q->on = 0; break; }
    case 0x13: case 0x18: { GbSquare* q = &p->sq[r == 0x18]; q->freq = (q->freq & 0x700) | v; break; }
    case 0x14: case 0x19: {
        const int i = r == 0x19; GbSquare* q = &p->sq[i];
        q->freq = (q->freq & 0xff) | ((v & 7) << 8); q->len_en = (v >> 6) & 1;
        if (v & 0x80) square_trigger(g, i);
        break;
    }
    case 0x1a: p->wv.dac = (v & 0x80) != 0; if (!p->wv.dac) p->wv.on = 0; break;
    case 0x1b: p->wv.len = 256 - v; break;
    case 0x1c: p->wv.vol = (v >> 5) & 3; break;
    case 0x1d: p->wv.freq = (p->wv.freq & 0x700) | v; break;
    case 0x1e:
        p->wv.freq = (p->wv.freq & 0xff) | ((v & 7) << 8); p->wv.len_en = (v >> 6) & 1;
        if (v & 0x80) { p->wv.on = p->wv.dac; if (p->wv.len == 0) p->wv.len = 256; p->wv.t = (2048 - p->wv.freq) * 2; p->wv.pos = 0; }
        break;
    case 0x20: p->nz.len = 64 - (v & 63); break;
    case 0x21: p->nz.dac = (v & 0xf8) != 0; if (!p->nz.dac) p->nz.on = 0; break;
    case 0x22: { const int d = v & 7, s = v >> 4; p->nz.per = (s32)((d ? 16 * d : 8) << s); p->nz.narrow = (v >> 3) & 1; break; }
    case 0x23:
        p->nz.len_en = (v >> 6) & 1;
        if (v & 0x80) {
            const u8 env = g->io[0x21];
            p->nz.on = p->nz.dac; if (p->nz.len == 0) p->nz.len = 64;
            p->nz.vol = env >> 4; p->nz.env_up = (env >> 3) & 1; p->nz.env_per = env & 7; p->nz.env_t = p->nz.env_per;
            p->nz.lfsr = 0x7fff; p->nz.t = p->nz.per;
        }
        break;
    case 0x26:
        if (!(v & 0x80) && p->on) {   /* power off: every sound register clears */
            for (int k = 0x10; k < 0x26; k++) g->io[k] = 0;
            p->sq[0].on = p->sq[1].on = p->wv.on = p->nz.on = 0;
            p->sq[0].dac = p->sq[1].dac = p->wv.dac = p->nz.dac = 0;
        }
        if ((v & 0x80) && !p->on) p->seq = 0;
        p->on = (v & 0x80) != 0;
        break;
    default: break;
    }
}
u8 gb_apu_read(Gb* g, u8 r) {
    GbApu* p = &g->apu;
    gb_apu_run(g);
    if (r >= 0x30 && r < 0x40) return g->io[r];
    if (r == 0x26) return (u8)((p->on ? 0x80 : 0) | 0x70 | (p->sq[0].on ? 1 : 0) | (p->sq[1].on ? 2 : 0) | (p->wv.on ? 4 : 0) | (p->nz.on ? 8 : 0));
    if (r < 0x10 || r > 0x3f) return 0xff;
    return (u8)(g->io[r] | kMask[r - 0x10]);
}
