/* Video interface timing, DVD file access (host filesystem), controller. */
#include "hle.h"
#include "progsw_rt.h"   /* T99z17: per-program tables and values through the current program */
void hle_starve_check(Ctx* c);
void hle_busy_wait(Ctx* c, unsigned long long ticks); unsigned long long hle_dvd_sync_ticks(unsigned disc_off, unsigned len);
#include <ctype.h>
#include <sys/stat.h>

/* ------------------------------------------------------------------- VI */
static u32 g_retrace_count = 0, g_pre_cb = 0, g_post_cb = 0, g_next_fb = 0;
HLE(VIInit) {}
/* T99z6: counts the game's own VIFlush / VISetNextFrameBuffer / VIWaitForRetrace calls: gx_wrap.cpp tells a display copy the game
 * flips right after (a frame) from one it follows with more drawing and another copy (a mid-frame clear, gc2pc_zclearcopy). */
unsigned g_vi_game_flips;
HLE(VIFlush) { g_vi_game_flips++; }
HLE(VISetBlack) {}
static int g_fb_dirty = 0;
static u32 g_nfb, g_nwait, g_ncopy;
/* a frame was copied to the XFB (GXCopyDisp): show it at the next retrace, even if the game keeps the same XFB address */
static u32 g_retrace_count_at_copy;
void hle_vi_frame_ready(void) { if (!g_legacy_sched) g_fb_dirty = 1; g_ncopy++; g_retrace_count_at_copy = g_retrace_count; }
static int g_copy_mode = 0;   /* frames are shown at GXCopyDisp (hle_vi_copydisp_done) */
/* A game that shows its frames through GXCopyDisp also names the XFB here every frame: that must not queue a second
 * present (it showed whatever part of the next frame was drawn by the retrace: Dragon Ball Z / Billy Hatcher /
 * Strikers flashed, and the fps counter read double).  Games that never copy to the XFB still present from here. */
/* A game that names an XFB without having copied a frame to it for a while wrote that frame with the CPU (movie
 * players decoding straight to YUV 4:2:2: Viewtiful Joe's HVQM4 intro).  The renderer never saw it, nothing was
 * presented and Windows called the game "not responding": the platform layer shows that XFB as an image instead. */
void platform_cpu_xfb(u32 addr);
/* T63: the frame buffers the game has asked the VI to show.  A display copy (GXCopyDisp) into memory that is none of
 * them is never seen on the console (Digimon World 4 copies into a spare buffer only to clear the picture after
 * drawing an offscreen texture); gx_wrap.cpp then does not present it (hle_vi_fb_shown). */
static u32 g_vi_fbs[8]; static int g_vi_nfbs;
static void vi_note_fb(u32 a) {
    a &= 0x03ffffffu; if (!a) return;
    for (int i = 0; i < g_vi_nfbs; i++) if (g_vi_fbs[i] == a) return;
    if (g_vi_nfbs < 8) g_vi_fbs[g_vi_nfbs++] = a; else { memmove(g_vi_fbs, g_vi_fbs + 1, 7 * sizeof(u32)); g_vi_fbs[7] = a; }
}
/* 1: a copy to 'a' lands in (or near the start of) a buffer the VI shows, or too little is known yet; 0: it does not */
int hle_vi_fb_shown(u32 a) {
    a &= 0x03ffffffu;
    if (g_nfb < 60 || !g_vi_nfbs) return 1;
    for (int i = 0; i < g_vi_nfbs; i++) if (a >= g_vi_fbs[i] && a < g_vi_fbs[i] + 720u * 576u * 2u) return 1;   /* a copy into part of a shown buffer (two-pass copies) counts */
    return 0;
}
HLE(VISetNextFrameBuffer) {
    g_vi_game_flips++;   /* T99z6 */
    { static int tr = -1, k; if (tr < 0) tr = getenv("GC2PC_VITRACE") != NULL; if (tr && k++ < 6) fprintf(stderr, "[vi] VISetNextFrameBuffer %08x lr=%08x\n", ARG(0), c->lr); }
    g_next_fb = ARG(0); g_nfb++;
    vi_note_fb(ARG(0));
    { static int xl = -1; static unsigned xn; if (xl < 0) xl = getenv("GC2PC_XFBLOG") != NULL; if (xl && xn++ < 3000) fprintf(stderr, "[xfb] VISetNextFrameBuffer(%08x) lr=%08x thread %d\n", ARG(0), c->lr, 0); }
    if (!g_legacy_sched && g_next_fb) {
        /* The XFB counts as written by the CPU only when its memory changes while nothing is copied to it: a game
         * that just stops copying for a while (a loading pause: Pokemon XD) keeps its last presented frame. */
        static u32 fb_addr[4], fb_hash[4]; static int fb_n, cpu_on;
        u32 h = 2166136261u;
        for (u32 o = 0; o < 640u * 480u * 2u; o += 128u) h = (h ^ LD32(g_next_fb + o)) * 16777619u;
        int k; for (k = 0; k < fb_n && fb_addr[k] != g_next_fb; k++) {}
        if (k == fb_n) { if (fb_n < 4) { fb_addr[fb_n] = g_next_fb; fb_hash[fb_n] = h; fb_n++; } k = -1; }
        if (g_retrace_count - g_retrace_count_at_copy <= 3) cpu_on = 0;
        else if (!cpu_on && k >= 0 && fb_hash[k] != h) cpu_on = 1;
        if (k >= 0) fb_hash[k] = h;
        if (cpu_on) {
            static int said; if (!said++) fprintf(stderr, "[vi] frames written to the XFB by the CPU (no GXCopyDisp): showing XFB %08x\n", g_next_fb);
            platform_cpu_xfb(g_next_fb); g_fb_dirty = 1; return;
        }
    }
    if (!g_copy_mode) g_fb_dirty = 1;
}
/* the SDK's __VIRetraceCount in small data is kept in step, for game copies of VIGetRetraceCount the host does not replace */
void hle_wake_key(Ctx* c, u32 key); void hle_wait_on(Ctx* c, u32 key);
#define RETRACE_KEY 0xffff0001u   /* threads sleeping in VIWaitForRetrace */
unsigned hle_vi_retrace_count(void) { return g_retrace_count; }
static void vi_count(Ctx* c) { g_retrace_count++; { extern void rt_code_read_tick(u32 now); rt_code_read_tick(g_retrace_count); extern void hle_frec_retrace(void); hle_frec_retrace(); extern void hle_vgpu_retrace(void); hle_vgpu_retrace(); } hle_wake_key(NULL, RETRACE_KEY); if (g_vi_retrace_sda_ok && c->r[13]) ST32(c->r[13] + (u32)g_vi_retrace_sda, g_retrace_count); }
HLE(VIGetRetraceCount) { RET(g_retrace_count); }
HLE(VIGetTvFormat) { RET(0); }          /* VI_NTSC */
/* Progressive output: always the same field (alternating made field-rendered games shake).
 * T62 (default; GC2PC_VIFIELD=0 = the old fixed field): inside a retrace callback the field alternates every retrace, as on an
 * interlaced console.  A movie player that times its frames by field from its retrace callback (Mario Kart: Double Dash!!'s
 * THP player shows the next frame only on the field the movie expects) never got that field: the intro stayed on its
 * first frame, and with it the movie's sound, whose decoding waits for the pictures.  Calls from game code outside the
 * callbacks (how field-rendering games choose a field) still get the fixed one. */
static int g_in_vi_cb;
HLE(VIGetNextField) {
    static int on = -1; if (on < 0) { const char* e = getenv("GC2PC_VIFIELD"); on = !(e && *e == '0'); }
    if (on && g_in_vi_cb) { RET((g_retrace_count & 1) ^ 1); return; }
    RET(1);
}
HLE(VIGetDTVStatus) { RET(0); }
HLE(VISetPreRetraceCallback) { u32 old = g_pre_cb; g_pre_cb = ARG(0); RET(old); }
static u32 g_npostcb;   /* T99f: post-retrace callbacks run (stall report) */
void hle_vi_cb_info(u32* pre, u32* post, u32* npost) { *pre = g_pre_cb; *post = g_post_cb; *npost = g_npostcb; }
HLE(VISetPostRetraceCallback) { u32 old = g_post_cb; g_post_cb = ARG(0); RET(old); }
void hle_OSYieldThread(Ctx* c);
/* One video retrace: show a queued frame, bump the counter, run the game's retrace callbacks. */
int hle_thread_index(void);
static u32 g_npresent;
void hle_run_main_now(Ctx* c);
/* called on the main thread whenever it gets the CPU back: present a frame another thread queued */
static void vi_present(int at_retrace);
void hle_present_ctx(Ctx* c);   /* T96: thread.c */
void hle_vi_main_turn(void) { if (g_fb_dirty && !g_legacy_sched) vi_present(0); }
/* The game finished a frame (GXCopyDisp just went into the command stream): show it now, before the game issues a
 * single command of its next frame.  Presenting later, at the next 60 Hz tick, cut whatever part of the next frame
 * had already been issued off the frame it belongs to: the renderer starts a fresh frame at every present, so the
 * first part of the following frame was lost (Super Mario Sunshine's black sky and grey sea - only what it drew after
 * the tick survived - and the flashing in Billy Hatcher and Mario Strikers).  Only the main thread may present; a
 * frame finished by another thread hands the CPU to the main thread right here. */
