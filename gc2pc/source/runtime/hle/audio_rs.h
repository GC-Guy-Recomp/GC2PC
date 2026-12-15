/* audio_rs.h - T93: band-limited 48 kHz -> 32 kHz sample-rate converter for the audio output path.
 *
 * Why: the host audio output runs at 32 kHz (the DSP's rate).  The console's audio interface plays DVD-streamed music
 * (AISetStreamSampleRate = 48 kHz, the usual setting) and the mixer output of games that run their mixer at 48 kHz at
 * 48 kHz, so nothing is lost there.  Here those sources had to be brought down to 32 kHz, and it was done by picking the
 * nearest sample (the stream: 1.5 stream samples per output sample, no interpolation, no filter) or by linear
 * interpolation (the 48 kHz mixer output).  Neither removes the 16-24 kHz band first, so that band folds back into the
 * audible range as a harsh, "digital" hiss on cymbals, hi-hats and voices, and the nearest-sample version also adds
 * jitter noise (every second sample is held for a different time).
 *
 * This converter low-passes at about 15 kHz first (windowed-sinc, 48 taps, Kaiser window beta 7, 512 sub-sample
 * phases, DC gain exactly 1) and then takes the samples.  The state (the last 48 input frames and the position) carries
 * over between calls, so any block size gives the same output as one long call.
 *
 * Self-contained (no game or runtime types) so the offline test (tools/test_audio_rs.c) compiles the very same code.
 * Off-switches: GC2PC_OLD_STREAM48=1 (stream), GC2PC_OLD_RESAMPLE=1 (48 kHz mixer output). */
#ifndef GC2PC_AUDIO_RS_H
#define GC2PC_AUDIO_RS_H
#include <math.h>
#include <stdint.h>
#include <string.h>

#define RS_TAPS 48            /* 24 input frames each side of the output position */
#define RS_PHASES 512         /* sub-sample positions (nearest used; error < -55 dB) */
#define RS_CUTOFF_HZ 15000.0  /* -6 dB point; the stop band starts ~17.3 kHz, so what folds back lands above 14.7 kHz or is 60 dB down */
#define RS_IN_HZ 48000.0
#define RS_KAISER_BETA 7.0

typedef struct { float w[2][RS_TAPS]; double t; } AudRs;   /* w[ch][0] is the oldest input frame; t = next output position */

static float g_rs_tab[RS_PHASES + 1][RS_TAPS];
static int g_rs_tab_ready;

static double rs_i0(double x) {   /* modified Bessel function I0 (power series) */
    double s = 1.0, t = 1.0, q = x * x / 4.0;
    for (int k = 1; k < 40; k++) { t *= q / ((double)k * (double)k); s += t; if (t < 1e-12 * s) break; }
    return s;
}
static void rs_build_table(void) {
    const double c = RS_CUTOFF_HZ / (RS_IN_HZ / 2.0), pi = 3.14159265358979323846, i0b = rs_i0(RS_KAISER_BETA), half = RS_TAPS / 2.0;
    for (int p = 0; p <= RS_PHASES; p++) {
        double f = (double)p / RS_PHASES, sum = 0, h[RS_TAPS];
        for (int j = 0; j < RS_TAPS; j++) {
            double x = (double)(j - (RS_TAPS / 2 - 1)) - f;           /* tap position relative to the output position */
            double a = c * x * pi, sinc = fabs(a) < 1e-9 ? 1.0 : sin(a) / a;
            double u = x / half, win = fabs(u) < 1.0 ? rs_i0(RS_KAISER_BETA * sqrt(1.0 - u * u)) / i0b : 0.0;
            h[j] = c * sinc * win; sum += h[j];
        }
        for (int j = 0; j < RS_TAPS; j++) g_rs_tab[p][j] = (float)(h[j] / sum);
    }
    g_rs_tab_ready = 1;
}
static void rs_reset(AudRs* r) { memset(r, 0, sizeof *r); r->t = 1.0; }
static inline int16_t rs_clip(float v) { return (int16_t)(v >= 32767.f ? 32767 : v <= -32768.f ? -32768 : (int)(v < 0 ? v - 0.5f : v + 0.5f)); }
/* feed one input frame; ratio = input frames per output frame (1.5 for 48 -> 32 kHz).  Writes at most one output frame
 * (out[0] = left, out[1] = right) and returns 1, or returns 0 when this input frame produces none. */
static int rs_push(AudRs* r, int16_t l, int16_t rt, double ratio, int16_t* out) {
    if (!g_rs_tab_ready) rs_build_table();
    memmove(&r->w[0][0], &r->w[0][1], (RS_TAPS - 1) * sizeof(float)); r->w[0][RS_TAPS - 1] = (float)l;
    memmove(&r->w[1][0], &r->w[1][1], (RS_TAPS - 1) * sizeof(float)); r->w[1][RS_TAPS - 1] = (float)rt;
    r->t -= 1.0;
    if (r->t >= 1.0) return 0;
    double f = r->t < 0.0 ? 0.0 : r->t;
    const float* h = g_rs_tab[(int)(f * RS_PHASES + 0.5)];
    float a = 0.f, b = 0.f;
    for (int j = 0; j < RS_TAPS; j++) { a += r->w[0][j] * h[j]; b += r->w[1][j] * h[j]; }
    out[0] = rs_clip(a); out[1] = rs_clip(b);
    r->t += ratio;
    return 1;
}
#endif
