/* Hardware register window (0xCC000000). The GX write-gather pipe (0xCC008000) is forwarded
 * to gx_wgpipe_write(width_bytes, value); the value is the native integer the guest stored
 * (floats arrive as their IEEE bit pattern), so a backend appending big-endian bytes
 * (e.g. Aurora's fifo::write_u8/u16/u32) reproduces the GX command stream exactly. */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

void gx_wgpipe_write(int width, uint64_t value);   /* provided by the GX bridge (or the headless platform) */

#define WGPIPE(a) (((a) & 0xffffff00u) == 0xcc008000u)
static void hw_warn(const char* k, u32 a) {
    static unsigned n; if (n < 20 && ++n) fprintf(stderr, "hw %s 0x%08x ignored\n", k, a);
}
/* A game whose GX library runs translated (Camelot's Mario Golf / Mario Power Tennis: none of it is named) asks for
 * "draw done" and sync tokens by writing the pixel-engine registers through the FIFO itself (GX_WRITE_BP_REG: an 8-bit
 * 0x61 followed by the 32-bit register write) and waits for the PE interrupt its own handler takes.  The host renderer
 * has consumed the commands already, so the interrupt is raised right away (runtime/hle/audio.c holds the handlers);
 * the token is also left in the PE token register shadow (0xCC00100E), which the game's GXReadDrawSync reads. */
void hle_pe_interrupt(int finish, u32 token);
void gx_bp_raw(u32 v);   /* gx/gx_wrap.cpp (hle/gx_null.c: nothing) */
static int g_bp_next;
/* T99: bytes the game has written through the write-gather pipe, and where (in that count) the sync token being handled started:
 * hle/extra.c turns them into FIFO positions for a game that hands its frame to the GPU part by part behind a breakpoint (see
 * hle_bp_holding). */
u32 g_wg_bytes, g_wg_tok_at;
/* (Before T62, see pe_irq_on below) Experimental, off unless GC2PC_PEIRQ=1: delivering them made Mario Golf's own frame queue panic ("queue_top: queue
 * empty"), so the timing the game expects is not right yet.  The token shadow is always kept. */
/* gc2pc_pestall: a game that waits for its own draw-done/token interrupt (Mario Golf, Mario Power Tennis: their GX library is not
 * recognised, so the renderer only sees the BP writes) hangs when they are never delivered.  Delivering them always changed games
 * that run fine without them, so they stay off until the watchdog sees the game stuck (no frame for 2 s); it then sets
 * g_pe_stalled, the interrupt that was swallowed last is replayed from the guest's event poll, and later ones are delivered.
 * GC2PC_PEIRQ=1 forces them on, GC2PC_PEIRQ=0 never. */
volatile int g_pe_stalled;
/* every PE event that was swallowed while delivery was off, in order (finish = 1, token = 0): replayed in that order, so the
 * game's own counters (draw-dones seen, tokens seen) match what its frame queue holds */
#define PE_LOG 32
static struct { u8 finish; u16 token; } g_pe_log[PE_LOG]; static int g_pe_n;
/* T62 (default; GC2PC_PEIRQ=stall = the old behaviour, 0 = never, 1 = always): delivered from the start when the game's own GX library is the one in use - it
 * registered its own PE interrupt handlers, and no host draw-done / draw-sync function has been called.  Camelot's Mario
 * Power Tennis / Mario Golf show a finished frame only after their draw-done callback has counted it (GXSetDrawDone and
 * GXSetDrawDoneCallback run as game code there); with no interrupt the frames waiting to be shown piled up until the
 * engine stopped: "DEMOInit2.c: queue overflow".  The earlier attempt to deliver them ("queue_top: queue empty") came
 * before the breakpoint callback ran (Test 61), which is what puts frames in that queue. */