static int g_vi_busy;
u64 rt_tb_real_now(void);
/* real time: the frontend may run a virtual timebase that only advances once per retrace, which would never reach the next retrace */
static u64 vi_now(void) { return rt_tb_real_now(); }
/* T95: real time of the last presented frame (thread.c's load turbo: how long the picture has been frozen) */
static u64 g_last_present_tb;
unsigned hle_ms_without_present(void) {
    static u64 first; const u64 now = vi_now(); if (!first) first = now;
    const u64 since = g_last_present_tb ? g_last_present_tb : first;
    return now > since ? (unsigned)((now - since) / 40500u) : 0;
}
/* THE retrace clock (timebase ticks).  There used to be two: the event poll ran a retrace every 1/60 s of real time and
 * the frontend then slept to its own 59.94 Hz deadline inside it - in the middle of the game's frame.  The two drifted
 * apart by 1/60 ms per frame, so after ~17 s every retrace stole up to a whole frame of sleep from the game: frames
 * started to take 2-3 retraces (Billy Hatcher, Dragon Ball Z, Sunshine, Baseball got slower the longer they ran, and a
 * pause - clicking out of the window - reset both clocks and "fixed" it).  Now a retrace fires when this one clock says
 * so, nothing sleeps while the game is working, and the CPU only sleeps when every thread is waiting. */
static u64 g_rt_due;
static u64 retrace_period(void) { double hz = platform_retrace_hz(); if (hz < 1.0) hz = 1.0; return (u64)(40500000.0 / hz); }
static int retrace_due(void) {
    u64 now = vi_now(), per = retrace_period();
    if (!g_rt_due) { g_rt_due = now + per; return 0; }
    if (now < g_rt_due) return 0;
    g_rt_due += per;   /* a late retrace keeps the average rate (the next one comes a little sooner)... */
    if (now >= g_rt_due + per) g_rt_due = now + per;   /* ...but after a hitch or a pause start over instead of bursting */
    return 1;
}
u64 hle_vi_until_retrace_ns(void) {
    u64 now = vi_now();
    if (g_legacy_sched || !g_rt_due || now >= g_rt_due) return 0;
    return (g_rt_due - now) * 2000ull / 81ull;   /* 40.5 MHz ticks -> ns */
}
static void sleep_until_retrace(void) { u64 ns = hle_vi_until_retrace_ns(); if (ns) platform_sleep_ns(ns); }
/* The screen shows one frame per retrace: g_shown is the retrace that shows the last presented frame (the next one).
 * Every present goes through vi_present, so no path can show two frames in one retrace (Mario Superstar Baseball
 * presented from a second thread and ran at 120 fps).  A frame that is not allowed yet stays queued (g_fb_dirty) and the
 * next retrace shows it. */
static u32 g_shown = 0;
/* T99z81 gc2pc_cpuxfbscan (SSX Tricky: the boot videos were black while their sound played).  A movie player that writes its
 * frames straight into the XFB the VI shows (SSX Tricky points the write-gather pipe at the XFB, one line at a time) and never
 * copies a frame with GXCopyDisp or names the XFB again was not seen: the frames written by the CPU are only looked for when the
 * game calls VISetNextFrameBuffer, and SSX calls it once, at boot.  Now, while no display copy has been made for 6 retraces, the
 * XFB the VI shows is sampled every other retrace; when it changes, it is shown as written (as VISetNextFrameBuffer's check does).
 * GC2PC_NO_CPUXFBSCAN=1: as before. */
static void cpu_xfb_scan(void) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_CPUXFBSCAN") != NULL;
    static u32 last_fb, last_hash; static int have;
    if (off || g_legacy_sched || !g_next_fb || (g_retrace_count & 1)) return;
    if (g_retrace_count - g_retrace_count_at_copy <= 6) { have = 0; return; }   /* the game shows its frames with display copies */
    u32 h = 2166136261u;
    for (u32 o = 0; o < 640u * 480u * 2u; o += 128u) h = (h ^ LD32(g_next_fb + o)) * 16777619u;
    if (have && last_fb == g_next_fb && h != last_hash) {
        static unsigned nl; if (nl++ < 2) fprintf(stderr, "[vi] T99z81: the XFB %08x changes while nothing is copied to it (frames written by the CPU): showing it\n", g_next_fb);
        platform_cpu_xfb(g_next_fb); g_fb_dirty = 1;
    }
    last_fb = g_next_fb; last_hash = h; have = 1;
}
static int frame_allowed(void) { return (s32)(g_shown - g_retrace_count) <= 0; }
int hle_in_render_wait(void);   /* T99y: thread.c */
static void vi_present(int at_retrace) {
    if (!at_retrace && !g_legacy_sched && !frame_allowed()) return;   /* stays queued for the next retrace */
    if (hle_in_render_wait()) return;   /* T99y: never a present inside the renderer's own wait (the game's audio code reached a retrace): stays queued */
    { static int dump = -1; static unsigned dn; extern volatile unsigned g_rawwrites; if (dump < 0) dump = getenv("GC2PC_FIFODUMP") != NULL;
      if (dump && dn < 4000) { dn++; fprintf(stderr, "[present] #%u raw writes so far %u (thread %d, at_retrace %d, busy %d)\n", g_npresent, g_rawwrites, hle_thread_index(), at_retrace, g_vi_busy); } }
    g_fb_dirty = 0; g_npresent++; g_last_present_tb = vi_now(); g_shown = g_retrace_count + 1; platform_present();
}
static void vi_retrace(Ctx* c) {
    g_vi_busy = 1;
    if (g_fb_dirty) {   /* show a queued frame; only the main thread may touch the window, so borrow it if another thread is running */
        if (!frame_allowed()) {}   /* a frame was already shown for this retrace (a game that copies twice per retrace): this one waits */
        else if (hle_thread_index() == 0) { hle_present_ctx(c); vi_present(1); hle_present_ctx(NULL); }   /* T96: see gc2pc_render_wait_hook (thread.c) */
        else hle_run_main_now(c);
    }
    { static int dump = -1; static unsigned dn; extern volatile unsigned g_rawwrites, g_rawwrites_at_block; u32 hle_int_get(void); if (dump < 0) dump = getenv("GC2PC_FIFODUMP") != NULL;
      if (dump && dn < 4000) { dn++; fprintf(stderr, "[retrace] %u: %u raw writes since the last copy block, interrupts %s, thread %d, lr %08x\n", g_retrace_count, g_rawwrites - g_rawwrites_at_block, hle_int_get() ? "on" : "OFF", hle_thread_index(), c->lr); } }
    { static int jd = -1; if (jd < 0) jd = getenv("GC2PC_XDJOBS") != NULL;   /* diagnostics (Pokemon XD): its XFB job table at 804e6ba8 */
      if (jd) { u32 t = 0x804e6ba8u; fprintf(stderr, "[jobs] retrace %u thread %d: n=%u cur=%08x states:", g_retrace_count, hle_thread_index(), (unsigned)LD8(t + 0x58), LD32(t + 0x54)); for (u32 i = 0; i < LD8(t + 0x58) && i < 8; i++) fprintf(stderr, " %u", LD32(t + 0x3c + 8 * i)); fprintf(stderr, " | 8c=%u 8d=%u 60=%u 6c=%u 70=%u\n", (unsigned)LD8(t + 0x8c), (unsigned)LD8(t + 0x8d), LD32(t + 0x60), LD32(t + 0x6c), LD32(t + 0x70)); } }
    cpu_xfb_scan();   /* T99z81 */
    vi_count(c);
    { static int tr = -1; static u32 nfb; if (tr < 0) tr = getenv("GC2PC_VITRACE") != NULL; if (tr && !(g_retrace_count % 30)) fprintf(stderr, "[vi] retrace %u (t=%.2fs) presented %u copies %u  wait-for-retrace calls %u thread %d dirty %d\n", g_retrace_count, (double)vi_now() / 40500000.0, g_npresent, g_ncopy, g_nwait, hle_thread_index(), g_fb_dirty); (void)nfb; }
    g_in_vi_cb = 1;
    if (g_pre_cb)  hle_call_guest(c, g_pre_cb, g_retrace_count, 0, 0, 0);
    if (g_post_cb) { hle_call_guest(c, g_post_cb, g_retrace_count, 0, 0, 0); g_npostcb++; }
    g_in_vi_cb = 0;
    { extern u32 g_pad_sampling_cb; if (g_pad_sampling_cb) hle_call_guest(c, g_pad_sampling_cb, 0, 0, 0, 0); }   /* SI sampled the pads */
    g_vi_busy = 0;
}
HLE(VIWaitForRetrace) {
    g_nwait++; g_vi_game_flips++;   /* T99z6 */
    { static int tr = -1; static u32 lrs[16], cnt[16], tot; if (tr < 0) tr = getenv("GC2PC_VIWAIT") != NULL;   /* diagnostics: who waits for the retrace */
      if (tr) { int i; for (i = 0; i < 16 && lrs[i] && lrs[i] != c->lr; i++); if (i < 16) { lrs[i] = c->lr; cnt[i]++; }
        if (++tot % 600 == 0) { fprintf(stderr, "[viwait]"); for (i = 0; i < 16 && lrs[i]; i++) fprintf(stderr, " %08x:%u", lrs[i], cnt[i]); fprintf(stderr, "\n"); } } }
    if (g_legacy_sched) {   /* exactly the TTYD port's original sequence */
        if (g_fb_dirty) { g_fb_dirty = 0; platform_present(); }
        while (!retrace_due()) { u64 n = vi_now(); if (g_rt_due > n) platform_sleep_ns((g_rt_due - n) * 2000ull / 81ull); }
        platform_wait_vblank(); vi_count(c);
        g_in_vi_cb = 1;
        if (g_pre_cb)  hle_call_guest(c, g_pre_cb, g_retrace_count, 0, 0, 0);
        if (g_post_cb) hle_call_guest(c, g_post_cb, g_retrace_count, 0, 0, 0);
        g_in_vi_cb = 0;
        hle_poll_events(c); hle_OSYieldThread(c); return;
    }
    if (!g_legacy_sched) {   /* sleep until the next retrace (the 60 Hz event poll): lower-priority threads run meanwhile */
        /* no event poll first: a high-priority thread that ran the retrace itself here would wake straight back up
         * and never let lower-priority threads (the main thread) run (Dragon Ball Z's VI threads starved its main) */
        hle_starve_check(c);   /* see thread.c: a lower-priority thread that has had no time for two frames gets a turn */
        u32 t = g_retrace_count;
        u64 w0 = vi_now();
        while (g_retrace_count == t) hle_wait_on(c, RETRACE_KEY);
        { static int tr = -1; static u64 sum; static unsigned n; if (tr < 0) tr = getenv("GC2PC_VIWAIT") != NULL;   /* how much of each frame the waiting thread really sleeps */
          if (tr) { sum += vi_now() - w0; if (++n == 120) { fprintf(stderr, "[viwait] average sleep %.2f ms per retrace wait\n", (double)sum / n / 40500.0); sum = 0; n = 0; } } }
        return;
    }
    hle_poll_events(c);
    /* real hardware preempts: the main thread sleeps in VIWaitForRetrace and the lower-priority DVD/sound threads run.
     * Our threads are cooperative, so give them a turn here (otherwise async file loads never progress). */
    hle_OSYieldThread(c);
}
/* Games that never call VIWaitForRetrace (they wait on a message/flag set by their retrace callback) still need the
 * 60 Hz retrace "interrupt": run it from the event poll when its time has come.  Main thread only (it owns the window). */
