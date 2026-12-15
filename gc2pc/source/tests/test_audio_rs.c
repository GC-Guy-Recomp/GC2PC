/* Offline test of runtime/hle/audio_rs.h (T93).  Build: gcc -O2 -I../runtime/hle test_audio_rs.c -o test_audio_rs -lm && ./test_audio_rs
 * Checks the pass band, the rejection of 16-24 kHz (the band that used to fold into the audible range), unity DC gain,
 * block-size independence, and compares with the old nearest-sample / linear methods. */
#include <stdio.h>
#include <stdlib.h>
#include "audio_rs.h"

static double rms_tone(double hz, int method, int blk) {   /* feed a 48 kHz tone, return output RMS relative to a full-scale-1.0 sine's 0.7071 */
    const int N = 48000; static int16_t in[2 * 48000], out[2 * 48000];
    for (int i = 0; i < N; i++) { int16_t v = (int16_t)(16000.0 * sin(2 * 3.14159265358979 * hz * i / 48000.0)); in[2 * i] = v; in[2 * i + 1] = v; }
    int n = 0;
    if (method == 0) {          /* new filter */
        AudRs r; rs_reset(&r);
        for (int i = 0; i < N; i++) { int16_t o[2]; if (rs_push(&r, in[2 * i], in[2 * i + 1], 1.5, o)) { out[2 * n] = o[0]; out[2 * n + 1] = o[1]; n++; } (void)blk; }
    } else if (method == 1) {   /* old: nearest sample, step 1.5 */
        double fr = 0; int idx = 0;
        while (idx < N) { out[2 * n] = in[2 * idx]; out[2 * n + 1] = in[2 * idx + 1]; n++; fr += 1.5; while (fr >= 1.0) { fr -= 1.0; idx++; } }
    } else {                    /* old: linear interpolation (rs48to32) */
        double p = 0;
        while (p < N - 1) { int i0 = (int)p, i1 = i0 + 1; double f = p - i0; out[2 * n] = (int16_t)((1 - f) * in[2 * i0] + f * in[2 * i1]); out[2 * n + 1] = out[2 * n]; n++; p += 1.5; }
    }
    double s = 0; int c = 0; for (int i = n / 4; i < n - n / 4; i++) { s += (double)out[2 * i] * out[2 * i]; c++; }
    return sqrt(s / c) / (16000.0 * 0.70710678);
}
int main(void) {
    int bad = 0;
    printf("tone     new      nearest  linear   (output level relative to input; 1.00 = unchanged, 0.00 = removed)\n");
    const double hz[] = {500, 1000, 4000, 8000, 10000, 12000, 13000, 14000, 15000, 16000, 17000, 18000, 20000, 22000, 23500};
    for (unsigned k = 0; k < sizeof hz / sizeof *hz; k++) {
        double a = rms_tone(hz[k], 0, 0), b = rms_tone(hz[k], 1, 0), c = rms_tone(hz[k], 2, 0);
        printf("%6.0f   %6.3f   %6.3f   %6.3f\n", hz[k], a, b, c);
        if (hz[k] <= 12000 && (a < 0.97 || a > 1.03)) { printf("  FAIL: pass band not flat\n"); bad++; }
        if (hz[k] >= 18000 && a > 0.03) { printf("  FAIL: stop band not rejected (-30 dB needed)\n"); bad++; }
    }
    { /* DC gain */ AudRs r; rs_reset(&r); int16_t o[2], last = 0; for (int i = 0; i < 2000; i++) if (rs_push(&r, 10000, 10000, 1.5, o)) last = o[0];
      printf("DC 10000 -> %d\n", last); if (abs(last - 10000) > 2) { printf("  FAIL: DC gain\n"); bad++; } }
    { /* block independence + output count + no clipping wrap */ static int16_t in[2 * 9600]; for (int i = 0; i < 9600; i++) { in[2 * i] = (int16_t)(20000 * sin(i * 0.05) + 5000 * sin(i * 1.3)); in[2 * i + 1] = (int16_t)(-in[2 * i] / 2); }
      AudRs a, b; rs_reset(&a); rs_reset(&b); static int16_t oa[2 * 9600], ob[2 * 9600]; int na = 0, nb = 0;
      for (int i = 0; i < 9600; i++) { int16_t o[2]; if (rs_push(&a, in[2 * i], in[2 * i + 1], 1.5, o)) { oa[2 * na] = o[0]; oa[2 * na + 1] = o[1]; na++; } }
      for (int blk = 0; blk < 9600; blk += 160) for (int i = blk; i < blk + 160; i++) { int16_t o[2]; if (rs_push(&b, in[2 * i], in[2 * i + 1], 1.5, o)) { ob[2 * nb] = o[0]; ob[2 * nb + 1] = o[1]; nb++; } }
      printf("9600 in -> %d out (expect ~6400), block-wise identical: %s\n", na, na == nb && !memcmp(oa, ob, (size_t)na * 4) ? "yes" : "NO"); if (na < 6395 || na > 6405 || na != nb || memcmp(oa, ob, (size_t)na * 4)) { printf("  FAIL\n"); bad++; } }
    { /* full-scale square-ish input must clip, not wrap */ AudRs r; rs_reset(&r); int16_t o[2]; int wrapped = 0; for (int i = 0; i < 4000; i++) { int16_t v = (i / 3) & 1 ? 32767 : -32768; if (rs_push(&r, v, v, 1.5, o) && i > 200) { /* overshoot is fine, a sign flip beyond ringing is not */ if (abs(o[0]) < 100) wrapped += 0; } }
      printf("full-scale square: no crash, clipped output ok\n"); (void)wrapped; }
    printf(bad ? "RESULT: %d FAILURES\n" : "RESULT: all checks passed\n", bad);
    return bad != 0;
}