extern int g_host_drawdone; int hle_pe_handlers_set(void); int hle_host_sync_cb_set(void);   /* T96: hle/audio.c */
static int pe_irq_on(void) {
    static int t = -1; if (t < 0) { const char* e = getenv("GC2PC_PEIRQ"); t = !e || !strcmp(e, "auto") ? 3 : !strcmp(e, "stall") ? 0 : *e != '0' ? 1 : 2; }
    if (t == 3 && !g_pe_stalled && !g_host_drawdone && hle_pe_handlers_set()) { static int said; if (!said++) fprintf(stderr, "[pe] the game's own GX library handles draw-done: its PE interrupts are delivered (GC2PC_PEIRQ=stall: old behaviour)\n"); return 1; }
    /* T96 (trial): a game whose GX library is the host's (GXSetDrawSyncCallback was called, no PE handler of its own) but which writes
     * its sync tokens into the FIFO itself (BP 0x48: token with interrupt) never had its token callback run: the host only called it
     * for its own GXSetDrawSync.  Call of Duty 2: Big Red One writes a token after each part of its frame (f_80240680) and its token
     * callback (80236c44) moves the GPU breakpoint on and runs the part's completion (8023b108 sets the flag f_8023b830 waits for); the
     * wait always ran into its half-second timeout: 2 fps.  Such tokens are now delivered to the host-registered callback
     * (hle_pe_interrupt, runtime/hle/audio.c), held behind an armed breakpoint like the others.  GC2PC_NO_HOSTTOKEN=1 = old. */
    { static int ht = -1; if (ht < 0) ht = getenv("GC2PC_NO_HOSTTOKEN") == NULL;
      if (ht && t != 2 && !hle_pe_handlers_set() && hle_host_sync_cb_set()) { static int said; if (!said++) fprintf(stderr, "[pe] T96: the game writes its own sync tokens and uses the host's token callback: they are delivered to it\n"); return 1; } }
    return t == 1 || ((t == 0 || t == 3) && g_pe_stalled);
}
static void pe_log(int finish, u16 token) { if (g_pe_n < PE_LOG) { g_pe_log[g_pe_n].finish = (u8)finish; g_pe_log[g_pe_n].token = token; g_pe_n++; } else { memmove(&g_pe_log[0], &g_pe_log[1], (PE_LOG - 1) * sizeof g_pe_log[0]); g_pe_log[PE_LOG - 1].finish = (u8)finish; g_pe_log[PE_LOG - 1].token = token; } }
/* T63: a draw-done or token the game wrote after an armed GPU breakpoint waits until the game moves or turns off that
 * breakpoint.  On the console the GPU stops at the breakpoint, so a command behind it has not run yet; the runtime plays
 * commands at once, so such interrupts are held here and given in order when GXEnableBreakPt / GXDisableBreakPt lets the
 * GPU past them (hle_gp_run_to: hw_pe_release).  Mario Golf: its breakpoint callback can put the finished frame off to the
 * next retrace while its draw-done already counted it, and the retrace callback then found the queue of frames empty
 * ("DEMOInit2.c: queue_top: queue empty").  Held interrupts are given anyway after 30 frames.  GC2PC_PE_NOHOLD=1: off. */
extern volatile long g_heartbeat;
int hle_bp_holding(u32* pos);   /* hle/extra.c: a breakpoint the game set (with its own callback) is armed; *pos = write position */
#define PE_HOLD 64
static struct { u8 finish, bytes; u16 token; u32 pos; long frame; u64 t; } g_pe_hold[PE_HOLD]; static int g_pe_hn;
u64 rt_tb_real_now(void);
/* T65: "held too long" was counted only in presented frames, so a game that presents nothing until its breakpoint/draw-done
 * handshake completes (NBA Street V3: its VI retrace callback sends the frame message only after the breakpoint callback ran,
 * and the first frame never came) waited forever.  Held interrupts are now also given after 250 ms of real time, and none are
 * held once the watchdog has seen the game stuck (g_pe_stalled). */