int hle_thread_index(void);
static u32 g_npoll, g_nbusy;
void hle_prof_report(Ctx* c);
void platform_pump_os(void);   /* T99f: platform_aurora.cpp */
void hle_vi_poll(Ctx* c) {
    if (g_legacy_sched) return;
    { /* T99f: while no frame has been presented for 200 ms, the main thread (it owns the window) lets Windows deliver the window's
       * messages every 25 ms.  SSX 3 presents nothing between its boot videos while its main thread waits in OSYieldThread for its
       * GPU queue to drain, sometimes for as long as the video's sound lasts; the window showed "Not Responding".  GC2PC_NO_IDLEPUMP=1 = old. */
      static int off = -1; if (off < 0) off = getenv("GC2PC_NO_IDLEPUMP") != NULL;
      if (!off && hle_thread_index() == 0) {
          static u64 lastpump; const u64 n = vi_now(), since = g_last_present_tb ? g_last_present_tb : n;
          if (n - since > 8100000u && n - lastpump > 1012500u) {
              lastpump = n; platform_pump_os();
              static int said; if (!said++) fprintf(stderr, "[vi] T99f: no frame for 200 ms: window messages are handled meanwhile (no \"Not Responding\")\n");
          } } }
    hle_prof_report(c);
    g_npoll++;
    { extern void hle_dump_timers(unsigned retraces, unsigned presents); static u32 seen = ~0u; static u64 since; static int done;   /* T88: a stall report */
      u64 n = vi_now(); if (seen != g_npresent) { seen = g_npresent; since = n; done = 0; }
      else if (!done && since && n - since > 121500000u) { done = 1; hle_dump_timers(g_retrace_count, g_npresent); } }
    if (g_vi_busy) {   /* a retrace is running its callbacks... unless a callback switched stacks and never came back */
        static u64 since; static u32 at;
        if (at != g_retrace_count) { at = g_retrace_count; since = vi_now(); }
        if (vi_now() - since < 8100000u) { g_nbusy++; return; }
        fprintf(stderr, "[vi] a retrace callback never returned (200 ms); retraces resume\n"); g_vi_busy = 0;
    }
    u64 now = vi_now();
    { static u64 last; static int tr = -1; if (tr < 0) tr = getenv("GC2PC_VITRACE") != NULL;
      if (tr && now - last > 40500000ull) { last = now; fprintf(stderr, "[vi] polls %u busy %u retraces %u\n", g_npoll, g_nbusy, g_retrace_count); } }
    (void)now;
    { /* gc2pc_frameopen: see gx_wrap.cpp */
      extern volatile int g_gx_frame_open, g_gx_rawcopy_seen; static u64 since; static int off = -1; if (off < 0) off = getenv("GC2PC_NO_FRAMEOPEN") != NULL;
      if (!off && g_gx_rawcopy_seen && g_gx_frame_open) { u64 n = vi_now(); if (!since) since = n; if (n - since < 4050000u) return; { static unsigned k; if (getenv("GC2PC_FIFODUMP") && k++ < 3000) { extern volatile unsigned g_rawwrites, g_rawwrites_at_dd, g_rawwrites_at_block, g_dd_calls; fprintf(stderr, "[frameopen] retrace %u: open for 100 ms, delivered anyway (thread %d): %u raw writes since the last block, %u since GXSetDrawDone (%u calls)\n", g_retrace_count, hle_thread_index(), g_rawwrites - g_rawwrites_at_block, g_rawwrites - g_rawwrites_at_dd, g_dd_calls); } } }   /* 100 ms */
      since = 0; }
    { /* gc2pc_retraceholdmain: a game that copies its frame in its retrace callback (Pokemon XD) expects the main thread, which has the higher priority,
       * to have drawn the frame before the retrace; here a lower-priority job thread can hold the CPU for a whole retrace period (starvation grant)
       * while the main thread has not started its frame, and the callback then copied a cleared EFB (a black or half-drawn frame about every 7th frame).
       * The retrace waits for the main thread's turn (at most 100 ms).  GC2PC_NO_RETRACEHOLD turns it off. */
      extern volatile int g_gx_rawcopy_seen, g_gx_main_yielded; static u64 since2; static int off2 = -1; if (off2 < 0) off2 = getenv("GC2PC_NO_RETRACEHOLD") != NULL;
      if (!off2 && g_gx_rawcopy_seen && !g_gx_main_yielded && retrace_due()) { u64 n = vi_now(); if (!since2) since2 = n; if (n - since2 < 4050000u) return;
        static int touts; if (++touts >= 3) { off2 = 1; fprintf(stderr, "[vi] the main thread never reached its end-of-frame wait: retraces are no longer held for it (gc2pc_retraceholdmain)\n"); } }
      since2 = 0; }
    if (!retrace_due()) return;
    platform_wait_vblank();   /* bookkeeping + advances the frontend's virtual timebase (no sleep) */
    vi_retrace(c);
}
/* A frame was finished (GXCopyDisp): show it now rather than at the next retrace - presenting later cut whatever part
 * of the next frame had already been issued off the frame it belongs to (the renderer starts a fresh frame at every
 * present: Sunshine's black sky, flashing in Billy Hatcher and Strikers).  The screen shows at most one frame per
 * retrace, so a game that finishes frames faster than that (it never waits for the retrace: Mario Superstar Baseball
 * ran at the monitor's 144 Hz) waits here for the next one.  Only the main thread may present; a frame finished by
 * another thread hands the CPU to the main thread. */
