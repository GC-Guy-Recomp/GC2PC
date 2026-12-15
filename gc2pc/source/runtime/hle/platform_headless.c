#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdlib.h>
/* Headless platform: no window, controllers disconnected. */
#include "hle.h"
void platform_present(void) {   /* headless tests: how far did the game get */
    static unsigned n; n++; if (n <= 3 || n % 300 == 0) fprintf(stderr, "[present] frame %u\n", n);
}
void rt_tb_virtual_frame(u64 ticks_per_frame, double speed);
/* same virtual timebase as the windowed frontend, so headless tests see the same timing behaviour */
void platform_wait_vblank(void) { rt_tb_virtual_frame((u64)(40500000.0 / 59.94), 1.0); }
double platform_retrace_hz(void) { return 59.94; }
#include <time.h>
void platform_sleep_ns(u64 ns) { struct timespec ts = { (time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull) }; nanosleep(&ts, NULL); { extern volatile unsigned long long g_prof_sleep_ns; g_prof_sleep_ns += ns; } }
u64 rt_tb_real_now(void);
/* port 1: connected; GC2PC_PRESS="12:start,20:a" presses buttons at those seconds (0.25 s) for scripted tests */
void platform_pad_read(int port, u8 out[12]) {
    memset(out, 0, 12); if (port) { out[10] = 0xff; return; }
    static u64 t0; if (!t0) t0 = rt_tb_real_now();
    double t = (double)(rt_tb_real_now() - t0) / 40500000.0;
    const char* e = getenv("GC2PC_PRESS"); u16 b = 0;
    while (e && *e) {
        double at = atof(e); const char* k = strchr(e, ':'); if (!k) break; k++;
        u16 m = !strncmp(k, "start", 5) ? 0x1000 : !strncmp(k, "a", 1) ? 0x0100 : !strncmp(k, "b", 1) ? 0x0200 : !strncmp(k, "up", 2) ? 0x0008 : !strncmp(k, "down", 4) ? 0x0004 : 0;
        if (t >= at && t < at + 0.25) b |= m;
        e = strchr(k, ','); if (e) e++;
    }
    out[0] = b >> 8; out[1] = b & 0xff;
    if (b & 0x0100) out[8] = 0xff; if (b & 0x0200) out[9] = 0xff;   /* analog A / B, as a pressed button reads */
}
void platform_pad_init(void) {}
void platform_pad_motor(u32 chan, u32 cmd) { (void)chan; (void)cmd; }
void platform_pad_clamp(u8 st[48]) { (void)st; }
void platform_pad_clamp_circle(u8 st[48]) { (void)st; }

/* headless build: no audio device (virtual clock inside audio.c) */
/* headless audio sink: a real-time 32 kHz clock (so the game's audio callbacks run at the console's rate), and with
 * GC2PC_WAV=<file> the output is written to a WAV file for checking */
#include <time.h>
static double hl_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static double g_hl_t0; static long long g_hl_pushed; static FILE* g_hl_wav; static int g_hl_wav_tried; static long long g_hl_wav_n;
static void hl_wav_hdr(void) {
    unsigned d = (unsigned)(g_hl_wav_n * 4), r = 32000, br = 32000 * 4;
    unsigned char h[44] = {'R','I','F','F',0,0,0,0,'W','A','V','E','f','m','t',' ',16,0,0,0,1,0,2,0,0,0,0,0,0,0,0,0,4,0,16,0,'d','a','t','a',0,0,0,0};
    unsigned t = d + 36; memcpy(h + 4, &t, 4); memcpy(h + 24, &r, 4); memcpy(h + 28, &br, 4); memcpy(h + 40, &d, 4);
    fseek(g_hl_wav, 0, SEEK_SET); fwrite(h, 1, 44, g_hl_wav); fseek(g_hl_wav, 0, SEEK_END); fflush(g_hl_wav);
}
void platform_audio_push(const short* lr, int frames) {
    if (!g_hl_t0) g_hl_t0 = hl_now();
    g_hl_pushed += frames;
    if (!g_hl_wav_tried) { g_hl_wav_tried = 1; const char* w = getenv("GC2PC_WAV"); if (w) { g_hl_wav = fopen(w, "wb"); if (g_hl_wav) hl_wav_hdr(); } }
    if (g_hl_wav) { fwrite(lr, 4, (size_t)frames, g_hl_wav); g_hl_wav_n += frames; if ((g_hl_wav_n & 0x3fff) < frames) hl_wav_hdr(); }
}
int platform_audio_queued(void) {
    if (!g_hl_t0) return 0;
    long long el = (long long)((hl_now() - g_hl_t0) * 32000.0), q = g_hl_pushed - el;
    return q > 0 ? (int)q : 0;
}
volatile long g_heartbeat;   /* presented frames (platform_aurora.cpp in the renderer build) */
volatile unsigned long long g_prof_sleep_ns;
void platform_cpu_xfb(unsigned addr) { (void)addr; }
void platform_pump_os(void) {}   /* T99f: no window */