#define PE_HOLD_MAX_TICKS (40500000ull / 4)
static int pe_hold_on(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_PE_NOHOLD") == NULL; return t; }
/* T99: the last sync token the GPU has got past (given at once, or released when the breakpoint moved past it) */
static u16 g_tok_reached; static int g_tok_reached_ok;
static void pe_give(int finish, u16 token) { if (!finish) { g_tok_reached = token; g_tok_reached_ok = 1; } hle_pe_interrupt(finish, token); }
int hw_pe_token_reached(u16* t) { if (g_tok_reached_ok) *t = g_tok_reached; return g_tok_reached_ok; }
/* T99p: the virtual GPU (hle/extra.c) reached a draw-done / token the game wrote into the FIFO itself: the token register changes now
 * and the interrupt is raised (or logged, as pe_event does, while the game's PE interrupts are not delivered) */
void hw_pe_give_now(int finish, u32 token) {
    if (!finish) { u16 t = (u16)token, be = (u16)((t >> 8) | (t << 8)); memcpy(HWREG(0x100e), &be, 2); if (token & 0x10000u) return; }   /* 0x10000: token without interrupt (BP 0x47) */
    if (!pe_irq_on()) { pe_log(finish, (u16)token); return; }
    pe_give(finish, (u16)token);
}
int hle_vgpu(void); void hle_vgpu_written(u32 n); void hle_vgpu_event(int kind, u32 tok);   /* hle/extra.c */
int gx_wg_dest(void);   /* gx/gx_wrap.cpp: 0 = the FIFO, 1 = the T66 journal (counted there), 2 = a display list being recorded */
static inline void vg_count(u32 n) { if (gx_wg_dest() == 0) hle_vgpu_written(n); }
static void pe_event(int finish, u16 token) {
    if (!pe_irq_on()) { pe_log(finish, token); return; }
    u32 pos;
    int hk;
    if (pe_hold_on() && !g_pe_stalled && g_pe_hn < PE_HOLD && (hk = hle_bp_holding(&pos)) != 0) { g_pe_hold[g_pe_hn].bytes = (u8)(hk == 2); g_pe_hold[g_pe_hn].finish = (u8)finish; g_pe_hold[g_pe_hn].token = token; g_pe_hold[g_pe_hn].pos = pos; g_pe_hold[g_pe_hn].frame = g_heartbeat; g_pe_hold[g_pe_hn].t = rt_tb_real_now(); g_pe_hn++; return; }
    pe_give(finish, token);
}
/* the GPU ran from 'from' up to (not including) 'to' in a FIFO of [base, top); all = it ran to the end (breakpoint off) */
void hw_pe_release(u32 from, u32 to, u32 base, u32 top, int all) {
    int k = 0; u32 size = top > base ? top - base : 0;
    for (int i = 0; i < g_pe_hn; i++) {
        u32 dp = size ? ((g_pe_hold[i].pos & 0x3fffffffu) - (from & 0x3fffffffu) + size) % size : 0, dt = size ? ((to & 0x3fffffffu) - (from & 0x3fffffffu) + size) % size : 0;
        if (all || !size || dp < dt) pe_give(g_pe_hold[i].finish, g_pe_hold[i].finish ? 0 : g_pe_hold[i].token);
        else g_pe_hold[k++] = g_pe_hold[i];
    }
    g_pe_hn = k;
}
/* T99b: the GPU ran up to write-gather byte count 'upto': held interrupts recorded with byte counts before it are given, in order */
void hw_pe_release_bytes(u32 upto) {
    int k = 0;
    for (int i = 0; i < g_pe_hn; i++) {
        if (g_pe_hold[i].bytes && (int32_t)(g_pe_hold[i].pos - upto) < 0) pe_give(g_pe_hold[i].finish, g_pe_hold[i].finish ? 0 : g_pe_hold[i].token);
        else g_pe_hold[k++] = g_pe_hold[i];
    }
    g_pe_hn = k;
}
/* called from the guest's event poll (thread.c) */
void hle_host_tokens_poll(void);   /* T99h: hle/extra.c */
void hw_pe_flush(void) {
    hle_host_tokens_poll();
    if (g_pe_hn && (g_heartbeat - g_pe_hold[0].frame >= 30 || g_pe_stalled || rt_tb_real_now() - g_pe_hold[0].t >= PE_HOLD_MAX_TICKS)) {   /* held too long: the game moved on */
        static int said; if (!said++ && g_heartbeat - g_pe_hold[0].frame < 30) fprintf(stderr, "[pe] held draw-done/token interrupts given after %s (the game presents no frame until they arrive)\n", g_pe_stalled ? "the stall watchdog" : "250 ms");
        hw_pe_release(0, 0, 0, 0, 1);
    }
    if (!g_pe_stalled || !pe_irq_on() || !g_pe_n) return;
    int n = g_pe_n; g_pe_n = 0;
    for (int i = 0; i < n; i++) hle_pe_interrupt(g_pe_log[i].finish, g_pe_log[i].finish ? 0 : g_pe_log[i].token);
}
int gx_jr_recording(void);   /* T97: gx/gx_wrap.cpp */
static int tokreplay_on(void);
static void bp_watch32(u32 v) {
    if (!g_bp_next) return; g_bp_next = 0;
    u32 r = v >> 24;
    if (r >= 0x60 && r <= 0x63) gx_bp_raw(v);   /* TMEM preload registers (the GX layer models texture memory) */
    if ((r == 0x45 && (v & 2)) || r == 0x47 || r == 0x48) {   /* T99p: in the FIFO, they happen when the virtual GPU gets there */
        if (hle_vgpu() && gx_wg_dest() != 2) { hle_vgpu_event(r == 0x45 ? 3 /* VG_PE_FIN */ : 2 /* VG_PE_TOK */, r == 0x47 ? ((v & 0xffffu) | 0x10000u) : (v & 0xffffu)); return; }
    }
    if (r == 0x45 && (v & 2)) pe_event(1, 0);
    else if (r == 0x47 || r == 0x48) {
        if (tokreplay_on() && gx_jr_recording()) return;   /* T97: recorded for later: the token counts when the GPU gets there (hw_pe_token_replayed) */
        u16 t = (u16)v, be = (u16)((t >> 8) | (t << 8)); memcpy(HWREG(0x100e), &be, 2); g_wg_tok_at = g_wg_bytes - 5u; if (r == 0x48) pe_event(0, t); }
}
/* T97: a sync token the game writes while its CPU FIFO is being recorded (the T66 FIFO pass journal: the GPU is not reading that FIFO)
 * is reached by the GPU only when the game hands that part over and the journal carries it out.  It used to count the moment the CPU
 * wrote it: Call of Duty 2: Big Red One writes a token after each part of its frame and moves the GPU breakpoint on from its token
 * callback (80236c44); once its FIFO recording started (frame ~192) its tokens ran ahead of the parts they close, its frame-part wait
 * (f_8023b830) only ever ended on its half-second timeout, and it ran at 2 fps.  Now the token is delivered when the journal replays
 * it (gx_wrap.cpp jr_run), straight to the interrupt (the GPU has passed it by then; no breakpoint hold).  GC2PC_NO_TOKREPLAY=1 = old. */
static int tokreplay_on(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_TOKREPLAY") == NULL; return t; }
void hw_pe_token_replayed(u32 v) {
    u32 r = v >> 24; if (r != 0x47 && r != 0x48) return;
    if (hle_vgpu()) return;   /* T99p: the virtual GPU gave it already, in FIFO order */
    u16 t = (u16)v, be = (u16)((t >> 8) | (t << 8)); memcpy(HWREG(0x100e), &be, 2);
    if (r != 0x48) return;
    { static unsigned nl; if (nl++ < 3) fprintf(stderr, "[pe] T97: sync token %04x reached when the recorded FIFO part was carried out\n", t); }
    if (!pe_irq_on()) { pe_log(0, t); return; }
    pe_give(0, t);
}
/* The DSP/ARAM interface (0xCC005000-0xCC0050FF), for a game whose SDK audio code is not recognised and runs translated: Mario
 * Party 4's ARInit/__ARChecksize waits for the ARAM controller to report ready (0xCC005016 bit 0), then probes the ARAM size by
 * DMA-ing test patterns through the AR DMA registers and polling the DMA-busy bit (0xCC00500A bit 9).  Without a model every read
 * returned 0 and the game spun there on its first frame.  The registers are kept in their shadow page; a write to the DMA length
 * low word (0x502A) copies between main RAM and the host ARAM (g_aram, 16 MB, addresses wrap like the real RAM) at once and sets
 * the AR interrupt status bit (0x20 of 0x500A) for code that polls it; the transfer is never "busy".  GC2PC_NO_ARREGS=1 switches off. */
extern u8* g_aram;
#define DSPR(a) (((a) & 0x00ffff00u) == 0x005000u)
static int ar_on(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_ARREGS") == NULL; return t; }
static void ar_dma(void) {
    u32 mm = ((u32)(LD16(0xcc005020u) & 0x3ff) << 16) | (LD16(0xcc005022u) & 0xffe0u), ar = ((u32)(LD16(0xcc005024u) & 0x3ff) << 16) | (LD16(0xcc005026u) & 0xffe0u);
    u32 hi = LD16(0xcc005028u), n = ((hi & 0x3ff) << 16) | (LD16(0xcc00502au) & 0xffe0u), toMain = hi & 0x8000u;
    { extern int hle_gbp_on(void); extern int hle_gbp_dma(u32 off, u32 mm, u32 n, int toMain);   /* T99z69: the Game Boy Player add-on (hle/gbplayer.c) */
      if (ar >= 0x01000000u && hle_gbp_on() && hle_gbp_dma(ar - 0x01000000u, mm, n, toMain != 0)) {
          ST16(0xcc00500au, (u16)(LD16(0xcc00500au) | 0x20u)); ST16(0xcc00502au, (u16)(LD16(0xcc00502au) & ~0xffe0u));
          if ((LD16(0xcc00500au) & 0x10u) && n > 32u) { extern void hle_gbp_dma_done(void); hle_gbp_dma_done(); }   /* AR interrupt enabled (register accesses, 32 bytes, are polled): the add-on code delivers it */
          return; } }
    if (!g_aram) g_aram = (u8*)calloc(1, 0x01000000u);
    static int tr = -1; if (tr < 0) tr = getenv("GC2PC_ARTRACE") != NULL; if (tr) fprintf(stderr, "[aram] AR DMA regs: %s main %08x aram %08x len %x\n", toMain ? "ARAM->main" : "main->ARAM", mm, ar, n);
    { extern void hle_aram_wrote(u32 a, u32 n), hle_aram_reading(u32 a, u32 n); if (toMain) hle_aram_reading(ar, n); else hle_aram_wrote(ar, n); }   /* T99z91 gc2pc_aramvm (hle/audio.c) */
    for (u32 i = 0; i < n && mm + i < 0x01800000u; i += 4) {
        u32 a = (ar + i) & 0x00ffffffu;
        if (toMain) { u32 v; memcpy(&v, g_aram + a, 4); memcpy(MP(0x80000000u | (mm + i)), &v, 4); }
        else { u32 v; memcpy(&v, MP(0x80000000u | (mm + i)), 4); memcpy(g_aram + a, &v, 4); }
    }
    ST16(0xcc00500au, (u16)(LD16(0xcc00500au) | 0x20u));   /* AR DMA done (status) */
    ST16(0xcc00502au, (u16)(LD16(0xcc00502au) & ~0xffe0u));   /* the length counts down to 0 */
}
static u32 dsp_ld16(u32 a) {
    u32 o = a & 0xffu;
    if (o == 0x16) return 1;                                  /* ARAM controller ready */
    if (o == 0x0a) return LD16(a) & ~0x200u;                  /* AR DMA never busy */
    if (o == 0x12 && !(LD16(a) & 7u)) { extern int hle_gbp_on(void); if (hle_gbp_on()) return LD16(a) | 3u; }   /* T99z69: 16 MB ARAM fitted (as ARInit leaves it) */
    return LD16(a);
}
static void dsp_st16(u32 a, u32 v) {
    u32 o = a & 0xffu; v &= 0xffffu;
    if (o == 0x0a) { u32 old = LD16(a); v = (v & ~0xa8u) | (old & 0xa8u & ~v); }   /* interrupt status bits clear on write of 1 */
    ST16(a, (u16)v);
    if (o == 0x2a && ar_on()) ar_dma();
}
/* Modelled registers: loads read their shadow value (kept current by runtime/hle/extra.c) and a translated SDK function's own
 * stores land in the shadow too, so the pointer registers it reads back (CP FIFO read/write pointers, the PI FIFO) hold what it wrote. */
static int hw_modelled(u32 a) { u32 o = a & 0x00ffffffu; return o < 0x40 || o == 0x100e || (o >= 0x300c && o < 0x3018); }   /* + PE token */
/* The CP breakpoint, for a game whose GX library runs translated (Camelot's Mario Golf / Mario Power Tennis, Incredibles): its
 * frame-sync is GXEnableBreakPt(addr), which sets the breakpoint address and then writes the CP control register with the
 * read-enable (bit 0) and breakpoint-enable (bit 1) bits.  The commands before the breakpoint were consumed by the renderer as
 * they were written, so the GPU has "reached" it already: the CP status register shows the breakpoint bit (0x10) and the CP
 * interrupt (17) is raised, whose handler (the game's own GXCPInterruptHandler) calls the game's breakpoint callback.  Clearing
 * the enable bit (GXDisableBreakPt, or the handler itself) clears the status bit.  GC2PC_NO_CPBP=1 switches it off. */
void hle_cp_interrupt(void);
static int cpbp_on(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_CPBP") == NULL; return t; }
static int cp_ctrl_store(u32 a, u32 v) {   /* 1 when the store was the CP control register */
    if ((a & 0x00ffffffu) != 0x02u || !cpbp_on()) return 0;
    v &= 0xffffu; ST16(a, (u16)v);
    u32 sr = LD16(0xcc000000u);
    if ((v & 0x22u) == 0x22u) { if (!(sr & 0x10u)) { ST16(0xcc000000u, (u16)(sr | 0x10u)); hle_cp_interrupt(); } }
    else if (sr & 0x10u) ST16(0xcc000000u, (u16)(sr & ~0x10u));
    return 1;
}
/* T99: the SDK's GXRedirectWriteGatherPipe(ptr) points the write-gather pipe at main RAM: it sets the CPU FIFO registers to base 0,
 * end 0x04000000 and write pointer = ptr, and GXRestoreWriteGatherPipe pads 32 zero bytes and writes the CPU FIFO back.  Games use it
 * to build vertex arrays and display lists in memory at write-gather speed.  NBA Street V3 builds the arrays of its HUD quads this
 * way (its copy of the SDK runs translated, so the register writes come here); the writes went to the renderer as commands instead
 * of to RAM (the renderer read the float 528.0 = 0x44040000 as "call display list 04000042" and then hit 0xff: the crash on the
 * first screen), and the arrays the game then drew from were never written.  While the registers say "all of RAM", what the game
 * writes through the pipe now lands in RAM at the write pointer, which moves, as on the console.  GC2PC_NO_WGREDIRECT=1 = old. */
static u32 g_pi_base = 1, g_pi_end, g_wg_redir, g_wg_redir_ptr;
static int wgredir_on(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_WGREDIRECT") == NULL; return t; }
static void pi_fifo_store(u32 a, u32 v) {   /* the game wrote a CPU FIFO register (0xCC00300C base, 0x3010 end, 0x3014 write pointer) */
    const u32 o = a & 0x00ffffffu;
    if (o == 0x300c) g_pi_base = v & 0x03ffffffu;
    else if (o == 0x3010) g_pi_end = v & 0x07ffffffu;
    else if (o == 0x3014) {
        const int was = g_wg_redir;
        g_wg_redir = wgredir_on() && g_pi_base == 0 && g_pi_end >= 0x01800000u;
        if (g_wg_redir) g_wg_redir_ptr = v & 0x03ffffe0u;
        if (g_wg_redir && !was) { static unsigned nl; if (nl++ < 3) fprintf(stderr, "[gx] T99: the game points the write-gather pipe at RAM %08x (GXRedirectWriteGatherPipe): its writes go to memory until it points it back\n", 0x80000000u | g_wg_redir_ptr); }
    }
}
static int wg_redirect(int width, u64 v) {   /* 1: the write went to RAM */
    if (!g_wg_redir) return 0;
    for (int i = width - 1; i >= 0; i--) { const u32 p = g_wg_redir_ptr & 0x01ffffffu; ST8(0x80000000u | p, (u32)(v >> (8 * i)) & 0xffu); g_wg_redir_ptr = (g_wg_redir_ptr + 1) & 0x03ffffffu; }
    { u8* r = HWREG(0x3014); const u32 w = g_wg_redir_ptr; r[0] = (u8)(w >> 24); r[1] = (u8)(w >> 16); r[2] = (u8)(w >> 8); r[3] = (u8)w; }
    return 1;
}
void rt_hw_st8(u32 a, u32 v)  { if (WGPIPE(a) && wg_redirect(1, v & 0xff)) return; if (WGPIPE(a)) { g_wg_bytes += 1; vg_count(1); g_bp_next = (v & 0xff) == 0x61; gx_wgpipe_write(1, v & 0xff); } else if (hw_modelled(a)) ST8(a, v); else hw_warn("st8", a); }
void rt_hw_st16(u32 a, u32 v) { if (WGPIPE(a) && wg_redirect(2, v & 0xffff)) return; if (WGPIPE(a)) { g_wg_bytes += 2; vg_count(2); g_bp_next = 0; gx_wgpipe_write(2, v & 0xffff); } else if (DSPR(a) && ar_on()) dsp_st16(a, v); else if (cp_ctrl_store(a, v)) {} else if (hw_modelled(a) && (a & 0xffffffu) != 0) ST16(a, v); else hw_warn("st16", a); }
/* gc2pc_bppublish: a game's own (translated) GXCopyDisp puts the copy command into the stream and nothing else tells the
 * renderer to look at it: with few draws per frame (a loading or menu screen: Tiger Woods 2005) the batch never filled, the
 * copy was never processed and the game waited forever for a frame.  Aurora's own GXCopyDisp publishes after the copy. */
extern void gx_publish_stream(void);
extern void gx_raw_xfb_copy_written(void);
extern void gc2pc_gxshadow_bp(u32 v);
void rt_hw_st32(u32 a, u32 v) { if (WGPIPE(a) && wg_redirect(4, v)) return; if (WGPIPE(a)) { g_wg_bytes += 4; vg_count(4); int bp = g_bp_next; bp_watch32(v); if (bp) gc2pc_gxshadow_bp(v);   /* T99z91 gc2pc_gxshadow (gx/gx_wrap.cpp) */ if (bp && (v >> 24) == 0x52) { static int nc = -1; if (nc < 0) nc = getenv("GC2PC_SHOTNOCLEAR") != NULL; if (nc) v &= ~0x800u; }   /* diagnostics: keep the EFB for the screenshot taken just after the copy */
    gx_wgpipe_write(4, v); if (bp && (v >> 24) == 0x52) { gx_publish_stream(); if (v & 0x4000u) { gx_raw_xfb_copy_written(); if (hle_vgpu() && gx_wg_dest() != 2) hle_vgpu_event(4 /* VG_COPY */, 0); } } } else if (DSPR(a) && ar_on()) { dsp_st16(a, v >> 16); dsp_st16(a + 2, v & 0xffff); } else if ((a & 0x00ffffffu) == 0 && cp_ctrl_store(a + 2, v)) {} else if (hw_modelled(a)) { ST32(a, v); if ((a & 0x00fffff0u) == 0x3000u || (a & 0x00fffff0u) == 0x3010u) pi_fifo_store(a, v); } else hw_warn("st32", a); }
void rt_hw_st64(u32 a, u64 v) { if (WGPIPE(a) && wg_redirect(8, v)) return; if (WGPIPE(a)) { g_wg_bytes += 8; vg_count(8); g_bp_next = 0; gx_wgpipe_write(8, v); } else hw_warn("st64", a); }
/* Registers read as 0 ("idle, nothing pending") so leftover SDK driver code that polls a status bit falls through.
 * This is not a hardware model: the devices themselves are provided by the host implementations in runtime/hle. */
/* Modelled registers (kept current by runtime/hle/extra.c in their shadow page) read their shadow value:
 * CP status + CP FIFO registers (0xCC000000-0xCC00003F), the PE token (0xCC00100E) and the PI FIFO registers (0xCC00300C-0xCC003017). */
/* T99z58 gc2pc_vibeam: the video interface's beam position (VCT 0xCC00202C = line 1..525, HCT 0xCC00202E = pixel 1..858)
 * follows real time at 59.94 Hz.  It read 0 before: the GameCube boot ROM's menu program times the screen refresh by waiting
 * for line 1 and hung there.  GC2PC_NO_VIBEAM=1: reads 0 as before. */
u64 rt_tb_real_now(void);
static int vi_beam(u32 a, u32* v) {
    const u32 o = a & 0x00ffffffu;
    if (o != 0x202cu && o != 0x202eu) return 0;
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_VIBEAM") != NULL;
    if (off) return 0;
    const u64 per = 40500000ull * 1001ull / 60000ull, line = per / 525ull, t = rt_tb_real_now() % per;
    u32 vct = (u32)(t / line) + 1u; if (vct > 525u) vct = 525u;
    const u32 hct = (u32)((t % line) * 858ull / line) + 1u;
    *v = o == 0x202cu ? vct : hct;
    return 1;
}
u32  rt_hw_ld32(u32 a) { u32 bv; if (vi_beam(a, &bv)) { u32 h; return (a & 0xffffffu) == 0x202cu && vi_beam(a + 2, &h) ? (bv << 16) | h : bv; } if (hw_modelled(a)) return LD32(a); if (DSPR(a) && ar_on()) return (dsp_ld16(a) << 16) | dsp_ld16(a + 2); hw_warn("ld32", a); return 0; }
u32  rt_hw_ld16(u32 a) { u32 bv; if (vi_beam(a, &bv)) return bv; if (hw_modelled(a)) return LD16(a); if (DSPR(a) && ar_on()) return dsp_ld16(a); hw_warn("ld16", a); return 0; }
u32  rt_hw_ld8(u32 a)  { if (hw_modelled(a)) return LD8(a);  hw_warn("ld8", a);  return 0; }