void hle_vi_copydisp_done(Ctx* c) {
    if (g_legacy_sched || !g_fb_dirty) return;
    g_copy_mode = 1;
    if (!frame_allowed() && !g_vi_busy) {   /* finished faster than the screen: wait for the retrace, as vsync would */
        u64 t0 = vi_now();
        { /* T99z91 gc2pc_cdwaitrun (One Piece: Grand Adventure: about 2 minutes of black screen at boot).  This wait held the CPU:
           * the thread slept on the host until the retrace and no other thread ran.  On the console the display copy does not
           * wait; the game waits in VIWaitForRetrace, and lower-priority threads run then.  A game whose frame loop finds the
           * retrace already passed skips that call, so its lower-priority loader thread (One Piece unpacks its data on a thread
           * below the main one) got about 1 ms of CPU every 2 s.  Now, when another thread is ready, this wait sleeps the way
           * VIWaitForRetrace does and the other threads run until the retrace.  GC2PC_NO_CDWAITRUN=1: as before. */
          static int off = -1; if (off < 0) off = getenv("GC2PC_NO_CDWAITRUN") != NULL;
          extern int hle_other_ready(void);
          if (!off && hle_other_ready()) {
              static int said; if (!said++) fprintf(stderr, "[vi] T99z91: other threads run while a display copy waits for the retrace (gc2pc_cdwaitrun)\n");
              const u32 t = g_retrace_count;
              while (g_retrace_count == t && !frame_allowed()) hle_wait_on(c, RETRACE_KEY);
          } }
        while (!frame_allowed() && vi_now() - t0 < 4050000u) { sleep_until_retrace(); hle_vi_poll(c); }   /* never more than 100 ms */
        if (!g_fb_dirty) return;   /* that retrace showed it */
    }
    if (hle_thread_index() == 0) { hle_present_ctx(c); vi_present(0); hle_present_ctx(NULL); }   /* T96: see gc2pc_render_wait_hook (thread.c) */
    else hle_run_main_now(c);
}

/* ------------------------------------------------------------------ DVD */
#define MAXF 4096
/* Files are addressed the way the disc does it: entry numbers are FST indices (sys/fst.bin) and DVDFileInfo.startAddr
 * is the file's real disc offset, so games that walk the FST themselves, use DVDFastOpen(entrynum) with their own
 * numbers, or read by absolute disc offset (DVDReadAbs*) all see a consistent disc.  Paths that are not in the FST
 * (or a disc dumped without sys/) fall back to plain host files with ids >= DVDFS_LOOSE. */
static char g_root[1024] = ".";
static char* g_paths[MAXF]; static int g_nfiles = 0;          /* loose host files (no FST entry) */
#define DVDFS_LOOSE 0x100000
#define DVDFS_LOOSE_START 0xF0000000u                       /* startAddr tag for loose files (beyond any GC disc) */
static u8* g_fst; static u32 g_fst_size, g_fst_n; static char** g_fst_rel; static u32* g_fst_sorted; static u32 g_fst_nfiles;
u8 g_disc_header[0x440]; int g_have_disc_header;
static u32 be32(const u8* p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static int fst_isdir(u32 i) { return g_fst[i * 12] != 0; }
static const char* fst_name(u32 i) { return (const char*)g_fst + g_fst_n * 12 + (be32(g_fst + i * 12) & 0xffffff); }
static u32 fst_w1(u32 i) { return be32(g_fst + i * 12 + 4); }      /* file: disc offset   dir: parent */
static u32 fst_w2(u32 i) { return be32(g_fst + i * 12 + 8); }      /* file: length        dir: next entry after the dir */
static u8* slurp(const char* path, u32* n) {
    FILE* f = fopen(path, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    u8* b = (u8*)malloc(sz > 0 ? sz : 1); if (sz > 0 && fread(b, 1, sz, f) != (size_t)sz) { fclose(f); free(b); return NULL; }
    fclose(f); *n = (u32)sz; return b;
}
static int cmp_off(const void* a, const void* b) { u32 x = fst_w1(*(const u32*)a), y = fst_w1(*(const u32*)b); return x < y ? -1 : x > y; }
static void fst_load(void) {
    char p[1200]; u32 n = 0;
    snprintf(p, sizeof p, "%s/../sys/boot.bin", g_root);
    u8* hb = slurp(p, &n); if (hb && n >= 0x440) { memcpy(g_disc_header, hb, 0x440); g_have_disc_header = 1; } free(hb);
    snprintf(p, sizeof p, "%s/../sys/fst.bin", g_root);
    g_fst = slurp(p, &g_fst_size); if (!g_fst || g_fst_size < 12 || !fst_isdir(0)) { free(g_fst); g_fst = NULL; return; }
    g_fst_n = fst_w2(0); if (g_fst_n * 12 > g_fst_size) { free(g_fst); g_fst = NULL; return; }
    g_fst_rel = (char**)calloc(g_fst_n, sizeof(char*)); g_fst_sorted = (u32*)malloc(g_fst_n * 4);
    /* build relative paths with a directory stack */
    u32 stk_end[64]; char* stk_path[64]; int sp = 0; stk_path[0] = strdup(""); stk_end[0] = g_fst_n;
    for (u32 i = 1; i < g_fst_n; i++) {
        while (sp > 0 && i >= stk_end[sp]) { free(stk_path[sp]); sp--; }
        char buf[1024]; snprintf(buf, sizeof buf, "%s%s%s", stk_path[sp], *stk_path[sp] ? "/" : "", fst_name(i));
        g_fst_rel[i] = strdup(buf);
        if (fst_isdir(i)) { if (sp < 63) { sp++; stk_path[sp] = strdup(buf); stk_end[sp] = fst_w2(i); } }
        else g_fst_sorted[g_fst_nfiles++] = i;
    }
    while (sp >= 0) free(stk_path[sp--]);
    qsort(g_fst_sorted, g_fst_nfiles, 4, cmp_off);
    fprintf(stderr, "[dvd] disc FST: %u entries, %u files\n", g_fst_n, g_fst_nfiles);
}
/* ---- multi-disc games (Tiger Woods 2005, Tales of Symphonia, Resident Evil 4...) --------------------------------
 * Every disc of a set has the same 6-character ID and its number in byte 6 of sys/boot.bin.  The other discs are found
 * next to this one (the folders beside game_dir), so a game that asks for "disc 2" gets it at once - the swap Dolphin
 * does on the game's eject command (cover open, then the new disc a second later), with no cover and no waiting:
 * DVDChangeDisk(Async) switches to the disc the game names, and a file that is only on another disc of the set
 * switches to that disc when the game opens it. */
#define MAXDISC 8
static u32 g_cwd;   /* (defined below) */
static char g_disc_dir[MAXDISC][1024]; static int g_disc_cur = -1, g_disc_scanned;
static int disc_id_of(const char* gamedir, u8 id[8]) {
    char p[1200]; snprintf(p, sizeof p, "%s/sys/boot.bin", gamedir);
    FILE* f = fopen(p, "rb"); if (!f) return 0;
    int ok = fread(id, 1, 8, f) == 8; fclose(f); return ok;
}
#ifdef _WIN32
#include <io.h>
#else
#include <dirent.h>
#endif
static void disc_consider(const char* parent, const char* nm, const u8 me[8]) {   /* another disc of this set? */
    char od[1300]; snprintf(od, sizeof od, "%s/%s", parent, nm); u8 id[8];
    if (!disc_id_of(od, id) || memcmp(id, me, 6) || id[6] == me[6] || id[6] >= MAXDISC || g_disc_dir[id[6]][0]) return;
    snprintf(g_disc_dir[id[6]], sizeof g_disc_dir[0], "%s/files", od);
    fprintf(stderr, "[dvd] disc %d of this game found: %s\n", id[6] + 1, od);
}
static void disc_scan(void) {   /* g_root is "<game_dir>/files" */
    if (g_disc_scanned) return; g_disc_scanned = 1;
    /* the game folder is g_root without its last component (textually: "files" may be a link to elsewhere) */
    char gd[1024]; snprintf(gd, sizeof gd, "%s", g_root);
    { size_t n = strlen(gd); while (n && (gd[n - 1] == '/' || gd[n - 1] == '\\')) gd[--n] = 0;
      while (n && gd[n - 1] != '/' && gd[n - 1] != '\\') n--; if (n) gd[n - 1] = 0; else snprintf(gd, sizeof gd, "%s/..", g_root); }
    u8 me[8]; if (!disc_id_of(gd, me)) return;
    g_disc_cur = me[6] < MAXDISC ? me[6] : 0;
    snprintf(g_disc_dir[g_disc_cur], sizeof g_disc_dir[0], "%s", g_root);
    char parent[1100]; snprintf(parent, sizeof parent, "%s/..", gd);
#ifdef _WIN32
    char pat[1200]; snprintf(pat, sizeof pat, "%s/*", parent);
    struct _finddata_t fd; intptr_t h = _findfirst(pat, &fd);
    if (h != -1) {
        do { if ((fd.attrib & _A_SUBDIR) && fd.name[0] != '.') disc_consider(parent, fd.name, me); } while (_findnext(h, &fd) == 0);
        _findclose(h);
    }
#else
    DIR* dd = opendir(parent);
    if (dd) {
        struct dirent* de;
        while ((de = readdir(dd))) if (de->d_name[0] != '.') disc_consider(parent, de->d_name, me);
        closedir(dd);
    }
#endif
}
static void fst_unload(void) {
    if (g_fst_rel) { for (u32 i = 0; i < g_fst_n; i++) free(g_fst_rel[i]); free(g_fst_rel); g_fst_rel = NULL; }
    free(g_fst); g_fst = NULL; free(g_fst_sorted); g_fst_sorted = NULL; g_fst_n = g_fst_size = g_fst_nfiles = 0;
    for (int i = 0; i < g_nfiles; i++) free(g_paths[i]); g_nfiles = 0;
}
/* T99z41 gc2pc_discflush: the disc files kept open between reads (T99z24, below) are known by their entry number in the
 * disc's file table; after a disc change the same number is another file of the new disc, but the old disc's file was
 * still the one read.  They are closed at the change.  GC2PC_NO_DISCFLUSH=1: off. */
static void dvdh_flush(void);
/* switch to disc `n` (0-based); 1 = done (or already in) */
int dvdfs_switch_disc(int n) {
    disc_scan();
    if (n == g_disc_cur) return 1;
    if (n < 0 || n >= MAXDISC || !g_disc_dir[n][0]) { fprintf(stderr, "[dvd] the game asked for disc %d, which was not found next to this one\n", n + 1); return 0; }
    u32 old_fst_at = LD32(0x80000038), old_fst_n = LD32(0x8000003C);
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_DISCFLUSH") != NULL; if (!off) dvdh_flush(); }   /* T99z41 gc2pc_discflush */
    fst_unload(); strncpy(g_root, g_disc_dir[n], sizeof g_root - 1); fst_load(); g_cwd = 0; g_disc_cur = n;
    fprintf(stderr, "[dvd] now reading disc %d (%s)\n", n + 1, g_root);
    if (g_have_disc_header) memcpy(MP(0x80000000), g_disc_header, 0x20);   /* the disk ID the SDK keeps (DVDGetCurrentDiskID) */
    /* the FST copy in memory: game code that walks it itself sees the new disc (only where the old copy had room) */
    extern u32 g_fst_cap;   /* room the first disc's table was given (lowmem.c): the largest table of the set */
    if (g_fst && old_fst_at >= 0x80000000u && g_fst_size <= (g_fst_cap > old_fst_n ? g_fst_cap : old_fst_n)) { memcpy(MP(old_fst_at), g_fst, g_fst_size); ST32(0x8000003C, g_fst_size); }
    else if (g_fst) fprintf(stderr, "[dvd] the new disc's file table (%u bytes) does not fit the old one's place (%u bytes); left as it was\n", g_fst_size, old_fst_n);
    return 1;
}
static int disc_with_file(const char* gpath) {   /* another disc of the set that has this file, or -1 */
    disc_scan();
    const char* p = gpath; while (*p == '/' || *p == '\\') p++;
    for (int i = 0; i < MAXDISC; i++) if (i != g_disc_cur && g_disc_dir[i][0]) {
        char full[1400]; struct stat st; snprintf(full, sizeof full, "%s/%s", g_disc_dir[i], p);
        if (stat(full, &st) == 0 && !(st.st_mode & S_IFDIR)) return i;
    }
    return -1;
}
/* T99z58 gc2pc_emptydrive: a disc folder whose sys\ holds "gc2pc_empty_drive" is the GameCube menu launcher (the user's own
 * boot ROM menu program, made by tools/bios.py): launcher mode for the whole run, and the drive starts empty (no disc is
 * reported, so the boot ROM goes to its menu instead of booting that folder).  The launcher's Games menu then "inserts" a
 * converted game's disc folder (hle_launcher_insert): the drive reports that disc, the boot ROM's Game Play face shows it, and
 * when the boot ROM starts to boot it (DVDReadAbsAsyncForBS) the launcher starts that game instead.  Games' folders never have
 * the file. */
static int g_launcher = -1, g_drive_empty = 0;
static int g_bios_tv;
static void launcher_check(void) {
    if (g_launcher >= 0) return;
    char p[1200]; snprintf(p, sizeof p, "%s/../sys/gc2pc_empty_drive", g_root); FILE* f = fopen(p, "rb");
    g_launcher = f != NULL; if (f) fclose(f); g_drive_empty = g_launcher;
    if (g_launcher) { fprintf(stderr, "[dvd] T99z58: GameCube menu launcher (sys/gc2pc_empty_drive): the drive starts empty\n");
        snprintf(p, sizeof p, "%s/../sys/bios_version.txt", g_root); f = fopen(p, "rb");   /* written by tools/bios.py */
        if (f) { char v[64] = {0}; if (fread(v, 1, sizeof v - 1, f)) {} fclose(f); g_bios_tv = !strncmp(v, "PAL", 3) ? 1 : !strncmp(v, "MPAL", 4) ? 2 : 0;
                 fprintf(stderr, "[dvd] T99z58: boot ROM: %.*s\n", (int)strcspn(v, "\r\n"), v); } }
}
int hle_launcher_bios_tv(void) { launcher_check(); return g_bios_tv; }   /* the boot ROM's own video: 0 NTSC, 1 PAL, 2 MPAL */
int hle_launcher_mode(void) { launcher_check(); return g_launcher; }
int hle_dvd_empty(void) { launcher_check(); return g_launcher && g_drive_empty; }
static void fst_unload(void);
void hle_launcher_insert(const char* game_dir) {   /* the chosen game's extracted disc goes into the drive ("" = take it out) */
    launcher_check(); if (!g_launcher) return;
    if (!game_dir || !*game_dir) { g_drive_empty = 1; fprintf(stderr, "[dvd] T99z58: the disc was taken out\n"); return; }
    char r[1100]; snprintf(r, sizeof r, "%s/files", game_dir);
    g_have_disc_header = 0; g_disc_cur = -1; g_disc_scanned = 0; g_cwd = 0;
    dvdh_flush();   /* T99z63: the old disc's open files (T99z24) are the same entry numbers on the new one: closed (the banner of the first disc was read again) */
    fst_unload(); strncpy(g_root, r, sizeof g_root - 1); fst_load(); disc_scan();
    g_drive_empty = 0;
    { extern void hle_dvd_disc_inserted(void); extern void hle_bsloader_reset(void); hle_bsloader_reset(); hle_dvd_disc_inserted(); }
    fprintf(stderr, "[dvd] T99z58: disc inserted: %s\n", game_dir);
}
/* the inserted disc's boot information (sys/bi2.bin, 0x2000 bytes) for the launcher's disc loader (extra.c); 0 = none */
int hle_launcher_bi2(u8* out) {
    char p[1200]; snprintf(p, sizeof p, "%s/../sys/bi2.bin", g_root);
    FILE* f = fopen(p, "rb"); if (!f) return 0; const size_t n = fread(out, 1, 0x2000, f); fclose(f); return n >= 0x20;
}
void dvdfs_set_root(const char* r) { strncpy(g_root, r, sizeof g_root - 1); fst_load(); disc_scan(); launcher_check(); }
const u8* dvdfs_fst(u32* size) { *size = g_fst_size; return g_fst; }
static int ci_ncmp(const char* a, const char* b, size_t n) { for (size_t i = 0; i < n; i++) { int x = tolower((unsigned char)a[i]), y = tolower((unsigned char)b[i]); if (x != y) return x - y; if (!x) return 0; } return 0; }
/* The disc's current directory (DVDChangeDir).  The game's own DVDChangeDir often runs translated and keeps it in a
 * variable of its own; it always looks the directory up through DVDConvertPathToEntrynum first, so the last directory
 * looked up there stands in for it (Super Mario Sunshine opens "EX128x144_q0.thp" after changing to /data). */
static u32 g_cwd;
static int g_host_chdir;   /* the game calls the host DVDChangeDir */
static int fst_lookup_from(const char* gpath, u32 dir);
static int fst_lookup(const char* gpath) {   /* DVDConvertPathToEntrynum semantics: case-insensitive, '/'-separated */
    if (!g_fst) return -1;
    if (g_cwd && gpath[0] != '/' && gpath[0] != '\\') { int e = fst_lookup_from(gpath, g_cwd); if (e >= 0) return e; }
    return fst_lookup_from(gpath, 0);
}
static int fst_lookup_from(const char* gpath, u32 dir) {
    /* T74: the SDK's DVDConvertPathToEntrynum skips exactly one '/' after a directory name; a '/' at the start of a
     * component goes back to the root.  So "a/b//c/d" is "/c/d" on a console.  Pikmin 2 builds its pellet text path
     * twice over (load_texArc makes "/user/Abe/Pellet/us/pellet_texts.szs", openTextArc puts "/user/Abe/Pellet/us/" and
     * "/" in front of it again): the console reads "/user/Abe/Pellet/us///user/Abe/Pellet/us/pellet_texts.szs" as the
     * file; the host skipped the slashes, looked for "user" inside "us", and the game stopped loading ("not found"). */
    const char* p = gpath;
    for (;;) {
        if (*p == '/' || *p == '\\') { dir = 0; while (*p == '/' || *p == '\\') p++; }
        if (!*p) return (int)dir;
        const char* e = p; while (*e && *e != '/' && *e != '\\') e++;
        size_t len = (size_t)(e - p);
        if (len == 1 && p[0] == '.') { p = e; if (*p) p++; continue; }
        if (len == 2 && p[0] == '.' && p[1] == '.') { dir = dir ? fst_w1(dir) : 0; p = e; if (*p) p++; continue; }
        u32 j = dir + 1, end = dir ? fst_w2(dir) : g_fst_n; int found = -1;
        while (j < end) {
            const char* nm = fst_name(j);
            if (strlen(nm) == len && !ci_ncmp(nm, p, len)) { found = (int)j; break; }
            j = fst_isdir(j) ? fst_w2(j) : j + 1;
        }
        if (found < 0) return -1;
        if (!*e) return found;
        if (!fst_isdir((u32)found)) return -1;
        dir = (u32)found; p = e + 1;   /* exactly one separator */
    }
}
static int resolve(const char* gpath, char* out, size_t n) {
    const char* p = gpath; while (*p == '/' || *p == '\\') p++;
    snprintf(out, n, "%s/%s", g_root, p);
    struct stat st; if (stat(out, &st) == 0) return 1;
    return 0;
}
int dvdfs_open(const char* gpath) {
    int e = fst_lookup(gpath);
    if (e > 0 && !fst_isdir((u32)e)) return e;
    if (e >= 0) return -1;   /* directory */
    char full[1400]; if (!resolve(gpath, full, sizeof full)) {
        /* T60: a file that is only on another disc of the set no longer puts that disc in by itself.  Resident Evil 4 asks
         * for a list of files of both discs at boot just to see which exist; each miss swapped the disc (1 -> 2 -> 1 -> 2 in
         * the log) and the game then read disc 2 through disc 1's file table and hung.  A console answers "no such file";
         * the disc changes when the game asks for it (DVDChangeDisk).  GC2PC_DISC_AUTOSWAP=1 restores the old behaviour. */
        static int autoswap = -1; if (autoswap < 0) autoswap = getenv("GC2PC_DISC_AUTOSWAP") != NULL;
        int d = autoswap ? disc_with_file(gpath) : -1;   /* only on another disc of the set: that disc goes in */
        if (d >= 0 && dvdfs_switch_disc(d)) return dvdfs_open(gpath);
        if (hle_trace_on()) fprintf(stderr, "[dvd] MISSING %s\n", gpath); return -1; }
    for (int i = 0; i < g_nfiles; i++) if (!strcmp(g_paths[i], full)) return DVDFS_LOOSE + i;
    if (g_nfiles >= MAXF) return -1; g_paths[g_nfiles] = strdup(full); return DVDFS_LOOSE + g_nfiles++;
}
int dvdfs_path_to_entry(const char* gpath) { int e = fst_lookup(gpath); return e >= 0 ? e : dvdfs_open(gpath); }
int dvdfs_count(void) { return g_fst ? (int)g_fst_n : DVDFS_LOOSE + g_nfiles; }
int dvdfs_is_file(int e) { if (e >= DVDFS_LOOSE) return e - DVDFS_LOOSE < g_nfiles; return g_fst && e > 0 && (u32)e < g_fst_n && !fst_isdir((u32)e); }
static const char* host_path(int e, char* buf, size_t n) {
    if (e >= DVDFS_LOOSE) return (e - DVDFS_LOOSE < g_nfiles) ? g_paths[e - DVDFS_LOOSE] : NULL;
    if (!dvdfs_is_file(e)) return NULL;
    snprintf(buf, n, "%s/%s", g_root, g_fst_rel[e]); return buf;
}
u32 dvdfs_length(int e) {
    if (e < DVDFS_LOOSE) return dvdfs_is_file(e) ? fst_w2((u32)e) : 0;
    struct stat st; char b[1400]; const char* p = host_path(e, b, sizeof b); return (p && stat(p, &st) == 0) ? (u32)st.st_size : 0;
}
u32 dvdfs_start(int e) { return e >= DVDFS_LOOSE ? DVDFS_LOOSE_START + (u32)(e - DVDFS_LOOSE) : (dvdfs_is_file(e) ? fst_w1((u32)e) : 0); }
#define DVD_RECENT 256
typedef struct { u32 a, n; } DvdRecent;
static DvdRecent g_dvd_recent[DVD_RECENT]; static unsigned g_dvd_recent_n;
/* T99z24 gc2pc_dvdhandles (Mario Golf: the Nintendo logo movie stuttered near its end).  Every disc read opened the extracted file,
 * read and closed it again.  A movie player reads many small blocks (Golf's THP player: about 44 reads in one frame at the logo's
 * end), and on Windows each open costs far more than the read (the file system and the virus scanner look at every open), so the
 * frame ran long.  The last few files read are now kept open and reused.  Disc files never change while the game runs.
 * GC2PC_NO_DVDHANDLES=1: open and close at every read, as before. */
#define DVDH_N 8
static struct { int e; FILE* f; unsigned used; } g_dvdh[DVDH_N];
static unsigned g_dvdh_tick;
static volatile int g_dvdh_lock;
static void dvdh_lock(void) { while (__atomic_exchange_n(&g_dvdh_lock, 1, __ATOMIC_ACQUIRE)) { } }
static void dvdh_unlock(void) { __atomic_store_n(&g_dvdh_lock, 0, __ATOMIC_RELEASE); }
static void dvdh_flush(void) {   /* T99z41 gc2pc_discflush (see dvdfs_switch_disc) */
    dvdh_lock();
    for (int i = 0; i < DVDH_N; i++) if (g_dvdh[i].f) { fclose(g_dvdh[i].f); g_dvdh[i].f = NULL; }
    dvdh_unlock();
}
static int dvdh_on(void) { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_DVDHANDLES") == NULL; return on; }
/* the open file for entry e (locked: the caller unlocks after its read), or NULL */
static FILE* dvdh_get(int e, const char* path) {
    dvdh_lock();
    int free_i = -1, old_i = 0;
    for (int i = 0; i < DVDH_N; i++) {
        if (g_dvdh[i].f && g_dvdh[i].e == e) { g_dvdh[i].used = ++g_dvdh_tick; return g_dvdh[i].f; }
        if (!g_dvdh[i].f) { if (free_i < 0) free_i = i; }
        else if (g_dvdh[i].used < g_dvdh[old_i].used || !g_dvdh[old_i].f) old_i = i;
    }
    FILE* f = fopen(path, "rb");
    if (!f) { dvdh_unlock(); return NULL; }
    const int i = free_i >= 0 ? free_i : old_i;
    if (g_dvdh[i].f) fclose(g_dvdh[i].f);
    g_dvdh[i].e = e; g_dvdh[i].f = f; g_dvdh[i].used = ++g_dvdh_tick;
    { static int said; if (!said) { said = 1; fprintf(stderr, "[dvd] T99z24: disc files are kept open between reads (GC2PC_NO_DVDHANDLES=1: reopen at every read)\n"); } }
    return f;
}
int dvdfs_read(int e, void* dst, u32 len, u32 off) {
    char b[1400]; const char* p = host_path(e, b, sizeof b); if (!p) return -1;
    const int keep = dvdh_on();
    FILE* f = keep ? dvdh_get(e, p) : fopen(p, "rb");
    if (!f) {
        static int warned; if (warned++ < 400) fprintf(stderr, "[dvd] file listed on the disc but missing from the extracted folder: %s\n", p);
        /* diagnostics (test rig): GC2PC_MISSING_ZERO=1 reads a missing file as zeros so a run lists every file it needs */
        static int zero = -1; if (zero < 0) zero = getenv("GC2PC_MISSING_ZERO") != NULL;
        if (zero) { u32 n = dvdfs_length(e); n = off < n ? n - off : 0; if (len < n) n = len; memset(dst, 0, n); return (int)n; }
        return -1;
    }
    extern void rt_watch_bulk(void* dst, u32 len, int before);
    rt_watch_bulk(dst, len, 1); { extern u8* g_mem; extern void rt_ld_before_read(u32, u32); u8* d0 = (u8*)dst; if (d0 >= g_mem && d0 < g_mem + 0x30000000u) rt_ld_before_read((u32)(d0 - g_mem) | 0x80000000u, len); } fseek(f, off, SEEK_SET); int n = (int)fread(dst, 1, len, f); if (keep) dvdh_unlock(); else fclose(f); rt_watch_bulk(dst, len, 0);   /* T63: rt.c write watch */
    { extern u8* g_mem; u8* d = (u8*)dst; if (n > 0 && d >= g_mem && d < g_mem + 0x30000000u) { g_dvd_recent[g_dvd_recent_n++ % DVD_RECENT] = (DvdRecent){(u32)(d - g_mem) | 0x80000000u, (u32)n};
        extern void rt_code_read_note(u32 a, u32 n, const char* path, u32 now); rt_code_read_note((u32)(d - g_mem) | 0x80000000u, (u32)n, p, g_retrace_count);
        extern void rt_ld_read_note(u32 a, u32 n, const char* path, u32 off, u32 now); rt_ld_read_note((u32)(d - g_mem) | 0x80000000u, (u32)n, p, off, g_retrace_count); } }   /* T65c, T99n: rt.c */
    return n;
}
/* T74 (thread.c hle_queue_dvd_read): whether an asynchronous read can be done later, and the read itself, done when its
 * completion is delivered (same zero fill past the end of the file as DVDReadPrio) */
int dvdfs_readable(int e) { char b[1400]; const char* p = host_path(e, b, sizeof b); if (!p) return 0; FILE* f = fopen(p, "rb"); if (!f) return 0; fclose(f); return 1; }
/* T99j (diagnostics in the normal build): disc data that lands past the end of the heap block its buffer is in, or in heap memory
 * that is free, overwrites memory the game has given to something else.  Burnout 2's track-preview movie (fwyl.PSS, 0x24800-byte
 * chunks) wrote over an object it had just built at 80627de0 and the game called 0x5b0c4228: these lines say which blocks meet. */
int hle_heap_where(u32 addr, u32* lo, u32* hi);
static void dvd_land_check(int e, u32 buf, u32 len, u32 off) {
    static unsigned nl; if (nl >= 6 || !len) return;
    const u32 a = 0x80000000u | (buf & 0x01ffffffu); u32 lo, hi, lo2, hi2;
    const int w = hle_heap_where(a, &lo, &hi);
    if (w == 2) { nl++; fprintf(stderr, "[dvd] T99j: disc read (entry %d, offset %x, %u bytes) lands at %08x in FREE heap memory (%08x-%08x)\n", e, off, len, a, lo, hi); return; }
    if (w == 1 && a + len > hi) {
        const int w2 = hle_heap_where(hi, &lo2, &hi2); nl++;
        fprintf(stderr, "[dvd] T99j: disc read (entry %d, offset %x, %u bytes) into %08x runs %u bytes past its heap block %08x-%08x into %s %08x-%08x\n",
                e, off, len, a, a + len - hi, lo, hi, w2 == 1 ? "the allocated block" : w2 == 2 ? "free memory" : "no heap block", w2 ? lo2 : hi, w2 ? hi2 : hi);
    }
}
void hle_dvd_finish_read(int e, u32 buf, u32 len, u32 off) {
    dvd_land_check(e, buf, len, off);
    int n = dvdfs_read(e, MP(buf), len, off);
    if (n < 0) n = 0;
    if (n < (int)len) memset(MP(buf) + n, 0, len - (u32)n);
}
/* where the disc reads of the game landed lately, for the run-time code capture (rt.c) */
int hle_dvd_recent_range(u32 a, u32* lo, u32* hi) {
    for (unsigned i = 0; i < g_dvd_recent_n && i < DVD_RECENT; i++) {
        const DvdRecent* r = &g_dvd_recent[(g_dvd_recent_n - 1 - i) % DVD_RECENT];
        if (a >= r->a && a < r->a + r->n) {
            *lo = r->a; *hi = r->a + r->n;
            /* T65c: a file read in several pieces into one buffer (each read starting where the last ended, up to 32 bytes
             * of alignment apart) is one block: the code capture saves all of it at once */
            for (int grew = 1, k = 0; grew && k < 64; k++) {
                grew = 0;
                for (unsigned j = 0; j < g_dvd_recent_n && j < DVD_RECENT; j++) {
                    const DvdRecent* q = &g_dvd_recent[j];
                    if (*hi - *lo >= 0x800000u) break;
                    if (q->a >= *hi && q->a <= *hi + 32 && q->a + q->n > *hi) { *hi = q->a + q->n; grew = 1; }
                    else if (q->a + q->n <= *lo && q->a + q->n + 32 >= *lo && q->a < *lo) { *lo = q->a; grew = 1; }
                }
            }
            return 1;
        }
    }
    return 0;
}
/* the folder of the extracted disc (g_root is "<game_dir>/files"), where the run-time code dumps go */
int hle_disc_game_dir(char* out, int n) {
    snprintf(out, n, "%s", g_root); char* q = strrchr(out, '/'); if (!q) { snprintf(out, n, "."); return 1; } *q = 0; return 1;
}
/* the file whose disc extent contains `off` (or the loose file tagged by a DVDFS_LOOSE_START startAddr) */
int dvdfs_entry_at(u32 off) {
    if (off >= DVDFS_LOOSE_START) { int k = (int)(off - DVDFS_LOOSE_START); return k < g_nfiles ? DVDFS_LOOSE + k : -1; }
    if (!g_fst) return -1;
    u32 lo = 0, hi = g_fst_nfiles;
    while (lo < hi) { u32 m = (lo + hi) / 2; if (fst_w1(g_fst_sorted[m]) <= off) lo = m + 1; else hi = m; }
    while (lo > 0) { u32 e = g_fst_sorted[--lo]; if (off < fst_w1(e) + fst_w2(e)) return (int)e; if (fst_w2(e)) break; }
    return -1;
}
/* absolute disc read: the boot header / FST areas and any file extents; gaps read as zero */
int dvdfs_read_abs(void* dst, u32 len, u32 off) {
    u8* d = (u8*)dst; u32 done = 0;
    if (off >= DVDFS_LOOSE_START) return -1;   /* loose host files have no disc address */
    while (done < len) {
        u32 o = off + done, n = len - done;
        if (o < 0x440 && g_have_disc_header) { u32 k = 0x440 - o; if (k > n) k = n; memcpy(d + done, g_disc_header + o, k); done += k; continue; }
        { u32 fo = be32(g_disc_header + 0x424);   /* the file table itself (a game reloading it after a disc change) */
          if (g_have_disc_header && g_fst && fo && o >= fo && o < fo + g_fst_size) { u32 k = fo + g_fst_size - o; if (k > n) k = n; memcpy(d + done, g_fst + (o - fo), k); done += k; continue; } }
        int e = dvdfs_entry_at(o);
        if (e < 0) { memset(d + done, 0, 32 > n ? n : 32); done += 32 > n ? n : 32; continue; }
        u32 fo = o - fst_w1((u32)e), fl = fst_w2((u32)e); u32 k = fl - fo; if (k > n) k = n;
        int r = dvdfs_read(e, d + done, k, fo); if (r < (int)k) memset(d + done + (r > 0 ? r : 0), 0, k - (r > 0 ? r : 0));
        done += k;
    }
    return (int)len;
}
/* The SDK's DVDInit runs __DVDFSInit, which keeps the FST location the apploader left at 0x80000038 in variables of
 * the DVD library.  When the game's own path/directory routines run translated (Tony Hawk's American Wasteland's are
 * unnamed) they read those variables: the game's copy of __DVDFSInit is run here so they are set. */
void hle_dvdfs_vars(Ctx* c) {   /* also from OSInit: the SDK's OSInit sets them up too, and some games walk the disc before DVDInit (Tony Hawk's American Wasteland) */
    if (!g_game_DVDFSInit) return;
    u32 lr = c->lr, r3 = c->r[3], r0 = c->r[0]; rt_call(c, g_game_DVDFSInit); c->lr = lr; c->r[3] = r3; c->r[0] = r0;
}
static int g_dvdinit_done;   /* T99z17: cleared by a program switch */
HLE(DVDInit) { if (g_dvdinit_done) return; g_dvdinit_done = 1; hle_dvdfs_vars(c); }
HLE(DVDConvertPathToEntrynum) {
    int e = dvdfs_path_to_entry(gstr(ARG(0)));
    if (e < 0 && hle_trace_on()) { static unsigned n; if (n++ < 8) fprintf(stderr, "[dvd] DVDConvertPathToEntrynum(%s) not found, lr=%08x\n", gstr(ARG(0)), c->lr); }
    /* see g_cwd - only for games whose DVDChangeDir runs translated: when the host one is used it holds the directory,
     * and a lookup of some other directory (Super Monkey Ball checks "recdata" after loading from it) must not move it
     * (its init/ models and ape/ textures were then looked up under recdata/: missing models in the menus, r51) */
    if (e >= 0 && !g_host_chdir && g_fst && (u32)e < g_fst_n && fst_isdir((u32)e)) g_cwd = (u32)e;
    RET(e);
}
HLE(DVDChangeDir) { g_host_chdir = 1; int e = fst_lookup(gstr(ARG(0))); if (hle_trace_on()) fprintf(stderr, "DVDChangeDir(%s) -> %d (cwd was %u) lr=%08x\n", gstr(ARG(0)), e, g_cwd, c->lr); if (e >= 0 && fst_isdir((u32)e)) { g_cwd = (u32)e; RET(1); } else RET(0); }
/* Directory listing (DVDDir {entryNum, location, next}, DVDDirEntry {entryNum, isDir, name}).  The SDK's own versions
 * read FST pointers that __DVDFSInit sets up from the boot info, which the host DVD layer replaces: run translated they
 * listed garbage names (Tony Hawk's American Wasteland walked "/GWJE52/..." forever, then crashed).  Names point into
 * the FST copy the apploader leaves in memory (0x80000038). */
static void dir_open(u32 e, u32 dir) { ST32(dir, e); ST32(dir + 4, e + 1); ST32(dir + 8, e ? fst_w2(e) : g_fst_n); }
HLE(DVDOpenDir) { int e = g_fst ? fst_lookup(gstr(ARG(0))) : -1; if (e < 0 || !fst_isdir((u32)e)) { RET(0); return; } dir_open((u32)e, ARG(1)); RET(1); }
HLE(DVDFastOpenDir) { s32 e = (s32)ARG(0); if (!g_fst || e < 0 || (u32)e >= g_fst_n || !fst_isdir((u32)e)) { RET(0); return; } dir_open((u32)e, ARG(1)); RET(1); }
HLE(DVDReadDir) {
    u32 dir = ARG(0), ent = ARG(1), d = LD32(dir), loc = LD32(dir + 4), end = LD32(dir + 8);
    if (!g_fst || loc <= d || loc >= end || loc >= g_fst_n) { RET(0); return; }
    u32 fst_at = LD32(0x80000038), noff = be32(g_fst + loc * 12) & 0xffffff;
    ST32(ent, loc); ST32(ent + 4, fst_isdir(loc) ? 1 : 0); ST32(ent + 8, fst_at ? fst_at + g_fst_n * 12 + noff : 0);
    ST32(dir + 4, fst_isdir(loc) ? fst_w2(loc) : loc + 1);
    RET(1);
}
HLE(DVDCloseDir) { RET(1); }
HLE(DVDRewindDir) { ST32(ARG(0) + 4, LD32(ARG(0)) + 1); }
HLE(DVDOpen) {   /* BOOL DVDOpen(const char* path, DVDFileInfo* fi) */
    int e = dvdfs_open(gstr(ARG(0)));
    if (hle_trace_on()) fprintf(stderr, "DVDOpen(%s) -> %d\n", gstr(ARG(0)), e);
    if (e < 0) { fprintf(stderr, "DVDOpen: missing file %s\n", gstr(ARG(0))); RET(0); return; }
    u32 fi = ARG(1); ST32(fi + 0x30, dvdfs_start(e)); ST32(fi + 0x34, dvdfs_length(e)); ST32(fi + 0x38, 0);
    { extern void rt_prog_note_open(u32); rt_prog_note_open(dvdfs_start(e)); }   /* T99z19 gc2pc_dolprog */
    ST32(fi + 0x08, 0);   /* state: DVD_STATE_END */
    RET(1);
}
void hle_dvd_cancel(Ctx* c, u32 block);
HLE(DVDClose) { hle_dvd_cancel(c, ARG(0)); RET(1); }
int g_dvd_async_call;   /* set by DVDReadAsyncPrio while it reads through DVDReadPrio */
HLE(DVDReadPrio) {  /* s32 DVDReadPrio(fi, buf, len, offset, prio) */
    u32 start = LD32(ARG(0) + 0x30), flen = LD32(ARG(0) + 0x34); u32 len = ARG(2), off = ARG(3);
    int e = dvdfs_entry_at(start);
    if (hle_trace_on()) fprintf(stderr, "DVDReadPrio(e=%d start=%x len=%x off=%x)\n", e, start, len, off);
    if (off == 0) { extern void rt_prog_note_open(u32); rt_prog_note_open(start); }   /* T99z19 gc2pc_dolprog: a DOL opened by entry number */
    (void)flen;   /* reads past the end (32-byte rounded lengths) are zero-filled and report the full length, as before */
    int n = e < 0 ? -1 : dvdfs_read(e, MP(ARG(1)), len, off);
    RET(n < 0 ? -1 : (n < (int)len ? (memset(MP(ARG(1)) + n, 0, len - n), (int)len) : n));
    /* the transfer time (thread.c) - only for a synchronous read: DVDReadAsync* reads through here too, and its caller
     * goes straight on (the completion comes later, hle_queue_dvd_done).  Waiting here handed the CPU to the other
     * ready threads for the whole transfer at every asynchronous read: Pokemon XD issues its movie ring's first block
     * from the main thread, which then sat behind the priority-31 job thread for most of a frame, so the block came in
     * long after it was due and the ring was still short when the movie player took it (r50). */
    if (n > 0 && !g_dvd_async_call) { u32 r3 = c->r[3]; hle_busy_wait(c, hle_dvd_sync_ticks(start + off, len));   /* T88: the drive's own timing (thread.c) */ c->r[3] = r3; }
}
/* The drive reports DVD_STATE_BUSY (1) while a transfer is in flight, DVD_STATE_END (0) when idle.  Always answering
 * "idle" made streaming movie players that issue their next read only when the drive is idle (the Bink player in Heavy
 * Iron's games: SpongeBob Movie, The Incredibles) re-issue the same read thousands of times: the movie never advanced. */
int hle_dvd_any_pending(void);
void hle_spin_poll(Ctx* c);
void hle_dvd_irq_point(Ctx* c);
int hle_dvd_untaken(Ctx* c);   /* T95 (thread.c): a finished read whose completion has not been taken keeps the drive busy */
/* T96: the answer is taken AFTER the due completions were delivered.  Delivering one runs the game's callback, and a streaming
 * loader's callback issues its next read at once; the status computed before that said "idle", so the code that asked (Tak's
 * Bink reader 8013e6fc: status idle -> read at the current stream position) issued the same chunk the callback had just
 * issued.  On the console the interrupt handler runs before the status register is read, so the answer is BUSY with the new
 * command.  GC2PC_NO_STATUSAFTER=1 = T95. */
HLE(DVDGetDriveStatus) { static int old = -1; if (old < 0) old = getenv("GC2PC_NO_STATUSAFTER") != NULL;
    if (hle_dvd_empty()) { RET(4); return; }   /* T99z58: DVD_STATE_NO_DISK */
    hle_spin_poll(c); int busy = hle_dvd_any_pending();
    if (!busy) { hle_dvd_irq_point(c); busy = (!old && hle_dvd_any_pending()) || hle_dvd_untaken(c); }
    RET(busy ? 1 : 0); }   /* gc2pc_spinpoll */
HLE(defaultOptionalCommandChecker) {}

/* ------------------------------------------------------------------ PAD */
HLE(PADInit) { platform_pad_init(); RET(1); }
HLE(PADReset) { RET(1); }
/* T99z89 gc2pc_padmotor (Zelda Collector's Edition: the rumble choice could only be set to "No").  PADRead returns which controllers can
 * rumble (bit 0x80000000 >> port for each standard controller that answered), as the SDK does.  It returned 0 ("no controller can
 * rumble"), and JSystem games keep that answer as their rumble support (JUTGamePad::sRumbleSupported): the CE menu greyed out "Yes" and
 * no JSystem game started the motor.  Every connected port now reports rumble support; the window's controller decides whether it
 * shakes.  GC2PC_NO_PADMOTOR=1: return 0 as before. */
HLE(PADRead) {
    u32 st = ARG(0), motor = 0;
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_PADMOTOR") != NULL;
    for (int p = 0; p < 4; p++) { u8 b[12]; platform_pad_read(p, b); memcpy(MP(st + p * 12), b, 12); if ((s8)b[10] == 0) motor |= 0x80000000u >> p; }
    RET(off ? 0 : motor);
}
HLE(PADClamp) { u8 b[48]; memcpy(b, MP(ARG(0)), 48); platform_pad_clamp(b); memcpy(MP(ARG(0)), b, 48); }
HLE(PADControlMotor) { platform_pad_motor(ARG(0), ARG(1)); }
HLE(SPEC2_MakeStatus) {}
HLE(SIGetType) { RET(0x09000000); }

/* ------------------------------------------------------------- AI / AR */
/* AI / AR / DSP live in audio.c */

/* ------------------------------------------------------------- misc */
HLE(InitializeUART) { RET(0); } HLE(WriteUARTN) { RET(0); }
HLE(DEMOInitCaption) {} HLE(DEMOPuts) {} HLE(DEMOWriteStats) {}
HLE(DEMOPrintf) { char b[512]; hle_format(c, ARG(2), 5, b, sizeof b); fputs(b, stderr); }

/* T99z17 gc2pc_programs: the VI callbacks and the disc state of the old program are dropped at a program switch; the new program's
 * files are read from root (its own folder) */
const char* dvdfs_root(void) { return g_root; }
void hle_vi_dvd_prog_reset(const char* root) {
    g_pre_cb = g_post_cb = 0; g_next_fb = 0; g_vi_nfbs = 0; g_in_vi_cb = 0; g_dvdinit_done = 0; g_cwd = 0; g_host_chdir = 0; g_dvd_recent_n = 0;
    g_have_disc_header = 0; g_disc_cur = -1; g_disc_scanned = 0;
    fst_unload(); dvdfs_set_root(root);
}
