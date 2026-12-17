#include <map>
#include <atomic>
#include <cstdarg>
#include <string>
#include <set>
#include <memory>
/* Guest (PowerPC EABI) -> Aurora GX bridge.
 * Every hle_GX* function reads its arguments from the guest register file (ints in r3.., floats in f1..,
 * structs by pointer), converts big-endian guest data to host layout, and calls Aurora's C API.
 * Texture/light/TLUT "objects" live in guest memory, so they are encoded there in our own layout and
 * turned into Aurora's opaque host objects when loaded (host objects are cached to keep Aurora's
 * texture-object cache effective). */
/* standard headers first: they must not be pulled in inside extern "C" (MSVC's STL headers contain templates) */
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
extern "C" {
#include "hle.h"
}
#undef HLE
#define HLE(name) extern "C" void hle_##name(Ctx* c)
#include <dolphin/gx.h>
#ifndef TTYD_MOCK_GX
#include <dolphin/thp.h>
#endif
#include <unordered_map>
#include <deque>
#include <algorithm>
#include <string>
#include <cmath>
#include <vector>
#include <unordered_set>
#include <cstring>
#include <cstdint>
#include <cstdio>

#include "hd_tex.h"

/* T66: FIFO pass journal (see the end of this file and runtime/hle/extra.c).  Every GX host function defined in this file
 * goes through jr_enter first: while the game records into a FIFO the GPU is not reading, the call is written down and
 * carried out later, when the game hands that part of the FIFO to the GPU. */
static bool jr_enter(const char* name, int* cls, Ctx* c, void (*impl)(Ctx*));
extern "C" { int hle_vgpu(void); void hle_vgpu_written(unsigned n); void hle_vgpu_event(int kind, unsigned tok); void hle_vgpu_draw(void); void hle_vgpu_sync_wait(void); void hle_vgpu_flush(void);
             int hle_vgpu_token(unsigned short* t, unsigned short* prev); void hle_vgpu_read_spin(void); int hle_vgpu_bp_reached(void);
             void hle_vgpu_status_spin(void); extern unsigned g_vi_game_flips; }   /* T99p: hle/extra.c (T99z6: hle_vgpu_status_spin) */
#undef HLE
static void gxs_post();   /* T99z91 gc2pc_gxshadow */
#define HLE(name) static void impl_##name(Ctx* c); extern "C" void hle_##name(Ctx* c) { static int cls = -1; if (jr_enter(#name, &cls, c, impl_##name)) return; impl_##name(c); gxs_post(); } static void impl_##name(Ctx* c)
#ifndef TTYD_MOCK_GX
#include "gx/fifo.hpp"       /* aurora internal: raw big-endian command FIFO */
#endif

/* ------------------------------------------------------------------ helpers */
static inline void* gptr(u32 a) { return a ? (void*)MP(a) : nullptr; }
/* End of guest memory as the converted game sees it.  The console has 24 MB, but the converter links a game's code
 * modules (RELs) above that (from 0x81800000 up to g_rel_hi), and their data, heaps and textures live there.  Limiting
 * everything to 24 MB treated those as invalid: their textures were never re-checked when the game rewrote them
 * (Animal Crossing's text), their palettes read as empty, and vertex arrays / display lists there were dropped. */
static inline u32 ram_end() { return GUEST_RAM_END & 0x03ffffffu; }
/* Aurora patch hook (CMakeLists "gc2pc_arraybase"): display lists may load a vertex-array base with a raw CP register write,
 * which holds a guest physical address.  Map it to host memory; *avail = bytes up to the end of main RAM. */
/* T99b: display lists that did not fit the game's buffer in the renderer's format (see HLE(GXEndDisplayList)): kept here, reached
 * through the fake addresses 0x7e000000 + id that the stub left in the game's buffer calls. */
#define DLEXT_BASE 0x7e000000u
#define DLEXT_MAX 65536u
static std::vector<uint8_t>* volatile g_dl_ext[DLEXT_MAX];   /* fixed table: the renderer thread reads it while the game records */
static volatile long g_dl_ext_used[DLEXT_MAX];               /* frame each recording was last called in */
static u32 g_dl_ext_n;
extern "C" volatile long g_heartbeat;
static const uint8_t* dl_ext_get(u32 addr, u32* n) {
    if ((addr & 0xff000000u) != DLEXT_BASE) return nullptr;
    const u32 id = addr & 0x00ffffffu; if (id >= DLEXT_MAX) return nullptr;
    std::vector<uint8_t>* v = g_dl_ext[id]; if (!v || v->empty()) return nullptr;
    g_dl_ext_used[id] = g_heartbeat;
    *n = (u32)v->size(); return v->data();
}
extern "C" const void* gc2pc_guest_ptr(unsigned int addr, unsigned int* avail) {
    { u32 n; const uint8_t* h = dl_ext_get(addr, &n); if (h) { if (avail) *avail = n; return h; } }
    u32 a = addr & 0x03ffffffu;
    if (a >= ram_end()) { if (avail) *avail = 0; return nullptr; }
    if (avail) *avail = ram_end() - a;
    return (const void*)MP(0x80000000u | a);
}
static inline GXColor rd_color(u32 a) { GXColor c; c.r = LD8(a); c.g = LD8(a + 1); c.b = LD8(a + 2); c.a = LD8(a + 3); return c; }
static inline GXColorS10 rd_color10(u32 a) { GXColorS10 c; c.r = (s16)LD16(a); c.g = (s16)LD16(a + 2); c.b = (s16)LD16(a + 4); c.a = (s16)LD16(a + 6); return c; }
static inline f32 rd_f32(u32 a) { return ldf32(a); }
static inline void wr_f32(u32 a, f32 f) { stf32(a, f); }
static inline u32 STK(Ctx* c, int i) { return LD32(c->r[1] + 8 + 4 * i); }   /* i-th stack-passed argument */

static bool g_in_begin = false;
extern "C" { const char* g_last_gx = "(none)"; }
static void gx_flush_begin();
/* The renderer's per-frame upload buffer is nearly full: the game has drawn a huge amount without finishing a frame
 * (NFL Blitz 2003 kept drawing through a loading screen with no display copy and aborted after "staging buffer
 * overflow").  Finish the renderer's frame there, as the console would simply keep drawing into the EFB. */
extern "C" { volatile int gc2pc_staging_full = 0; }
extern "C" { int gc2pc_copy_gamma = 0; int gc2pc_gamma_req = 0; }   /* T94: display-copy gamma 0 / 1 / 2 = 1.0 / 1.7 / 2.2: requested by GXSetDispCopyGamma, latched at each display copy, read by the patched present pass in the renderer */
extern "C" { float gc2pc_present_crop[6] = {0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f}; }   /* T99z77 gc2pc_presentcrop: the part of the EFB the present pass shows (u0 v0 u1 v1) over the screen area (dl dr), set at each display copy (present_crop_latch) */
extern "C" { int gc2pc_efb_keep = 0; }   /* T63: 1 = the next frame starts with the previous picture, 2 = with its depth (see HLE(GXCopyDisp)) */
extern "C" void platform_present(void);
/* T99i: a picture kept for the next frame keeps its wide sides when they are current (see HLE(GXCopyDisp)); bit 4 of gc2pc_efb_keep,
 * read by the patched gfx/recording.cpp (gc2pc_sideskeep).  GC2PC_NO_SIDESKEEP=1: the sides of a kept picture are always cleared (T64). */
static int sideskeep_on() { static int on = -1; if (on < 0) { const char* e = getenv("GC2PC_NO_SIDESKEEP"); on = !(e && *e == '1'); } return on; }
/* T99t: what this frame sent to the renderer so far, printed when its upload buffer fills (Luigi's Mansion and Metroid Prime 2
 * cutscenes, Fairly OddParents: "staging buffer overflow ... draw dropped").  Reset at each presented frame (gx_stage_frame_end). */
extern "C" { unsigned g_fr_dl_n = 0; unsigned long long g_fr_dl_bytes = 0; unsigned g_fr_draws0 = 0, g_fr_raw0 = 0; unsigned long long g_fr_arr0 = 0; }
extern "C" unsigned g_stat_draws; extern "C" volatile unsigned g_rawwrites; extern "C" unsigned long long g_stat_arrbytes;
extern "C" void gx_stage_report(const char* why) {
    static unsigned n; if (n++ >= 12) return;
    fprintf(stderr, "[stage] T99t: %s; this frame so far: %u draw(s) through GXBegin, %u display list call(s) (%.1f MB), vertex arrays %.1f MB, %u raw GPU writes, last GX call %s\n",
            why, g_stat_draws - g_fr_draws0, g_fr_dl_n, g_fr_dl_bytes / 1048576.0, (g_stat_arrbytes - g_fr_arr0) / 1048576.0, g_rawwrites - g_fr_raw0, g_last_gx);
}
extern "C" void gx_stage_frame_end(void) { g_fr_dl_n = 0; g_fr_dl_bytes = 0; g_fr_draws0 = g_stat_draws; g_fr_raw0 = g_rawwrites; g_fr_arr0 = g_stat_arrbytes; }
static void gx_staging_relief() {
    static bool busy = false; if (busy) return; busy = true; gc2pc_staging_full = 0;
#ifndef TTYD_MOCK_GX
    { static unsigned n; if (n++ < 5) fprintf(stderr, "[ttyd] renderer upload buffer nearly full without a frame end - finishing the frame early\n"); }
    gx_stage_report("the renderer's upload buffer is 3/4 full: finishing the frame early");
    gc2pc_efb_keep = sideskeep_on() ? 7 : 3;   /* T63: the game is still drawing this frame: carry on from what it drew so far (T99i: sides included: they are this frame's) */
    platform_present();
#endif
    busy = false;
}
/* The renderer's GX library keeps shadow copies of the hardware registers, and its GXInit stamps each one with its register
 * number.  When the converter cannot name a game's GXInit (Super Monkey Ball's early SDK), the game's own copy runs and
 * the renderer's GXInit never does: every renderer-side GX call then wrote register 0 (scissor, blend, TEV, z mode...),
 * the scissor stayed empty and nothing the game drew appeared -- a screen of the clear colour.  So the renderer's GXInit
 * runs before the first GX call if the game has not called a recognised GXInit by then; the game's own GXInit then sets
 * its state through the same calls on top of it, as on the console. */
static bool g_gx_inited = false;
static void gx_auto_init();
static void g_rs_new_fwd();   /* T99t (below): a new run of raw GPU writes starts after each GX call */
extern "C" int hle_in_irq(void); extern "C" int hle_thread_index(void);
static void rk_gx_call(); static void rk_frame_end(); static void rk_stats();   /* T99w (below): a GX call by the game is a command boundary */
/* T99w: a draw the game is sending through GXBegin stays open until its own vertex data is complete.  On the console GXEnd is
 * empty and nothing else ends a draw; here the next host GX call ended it, wherever that call came from.  An interrupt callback
 * that makes a GX call (Call of Duty: Finest Hour's, Pokemon XD's: "[vtx] ... got 656 bytes ... irq 1"), another thread, or the
 * frame end at the retrace cut the draw short; the rest of its vertices then went to the renderer as commands (unreadable
 * command lists, dropped frames).  A GX call from another thread or interrupt level, or the retrace's frame end while vertex
 * bytes are still missing, now leaves the draw open; the game's own next GX call ends it as before.  GC2PC_NO_DRAWKEEP=1 = old. */
static int g_begin_irq = 0, g_begin_thr = 0, g_frame_end_async = 0;
static const char* g_flush_by = nullptr;   /* what ended the current draw (for the [vtx] line) */
static size_t g_bexpect_fwd(); static size_t g_vbuf_size_fwd();
static int drawkeep_on() { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_DRAWKEEP") == NULL; return t; }
static bool begin_keep() {
    if (!drawkeep_on()) return false;
    const bool foreign = hle_in_irq() != g_begin_irq || hle_thread_index() != g_begin_thr;
    const bool missing = g_frame_end_async && g_bexpect_fwd() && g_vbuf_size_fwd() < g_bexpect_fwd();
    if (foreign || missing) {
        static unsigned nl; if (nl++ < 6) fprintf(stderr, "[gx] T99w: %s %s while the game was sending a draw's vertices (%zu of %zu bytes; draw begun on thread %d irq %d, now thread %d irq %d): the draw stays open\n",
            missing && !foreign ? "the frame end" : (g_last_gx ? g_last_gx : "a GX call"), missing && !foreign ? "came" : "was called", g_vbuf_size_fwd(), g_bexpect_fwd(), g_begin_thr, g_begin_irq, hle_thread_index(), hle_in_irq());
        return true;
    }
    return false;
}
static inline void gx_pre_impl() { g_rs_new_fwd(); if (!g_gx_inited) gx_auto_init(); if (gc2pc_staging_full) gx_staging_relief();
    if (!hle_in_irq() && !g_frame_end_async) rk_gx_call();
    if (g_in_begin && !begin_keep()) { g_flush_by = g_frame_end_async ? "the frame end" : g_last_gx; gx_flush_begin(); } }
static bool g_in_begin_fwd() { return g_in_begin; }
extern "C" volatile int g_gx_trace;
extern "C" volatile int g_gx_trace = 0;
static FILE* g_trf = nullptr;
static const u8 kGX2HWFilt[6] = {0x00, 0x04, 0x01, 0x05, 0x02, 0x06};
static const u8 kHW2GXFilt[8] = {0x00, 0x02, 0x04, 0x00, 0x01, 0x03, 0x05, 0x00};
struct TexF { u32 data, w, h, fmt, ci, mip, ws, wt, minf, magf, tlut, bc, edge, aniso; float minl, maxl, bias; };
static void tex_decode(u32 o, TexF* t) {
    u32 m0 = LD32(o), m1 = LD32(o + 4), i0 = LD32(o + 8), i3 = LD32(o + 12), fl = LD8(o + 0x1f);
    t->data = (i3 & 0x1fffffu) ? (0x80000000u | ((i3 & 0x1fffffu) << 5)) : 0;
    t->w = (i0 & 0x3ff) + 1; t->h = ((i0 >> 10) & 0x3ff) + 1; t->fmt = LD32(o + 0x14);
    /* T99z26 gc2pc_texfmt (F-Zero GX closed going into a race: "convert_texture: unknown texture format 4087149468", 0xf39cf39c =
     * pixel data in the texture object's format word).  The hardware takes a texture's format from the 4-bit field of its image
     * register (word 2, bits 20-23); the 32-bit copy at +0x14 is only the SDK's note for GXGetTexObjFmt.  A format word that is no
     * texture format is replaced by the hardware field (and that, if it is no format either, by I8), so nothing stops; logged.
     * GC2PC_NO_TEXFMT=1: as before. */
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_TEXFMT") != NULL;
      auto ok = [](u32 f) { switch (f) { case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 8: case 9: case 0xa: case 0xe:
                                         case 0x11: case 0x13: case 0x16: case 0x20: case 0x22: case 0x23: case 0x27: case 0x28: case 0x29: case 0x2a:
                                         case 0x2b: case 0x2c: case 0x2d: case 0x30: case 0x39: case 0x3a: case 0x3c: return true; default: return false; } };
      if (!off && !ok(t->fmt)) {
          const u32 hw = (i0 >> 20) & 0xfu, nf = ok(hw) ? hw : 1u;
          static unsigned nl; if (nl++ < 8) fprintf(stderr, "[gx] T99z26: texture object %08x has format word %08x (no texture format): format %u from its image register used\n", o, t->fmt, nf);
          t->fmt = nf;
      } }
    t->ci = (fl & 2) ? 0 : 1; t->mip = fl & 1; t->tlut = LD32(o + 0x18);
    t->ws = m0 & 3; t->wt = (m0 >> 2) & 3; t->magf = (m0 >> 4) & 1; t->minf = kHW2GXFilt[(m0 >> 5) & 7];
    t->edge = ((m0 >> 8) & 1) ? 0 : 1; t->bias = (float)(s8)((m0 >> 9) & 0xff) / 32.f; t->aniso = (m0 >> 19) & 3; t->bc = (m0 >> 21) & 1;
    t->minl = (float)(m1 & 0xff) / 16.f; t->maxl = (float)((m1 >> 8) & 0xff) / 16.f;
}

/* Automatic capture trace (diagnostics, all games): until three have been written, every frame's GX calls are kept in memory
 * and the frame is saved to gxtrace_copy_N.txt when it made a small cleared EFB copy (an offscreen capture of a character or
 * object, see HLE(GXCopyTex)), so how a capture is made and used can be read without pressing F12 at the right moment.
 * Stops after three files or ~15 minutes, whichever comes first. */
static bool g_trb_on = false, g_trb_hit = false;   /* off by default (it costs frame time); GC2PC_CAPTURE_TRACE=1 turns it on */ static std::string g_trb; static int g_trb_n = 0; static unsigned g_trb_frames = 0;
static FILE* g_tro = nullptr;   /* where tpf writes: the F12 file, or (null) the in-memory frame */
static void tpf(const char* fmt, ...) {
    char b[1024]; va_list ap; va_start(ap, fmt); int k = vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    if (k < 0) return; if (k >= (int)sizeof b) k = sizeof b - 1;
    if (g_tro) fwrite(b, 1, (size_t)k, g_tro); else if (g_trb.size() < (24u << 20)) g_trb.append(b, (size_t)k);
}
struct TrArr { u32 addr, attr, h; };
static std::vector<TrArr> g_tr_arrs;
static u32 arr_hash(u32 a) { u32 h = 2166136261u; for (int i = 0; i < 48; i++) h = (h ^ LD32(a + 4 * i)) * 16777619u; return h; }
extern "C" volatile long g_heartbeat;
extern "C" volatile unsigned g_rawwrites;
static std::vector<uint8_t> g_rawcap;   /* F12: the raw write-gather bytes of the traced frame -> gxraw_N.bin (what a game that bypasses the SDK sends) */
static void gx_trace(const char* fn, Ctx* c) {   /* F12: dump every GX call of one frame to gxtrace.txt */
    FILE*& f = g_trf; static unsigned n = 0;
    /* T95: the wrappers are called impl_GX... since the FIFO pass journal (T66/T67 HLE macro), hle_GX... only where named by hand.  The
     * checks below compared against "hle_GX..." only, so since T66/T67 no F12 trace carried the texture details (data, size, format,
     * palette), projection / matrix values, colours or array contents, and GC2PC_GXLOG logged nothing.  nm = the name without prefix. */
    const char* nm = !strncmp(fn, "impl_", 5) ? fn + 5 : !strncmp(fn, "hle_", 4) ? fn + 4 : fn;
    { /* GC2PC_GXLOG=1 (diagnostics): every render-state call (blend, alpha test, culling, TEV setup...) with the frame number,
       * to gxlog.txt -- shows which state is in force at a draw when it was set many frames earlier */
        static FILE* lf = nullptr; static int on = -1; static unsigned ln = 0;
        static long allf = -2; if (allf == -2) { const char* e = getenv("GC2PC_GXLOG_ALL"); allf = e ? atol(e) : -1; }   /* GC2PC_GXLOG_ALL=<frame>: log every GX call of that frame */
        if (on < 0) { on = getenv("GC2PC_GXLOG") != NULL; if (on) lf = fopen("gxlog.txt", "w"); }
        if (on && lf && c && ln < 2000000 && !strncmp(nm, "GX", 2) &&
            (g_heartbeat == allf || strstr(fn, "Blend") || strstr(fn, "AlphaCompare") || strstr(fn, "Update") || strstr(fn, "Cull") || strstr(fn, "ZCompLoc") ||
             strstr(fn, "NumTev") || strstr(fn, "DstAlpha") || strstr(fn, "NumChans") || strstr(fn, "TevOrder") || strstr(fn, "Scissor") ||
             strstr(fn, "ClipMode") || strstr(fn, "PixelFmt") || strstr(fn, "Fog") || strstr(fn, "ChanCtrl") || strstr(fn, "CopyClear") ||
             strstr(fn, "ColorIn") || strstr(fn, "AlphaIn") || strstr(fn, "ColorOp") || strstr(fn, "AlphaOp") || strstr(fn, "SetZMode") ||
             strstr(fn, "Begin") || strstr(fn, "CopyDisp") || strstr(fn, "Viewport") || strstr(fn, "NumTexGens") || strstr(fn, "TevDirect"))) {
            ln++; fprintf(lf, "%ld %s %x %x %x %x %x %x rw=%u\n", (long)g_heartbeat, nm + 2, c->r[3], c->r[4], c->r[5], c->r[6], c->r[7], c->r[8], g_rawwrites);
            if (!(ln & 1023)) fflush(lf);
        }
    }
    if (g_gx_trace == 3) { if (f) { fclose(f); f = nullptr; } g_tr_arrs.clear(); g_gx_trace = 0; n = 0; return; }
    const bool buf = g_gx_trace == 0 && g_trb_on;
    if (g_gx_trace == 0 && !buf) return;
    if (g_gx_trace == 1) {
        if (f) fclose(f); static int idx = 0, aidx = 0; char nm[64];
        (void)aidx; snprintf(nm, sizeof nm, "gxtrace_%d.txt", 1 + (idx++ % 6));
        f = fopen(nm, "w"); g_gx_trace = 2; n = 0;
    }
    if (buf) { if (!c) return; g_tro = nullptr; }
    else { if (!f || !c || n > 400000) return; n++; g_tro = f; }
    tpf("%s %x %x %x %x %x %x %x %x | f %g %g %g %g", fn, c->r[3], c->r[4], c->r[5], c->r[6], c->r[7], c->r[8], c->r[9], c->r[10], c->f[1], c->f[2], c->f[3], c->f[4]);
    if (!strcmp(nm, "GXSetViewport") || !strcmp(nm, "GXSetViewportJitter")) tpf(" %g %g", c->f[5], c->f[6]);
    if (!strcmp(nm, "GXLoadTexObj") || !strcmp(nm, "GXLoadTexObjPreLoaded")) {
        u32 o = c->r[3]; TexF t; tex_decode(o, &t); tpf("  tex data=%x %ux%u fmt=%x ci=%x mip=%x tlut=%x", t.data, t.w, t.h, t.fmt, t.ci, t.mip, t.tlut);
        if (t.data >= 0x80000000u && (t.data & 0x03ffffffu) + 0x1000u < ram_end()) { unsigned nz = 0, sum = 0; for (unsigned i = 0; i < 0x1000; i++) { u8 b = LD8(t.data + i); nz += b != 0; sum += b; } tpf(" bytes[0..4095]: nonzero %u mean %u first %02x %02x %02x %02x", nz, sum / 4096, LD8(t.data), LD8(t.data + 1), LD8(t.data + 2), LD8(t.data + 3)); }   /* gc2pc_texpeek */
    }
    auto fl = [&](u32 a, int k) { for (int i = 0; i < k; i++) { u32 v = LD32(a + 4 * i); float x; memcpy(&x, &v, 4); tpf(" %g", x); } };
    if (!strcmp(nm, "GXLoadPosMtxImm")) { tpf("  mtx"); fl(c->r[3], 12); }
    else if (!strcmp(nm, "GXSetProjection")) { tpf("  proj"); fl(c->r[3], 16); }
    else if (!strcmp(nm, "GXSetProjectionv")) { tpf("  projv"); fl(c->r[3], 7); }
    else if (!strcmp(nm, "GXCallDisplayList") && c->r[4] <= 0x400) {   /* small lists (sprites): their bytes */
        tpf("  dl"); for (u32 i = 0; i < c->r[4]; i += 4) tpf(" %08x", LD32(c->r[3] + i));
    }
    else if (!strcmp(nm, "GXSetTevKColor")) { tpf("  kcol %08x", LD32(c->r[4])); }
    else if (!strcmp(nm, "GXSetTevColor") || !strcmp(nm, "GXSetCopyClear")) { tpf("  col %08x", LD32(!strcmp(nm, "GXSetTevColor") ? c->r[4] : c->r[3])); }
    else if (!strcmp(nm, "GXLoadTlut")) {   /* T95: the palette the load takes (address, format, entries, first entries) */
        const u32 o = c->r[3], d = 0x80000000u | ((LD32(o + 4) & 0x1fffffu) << 5), nn = LD16(o + 8);
        tpf("  tlut data=%x fmt=%u n=%u name=%u first %04x %04x %04x %04x", d, (LD32(o) >> 10) & 3, nn, c->r[4], LD16(d), LD16(d + 2), LD16(d + 4), LD16(d + 6));
    }
    else if (!strcmp(nm, "GXSetArray") && (c->r[3] == 9 || c->r[3] == 0xd)) {
        tpf("  arr"); fl(c->r[4], c->r[3] == 9 ? 12 : 8);
        if (g_tr_arrs.size() < 4096) g_tr_arrs.push_back({c->r[4], c->r[3], arr_hash(c->r[4])});
    }
    tpf("\n");
}
/* T65c: F12 traces also note the game's FIFO switches (GXSetCPUFifo / GXSetGPFifo / breakpoints / FIFO pointers), with the raw
 * byte offset reached in gxraw_N.bin at that moment, so the order in which a game records its passes and the order in which it
 * hands them to the GPU can be read side by side (Pokemon XD records each render layer into its own FIFO). */
extern "C" void gx_trace_note(const char* text) {
    if (g_gx_trace != 2 || !g_trf) return;
    FILE* o = g_tro; g_tro = g_trf; tpf("FIFO %s raw@%zu\n", text, g_rawcap.size()); g_tro = o;
}
extern "C" void ttyd_trace_frame_end() {   /* called when the frame's FIFO is about to be processed */
    { static int nraw = 0; if (!g_rawcap.empty()) { char nm[64]; snprintf(nm, sizeof nm, "gxraw_%d.bin", 1 + (nraw++ % 6)); if (FILE* o = fopen(nm, "wb")) { fwrite(g_rawcap.data(), 1, g_rawcap.size(), o); fclose(o); } g_rawcap.clear(); } }
    if (!g_trf) return; g_tro = g_trf; int bad = 0;
    for (auto& t : g_tr_arrs) if (arr_hash(t.addr) != t.h) { if (bad++ < 40) tpf("ARRAY CHANGED BEFORE FRAME END attr=%x addr=%x\n", t.attr, t.addr); }
    tpf("arrays=%zu changed=%d\n", g_tr_arrs.size(), bad);
}
#define gx_pre() (g_last_gx = __func__, gx_trace(__func__, c), gx_pre_impl())
extern "C" { unsigned g_stat_draws = 0, g_stat_copydisp = 0, g_stat_copytex = 0, g_stat_loadtex = 0; }
extern "C" void gx_snap_next_frame();
static void copyram_frame();   /* T99c, below */
static void scr_frame_end();   /* T99z8 gc2pc_scrframe (below, after vp_set) */
extern "C" void gx_end_pending(void) {
    Ctx* c = nullptr;
    scr_frame_end();
    /* T99c: F12 armed and nothing traced yet this frame: a game whose GX library runs as its own translated code (Mario Power Tennis,
     * Mario Golf) makes no named GX calls, so the trace used to open here at the frame's end and record an empty frame (gxtrace 20 bytes,
     * no gxraw).  It now opens at the game's first raw FIFO write of the next frame (gx_wgpipe_write) and records that whole frame. */
    g_frame_end_async = 1;   /* T99w: the frame end comes at the retrace, wherever the game is: it neither ends an incomplete draw nor marks a command boundary */
    if (g_gx_trace == 1) { g_last_gx = __func__; gx_pre_impl(); } else gx_pre();
    g_frame_end_async = 0;
    rk_frame_end(); rk_stats();
    gx_snap_next_frame(); copyram_frame();
    { static int once; if (!once) { once = 1; const char* e = getenv("GC2PC_CAPTURE_TRACE"); g_trb_on = e && *e == '1'; } }
    if (g_trb_on) {
        if (g_trb_hit && !g_trb.empty()) {
            char nm[64]; snprintf(nm, sizeof nm, "gxtrace_copy_%d.txt", ++g_trb_n);
            if (FILE* o = fopen(nm, "w")) { fwrite(g_trb.data(), 1, g_trb.size(), o); fclose(o); fprintf(stderr, "[trace] frame with an offscreen capture saved to %s\n", nm); }
        }
        g_trb.clear(); g_trb_hit = false;
        if (g_trb_n >= 3 || ++g_trb_frames > 60u * 60u * 15u) { g_trb_on = false; std::string().swap(g_trb); }
    }
}

/* widescreen: horizontal scale applied to projection x terms (1.0 = unmodified) */
extern "C" float g_gx_xscale = 1.0f;
/* game-side widescreen: ratio by which the game's own aspect constant was widened (1 = not patched).  The perspective matrices it builds already
 * contain that widening, so only the difference to the current window shape is applied here. */
extern "C" float g_gx_pscale = 1.0f;

/* ------------------------------------------------------- write-gather pipe */
static bool g_in_begin_fwd();
static size_t g_bexpect = 0;   /* bytes of vertex data the current GXBegin needs; reaching it ends the draw */
static std::vector<uint8_t> g_vbuf;
static int g_ended_by_size;
static void vtx_ring_dump();
static size_t g_bexpect_fwd() { return g_bexpect; } static size_t g_vbuf_size_fwd() { return g_vbuf.size(); }

extern "C" int hle_fifo_ram_active(void); extern "C" void hle_fifo_ram_write(int width, uint64_t v);
/* gc2pc_frameopen: Pokemon XD builds a frame with the CPU, ends it with GXSetDrawDone and has its retrace callback submit the display copy;
 * on the console the GPU runs the copy in stream order (a breakpoint holds it at the end of the frame), here the callback runs wherever the main
 * thread is, and a retrace in the middle of drawing put the copy into the middle of the frame (half-drawn frames, then double ones: flicker).
 * While such a game has drawn since its last copy and has not yet said GXSetDrawDone, the retrace waits (at most 100 ms). */
extern "C" { volatile int g_gx_frame_open = 0, g_gx_rawcopy_seen = 0, g_gx_main_yielded = 0; }
extern "C" { volatile unsigned g_rawwrites = 0, g_rawwrites_at_block = 0, g_rawwrites_prev = 0, g_rawwrites_at_block_prev = 0, g_rawwrites_at_dd = 0, g_dd_calls = 0; }   /* diagnostics (GC2PC_FIFODUMP) */
extern "C" unsigned hle_cpu_fifo_obj(void);
static bool g_jr_on = false, g_jr_replay = false; static void jr_raw(int width, uint64_t v); static bool g_in_dl_fwd();
/* T99t: after the renderer met a command list it cannot read (badlist_N.bin), the next 3 frames' raw GPU writes are traced
 * back to the game code that makes them: each distinct writer once (up to 40), with its call stack ("[rawsrc]" lines).  NFS HP2's
 * unreadable lists hold a draw's own vertex arrays right after the draw; this shows which routine puts them there. */
static std::atomic<long> g_rs_until{-1};
extern "C" unsigned gc2pc_frame_no;
static bool g_rs_new = true;
extern "C" Ctx* hle_cur_ctx(void);
extern "C" void rt_guest_backtrace(FILE* f, const Ctx* c, const char* indent);
static void rs_note(int width, uint64_t v) {
    static std::unordered_set<uint64_t> seen; static unsigned n;
    if (n >= 40) return;
    Ctx* c = hle_cur_ctx(); if (!c) return;
    uint64_t key = c->lr; u32 sp = c->r[1];
    for (int i = 0; i < 3 && sp >= 0x80000000u && sp < 0x81800000u - 8; i++) { u32 nx = LD32(sp); if (nx <= sp || nx >= 0x81800000u - 8) break; key = key * 1000003u ^ LD32(nx + 4); sp = nx; }
    if (!seen.insert(key).second) return;
    n++; fprintf(stderr, "[rawsrc] T99t: game code writing the GPU itself (frame %u, first write %d byte(s) %0*llx, CPU FIFO %08x); its call stack:\n",
                 gc2pc_frame_no, width, width * 2, (unsigned long long)v, hle_cpu_fifo_obj());
    rt_guest_backtrace(stderr, c, "    ");
}
static void g_rs_new_fwd() { g_rs_new = true; }
/* T99w: a GPU command the game writes itself is kept whole.  On the console the FIFO is one continuous stream: an interrupt
 * handler, the retrace or a GX call that writes nothing can come between a command's first byte and its last, and the GPU still
 * reads the command whole.  Here every raw byte went to the renderer at once, and the renderer works through its stream in
 * blocks: a frame end (the retrace's present), a GX call made from an interrupt callback, or a host call made between a header
 * and its data put host commands or a block end inside the game's command.  Both halves were then unreadable ("XF load ... runs
 * past the end of its command list", then "unknown opcode at pos 0..5" on the floats of a matrix: Fight Night Round 2's
 * characters, CoD Finest Hour, Madden 08).  The bytes of a command whose length is known from its first bytes (CP, XF, BP,
 * indexed loads, display-list calls) are now held here until the command is complete and only then handed over, so nothing
 * can land inside it.  A draw's length depends on the vertex layout, which the game may have set through its own code: after a
 * raw draw opcode the bytes go through as before until the game's next GX call (a command boundary).  GC2PC_NO_RAWKEEP=1 = old. */
static int rk_on() { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_RAWKEEP") == NULL; return t; }
static int g_rk_lost = 1;          /* boundaries unknown (start, after a raw draw or an unknown byte) until the next same-context GX call */
static int g_rk_state = 0;         /* 0 at a boundary, 1 fixed-size command, 2 XF header, 3 XF data */
static int g_raw_open = 0;         /* T99z94 gc2pc_drainsafe: raw bytes went to the renderer with their boundaries unknown since the last GX call */
static u32 g_rk_need = 0;
static uint8_t g_rk_buf[5 + 4 * 4096]; static u32 g_rk_n = 0;
static unsigned g_rk_frames = 0;   /* frame ends seen while a command was held */
static unsigned long long g_rk_cmds = 0, g_rk_held_at_call = 0, g_rk_held_at_frame = 0, g_rk_lostn = 0;
static inline void rk_emit(uint8_t b) {
#ifndef TTYD_MOCK_GX
    aurora::gx::fifo::write_u8(b);
#else
    (void)b;
#endif
}
static void rk_flush() {   /* hand over what is held (complete, or given up on) */
    for (u32 i = 0; i < g_rk_n; i++) rk_emit(g_rk_buf[i]);
    g_rk_n = 0; g_rk_state = 0; g_rk_need = 0; g_rk_frames = 0;
}
static void rk_lose() { rk_flush(); if (!g_rk_lost) g_rk_lostn++; g_rk_lost = 1; g_raw_open = 1; }
static void rk_byte(uint8_t b) {   /* one raw byte through the command parser (only while boundaries are known) */
    if (g_rk_state == 0) {
        switch (b) {
        case 0x00: case 0x48: rk_emit(b); return;                       /* NOP, invalidate vertex cache */
        case 0x08: g_rk_need = 5; break;                                 /* CP register: reg + u32 */
        case 0x61: g_rk_need = 4; break;                                 /* BP register */
        case 0x20: case 0x28: case 0x30: case 0x38: g_rk_need = 4; break; /* indexed XF loads */
        case 0x40: g_rk_need = 8; break;                                 /* call display list: address + size */
        case 0x10: g_rk_buf[0] = b; g_rk_n = 1; g_rk_state = 2; g_rk_need = 4; return;
        default: rk_emit(b); rk_lose(); return;                          /* a draw (length unknown here) or not a command */
        }
        g_rk_buf[0] = b; g_rk_n = 1; g_rk_state = 1; return;
    }
    g_rk_buf[g_rk_n++] = b;
    if (--g_rk_need) return;
    if (g_rk_state == 2) {
        const u32 cnt = (((u32)g_rk_buf[1] << 8) | g_rk_buf[2]) + 1;
        if (cnt > 4096) { rk_lose(); return; }   /* not a sane XF load: the stream is out of step already */
        g_rk_state = 3; g_rk_need = 4 * cnt; return;
    }
    g_rk_cmds++; rk_flush();
}
/* a GX call by the game itself (same thread, same interrupt level as its drawing): on the console it falls between commands */
static void rk_gx_call() {
    if (g_rk_state) { g_rk_held_at_call++; static unsigned nl; if (nl++ < 3) fprintf(stderr, "[gx] T99w: GX call %s came in the middle of a GPU command the game writes itself (%u of its bytes so far): the command is kept whole and goes to the renderer after it\n", g_last_gx ? g_last_gx : "?", g_rk_n); return; }
    g_rk_lost = 0; g_raw_open = 0;
}
/* frame end: a command still held after two frame ends is given up on (handed over as it is; boundaries unknown until the next call) */
static void rk_frame_end() {
    if (!g_rk_state) return;
    g_rk_held_at_frame++;
    if (++g_rk_frames >= 2) rk_lose();
}
static void rk_stats() {
    static int dbg = -1; if (dbg < 0) dbg = getenv("GC2PC_RKDBG") != NULL;
    static unsigned n, k; const bool tick = dbg && ++k % 600 == 0;
    if ((tick || (n < 3 && (g_rk_held_at_call || g_rk_held_at_frame) && ++k % 600 == 1)) && n++ < 400)
        fprintf(stderr, "[gx] T99w: raw GPU commands kept whole: %llu complete, %llu held across a GX call, %llu across a frame end, boundaries lost %llu times\n", g_rk_cmds, g_rk_held_at_call, g_rk_held_at_frame, g_rk_lostn);
}
extern "C" void gx_wgpipe_write(int width, uint64_t v) {
    if (g_gx_trace == 1 && !g_jr_replay) gx_trace("raw FIFO (F12)", nullptr);   /* T99c: see gx_end_pending */
    if (!g_jr_replay) g_rawwrites = g_rawwrites + 1;
    if (g_rs_new && !g_jr_replay && g_rs_until.load(std::memory_order_relaxed) >= (long)gc2pc_frame_no) { g_rs_new = false; rs_note(width, v); }
    if (!g_jr_replay && g_gx_trace == 2 && g_rawcap.size() < (32u << 20)) for (int i = width - 1; i >= 0; i--) g_rawcap.push_back((uint8_t)(v >> (8 * i)));
    if (g_gx_rawcopy_seen && v && !hle_fifo_ram_active() && !g_jr_replay) g_gx_frame_open = 1;   /* zero words are the GXFlush padding (GX NOPs) */
    if (g_jr_on && !g_jr_replay && !g_in_dl_fwd()) { jr_raw(width, v); return; }   /* T66: FIFO pass journal */
    { static int dbg = -1, n; if (dbg < 0) dbg = getenv("GC2PC_WGDBG") != NULL; if (dbg && g_in_begin_fwd() && n < 40) { n++; fprintf(stderr, "[wg] %d %llx\n", width, (unsigned long long)v); } }
    { static int st = -1; static long last = -1; static std::map<unsigned, unsigned> cnt;   /* diagnostics: GC2PC_FIFOSTAT=<from frame> prints the raw writes per CPU FIFO object once per frame */
      if (st == -1) { const char* e = getenv("GC2PC_FIFOSTAT"); st = e ? atoi(e) : -2; }   /* T70: was "st < 0", so with the variable unset (-2) it was looked up again on every raw write: Animal Crossing, Crash: Wrath of Cortex and DBZ Budokai 2 spent 55-88% of the game thread in getenv */
      if (st >= 0) { if (g_heartbeat != last) { if (last >= st && last < st + 12) { fprintf(stderr, "[fs] frame %ld:", last); for (auto& kv : cnt) fprintf(stderr, " %x=%u", kv.first, kv.second); fprintf(stderr, "\n"); } cnt.clear(); last = g_heartbeat; } cnt[hle_cpu_fifo_obj()]++; } }
    { static int ml = -1; static long mlfrom; static unsigned mlf[16]; static int nmlf; static unsigned nlog;   /* diagnostics: GC2PC_FIFOWRITES=807ef9bc,807533a0 GC2PC_FIFOWRITES_FROM=<frame> lists every raw write of that one frame made while one of those CPU FIFOs is current (write counter, object, width, value; GC2PC_GXLOG=1 lines carry the same counter) */
      if (ml < 0) { const char* e = getenv("GC2PC_FIFOWRITES"); ml = e != NULL; if (e) { const char* from = getenv("GC2PC_FIFOWRITES_FROM"); mlfrom = from ? atol(from) : 0; while (*e && nmlf < 16) { mlf[nmlf++] = (unsigned)strtoul(e, (char**)&e, 16); if (*e == ',') e++; else break; } } }
      if (ml && nlog < 40000 && g_heartbeat == mlfrom) { unsigned o = hle_cpu_fifo_obj(); for (int k = 0; k < nmlf; k++) if (mlf[k] == o) { nlog++; fprintf(stderr, "[fw] %u %x %d %llx\n", g_rawwrites, o, width, (unsigned long long)v); break; } } }
    if (g_in_begin_fwd()) {
        /* vertex data of the current draw; once all of it has arrived the draw is complete (GXEnd is an empty inline
         * in the SDK), so whatever the game writes next is an ordinary command and goes to the FIFO */
        if (!g_bexpect || g_vbuf.size() + (size_t)width < g_bexpect) {   /* T99z89 gc2pc_vgbatch: a write that does not end the draw, in one go */
            uint8_t b[8]; for (int k = 0; k < width; k++) b[k] = (uint8_t)(v >> (8 * (width - 1 - k)));
            g_vbuf.insert(g_vbuf.end(), b, b + width); return; }
        int i = width - 1;
        for (; i >= 0; i--) { g_vbuf.push_back((uint8_t)(v >> (8 * i))); if (g_bexpect && g_vbuf.size() >= g_bexpect) { i--; break; } }
        if (g_bexpect && g_vbuf.size() >= g_bexpect) {
            g_ended_by_size = 1; g_flush_by = "its size";
            gx_flush_begin();
            for (; i >= 0; i--) gx_wgpipe_write(1, (v >> (8 * i)) & 0xff);   /* the rest of a write that straddled the end */
        }
        return;
    }
    if (hle_fifo_ram_active()) { hle_fifo_ram_write(width, v); return; }   /* recording into a FIFO the GPU is not reading (hle/extra.c) */
    if (g_ended_by_size) {   /* first raw write after a draw that ended by size: it must start a command */
        g_ended_by_size = 0;
        const unsigned op = (unsigned)(v >> (8 * (width - 1))) & 0xff;
        const bool cmd = op == 0 || op == 0x08 || op == 0x10 || op == 0x20 || op == 0x28 || op == 0x30 || op == 0x38 ||
                         op == 0x40 || op == 0x48 || op == 0x61 || (op >= 0x80 && op < 0xc0);
        static int dbg = -1; static unsigned nlog; if (dbg < 0) dbg = getenv("GC2PC_VTXDBG") != NULL;
        if (!cmd && dbg && nlog++ < 20) { fprintf(stderr, "[vtx] the game kept writing after a draw of %zu bytes ended (next byte %02x, width %d)\n", g_bexpect, op, width); vtx_ring_dump(); }
    }
    { static int dbg = -1; static unsigned k, lo, hi = 0xffffffffu; if (dbg < 0) { const char* e = getenv("GC2PC_RAWLOG"); dbg = e != NULL; if (e && strchr(e, ',')) { lo = (unsigned)atoi(e); hi = (unsigned)atoi(strchr(e, ',') + 1); } }   /* raw FIFO writes outside draws; GC2PC_RAWLOG=lo,hi limits it to those frames */
      if (dbg && k < 20000 && (unsigned)g_heartbeat >= lo && (unsigned)g_heartbeat <= hi) { k++; fprintf(stderr, "[raw] %ld %d %llx\n", (long)g_heartbeat, width, (unsigned long long)v); } }
    if (rk_on() && (!g_rk_lost || g_rk_state)) {   /* T99w: command boundaries are known: keep each command whole */
        for (int i = width - 1; i >= 0; i--) { if (g_rk_lost && !g_rk_state) { g_raw_open = 1; rk_emit((uint8_t)(v >> (8 * i))); continue; } rk_byte((uint8_t)(v >> (8 * i))); }
        return;
    }
#ifdef TTYD_MOCK_GX
    static unsigned long n; ++n; (void)width; (void)v;
    { static int dbg = -1; if (dbg < 0) dbg = getenv("GC2PC_WGDBG2") != NULL; if (dbg && n % 1 == 0) { static unsigned long k; if (k++ < 200000) fprintf(stderr, "[wg2] %d %llx\n", width, (unsigned long long)v); } }
#else
    g_raw_open = 1;   /* T99z94: boundaries not tracked (GC2PC_NO_RAWKEEP) */
    switch (width) {
    case 1: aurora::gx::fifo::write_u8((uint8_t)v); break;
    case 2: aurora::gx::fifo::write_u16((uint16_t)v); break;
    case 4: aurora::gx::fifo::write_u32((uint32_t)v); break;
    default: aurora::gx::fifo::write_u64(v); break;
    }
#endif
}

/* -------------------------------------------- texture-memory change tracking */
struct FlushRec { u32 lo, hi; u64 seq; };
static std::vector<FlushRec> g_flush(256);
static u64 g_flush_seq = 1;
extern "C" void gx_notify_flush(u32 addr, u32 len) {
    FlushRec& r = g_flush[g_flush_seq & 255];
    r.lo = addr & 0x03ffffffu; r.hi = r.lo + len; r.seq = g_flush_seq++;
}
static bool g_flush_wrapped;   /* set by flushed_since: the answer came from a wrapped log (unknown, not seen) */
static bool flushed_since(u64 seq, u32 lo, u32 hi) {
    g_flush_wrapped = false;
    if (g_flush_seq - seq > 255) { g_flush_wrapped = true; return true; }   /* log wrapped: be conservative */
    for (u64 s = seq; s < g_flush_seq; s++) { const FlushRec& r = g_flush[s & 255]; if (r.lo < hi && lo < r.hi) return true; }
    return false;
}

/* ---------------------------------------------------------------- GX objects
 * Guest TexObj (32 bytes, big-endian words):
 *  w0 data | w1 width<<16|height | w2 fmt|ci<<8|mip<<16|aniso<<24 | w3 wrapS|wrapT<<8|minf<<16|magf<<24
 *  w4 tlut|biasClamp<<8|edgeLod<<16|lodSet<<24 | w5 minLod | w6 maxLod | w7 lodBias                     */
extern "C" u32 hle_block_end(u32 addr);
static unsigned g_snap_gen = 0;
extern "C" int g_tex_snapshot = 0, g_tex_recheck = 1;   /* ttyd.ini: texture_snapshot / texture_recheck */
static unsigned g_stat_texrefresh = 0, g_stat_texsnap = 0;
static std::vector<std::vector<uint8_t>> g_tex_dead[3];          /* retired snapshots stay alive until Aurora has processed the frame */
static std::unordered_set<u32> g_copy_dst;                         /* EFB-copy destinations: Aurora binds those by guest pointer, never snapshot */
static bool copy_live(u32 pa);                                     /* still a copy? (marker check, see HLE(memcpy)) */
struct HostTex { GXTexObj obj; u64 seq; u32 lo, hi; bool hd = false; bool copy = false; std::vector<uint8_t> snap; u32 sig = 0, n = 0; bool hdpend = false; unsigned hdtry = 0; unsigned chk = ~0u;
    bool vol = false; unsigned used = ~0u;   /* T64b: rewritten in place while in use (see tex_host): always copied when loaded */ };
static u32 tex_bytes(u32 fmt, u32 w, u32 h, bool mip) {
    u32 bw = 4, bh = 4, bpt = 32;
    switch (fmt & 0xf) { case 0: case 8: case 14: bw = 8; bh = 8; break; case 1: case 2: case 9: bw = 8; bh = 4; break; case 6: bpt = 64; break; default: break; }
    u32 t = 0;
    for (int l = 0; l < 12; l++) { t += ((w + bw - 1) / bw) * ((h + bh - 1) / bh) * bpt; if (!mip || (w <= 1 && h <= 1)) break; w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1; }
    return t;
}
static u32 tex_sig(const uint8_t* p, u32 n) {   /* content signature: the whole image up to 1 MB, ~1024 words spread over larger ones */
    /* Whole: a game that paints into a texture a little at a time changes few of the sampled words (Super Mario
     * Sunshine's goo map stayed missing; Dolphin needs "Texture Cache Accuracy: Safe" for it too).  Checked once per
     * frame per texture (tex_host), with a fast 64-bit mix. */
    if (n <= (1u << 20)) {
        /* T63: four independent lanes (about 4x faster than one chain of dependent multiplies; this runs for every texture
         * every frame with texture_recheck=1) */
        u64 h0 = 0x9E3779B97F4A7C15ull ^ n, h1 = 0xC2B2AE3D27D4EB4Full, h2 = 0x165667B19E3779F9ull, h3 = 0x27D4EB2F165667C5ull;
        const u32 w32 = n / 32;
        for (u32 i = 0; i < w32; i++) {
            u64 x0, x1, x2, x3; const uint8_t* q = p + 32 * (size_t)i;
            memcpy(&x0, q, 8); memcpy(&x1, q + 8, 8); memcpy(&x2, q + 16, 8); memcpy(&x3, q + 24, 8);
            h0 = (h0 ^ x0) * 0xff51afd7ed558ccdull; h0 ^= h0 >> 32; h1 = (h1 ^ x1) * 0xff51afd7ed558ccdull; h1 ^= h1 >> 32;
            h2 = (h2 ^ x2) * 0xff51afd7ed558ccdull; h2 ^= h2 >> 32; h3 = (h3 ^ x3) * 0xff51afd7ed558ccdull; h3 ^= h3 >> 32;
        }
        u64 h = h0 ^ (h1 * 0x9E3779B97F4A7C15ull) ^ (h2 * 0xC2B2AE3D27D4EB4Full) ^ (h3 * 0x165667B19E3779F9ull);
        for (u32 i = w32 * 32; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
        h ^= h >> 29; h *= 0xff51afd7ed558ccdull;
        return (u32)(h ^ (h >> 32));
    }
    u32 h = 2166136261u, words = n / 4; if (!words) return 0; u32 step = words > 1024 ? words / 1024 : 1;
    for (u32 i = 0; i < words; i += step) { u32 x; memcpy(&x, p + 4 * i, 4); h = (h ^ x) * 16777619u; }
    u32 x; memcpy(&x, p + 4 * (words - 1), 4); return (h ^ x) * 16777619u;
}
static u32 tex_clamp_n(u32 data, u32 n) {   /* texture memory must lie inside the 24 MB of guest RAM; garbage texture objects must never be dereferenced */
    u32 a = data & 0x03ffffffu, hi = data >> 24;
    if (((hi & 0xfc) != 0x80 && (hi & 0xfc) != 0xc0) || a >= ram_end()) return 0;
    if (n > ram_end() - a) n = ram_end() - a;
    return n;
}
static void tex_snapshot(HostTex& e, u32 data, u32 w, u32 h, u32 fmt, bool mip) {
    /* The renderer reads (and hashes) the whole image including every mip level it is told about, so the snapshot covers
     * the full chain.  It is not cut at the end of the heap block: games load textures into memory they manage
     * themselves, where the block size says nothing (a cut snapshot was read past its end: Mario Superstar Baseball's
     * glitched menus and crash). */
    u32 n = tex_bytes(fmt, w, h, true); if (n > 0x1000000u) n = 0x1000000u; n = tex_clamp_n(data, n);
    u32 sn = tex_bytes(fmt, w, h, mip); if (sn > n) sn = n;   /* the part that is the image itself: what the content check looks at */
    if (!n) { e.n = 0; e.sig = 0; return; }
    const uint8_t* src = (const uint8_t*)gptr(data);
    g_stat_texsnap++;
    /* T86: a texture loaded while the game records a display list is written into the list as a pointer to its data, and the list is
     * replayed for as long as the game keeps it.  A snapshot is freed three frames after it is replaced, so a recorded list must
     * never point at one (Tiger Woods PGA Tour 2005 records its course materials into lists): it points at the game's memory, as
     * the console's list does.  GC2PC_DL_TEXSNAP=1: as before. */
    { static int old = -1; if (old == -1) old = getenv("GC2PC_DL_TEXSNAP") != NULL;
      if (!old && g_in_dl_fwd()) { if (!e.snap.empty()) { g_tex_dead[g_snap_gen % 3].push_back(std::move(e.snap)); e.snap.clear(); } e.n = sn; e.sig = tex_sig(src, sn); return; } }
    if (!g_tex_snapshot && !e.vol) { e.n = sn; e.sig = tex_sig(src, sn); return; }   /* recheck only: keep pointing at guest memory */
    if (!e.snap.empty()) g_tex_dead[g_snap_gen % 3].push_back(std::move(e.snap));
    e.snap.assign(src, src + n); e.snap.resize((size_t)n + 4096, 0); e.n = sn; e.sig = tex_sig(src, sn);
}
static bool g_hd_on = false, g_hd_have = false;
struct TlutSlot { u32 data = 0, entries = 0; };
static TlutSlot g_tlut_slot[64]; static std::vector<uint8_t> g_dbg_snap[64]; struct HostTlut; static const uint8_t* dbg_host_copy(u32 slot); static u32 g_dbg_snap_name[64]; static long g_dbg_snap_frame[64];
static std::unordered_map<std::string, HostTex> g_tex_cache;

/* The guest GXTexObj is kept exactly as the SDK lays it out (__GXTexObjInt: mode0, mode1, image0, image3, userData,
 * fmt, tlutName, loadCnt:16 loadFmt:8 flags:8), because the game's own code reads and edits it too wherever one of the
 * SDK's texture-object functions was not identified (Super Mario Sunshine's GXGetTexObjAll, GXGetTexObjMipMap in Billy
 * Hatcher and Mario Superstar Baseball...): a private layout made those return nonsense and textures came out garbled.
 *  mode0: wrapS 0-1, wrapT 2-3, mag linear 4, min (hardware code) 5-7, !edgeLOD 8, LOD bias s2.5 9-16, aniso 19-20,
 *         bias clamp 21      mode1: min LOD u4.4 0-7, max LOD 8-15
 *  image0: width-1 0-9, height-1 10-19, format 20-23     image3: physical address >> 5 (21 bits)
 *  flags: 1 = mipmapped, 2 = not color-indexed */
static void tex_write(u32 o, u32 data, u32 w, u32 h, u32 fmt, u32 ci, u32 mip, u32 ws, u32 wt, u32 tlut) {   /* GXInitTexObj(CI) */
    for (int i = 0; i < 8; i++) ST32(o + 4 * i, 0);
    u32 m0 = (ws & 3) | ((wt & 3) << 2) | (1u << 4), m1 = 0; u8 fl = 0;
    if (mip) {
        fl |= 1; m0 |= ((fmt - 8u) <= 2u) ? 0xA0u : 0xC0u;
        u32 big = w > h ? w : h, lod = 0; while ((2u << lod) <= big) lod++;
        m1 |= ((u32)(u8)(16.0f * (float)lod)) << 8;
    } else m0 |= 0x80u;
    u32 i0 = ((w - 1) & 0x3ff) | (((h - 1) & 0x3ff) << 10) | ((fmt & 0xf) << 20);
    u32 i3 = (data >> 5) & 0x01ffffffu & 0x1fffffu;
    u32 rowT = 2, colT = 2, lf = 2;
    switch (fmt & 0xf) { case 0: case 8: lf = 1; rowT = 3; colT = 3; break; case 1: case 2: case 9: lf = 2; rowT = 3; colT = 2; break;
                         case 6: lf = 3; break; case 14: lf = 0; rowT = 3; colT = 3; break; default: break; }
    u32 cnt = (((w + (1u << rowT) - 1) >> rowT) * ((h + (1u << colT) - 1) >> colT)) & 0x7fff;
    if (!ci) fl |= 2;
    ST32(o, m0); ST32(o + 4, m1); ST32(o + 8, i0); ST32(o + 12, i3); ST32(o + 0x14, fmt); ST32(o + 0x18, ci ? tlut : 0);
    ST16(o + 0x1c, cnt); ST8(o + 0x1e, lf); ST8(o + 0x1f, fl);
}

HLE(GXInitTexObj) {
    tex_write(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), 0, ARG(7) & 0xff, ARG(5), ARG(6), 0);
}
HLE(GXInitTexObjCI) {
    tex_write(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), 1, ARG(7) & 0xff, ARG(5), ARG(6), STK(c, 0));
}
HLE(GXInitTexObjData) { ST32(ARG(0) + 12, (LD32(ARG(0) + 12) & ~0x1fffffu) | ((ARG(1) >> 5) & 0x1fffffu)); }
HLE(GXInitTexObjLOD) {   /* obj, min_filt, mag_filt, bias_clamp, edge_lod, aniso | f1=min f2=max f3=bias */
    u32 o = ARG(0); float minl = (float)FARG(0), maxl = (float)FARG(1), bias = (float)FARG(2);
    if (bias < -4.f) bias = -4.f; else if (bias >= 4.f) bias = 3.99f;
    u32 m0 = LD32(o);
    m0 = (m0 & ~(0xffu << 9)) | (((u32)(u8)(s8)(32.f * bias)) << 9);
    m0 = (m0 & ~(1u << 4)) | ((ARG(2) == 1 ? 1u : 0u) << 4);
    m0 = (m0 & ~(7u << 5)) | ((u32)kGX2HWFilt[ARG(1) <= 5 ? ARG(1) : 0] << 5);
    m0 = (m0 & ~(1u << 8)) | ((ARG(4) ? 0u : 1u) << 8);
    m0 &= 0xFFFDFFFFu; m0 &= 0xFFFBFFFFu;
    m0 = (m0 & ~(3u << 19)) | ((ARG(5) & 3) << 19);
    m0 = (m0 & ~(1u << 21)) | ((ARG(3) & 1) << 21);
    if (minl < 0.f) minl = 0.f; else if (minl > 10.f) minl = 10.f;
    if (maxl < 0.f) maxl = 0.f; else if (maxl > 10.f) maxl = 10.f;
    ST32(o, m0); ST32(o + 4, (LD32(o + 4) & 0xffff0000u) | (u32)(u8)(16.f * minl) | ((u32)(u8)(16.f * maxl) << 8));
}
HLE(GXGetTexObjData) { RET((LD32(ARG(0) + 12) & 0x1fffffu) << 5); }   /* a physical address, as the SDK returns it */
HLE(GXGetTexObjWidth) { RET((LD32(ARG(0) + 8) & 0x3ff) + 1); }
HLE(GXGetTexObjHeight) { RET(((LD32(ARG(0) + 8) >> 10) & 0x3ff) + 1); }
HLE(GXGetTexObjFmt) { RET(LD32(ARG(0) + 0x14)); }

/* T99z41 gc2pc_persppichd (Paper Mario TTYD with its texture pack: character pieces stretched four times wide when the camera
 * zoomed in).  A texture-pack picture is handed to the renderer at the pack's own size, so the renderer's widescreen tests that
 * look at a texture's size (T99z33 gc2pc_persppic: "a picture of the console screen's size", 600-680 x 440-490) saw a 152x120
 * character piece drawn from a 608x480 pack picture as a screen-sized picture.  The console size of every pack picture is kept
 * here; the renderer asks for it (CMakeLists gc2pc_persppichd).  GC2PC_NO_PERSPPICHD=1: off. */
#include <mutex>
static std::mutex g_hdsz_mu;
static std::unordered_map<const void*, u32> g_hdsz;   /* pack picture -> its size (w << 16 | h)*/
static std::unordered_map<const void*, u32> g_hdsz_con;   /* pack picture -> the console texture size it replaces */
static void hd_note_size(const void* img, u32 ow, u32 oh, u32 w, u32 h) {
    std::lock_guard<std::mutex> lk(g_hdsz_mu);
    if (g_hdsz.size() > 65536) { g_hdsz.clear(); g_hdsz_con.clear(); }
    g_hdsz[img] = (ow << 16) | (oh & 0xffffu); g_hdsz_con[img] = (w << 16) | (h & 0xffffu);
}
/* 1 = data is a texture-pack picture of size w x h; *cw x *ch = the console texture it replaces */
extern "C" int gc2pc_tex_console_size(const void* data, unsigned w, unsigned h, unsigned* cw, unsigned* ch) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_PERSPPICHD") != NULL;
    if (off || !data) return 0;
    std::lock_guard<std::mutex> lk(g_hdsz_mu);
    const auto it = g_hdsz.find(data);
    if (it == g_hdsz.end() || it->second != ((w << 16) | (h & 0xffffu))) return 0;   /* not a pack picture (or the memory was reused) */
    const u32 c = g_hdsz_con[data]; *cw = c >> 16; *ch = c & 0xffffu;
    return 1;
}
/* Look up a texture-pack replacement; true = e now holds it.  *pend = 1: it exists but is still being decoded */
static bool try_hd(HostTex& e, u32 data, u32 width, u32 height, u32 fmt, u32 ci, u32 mip, u32 tlut, u32 ws, u32 wt, u32 minf,
                   u32 magf, u32 bc, u32 edge, u32 est, int* pend) {
    u32 ow = 0, oh = 0; const TlutSlot* ts = (ci && tlut < 64) ? &g_tlut_slot[tlut] : nullptr;
    const void* img = hdtex_find((const uint8_t*)gptr(data), width, height, fmt, mip != 0,
                                 ts && ts->data ? (const uint8_t*)gptr(ts->data) : nullptr, ts ? ts->entries : 0, &ow, &oh, pend);
    if (!img) return false;
    hd_note_size(img, ow, oh, width, height);   /* T99z41 gc2pc_persppichd */
    if (!e.snap.empty()) { g_tex_dead[g_snap_gen % 3].push_back(std::move(e.snap)); e.snap.clear(); }
    GXInitTexObj(&e.obj, img, (u16)ow, (u16)oh, GX_TF_RGBA8, (GXTexWrapMode)ws, (GXTexWrapMode)wt, GX_FALSE);
    GXInitTexObjLOD(&e.obj, (GXTexFilter)(minf & 1 ? GX_LINEAR : GX_NEAR), (GXTexFilter)magf, 0.f, 0.f, 0.f, (GXBool)bc, (GXBool)edge, GX_ANISO_1);
    { u32 n = tex_bytes(fmt, width, height, mip != 0), cap = hle_block_end(data); if (n > cap) n = cap; n = tex_clamp_n(data, n); e.n = n; e.sig = tex_sig((const uint8_t*)gptr(data), n); }
    e.hd = true; e.hdpend = false; e.seq = g_flush_seq; e.lo = data & 0x03ffffffu; e.hi = e.lo + est;
    return true;
}
/* TLUT names.  On the console a palette and the textures that use it meet at a TMEM address; the SDK turns a TLUT "name"
 * into that address with a region callback, and a game may install its own (Billy Hatcher does, with names up to 34).
 * The renderer has 20 palette slots indexed by name, so names past 19 were dropped and names the game's callback maps
 * to other regions met the wrong palette: Billy Hatcher's menu icons (save-file face, button icons) were invisible.
 * When a game has its own callback, each name is resolved through it at load time to its TMEM address, and every
 * distinct address gets one of 44 extra renderer slots (20-63; the least recently used one when all are taken); textures use the slot their
 * name was last loaded to.  Without a callback, names 0-19 stay as they are (the default regions). */
static u32 g_tlut_cb = 0;
static int g_name_slot[256];
enum { TLUT_DYN0 = 20, TLUT_DYN1 = 64 };   /* renderer slots 20-63 (CMakeLists "gc2pc_tlutslots") */
static u32 g_slot_key[TLUT_DYN1]; static unsigned g_slot_used[TLUT_DYN1], g_slot_clock; static bool g_slot_init;
static int tlut_slot_for(u32 key) {
    if (!g_slot_init) { g_slot_init = true; for (int i = 0; i < 256; i++) g_name_slot[i] = -1; for (int i = 0; i < TLUT_DYN1; i++) g_slot_key[i] = 0xffffffffu; }
    int best = TLUT_DYN0;
    for (int i = TLUT_DYN0; i < TLUT_DYN1; i++) { if (g_slot_key[i] == key) { g_slot_used[i] = ++g_slot_clock; return i; } if (g_slot_used[i] < g_slot_used[best]) best = i; }
    g_slot_key[best] = key; g_slot_used[best] = ++g_slot_clock; return best;
}
static u32 tlut_slot_of_name(u32 name) {   /* the renderer slot a texture's TLUT name refers to */
    if (g_slot_init && name < 256 && g_name_slot[name] >= 0) return (u32)g_name_slot[name];
    return name < 20 ? name : 0;
}
extern "C" u32 hle_call_guest_ret(Ctx* c, u32 fn, u32 a0);
HLE(GXSetTlutRegionCallback) { u32 old = g_tlut_cb; g_tlut_cb = ARG(0); RET(old); }
static void pan43_reset();   /* T99z94 gc2pc_pan43prog (below) */
extern "C" void hle_gx_prog_reset(void) { g_tlut_cb = 0; pan43_reset(); }   /* T99z17: a program switch drops the old program's callback */
/* T99z20 gc2pc_hdnocopy: texture-pack replacements are matched by a hash of the texture's memory.  The memory of one of the game's
 * own EFB copies (a screen capture used for a fade or a transition) does not hold the copied picture - the copy lives on the GPU and
 * the RAM keeps whatever was there before, e.g. a boot logo the game has since freed - so its hash could match the pack's picture of
 * that old texture, and the pack's logo was drawn in place of the capture.  Copies are never replaced (as in Dolphin).
 * GC2PC_NO_HDNOCOPY=1: as before. */
static bool copy_live(u32 pa);
static bool hd_skip_copy(u32 data) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_HDNOCOPY") != NULL;
    if (off || !copy_live(data & 0x03ffffffu)) return false;
    static unsigned nl; if (nl++ < 5) fprintf(stderr, "[hdtex] T99z20: texture %08x is one of the game's screen copies: no texture-pack picture for it\n", data);
    return true;
}
static int g_force_recheck = 0;   /* gc2pc_tex_invalidate: look at the texture data again even if it was checked this frame */
extern "C" void gc2pc_launcher_tex_use(const uint8_t* p);   /* T99z58 (launcher.cpp): the BIOS cube's face labels are drawn (its main screen is up) */
static GXTexObj* tex_host(u32 o) {
    u32 w[8]; for (int i = 0; i < 8; i++) w[i] = LD32(o + 4 * i);
    if (w[6] || g_tlut_cb) w[6] = tlut_slot_of_name(w[6]);   /* the slot, not the name (see tlut_slot_for) */
    w[4] = 0; w[7] &= 0xffu;   /* userData and loadCnt/loadFmt do not change the texture */
    std::string key((const char*)w, sizeof w);
    TexF tf; tex_decode(o, &tf);
    u32 data = tf.data, width = tf.w, height = tf.h, fmt = tf.fmt, ci = tf.ci, mip = tf.mip;
    if (fmt == 0 && width == 200 && height == 32 && data) gc2pc_launcher_tex_use((const uint8_t*)gptr(data));   /* T99z58 launcher.cpp: the menu cube is on screen */
    u32 ws = tf.ws, wt = tf.wt, minf = tf.minf, magf = tf.magf;
    u32 tlut = (tf.tlut || g_tlut_cb) ? tlut_slot_of_name(tf.tlut) : tf.tlut, bc = tf.bc, edge = tf.edge, lodset = 1;
    float minl = tf.minl, maxl = tf.maxl, bias = tf.bias;
    { static int dump = -1; static std::set<u64> seen; if (dump < 0) dump = getenv("GC2PC_DUMPCI") != NULL;   /* diagnostics: palette textures + the palette they meet */
      if (dump && ci && tlut < 64 && g_tlut_slot[tlut].data && seen.size() < 200 && seen.insert(((u64)data << 8) | tlut).second) {
          char fn[96]; snprintf(fn, sizeof fn, "ci_%08x_s%u_f%ld.bin", data, tlut, (long)g_heartbeat);
          if (FILE* f = fopen(fn, "wb")) { u32 hd[6] = {width, height, fmt, (u32)(g_dbg_snap[tlut].size() / 2), tf.tlut, mip | 0x100}; fwrite(hd, 4, 6, f);
              { u32 hd2[2] = {g_dbg_snap_name[tlut], (u32)g_dbg_snap_frame[tlut]}; fprintf(stderr, "[ci] tex %08x name %u -> slot %u palette loaded as name %u at frame %ld (%zu bytes)\n", data, tf.tlut, tlut, hd2[0], g_dbg_snap_frame[tlut], g_dbg_snap[tlut].size());
                  fwrite(g_dbg_snap[tlut].data(), 1, g_dbg_snap[tlut].size(), f); if (const uint8_t* hc = dbg_host_copy(tlut)) fwrite(hc, 1, g_dbg_snap[tlut].size(), f); }
              u32 bytes = fmt == 8 ? width * height / 2 : width * height; fwrite(gptr(data), 1, bytes, f); fclose(f); } } }
    auto it = g_tex_cache.find(key);
    u32 est = data ? (width * height * 4 + 64) : 0;      /* conservative size of texture data for flush overlap */
    if (it != g_tex_cache.end()) {
        HostTex& e = it->second;
        const bool usedNow = e.used == g_snap_gen; e.used = g_snap_gen;   /* T64b: already loaded in this frame */
        if (e.hd && data && hd_skip_copy(data)) {   /* T99z20: its memory became one of the game's EFB copies: the pack's picture no longer applies */
            g_tex_cache.erase(it); return tex_host(o);
        }
        if (e.hdpend && !e.hd && e.hdtry != g_snap_gen && !hd_skip_copy(data)) {   /* its replacement was still decoding: once per frame, see if it is ready */
            int pend = 0; e.hdtry = g_snap_gen;
            if (try_hd(e, data, width, height, fmt, ci, mip, tlut, ws, wt, minf, magf, bc, edge, est, &pend)) return &e.obj;
            e.hdpend = pend != 0;
        }
        const bool live = data && copy_live(data & 0x03ffffffu);
        if (!e.hd && !e.copy && live) {   /* became an EFB-copy target after its first use */
            if (!e.snap.empty()) { g_tex_dead[g_snap_gen % 3].push_back(std::move(e.snap)); e.snap.clear(); }
            e.n = 0; e.copy = true; GXInitTexObjData(&e.obj, gptr(data)); e.seq = g_flush_seq; return &e.obj;
        }
        if (e.copy && !live) {   /* its copy was overwritten by ordinary data: a normal texture from RAM again */
            e.copy = false; tex_snapshot(e, data, width, height, fmt, mip != 0);
            GXInitTexObjData(&e.obj, e.snap.empty() ? gptr(data) : (const void*)e.snap.data()); e.seq = g_flush_seq; return &e.obj;
        }
        bool stale = flushed_since(e.seq, e.lo, e.hi);
        /* More than 256 cache flushes since its last use (Mario Strikers flushes every object it builds) wrapped the log,
         * and every texture counted as rewritten: all of them were copied and re-hashed each frame (13-24 GB per 300
         * frames in a match: frame drops).  A texture the content check covers whole (up to 1 MB) is compared instead. */
        if (stale && g_flush_wrapped && !e.hd && !e.copy && e.n && e.n <= (1u << 20) && tex_sig((const uint8_t*)gptr(data), e.n) == e.sig) { stale = false; e.chk = g_snap_gen; }
        if (g_tex_recheck && !stale && e.n && (e.chk != g_snap_gen || g_force_recheck || e.vol)) { e.chk = g_snap_gen; if (tex_sig((const uint8_t*)gptr(data), e.n) != e.sig) stale = true; }   /* data written without a cache flush (DMA, locked cache, partial CPU writes): once per frame */
        if (stale) {
            if (!e.hd) {
                if (e.copy) { GXInitTexObjData(&e.obj, gptr(data)); }
                else {
                    /* T64b: the game rewrote the texture's memory after loading it in this frame, or rewrote it and told the GPU
                     * to drop its texture cache (GXInvalidateTexAll).  The renderer reads texture memory later, on its own
                     * thread, so a draw from before the rewrite could get the new picture, or half of each: The Incredibles
                     * decodes each movie frame in two halves into one buffer and draws each half in turn, and both halves
                     * showed mixed pictures (the boot movies looked doubled).  From then on this texture is copied when it is
                     * loaded, so each draw keeps the picture it was given. */
                    if (!e.vol && (usedNow || g_force_recheck)) { e.vol = true; static unsigned nl; if (nl++ < 20) fprintf(stderr, "[tex] texture %08x %ux%u is rewritten while in use: it is copied at each load from now on\n", data, width, height); }
                    tex_snapshot(e, data, width, height, fmt, mip != 0); GXInitTexObjData(&e.obj, e.snap.empty() ? gptr(data) : (const void*)e.snap.data()); g_stat_texrefresh++; }
                e.seq = g_flush_seq; return &e.obj;
            }
            g_tex_cache.erase(it);            /* replacement chosen by content hash: look again */
            return tex_host(o);
        }
        e.seq = g_flush_seq;
        return &e.obj;
    }
    if (g_tex_cache.size() > 20000) { for (auto& kv : g_tex_cache) if (!kv.second.snap.empty()) g_tex_dead[g_snap_gen % 3].push_back(std::move(kv.second.snap)); g_tex_cache.clear(); }
    HostTex& e = g_tex_cache[key]; e.used = g_snap_gen;
    { static const int td = getenv("GC2PC_TEXNAMES") != nullptr;   /* diagnostics: dump every texture once (hd_tex.cpp), pack or not */
      if (td && data && !(g_hd_on && g_hd_have)) { u32 a, b; int pp; const TlutSlot* ts = (ci && tlut < 64) ? &g_tlut_slot[tlut] : nullptr;
          hdtex_find((const uint8_t*)gptr(data), width, height, fmt, mip != 0, ts && ts->data ? (const uint8_t*)gptr(ts->data) : nullptr, ts ? ts->entries : 0, &a, &b, &pp); } }
    if (g_hd_on && g_hd_have && data && !hd_skip_copy(data)) {
        int pend = 0;
        if (try_hd(e, data, width, height, fmt, ci, mip, tlut, ws, wt, minf, magf, bc, edge, est, &pend)) return &e.obj;
        e.hdpend = pend != 0; e.hdtry = g_snap_gen;
    }
    { static std::unordered_set<u32> seenl; static unsigned nl;
      if (nl < 80 && width >= 256 && (fmt == 4 || fmt == 6 || fmt == 5) && seenl.insert(data).second) { nl++;
          fprintf(stderr, "[copy] large texture %08x %ux%u fmt=%u: known copy target=%d\n", data, width, height, fmt, (int)g_copy_dst.count(data & 0x03ffffffu)); } }
    const void* tdata = gptr(data);
    e.copy = data && copy_live(data & 0x03ffffffu);
    if (data && !e.copy) { tex_snapshot(e, data, width, height, fmt, mip != 0); if (!e.snap.empty()) tdata = e.snap.data(); }
    if (ci) GXInitTexObjCI(&e.obj, tdata, (u16)width, (u16)height, (GXCITexFmt)fmt, (GXTexWrapMode)ws, (GXTexWrapMode)wt, (GXBool)mip, tlut);
    else GXInitTexObj(&e.obj, tdata, (u16)width, (u16)height, (GXTexFmt)fmt, (GXTexWrapMode)ws, (GXTexWrapMode)wt, (GXBool)mip);
    GXInitTexObjLOD(&e.obj, (GXTexFilter)minf, (GXTexFilter)magf, minl, maxl, bias, (GXBool)bc, (GXBool)edge, GX_ANISO_1);
    (void)lodset;
    e.seq = g_flush_seq; e.lo = data & 0x03ffffffu; e.hi = e.lo + est;
    return &e.obj;
}
static bool g_map_copy[8];
/* Shadow / screen-space texgen fix: was the pass that produced this EFB copy drawn with the widescreen widening? (see tex_sync) */
static std::unordered_map<u32, bool> g_cwide; static bool g_pass_wide = false; static bool g_map_cwide[8];
/* T99z85 gc2pc_orthocap: a copy made from a pass drawn only with kept 2D (capture) cameras holds a console-shaped picture */
static std::unordered_map<u32, bool> g_cokept; static bool g_pass_okept = false, g_pass_other = false; static bool g_map_okept[8];
static bool g_frame_drew = false, g_frame_wide = false;   /* T99i: since the last shown display copy: something was drawn / something was drawn across the wide sides */
struct MapZ { u32 data = 0, fmt = 0, w = 0, h = 0; };   /* gc2pc_ztex: what texture sits on each map (GXSetZTexture reads its depth from it) */
static MapZ g_map_z[8];
static void note_map(u32 obj, u32 map) { if (map < 8) { TexF t; tex_decode(obj, &t); g_map_copy[map] = copy_live(t.data & 0x03ffffffu); { auto w = g_cwide.find(t.data & 0x03ffffffu); g_map_cwide[map] = g_map_copy[map] && w != g_cwide.end() && w->second; }
                                                     { auto k = g_cokept.find(t.data & 0x03ffffffu); g_map_okept[map] = g_map_copy[map] && k != g_cokept.end() && k->second; }   /* T99z85 */ g_map_z[map] = MapZ{t.data, t.fmt, t.w, t.h}; } }
/* GC2PC_TEXTRACE=1 (diagnostics): the first time each texture image is used, with the presented-frame number -- a
 * timeline of which screens the game reached, readable without a renderer (headless) */
extern "C" volatile long g_heartbeat;
static void tex_trace(u32 obj) {
    static int on = -1; if (on < 0) on = getenv("GC2PC_TEXTRACE") != NULL; if (!on) return;
    static std::unordered_map<u32, int> seen; static unsigned n;
    u32 img = (LD32(obj + 12) & 0x1fffffu) << 5, w0 = LD32(obj + 8);
    if (seen.emplace(img, 1).second && n++ < 4000) {
        unsigned nz = 0; for (u32 i = 0; i < 4096; i += 4) nz += LD32(0x80000000u | (img + i)) != 0;   /* non-zero words in the first 4 KB */
        fprintf(stderr, "[tex] frame %ld first use %08x %ux%u fmt %u nz %u/1024\n", (long)g_heartbeat, img, (w0 & 0x3ff) + 1, ((w0 >> 10) & 0x3ff) + 1, (w0 >> 20) & 0xf, nz);
    }
}
static void tex_dump_diag(u32 o) {   /* GC2PC_TEXDUMP=frame: write the I8 textures bound in that frame as raw 8x4-tiled images (tex_<frame>_<n>.pgm) */
    static const char* e = getenv("GC2PC_TEXDUMP"); static long done = -1; static int k; if (!e) return;
    long want = atol(e); if ((long)g_heartbeat < want || (long)g_heartbeat > want + 2) return; if (done != (long)g_heartbeat) { done = (long)g_heartbeat; k = 0; }
    TexF t; tex_decode(o, &t); if ((t.fmt & 0xf) != 1 || t.w < 64 || k > 6) return;
    char nm[64]; snprintf(nm, sizeof nm, "tex_%ld_%d.pgm", (long)g_heartbeat, k++); FILE* f = fopen(nm, "wb"); if (!f) return;
    fprintf(f, "P5\n%u %u\n255\n", t.w, t.h);
    for (u32 y = 0; y < t.h; y++) for (u32 x = 0; x < t.w; x++) { u32 off = ((y / 4) * (t.w / 8) + x / 8) * 32 + (y & 3) * 8 + (x & 7); fputc(LD8(t.data + off), f); }
    fclose(f);
}
/* GXInvalidateTexAll / GXInvalidateTexRegion: the texture cache of the GPU is emptied, so the next draw reads the texture data
 * from RAM again.  A game that plays a movie or a software-decoded picture loads its texture object once, rewrites the pixels
 * in RAM every frame and invalidates (NFL Blitz 2003's logo movies: GXLoadTexObj in the first frame only, then
 * GXInvalidateTexAll + a draw each frame).  The host loads textures at GXLoadTexObj time, so without this the movie stayed
 * on the empty first frame.  The textures bound by a GXLoadTexObj since then are looked up again (the content check of
 * tex_host); an object the game has changed since loading it is left alone, as the GPU keeps what was loaded. */
static u32 g_map_obj[8]; static u32 g_map_w[8][8]; static u8 g_map_plain[8]; static unsigned g_inv_n[8], g_inv_gen[8];
static void map_bind_plain(u32 obj, u32 map) {
    if (map >= 8) return;
    g_map_obj[map] = obj; g_map_plain[map] = 1; for (int i = 0; i < 8; i++) g_map_w[map][i] = LD32(obj + 4 * i);
}
static GXTexObj* tex_host(u32 o);
extern "C" void gc2pc_tex_invalidate(void) {
#ifndef TTYD_MOCK_GX
    if (!g_tex_recheck) return;
    for (u32 m = 0; m < 8; m++) {
        if (!g_map_plain[m]) continue;
        u32 o = g_map_obj[m]; bool same = true;
        for (int i = 0; i < 8; i++) if (LD32(o + 4 * i) != g_map_w[m][i]) same = false;
        if (!same) continue;
        if (g_inv_gen[m] != g_snap_gen) { g_inv_gen[m] = g_snap_gen; g_inv_n[m] = 0; }
        if (g_inv_n[m]++ >= 4) continue;   /* a game that invalidates after every object: look at most 4 times per frame */
        g_force_recheck = 1; GXTexObj* h = tex_host(o); g_force_recheck = 0;
        GXLoadTexObj(h, (GXTexMapID)m);
    }
#endif
}
/* T99z7 gc2pc_blitclamp: a 2D (orthographic) draw that reads an EFB copy reads it clamped at its edges.  T99z2's snap2d moves 2D
 * vertices onto the console's pixel rows (floor(p + 5/12)) but leaves their texture coordinates, so a blit drawn with the usual
 * +0.5 offset (0.5..256.5) now covers 0..256 and its last row reads at v = 1.0.  SpongeBob BfBB saves the top-left 256x256 of
 * its picture (GXCopyTex 809d5e00, wrap REPEAT), draws its shadow there and draws the saved corner back: the last row wrapped
 * to the corner's top row (the line at y = 255, the colour of row 0 at every x; The Incredibles / SpongeBob Movie show the same
 * line).  A copy of the screen blitted back is never meant to wrap to its opposite edge; 3D draws keep the game's wrap mode
 * (a rendered texture tiled over a surface).  A map bound by a display list or by raw texture registers is left alone.
 * GC2PC_NO_BLITCLAMP=1: the game's wrap mode always. */
static int proj_is_ortho(void);   /* defined after g_portho */
struct BlitClamp { bool on, clamped; u32 obj; GXTexObj orig, clamp; };
static BlitClamp g_bc[8];
static int blitclamp_on(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_BLITCLAMP") == NULL && getenv("GC2PC_NO_SNAP2D") == NULL; return t; }
static void blitclamp_forget(u32 map) { if (map < 8) g_bc[map].on = false; }
static void blitclamp_apply(void) {   /* HLE(GXBegin): each such map is bound clamped for a 2D draw, as the game set it otherwise */
    for (int m = 0; m < 8; m++) {
        BlitClamp& b = g_bc[m]; if (!b.on) continue;
        if (g_map_obj[m] != b.obj || !g_map_plain[m]) { b.on = false; continue; }
        const bool want = proj_is_ortho() != 0;
        if (want != b.clamped) {
            GXLoadTexObj(want ? &b.clamp : &b.orig, (GXTexMapID)m); b.clamped = want;
            static unsigned nl; if (want && nl++ < 3) fprintf(stderr, "[tex] T99z7: a 2D draw reads the EFB copy bound to map %d (wrap REPEAT/MIRROR): read clamped at its edges\n", m);
        }
    }
}
HLE(GXLoadTexObj) { gx_pre(); note_map(ARG(0), ARG(1)); map_bind_plain(ARG(0), ARG(1)); tex_trace(ARG(0)); tex_dump_diag(ARG(0));
    GXTexObj* h = tex_host(ARG(0)); const u32 map = ARG(1);
    if (map < 8) {
        g_bc[map].on = false;
        if (blitclamp_on()) { TexF t; tex_decode(ARG(0), &t);
            if (t.data && copy_live(t.data & 0x03ffffffu) && (t.ws != GX_CLAMP || t.wt != GX_CLAMP)) {
                BlitClamp& b = g_bc[map]; b.on = true; b.obj = ARG(0); b.orig = *h; b.clamp = *h; GXInitTexObjWrapMode(&b.clamp, GX_CLAMP, GX_CLAMP);
                b.clamped = proj_is_ortho() != 0; GXLoadTexObj(b.clamped ? &b.clamp : &b.orig, (GXTexMapID)map); return; } }
    }
    GXLoadTexObj(h, (GXTexMapID)map); }
/* TMEM preloading (texture memory on the GPU).  On the console a game can copy a texture from RAM into the GPU's own
 * 1 MB texture memory once (GXPreLoadEntireTexture, or the raw "preload" registers BP 0x60-0x63 when its own code does
 * it) and later draw from that copy (GXLoadTexObjPreLoaded): the RAM is free to be reused in between.  Harvest Moon:
 * Another Wonderful Life preloads its menu font this way, then reuses the buffer, and the menu text came out as noise
 * while it was read from RAM at draw time.  So TMEM is modelled: preloads copy into it at the moment they are issued,
 * and preloaded textures are drawn from it.  RGBA8 tiles are split as the hardware does (A/R half to the even bank
 * address, G/B half to the odd one). */
static std::vector<uint8_t> g_tmem(1u << 20);
static unsigned g_tmem_gen = 0;
static u32 g_pl_addr, g_pl_even, g_pl_odd;   /* BP 0x60 / 0x61 / 0x62 */
static void tmem_load(u32 ram, u32 even, u32 odd, u32 lines, bool rgba8) {
    /* T64b: a load of 0 lines is not a preload: GXTexModeSync writes BP 0x63000000 as a sync.  Counting it made the host
     * think TMEM held preloaded textures, so every later GXLoadTexObjPreLoaded read empty TMEM (black textures). */
    if (!lines) return;
    const u32 pa = ram & 0x03ffffffu; if (pa >= ram_end()) return;
    const uint8_t* src = (const uint8_t*)gptr(0x80000000u | pa); u32 avail = ram_end() - pa;
    if (!rgba8) {
        u32 n = lines * 32u; if (n > avail) n = avail;
        for (u32 i = 0; i < n; i++) g_tmem[(even + i) & 0xfffffu] = src[i];
    } else {
        for (u32 t = 0; t < lines && (t + 1) * 64u <= avail; t++)
            for (u32 i = 0; i < 32; i++) { g_tmem[(even + 32 * t + i) & 0xfffffu] = src[64 * t + i]; g_tmem[(odd + 32 * t + i) & 0xfffffu] = src[64 * t + 32 + i]; }
    }
    g_tmem_gen++;
}
extern "C" void gx_bp_raw(u32 v) {   /* runtime/hw.c: every BP register write the game's own code puts in the FIFO */
    { const u32 r = v >> 24; if (r >= 0x94 && r <= 0x97) blitclamp_forget(r - 0x94); else if (r >= 0xb4 && r <= 0xb7) blitclamp_forget(r - 0xb4 + 4); }   /* T99z7 */
    switch (v >> 24) {
    case 0x60: g_pl_addr = (v & 0x1fffffu) << 5; break;
    case 0x61: g_pl_even = (v & 0x7fffu) << 5; break;
    case 0x62: g_pl_odd = (v & 0x7fffu) << 5; break;
    case 0x63: tmem_load(g_pl_addr, g_pl_even, g_pl_odd, v & 0x7fffu, ((v >> 15) & 3) == 3); break;
    default: break;
    }
}
/* GXTexRegion as the SDK lays it out: image1 (TMEM even address >> 5 in bits 0-14), image2 (odd), sizes... */
HLE(GXInitTexPreLoadRegion) {   /* (GXTexRegion* r, u32 tmemEven, u32 sizeEven, u32 tmemOdd, u32 sizeOdd) */
    u32 r = ARG(0);
    ST32(r + 0, ((ARG(1) >> 5) & 0x7fffu) | (1u << 21)); ST32(r + 4, (ARG(3) >> 5) & 0x7fffu);
    ST16(r + 8, (u16)(ARG(2) >> 5)); ST16(r + 10, (u16)(ARG(4) >> 5)); ST8(r + 12, 0); ST8(r + 13, 0);
}
HLE(GXPreLoadEntireTexture) {   /* (GXTexObj* obj, GXTexRegion* region) */
    gx_pre(); TexF t; tex_decode(ARG(0), &t);
    const u32 even = (LD32(ARG(1)) & 0x7fffu) << 5, odd = (LD32(ARG(1) + 4) & 0x7fffu) << 5;
    const bool rgba8 = (t.fmt & 0xf) == 6;
    u32 n = tex_bytes(t.fmt, t.w, t.h, t.mip != 0);
    tmem_load(t.data, even, odd, rgba8 ? (n + 63) / 64 : (n + 31) / 32, rgba8);
}
struct Preload { std::vector<uint8_t> buf; GXTexObj obj; std::string key; unsigned gen = ~0u; };
static std::unordered_map<std::string, Preload> g_preload;   /* by texture object words + TMEM addresses */
HLE(GXLoadTexObjPreLoaded) {   /* (GXTexObj* obj, GXTexRegion* region, GXTexMapID id) */
    gx_pre(); note_map(ARG(0), ARG(2)); tex_trace(ARG(0));
    /* T64b: only a region made by GXInitTexPreLoadRegion (bit 21 of its first word: "preloaded") is read from TMEM.  A
     * cache region (GXInitTexCacheRegion) makes the GPU read the texture from RAM through its cache, as GXLoadTexObj does;
     * the SDK's own GXLoadTexObj is GXLoadTexObjPreLoaded with the region from the game's region callback.  A game with its
     * own region callback that calls this directly (Dave Mirra Freestyle BMX 2) had all those textures read from empty TMEM:
     * black. */
    if (!g_tmem_gen || !ARG(1) || !(LD32(ARG(1)) & (1u << 21))) { map_bind_plain(ARG(0), ARG(2)); GXLoadTexObj(tex_host(ARG(0)), (GXTexMapID)ARG(2)); return; }
    if (ARG(2) < 8) g_map_plain[ARG(2)] = 0;
    const u32 o = ARG(0), even = (LD32(ARG(1)) & 0x7fffu) << 5, odd = (LD32(ARG(1) + 4) & 0x7fffu) << 5;
    u32 w[10]; for (int i = 0; i < 8; i++) w[i] = LD32(o + 4 * i); w[4] = 0; w[7] &= 0xffu; w[8] = even; w[9] = odd;
    std::string key((const char*)w, sizeof w);
    Preload& p = g_preload[key];
    if (p.gen != g_tmem_gen) {
        TexF t; tex_decode(o, &t);
        const bool rgba8 = (t.fmt & 0xf) == 6;
        u32 n = tex_bytes(t.fmt, t.w, t.h, t.mip != 0); if (n > (1u << 20)) n = 1u << 20;
        std::vector<uint8_t> img((size_t)n + 4096, 0);
        if (!rgba8) for (u32 i = 0; i < n; i++) img[i] = g_tmem[(even + i) & 0xfffffu];
        else for (u32 t64 = 0; t64 * 64u < n; t64++) for (u32 i = 0; i < 32; i++) { img[64 * t64 + i] = g_tmem[(even + 32 * t64 + i) & 0xfffffu]; img[64 * t64 + 32 + i] = g_tmem[(odd + 32 * t64 + i) & 0xfffffu]; }
        p.gen = g_tmem_gen;
        if (p.buf.empty() || memcmp(p.buf.data(), img.data(), n) != 0) {   /* changed: a new image for the renderer */
            if (!p.buf.empty()) g_tex_dead[g_snap_gen % 3].push_back(std::move(p.buf));
            p.buf = std::move(img);
            if (t.ci) GXInitTexObjCI(&p.obj, p.buf.data(), (u16)t.w, (u16)t.h, (GXCITexFmt)t.fmt, (GXTexWrapMode)t.ws, (GXTexWrapMode)t.wt, (GXBool)t.mip, t.tlut);
            else GXInitTexObj(&p.obj, p.buf.data(), (u16)t.w, (u16)t.h, (GXTexFmt)t.fmt, (GXTexWrapMode)t.ws, (GXTexWrapMode)t.wt, (GXBool)t.mip);
            GXInitTexObjLOD(&p.obj, (GXTexFilter)t.minf, (GXTexFilter)t.magf, t.minl, t.maxl, t.bias, (GXBool)t.bc, (GXBool)t.edge, GX_ANISO_1);
        }
    }
    GXLoadTexObj(&p.obj, (GXTexMapID)ARG(2));
}

/* TLUT obj: w0 data | w1 fmt | w2 entries */
struct HostTlut { GXTlutObj obj; u64 seq; u32 lo, hi; u32 sig = 0; std::vector<uint8_t> copy; };
/* The palette a slot holds must stay alive for as long as the slot holds it: the renderer remembers the pointer from
 * GXLoadTlut and reads it when it first draws with that palette, which can be many frames after the load (Billy Hatcher
 * loads the HUD palettes when the stage starts and draws with them from then on).  The old code kept one host copy per
 * (address, size) and threw the previous copy away on the next load with different contents, so palettes that a game
 * builds in the same buffer for several slots in a row (Billy Hatcher: names 22/23/24 from one address) pointed at freed
 * memory: noise and solid boxes where the sprites should be transparent.  Now each distinct load has its own object, kept
 * by the slot (g_slot_tlut) and, once replaced, for three more frames while the renderer may still read it. */
static std::shared_ptr<HostTlut> g_slot_tlut[64];
static std::vector<std::shared_ptr<HostTlut>> g_tlut_dead[3];
static const uint8_t* dbg_host_copy(u32 slot) { return (slot < 64 && g_slot_tlut[slot] && g_slot_tlut[slot]->copy.size() >= g_dbg_snap[slot].size()) ? g_slot_tlut[slot]->copy.data() : nullptr; }
/* When the GPU takes a palette.  GXLoadTlut puts a command in the GPU FIFO; the GPU copies the palette into its texture
 * memory when it gets to that command, and it stays there until the next load into that slot.
 *  - Pointing the renderer at RAM missed the second half: a palette loaded once and then overwritten or freed came out
 *    as garbage frames later (Billy Hatcher: invisible menu panels, a square of noise behind the egg menu).
 *  - Copying it at the GXLoadTlut call misses the first: many games fill the palette after issuing the load, before
 *    the GPU reaches it (Animal Crossing rewrites 16 of its 18 palettes per frame that way; its ground went black).
 * So the copy is taken when the call is made and refreshed from RAM up to the point the renderer processes the
 * frame's commands (a draw-done wait or the end of the frame).  The refresh is in place, so the renderer, which reads
 * the palette when it processes the draw, sees the contents the GPU would have used. */
struct TlutPending { std::shared_ptr<HostTlut> e; u32 data, bytes; };
static std::vector<TlutPending> g_tlut_pending;
static void tlut_refill() {
    /* T86: only the LAST load from an address is refreshed.  A game that builds every material's palette in one scratch buffer and
     * loads it again and again within a frame (Tony Hawk's Pro Skater 3: two fixed palette objects, loaded before each material) had
     * every earlier palette overwritten by the buffer's final contents here, so all its materials drew with the last palette: "models
     * don't have the correct textures".  An earlier load keeps the copy taken when it was issued.  GC2PC_TLUT_REFILL_ALL=1: as before. */
    static int all = -1; if (all == -1) all = getenv("GC2PC_TLUT_REFILL_ALL") != NULL;
    const size_t np = g_tlut_pending.size();
    for (size_t pi = 0; pi < np; pi++) { auto& p = g_tlut_pending[pi]; if (p.bytes && p.e->copy.size() >= p.bytes) {
        if (!all) { bool later = false; for (size_t q = pi + 1; q < np && !later; q++) later = g_tlut_pending[q].data == p.data && g_tlut_pending[q].e != p.e;
            if (later) { static unsigned nl; if (nl++ < 3) fprintf(stderr, "[tlut] T86: palette buffer %08x is loaded more than once before the frame is processed with different contents: each load keeps its own copy\n", p.data); continue; } }
        const uint8_t* src = (const uint8_t*)gptr(p.data);
        if (memcmp(p.e->copy.data(), src, p.bytes) != 0) {
            { static int dbg = -1; static unsigned n; if (dbg < 0) dbg = getenv("GC2PC_TLUTDBG") != NULL;
              if (dbg && n++ < 200) { unsigned d = 0; for (u32 i = 0; i < p.bytes; i++) d += p.e->copy[i] != src[i]; fprintf(stderr, "[tlut] palette %08x refreshed after its load: %u of %u bytes changed (frame %ld)\n", p.data, d, p.bytes, (long)g_heartbeat); } }
            memcpy(p.e->copy.data(), src, p.bytes); p.e->sig = tex_sig(src, p.bytes); }
    } }
    g_tlut_pending.clear();
}
static std::unordered_map<std::string, std::shared_ptr<HostTlut>> g_tlut_cache;
/* TLUT objects in the SDK's layout (__GXTlutObjInt): tlut (format in bits 10-11), loadTlut0 (address >> 5 in bits 0-20,
 * register 0x64 in 24-31), numEntries u16 at +8 */
HLE(GXInitTlutObj) { u32 o = ARG(0); ST32(o, (ARG(2) & 3) << 10); ST32(o + 4, (((ARG(1) & 0x3fffffffu) >> 5) & 0x1fffffu) | (0x64u << 24)); ST16(o + 8, ARG(3) & 0xffff); ST16(o + 10, 0); }
HLE(GXGetTlutObjData) { RET((LD32(ARG(0) + 4) & 0x1fffffu) << 5); }
HLE(GXGetTlutObjFmt) { RET((LD32(ARG(0)) >> 10) & 3); }
HLE(GXGetTlutObjNumEntries) { RET(LD16(ARG(0) + 8)); }
HLE(GXLoadTlut) {
    gx_pre(); u32 o = ARG(0);
    u32 data = 0x80000000u | ((LD32(o + 4) & 0x1fffffu) << 5), fmt = (LD32(o) >> 10) & 3, n = LD16(o + 8);
    { static int dbg = -1; static unsigned k; if (dbg < 0) dbg = getenv("GC2PC_TLUTDBG") != NULL;
      if (dbg && k++ < 6000) {
          unsigned nz = 0, a0 = 0, e0 = LD16(data), e1 = LD16(data + 2); for (u32 i = 0; i < n && i < 1024; i++) { u32 v = LD16(data + 2 * i); nz += v != 0; if (fmt == 2 ? (!(v & 0x8000) && !(v & 0x7000)) : (fmt == 0 ? !(v >> 8) : 0)) a0++; }
          fprintf(stderr, "[tlut] load %08x n=%u fmt=%u -> name %u (frame %ld, lr %08x) nonzero=%u alpha0=%u e0=%04x e1=%04x e1a=%04x ed9=%04x\n", data, n, fmt, ARG(1), (long)g_heartbeat, c->lr, nz, a0, e0, e1, n > 0xd9 ? LD16(data + 0x34) : 0, n > 0xd9 ? LD16(data + 0x1b2) : 0); } }
    u32 slot = ARG(1);
    if (g_tlut_cb || slot >= 20) {   /* resolve the name to a renderer slot (see tlut_slot_for) */
        u32 key = 0x40000000u | slot;
        if (g_tlut_cb) { u32 r = hle_call_guest_ret(c, g_tlut_cb, slot); if (r) key = LD32(r) & 0x3ffu; }   /* region's TMEM address >> 9 */
        u32 s2 = (u32)tlut_slot_for(key); if (slot < 256) g_name_slot[slot] = (int)s2; slot = s2;
    }
    if (slot < 64) { g_tlut_slot[slot].data = data; g_tlut_slot[slot].entries = n; }
    { static int dump = -1; if (dump < 0) dump = getenv("GC2PC_DUMPCI") != NULL; if (dump && slot < 64) { g_dbg_snap[slot].assign((const uint8_t*)gptr(data), (const uint8_t*)gptr(data) + n * 2); g_dbg_snap_name[slot] = ARG(1); g_dbg_snap_frame[slot] = (long)g_heartbeat; } }
    u32 w[3] = {data, fmt, n};
    std::string key((const char*)w, sizeof w);
    u32 bytes = tex_clamp_n(data, n * 2u);
    /* the palette's content is checked on every load (it is small): a palette copied or DMA'd into place without a cache
     * flush stayed stale (Mario Superstar Baseball's menus came out solid red) */
    u32 sig = bytes ? tex_sig((const uint8_t*)gptr(data), bytes) : 0;
    auto hold = [&](const std::shared_ptr<HostTlut>& h) {
        if (slot < 64) { if (g_slot_tlut[slot] && g_slot_tlut[slot] != h) g_tlut_dead[g_snap_gen % 3].push_back(std::move(g_slot_tlut[slot])); g_slot_tlut[slot] = h; }
    };
    auto it = g_tlut_cache.find(key);
    if (it != g_tlut_cache.end() && !flushed_since(it->second->seq, it->second->lo, it->second->hi) && it->second->sig == sig) {
        auto h = it->second; g_tlut_pending.push_back({h, data, bytes}); hold(h); GXLoadTlut(&h->obj, slot); return;
    }
    if (g_tlut_cache.size() > 4096) { tlut_refill(); for (auto& kv : g_tlut_cache) g_tlut_dead[g_snap_gen % 3].push_back(std::move(kv.second)); g_tlut_cache.clear(); }
    else if (it != g_tlut_cache.end()) g_tlut_dead[g_snap_gen % 3].push_back(it->second);
    auto e = std::make_shared<HostTlut>(); g_tlut_cache[key] = e;
    /* GXLoadTlut copies the palette into the GPU's texture memory at that moment; it stays there until the next load
     * into that slot, whatever happens to the RAM it came from.  Pointing the renderer at RAM made palettes that a game
     * loads once and then overwrites (or frees) come out as garbage: Billy Hatcher's menu panels went invisible and its
     * egg menu got a square of noise.  So the palette is copied, like the hardware does. */
    e->copy.assign((size_t)(n * 2u > bytes ? n * 2u : bytes) + 64, 0);
    if (bytes) memcpy(e->copy.data(), gptr(data), bytes);
    { static int ram = -1; if (ram < 0) ram = getenv("GC2PC_TLUT_FROM_RAM") != NULL;   /* diagnostics: the old behaviour (renderer reads the palette from RAM) */
      GXInitTlutObj(&e->obj, ram ? gptr(data) : (const void*)e->copy.data(), (GXTlutFmt)fmt, (u16)n); }
    g_tlut_pending.push_back({e, data, bytes});
    e->seq = g_flush_seq; e->lo = data & 0x03ffffffu; e->hi = e->lo + n * 2; e->sig = sig;
    hold(e);
    GXLoadTlut(&e->obj, slot);
}

/* Light object: the SDK's own layout (GXLightObj = reserved[3], color, a0 a1 a2, k0 k1 k2, pos[3], dir[3]), so the
 * functions the tool did not name (GXInitLightAttnA/AttnK, GXInitSpecularDir(HA), inlined field writes, light objects
 * stored in model files) and these host versions (here and in extra.c) agree.  The old host-only layout put the colour where GXInitLightAttnA
 * writes a2 and the position where the SDK keeps reserved words: lit models came out black (Colosseum, Kirby) or
 * black-and-white (Godzilla). */
enum { LO_COLOR = 0x0c, LO_A = 0x10, LO_K = 0x1c, LO_POS = 0x28, LO_DIR = 0x34 };
HLE(GXInitLightPos) { u32 o = ARG(0); stf32(o + LO_POS, (float)FARG(0)); stf32(o + LO_POS + 4, (float)FARG(1)); stf32(o + LO_POS + 8, (float)FARG(2)); }
HLE(GXInitLightDir) { u32 o = ARG(0); stf32(o + LO_DIR, -(float)FARG(0)); stf32(o + LO_DIR + 4, -(float)FARG(1)); stf32(o + LO_DIR + 8, -(float)FARG(2)); }   /* the SDK stores the negated direction */
HLE(GXInitLightColor) { u32 o = ARG(0); ST32(o + LO_COLOR, LD32(ARG(1))); }
HLE(GXInitLightAttn) { u32 o = ARG(0); for (int i = 0; i < 6; i++) stf32(o + LO_A + 4 * i, (float)FARG(i)); }
HLE(GXInitLightSpot) {   /* Dolphin SDK formulas */
    u32 o = ARG(0); float cutoff = (float)FARG(0); int fn = (int)ARG(1);
    float a0 = 1, a1 = 0, a2 = 0;
    if (cutoff > 0.f && cutoff <= 90.f) {
        float cr = cosf(cutoff * 3.14159265358979f / 180.f), d = (1.f - cr) * (1.f - cr);
        switch (fn) {
        case GX_SP_FLAT: a0 = -1000.f * cr; a1 = 1000.f; a2 = 0; break;
        case GX_SP_COS: a0 = -cr / (1.f - cr); a1 = 1.f / (1.f - cr); a2 = 0; break;
        case GX_SP_COS2: a0 = 0; a1 = -cr / (1.f - cr); a2 = 1.f / (1.f - cr); break;
        case GX_SP_SHARP: a0 = cr * (cr - 2.f) / d; a1 = 2.f / d; a2 = -1.f / d; break;
        case GX_SP_RING1: a0 = -4.f * cr / d; a1 = 4.f * (1.f + cr) / d; a2 = -4.f / d; break;
        case GX_SP_RING2: a0 = 1.f - 2.f * cr * cr / d; a1 = 4.f * cr / d; a2 = -2.f / d; break;
        default: break;
        }
    }
    stf32(o + LO_A, a0); stf32(o + LO_A + 4, a1); stf32(o + LO_A + 8, a2);
}
HLE(GXInitLightDistAttn) {
    u32 o = ARG(0); float rd = (float)FARG(0), rb = (float)FARG(1); int fn = (int)ARG(1);
    float k0 = 1, k1 = 0, k2 = 0;
    if (!(rd < 0.f || rb <= 0.f || rb >= 1.f)) {
        switch (fn) {
        case GX_DA_GENTLE: k1 = (1.f - rb) / (rb * rd); break;
        case GX_DA_MEDIUM: k1 = 0.5f * (1.f - rb) / (rb * rd); k2 = 0.5f * (1.f - rb) / (rb * rd * rd); break;
        case GX_DA_STEEP: k2 = (1.f - rb) / (rb * rd * rd); break;
        default: break;
        }
    }
    stf32(o + LO_K, k0); stf32(o + LO_K + 4, k1); stf32(o + LO_K + 8, k2);
}
HLE(GXLoadLightObjImm) {
    gx_pre(); u32 o = ARG(0); GXLightObj L;
    { static unsigned nl; if (nl < 40) { nl++;   /* T88 diagnostics: what the game's light objects hold (Metroid Prime's black lit objects) */
        fprintf(stderr, "[gx] light %u -> id %u: colour %08x a %g %g %g k %g %g %g pos %g %g %g dir %g %g %g (lr %08x)\n", o, ARG(1), LD32(o + LO_COLOR),
                rd_f32(o + LO_A), rd_f32(o + LO_A + 4), rd_f32(o + LO_A + 8), rd_f32(o + LO_K), rd_f32(o + LO_K + 4), rd_f32(o + LO_K + 8),
                rd_f32(o + LO_POS), rd_f32(o + LO_POS + 4), rd_f32(o + LO_POS + 8), rd_f32(o + LO_DIR), rd_f32(o + LO_DIR + 4), rd_f32(o + LO_DIR + 8), c->lr); } }
    GXInitLightPos(&L, rd_f32(o + LO_POS), rd_f32(o + LO_POS + 4), rd_f32(o + LO_POS + 8));
    GXInitLightDir(&L, -rd_f32(o + LO_DIR), -rd_f32(o + LO_DIR + 4), -rd_f32(o + LO_DIR + 8));
    GXInitLightColor(&L, rd_color(o + LO_COLOR));
    GXInitLightAttn(&L, rd_f32(o + LO_A), rd_f32(o + LO_A + 4), rd_f32(o + LO_A + 8), rd_f32(o + LO_K), rd_f32(o + LO_K + 4), rd_f32(o + LO_K + 8));
    GXLoadLightObjImm(&L, (GXLightID)ARG(1));
}

/* ----------------------------------------------------------------- matrices */
static void rd_floats(u32 a, float* out, int n) { for (int i = 0; i < n; i++) out[i] = rd_f32(a + 4 * i); }
/* T75: the position matrices the game loaded (PNMTX0..9) and the one it made current, so the full-screen fill check
 * (fs_fill_check) can place a draw's vertices on the screen the way the hardware will. */
static float g_posm[10][12]; static bool g_posm_ok[10]; static u32 g_curmtx = 0;
static void posm_note(u32 id, const float* m) { if (id < 30 && id % 3 == 0) { memcpy(g_posm[id / 3], m, sizeof g_posm[0]); g_posm_ok[id / 3] = true; } }
/* While the game records into a FIFO in memory (hle/extra.c) a matrix load must land there too, in order: the XF
 * register write the SDK's GXLoadPosMtxImm / GXLoadNrmMtxImm put in the FIFO. */
static bool mtx_to_fifo(u32 m, u32 addr, int rows3) {
    if (!hle_fifo_ram_active()) return false;
    const int n = rows3 ? 9 : 12;
    hle_fifo_ram_write(1, 0x10); hle_fifo_ram_write(4, ((u32)(n - 1) << 16) | addr);
    for (int r = 0; r < 3; r++) for (int k = 0; k < (rows3 ? 3 : 4); k++) hle_fifo_ram_write(4, LD32(m + 4 * (r * 4 + k)));
    return true;
}
HLE(GXLoadPosMtxImm) { if (mtx_to_fifo(ARG(0), ARG(1) * 4, 0)) return; gx_pre(); float m[12]; rd_floats(ARG(0), m, 12);
    { static unsigned n; bool bad = false; for (int i = 0; i < 12; i++) bad |= m[i] != m[i];   /* a NaN matrix hides everything drawn with it */
      if (bad && n++ < 8) fprintf(stderr, "[gx] GXLoadPosMtxImm(%08x, %u): NaN matrix, called from %08x\n", ARG(0), ARG(1), c->lr); }
    /* a matrix with no rotation/scale at all but a translation is a model collapsed to a point (Paper Mario's spawning X-Nauts
     * drew as thin white lines): say where it came from, with the guest call chain, so the code that built it can be found */
    { static unsigned nz; bool z = true; for (int i = 0; i < 11; i++) if ((i & 3) != 3 && m[i] != 0.0f) z = false;
      if (z && (m[3] != 0.0f || m[7] != 0.0f || m[11] != 0.0f) && nz++ < 12) {
          fprintf(stderr, "[gx] GXLoadPosMtxImm(%08x, %u): zero 3x3 (translation only) %g %g %g, f1-f4 %g %g %g %g, lr %08x chain", ARG(0), ARG(1), m[3], m[7], m[11], c->f[1], c->f[2], c->f[3], c->f[4], c->lr);
          u32 sp = c->r[1]; for (int i = 0; i < 8 && sp >= 0x80000000u && sp < 0x81800000u; i++) { u32 nsp = LD32(sp); if (nsp < 0x80000000u || nsp >= 0x81800000u) break; fprintf(stderr, " %08x", LD32(nsp + 4)); sp = nsp; }
          fprintf(stderr, "\n"); } }
    posm_note(ARG(1), m); GXLoadPosMtxImm(m, ARG(1)); }
HLE(GXLoadNrmMtxImm) { if (mtx_to_fifo(ARG(0), 0x400 + ARG(1) * 3, 1)) return; gx_pre(); float m[12]; rd_floats(ARG(0), m, 12); GXLoadNrmMtxImm(m, ARG(1)); }
/* The texture matrices the game loaded (as the game wrote them) and the matrix each tex coord ends in, so tex_sync can re-send a
 * corrected copy for draws that sample an EFB copy (see tex_sync). */
struct TMtx { float m[12]; int type; int valid; int adj; };
static TMtx g_tm[128];
static u32 g_tcg_mtx[8] = {60,60,60,60,60,60,60,60}, g_tcg_post[8] = {125,125,125,125,125,125,125,125};
static u8 g_tev_coord[16] = {0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff};
HLE(GXLoadTexMtxImm) {
    gx_pre(); float m[16]; GXTexMtxType t = (GXTexMtxType)ARG(2);
    rd_floats(ARG(0), m, t == GX_MTX2x4 ? 8 : 12);
    u32 id = ARG(1); if (id < 128) { memset(g_tm[id].m, 0, sizeof g_tm[id].m); memcpy(g_tm[id].m, m, (t == GX_MTX2x4 ? 8 : 12) * sizeof(float)); g_tm[id].type = (int)t; g_tm[id].valid = 1; g_tm[id].adj = 0; }
    GXLoadTexMtxImm(m, id, t);
}
/* T99k (Test 113, Super Mario Sunshine's grey boxes): the renderer reports, from its own thread, the draws that read an EFB copy
 * (runtime/patches/rtexgen.inc).  Log lines only.  Which matrix the lookup went through, whether the renderer corrected it for the
 * widened picture, and whether the game loaded that matrix with GXLoadTexMtxImm (the values match the last one) or another way (a
 * display list or a direct write); and any draw that reads a copy the renderer no longer has (it then reads game memory). */
static u32 host_to_guest(const void* p) {
    const uint8_t* b = (const uint8_t*)gptr(0x80000000u); const uint8_t* q = (const uint8_t*)p;
    return (q >= b && q < b + ram_end()) ? (0x80000000u | (u32)(q - b)) : 0u;
}
extern "C" void gc2pc_log_copy_missing(const void* p, unsigned w, unsigned h, unsigned fmt) {
    static u32 seen[16]; static unsigned ns;
    const u32 a = host_to_guest(p);
    for (unsigned i = 0; i < ns; i++) if (seen[i] == a) return;
    if (ns >= 16) return;
    seen[ns++] = a;
    fprintf(stderr, "[aurora] T99k: a draw reads %08x as a %ux%u texture (format %u): the game made an EFB copy there, but the renderer no longer has it, so the draw reads game memory instead\n", a, w, h, fmt);
}
extern "C" void gc2pc_log_copy_read(const void* p, int wide, unsigned coord, unsigned type, unsigned mtx, unsigned post,
                                    float f, int corrected, const float* row0, const float* row2) {
    struct Seen { u32 a, mtx, post; int corr; unsigned n; };
    static Seen seen[48]; static unsigned ns;
    const u32 a = host_to_guest(p);
    unsigned i = 0;
    for (; i < ns; i++) if (seen[i].a == a && seen[i].mtx == mtx && seen[i].post == post && seen[i].corr == corrected) break;
    if (i == ns) { if (ns >= 48) return; seen[ns++] = Seen{a, mtx, post, corrected, 0}; }
    if (seen[i].n++ >= 2) return;
    const u32 id = post != 125 ? post : mtx;
    const char* how = "no matrix (identity)";
    if (id != 60 && id != 125) {
        how = "another way (a display list or a direct write)";
        if (id < 128 && g_tm[id].valid) {
            bool same = true; for (int k = 0; k < 4; k++) same = same && fabsf(g_tm[id].m[k] - row0[k]) <= 1e-5f * (1.0f + fabsf(row0[k]));
            how = same ? "the game's GXLoadTexMtxImm" : "another way (a display list or a direct write; the last GXLoadTexMtxImm for it held other values)";
        }
    }
    fprintf(stderr, "[aurora] T99k: a draw reads EFB copy %08x (%s) through tex coord %u (%s, matrix %u, post matrix %u): %s; row 0 = %g %g %g %g, row 2 = %g %g %g %g; matrix loaded by %s\n",
            a, wide ? "drawn widened" : "not widened", coord, type == 0 ? "3x4, projected" : type == 1 ? "2x4" : "other kind", mtx, post,
            corrected ? "corrected for the widened picture" : (wide && f != 1.0f ? "NOT corrected (no matrix to correct, matrix-indexed, or used both ways)" : "no correction needed"),
            row0[0], row0[1], row0[2], row0[3], row2[0], row2[1], row2[2], row2[3], how);
    (void)f;
}
/* Widescreen: 2D (orthographic) draws are squeezed to keep the 4:3 UI centred.  But an EFB copy holds pixels at their real
 * logical-screen positions (the stretched wide picture), so a 2D draw that samples a copy (screen captures, page-turn
 * transitions, offscreen NPC / shadow sprites placed by the bounding box) must use the game's own projection, or the copy
 * is squeezed a second time.  The projection actually sent to Aurora is re-chosen at each draw. */
static float g_pm[16], g_pv[7]; static int g_pkind = 0, g_portho = 0, g_papplied = -1;
static int proj_is_ortho(void) { return g_portho; }   /* T99z7 gc2pc_blitclamp */
static u8 g_tev_map[16] = {0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff};
static u8 g_ntev = 1;
static int orthocap_on() { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_ORTHOCAP") == NULL; return t; }   /* T99z85 */
static bool copy_sampled() {   /* T99z85: not a console-shaped capture (gc2pc_orthocap): that is a picture, drawn like the 2D layer */
    for (int i = 0; i < g_ntev && i < 16; i++) { u8 m = g_tev_map[i]; if (m < 8 && g_map_copy[m] && !(orthocap_on() && g_map_okept[m])) return true; }
    return false;
}
/* Only a 2D layer drawn across the whole screen is squeezed.  An orthographic draw into a smaller viewport is offscreen work
 * that the game copies into a texture (Melee's 256x256 shadow map, drawn with an orthographic light camera into the corner of
 * the frame): squeezing it shrank the shadow map and the floors that sample it went black. */
static int g_vp_full = 1;
static int g_sc_origin = 0;   /* T97: the current scissor is a box in the EFB's top-left corner, narrower and shorter than the screen (a texture capture) */
static int g_sc_boxoff = 0;   /* T97: GXSetScissorBoxOffset is not (0,0): an offscreen pass drawn at an offset into the EFB corner (gc2pc_scissor_boxoff) */
static int g_sc_partial = 0;   /* T86: the current scissor was set under a partial viewport and is narrower than the screen: an offscreen pass's box (see sc_apply) */
static float g_vp_cx = 320.0f;   /* T99z2: centre of the current viewport (game pixels): widescreen widens and squeezes about it */
static void vp_track(float left, float wd) { g_vp_full = left < 16.0f && wd >= 512.0f; g_vp_cx = left + wd * 0.5f; }
/* T99z2 (Paper Mario TTYD's squeezed X-Nauts at 48:9): a game that captures a small part of the screen into a texture (each X-Naut of the
 * prologue crowd: drawn in the middle of the screen, then a 16x66 box copied out, 40 times) got a capture of the WIDENED picture, where
 * everything is squeezed towards the viewport centre by the widening factor: the sprites made from it came out a quarter as wide at
 * 48:9.  Every draw since the last copy notes the x factor it was drawn with (squeezed 2D layer, widened 3D camera, or 1 for draws at
 * the console's shape).  When all of them used the same factor f < 1 about the same centre c and the copy box is at most an eighth of
 * the EFB wide (an eighth: a screen copied in tiles, Super Mario Strikers, keeps the wide picture), the renderer copies the box the picture really occupies, [c + (x - c) f, width w f], into the console-sized texture
 * (renderer extension command 0x7E07 in 1/65536 game pixels, CMakeLists gc2pc_capsq): the copy holds the console's picture and is
 * marked not widened (no lookup correction).  Boxes in the offscreen scratch rows, corner and offset captures are not touched
 * (they are drawn at the console's shape already).  GC2PC_NO_CAPSQ=1 = as before. */
static float g_capsq_fmin = 2.0f, g_capsq_fmax = 0.0f, g_capsq_cx = 0.0f; static unsigned g_capsq_n = 0; static bool g_capsq_mixcx = false;
static float g_cur_pf = 1.0f;   /* x factor proj_send applied to the current projection */
static int capsq_on() { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_CAPSQ") == NULL; return on; }
static void capsq_note(float f) {
    if (f < g_capsq_fmin) g_capsq_fmin = f;
    if (f > g_capsq_fmax) g_capsq_fmax = f;
    if (g_capsq_n++ == 0) g_capsq_cx = g_vp_cx; else if (fabsf(g_capsq_cx - g_vp_cx) > 0.5f) g_capsq_mixcx = true;
}
static void capsq_reset() { g_capsq_fmin = 2.0f; g_capsq_fmax = 0.0f; g_capsq_n = 0; g_capsq_mixcx = false; }
/* ---- widescreen_scan (opt-in, off by default).  The games cull with their own CPU frustum, so at 48:9 the objects outside the 4:3 view are
 * never submitted (pop-in at the edges).  Dolphin's widescreen codes fix that per game by widening the game's aspect constant; here the
 * constant is found from what the game really does: the aspect of every perspective projection it sets (m11/m00) is read, the data
 * segments are searched for that exact float, and the matches are written scaled to the window shape, so the game's own camera and culling
 * see a wide view.  The GX widening then uses the aspect the game really projects with (persp_factor), so the picture is right whether
 * or not the patch changed the projection.  Constants shared with unrelated math are the risk, hence off by default. */
extern "C" int g_gx_scan = 0;
/* ---- T64c widescreen pop-in fix (F1 "Widescreen pop-in fix", ttyd.ini widescreen_popin_fix; T65: OFF by default - widening the game's
 * own camera 4x broke Pokemon XD (loading stalled after the logo movies) and Super Monkey Ball 2 (panic after START)).  When the game starts
 * at a wide shape, the game's own camera is made wide, so the game decides what is visible for the wide screen instead of
 * leaving out everything beyond the 4:3 edges.  Two ways, both decided once, the first time the game sets up a camera:
 *   1. the SDK's camera setup C_MTXPerspective(m, fovY, aspect, near, far) gets its aspect argument widened (rt_hook_mtxpersp,
 *      put in front of that function by the converter, recomp/gen.py);
 *   2. games that build their camera another way get the widescreen_scan treatment below (their stored aspect constant widened).
 * The GX layer then widens only what the game itself did not (persp_factor).  The platform layer keeps g_ws_cull_live up to date
 * (wide factor = window shape / (4/3), or 0 when off or not wide); changing it later needs a restart (the F1 menu says so). */
extern "C" float g_ws_cull_live = 0.0f;
static float g_ws_cull_k = -1.0f; static int g_ws_hooked = 0;   /* g_ws_hooked: the camera hook has widened a camera */
static float ws_cull_k() {
    if (g_ws_cull_k < 0.0f) {
        g_ws_cull_k = g_ws_cull_live > 1.001f ? g_ws_cull_live : 0.0f;
        fprintf(stderr, "[ws] pop-in fix %s for this run (wide factor %.3f, decided at the first camera; a different shape needs a restart)\n", g_ws_cull_k > 0.0f ? "on" : "off", g_ws_cull_k);
    }
    return g_ws_cull_k;
}
/* ---- T86: the pop-in fix reaches the game's camera record, not only its projection.  Widening the aspect ARGUMENT of C_MTXPerspective made
 * the game's projection wide, but a game decides what is off screen from the camera record it keeps (field of view, aspect, near, far),
 * which still said 4:3: nothing changed ("doesn't work at all").  Now, when the game sets up a 4:3 camera, its memory is searched for
 * that record: the same aspect value with the same field of view next to it and the same near or far distance close by.  That is
 * the camera record, or the constants the game fills it from; the aspect there is widened, so the game itself keeps what the wide
 * screen shows (as a game's own 16:9 option does).  Values a game writes back are widened again.  Nothing else in memory is touched.
 * GC2PC_NO_CAMREC=1 turns the search off. */
static struct { u32 addr, orig, wide; } g_camrec[48]; static int g_camrec_n; static unsigned g_camrec_calls, g_camrec_rewrites;
static u32 f32bits(float f) { u32 b; memcpy(&b, &f, 4); return b; }
static bool camrec_near(u32 a, u32 bits, u32 span) {   /* is the float `bits` stored within `span` bytes of a (4-byte steps)? */
    const u32 end = ram_end(), lo = a > span + 0x3100u ? a - span : 0x3100u, hi = a + span + 4 <= end ? a + span : end - 4;
    for (u32 q = lo; q <= hi; q += 4) if (q != a && LD32(0x80000000u | q) == bits) return true;
    return false;
}
static void camrec_scan(float fov, float asp, float nr, float fr, float k) {
    static int off = -1; if (off == -1) off = getenv("GC2PC_NO_CAMREC") != NULL;
    if (off) return;
    const u32 ab = f32bits(asp), fb = f32bits(fov), nb = f32bits(nr), rb = f32bits(fr), wb = f32bits(asp * k), end = ram_end();
    int added = 0;
    for (u32 a = 0x3100u; a + 4 <= end && g_camrec_n < 48; a += 4) {
        const u32 w = LD32(0x80000000u | a);
        if (w - (ab - 2u) > 4u) continue;                     /* the aspect, give or take the last bits */
        if (!camrec_near(a, fb, 0x20)) continue;              /* with the field of view beside it */
        if (!camrec_near(a, nb, 0x40) && !camrec_near(a, rb, 0x40)) continue;   /* and the near or far distance close by */
        bool have = false; for (int i = 0; i < g_camrec_n; i++) if (g_camrec[i].addr == a) have = true;
        if (have) continue;
        g_camrec[g_camrec_n].addr = a; g_camrec[g_camrec_n].orig = w; g_camrec[g_camrec_n].wide = wb; g_camrec_n++; added++;
        ST32(0x80000000u | a, wb);
        fprintf(stderr, "[ws] pop-in fix: camera record at %08x (fov %g, aspect %g, near %g, far %g): aspect widened to %g\n", 0x80000000u | a, fov, asp, nr, fr, asp * k);
    }
    if (!added) { static unsigned nl; if (nl++ < 3) fprintf(stderr, "[ws] pop-in fix: no camera record found for fov %g aspect %g near %g far %g (searched %u MB); only the projection is widened\n", fov, asp, nr, fr, end >> 20); }
}
static void camrec_keep() {   /* a record the game wrote its 4:3 value back into is widened again */
    for (int i = 0; i < g_camrec_n; i++) if (LD32(0x80000000u | g_camrec[i].addr) == g_camrec[i].orig) {
        ST32(0x80000000u | g_camrec[i].addr, g_camrec[i].wide);
        if (++g_camrec_rewrites == 600) fprintf(stderr, "[ws] pop-in fix: the game keeps writing its 4:3 aspect back to the camera record at %08x; if pop-in remains, that is why\n", 0x80000000u | g_camrec[i].addr);
    }
}
extern "C" void rt_hook_mtxpersp(Ctx* c) {
    const float k = ws_cull_k(); if (k <= 1.001f) return;
    const double a = c->f[2];   /* C_MTXPerspective(Mtx44 m, f32 fovY, f32 aspect, f32 n, f32 f): aspect in f2 */
    camrec_keep();
    if (a >= 1.20 * k && a <= 1.50 * k) { g_ws_hooked = 1; return; }   /* T86: the game's own camera is wide already (its record was widened) */
    if (!(a >= 1.20 && a <= 1.50)) return;   /* a 4:3-ish screen camera; square or other cameras (shadow maps, render targets) stay as they are */
    { /* T86: look for the camera record at the first cameras, then now and again (records are also created later), and for every new camera */
      static float seen[8][4]; static int ns; const float v[4] = {(float)c->f[1], (float)a, (float)c->f[3], (float)c->f[4]};
      bool nw = true; for (int i = 0; i < ns; i++) if (!memcmp(seen[i], v, sizeof v)) nw = false;
      if (nw && ns < 8) memcpy(seen[ns++], v, sizeof v);
      const unsigned n = g_camrec_calls++;
      if (nw || n == 30 || n == 300 || n == 3000) camrec_scan(v[0], v[1], v[2], v[3], k); }
    c->f[2] = (double)(float)(a * k); g_ws_hooked = 1;
    static unsigned n; if (n++ < 4) fprintf(stderr, "[ws] camera set up with aspect %.4f (fov %.1f): widened to %.4f so the game sees the wide screen\n", a, c->f[1], c->f[2]);
}
extern "C" int rt_const_scan(u32 lo, u32 hi);
extern "C" void rt_const_scale(float mul);
static float g_scan_applied = 1.0f; static float g_game_aspect = 0.0f;
static void aspect_scan_observe(float m00, float m11) {
    const float cull_k = ws_cull_k();
    if ((!g_gx_scan && cull_k <= 1.001f) || g_gx_pscale != 1.0f || m00 == 0.0f) return;
    if (!g_gx_scan && g_ws_hooked) return;   /* the game's camera already goes through the hook: no constants are touched */
    float a = fabsf(m11 / m00); g_game_aspect = a;
    { static float lastlog[6]; static int nl; bool nw = true; for (int i = 0; i < nl; i++) if (fabsf(lastlog[i] - a) < 1e-4f) nw = false;
      if (nw && nl < 6) { lastlog[nl++] = a; fprintf(stderr, "[ws] perspective projection with aspect %.4f (m00 %g, m11 %g)\n", a, m00, m11); } }
    const float want = cull_k > 1.001f ? cull_k : (g_gx_xscale != 1.0f ? 1.0f / g_gx_xscale : 1.0f);   /* window shape / 4:3 (T64c: fixed at the start with the pop-in fix) */
    static uint32_t seen[8]; static int ns, found;
    if (a >= 1.20f && a <= 1.38f && g_scan_applied == 1.0f) {
        uint32_t b; memcpy(&b, &a, 4);
        bool known = false; for (int i = 0; i < ns; i++) if (seen[i] == b) known = true;
        if (!known && ns < 8) {
            seen[ns++] = b;
            int n = rt_const_scan(b - 3, b + 3);
            found += n;
            fprintf(stderr, "[ws] game projects with aspect %.5f: %d matching constant(s) in the game's data%s\n", a, n, n ? "" : " (not patched)");
        }
    }
    if (found && want != g_scan_applied) {
        rt_const_scale(want); g_scan_applied = want;
        fprintf(stderr, "[ws] game aspect constants widened x%.3f for the window shape\n", want);
    }
}
/* x factor for a perspective projection: the 4:3-based one, or - when the game itself projects wider than 4:3 - from the aspect it really uses */
static float persp_factor(float m00, float m11) {
    float f = g_gx_pscale * g_gx_xscale;
    if (((g_gx_scan && g_gx_xscale != 1.0f) || ws_cull_k() > 1.001f) && g_gx_pscale == 1.0f && m00 != 0.0f) {
        float a = fabsf(m11 / m00);
        if (a > 1.40f) f = a * g_gx_xscale * (3.0f / 4.0f);   /* a / (window aspect) */
    }
    return f;
}
/* The XF projection registers written by a game that builds its own GX stream (Aurora's xf_load_projection calls this): the same
 * widescreen factor proj_send applies on the SDK path.  p = {m00, m02|m03, m11, m12|m13, ...}; type 1 = orthographic. */
/* Every projection the runtime itself sends (GXSetProjection/GXSetProjectionv through proj_send) is already widened and reaches the same Aurora
 * loader; those are counted here and skipped by gc2pc_raw_proj, which therefore only touches projections a game wrote to the FIFO itself. */
static volatile int g_hle_proj_pending = 0;
static float efb_centre_ndc();   /* T99z10 gc2pc_efbcentre, below (after g_vp_cur) */
static float raw_centre_ndc();   /* T99z24 gc2pc_rawvpcentre, below */
static int rawvp_on(); static float raw_efb_w();
static int g_rvp_game = 0;   /* T99z91 gc2pc_xfpartial: the last viewport Aurora loaded was the game's own (raw XF writes), not one set through GXSetViewport */
static int g_rvp_redo = 0, g_rvp_raw_last = 0; static float g_rvp_used_l = 0.0f, g_rvp_used_w = 0.0f, g_rvp_l = 0.0f, g_rvp_w = 0.0f; static int g_rvp_have = 0;
extern "C" void gc2pc_raw_proj(float* p, int type) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_RAWPROJ") != NULL;
    if (off) return;
    const int redo = g_rvp_redo; g_rvp_redo = 0;   /* T99z24: the same raw projection loaded again for a new viewport (not one the runtime sent) */
    if (!redo && __atomic_load_n(&g_hle_proj_pending, __ATOMIC_ACQUIRE) > 0) { __atomic_sub_fetch(&g_hle_proj_pending, 1, __ATOMIC_ACQ_REL); g_rvp_raw_last = 0; return; }
    g_rvp_raw_last = 1; g_rvp_used_l = g_rvp_l; g_rvp_used_w = g_rvp_w;
    float f = type == 1 ? g_gx_xscale : persp_factor(p[0], p[2]);
    if (f != 1.0f && rawvp_on() && g_rvp_have && g_rvp_w > 0.0f && g_rvp_w < 0.9f * raw_efb_w()) {   /* T99z24: a viewport narrower than the screen is offscreen work (a shadow map): the console's shape */
        f = 1.0f; static int said; if (!said) { said = 1; fprintf(stderr, "[ws] T99z24: a projection drawn into a %gx viewport (narrower than the screen: texture work) keeps the console's shape\n", g_rvp_w); }
        /* T99z36 gc2pc_narrowunwide (Mario Power Tennis: Mario and Luigi squeezed thin in the Versus intro at 48:9).  The console's shape
         * is the shape the game asked for - but a camera that went through C_MTXPerspective with a 4:3-ish aspect was widened there
         * (rt_hook_mtxpersp, aspect x k so the game sees the wide screen).  Drawn into a part-screen viewport that keeps the console's
         * size (the Versus portraits: a 320x448 viewport moved into the 4:3 middle), that widened camera squeezed the characters to a
         * quarter of their width.  Such a projection (aspect 1.2k .. 1.5k) gets the widening taken back: x factor 1/k.
         * GC2PC_NO_NARROWUNWIDE=1: kept as the game sent it, as before. */
        { static int nuoff = -1; if (nuoff < 0) nuoff = getenv("GC2PC_NO_NARROWUNWIDE") != NULL;
          const float k = ws_cull_k();
          if (!nuoff && type != 1 && k > 1.001f && p[0] != 0.0f) {
            const float a = fabsf(p[2] / p[0]);
            if (a >= 1.20f * k && a <= 1.50f * k) { f = 1.0f / k;
              static unsigned nl; if (nl++ < 4) fprintf(stderr, "[ws] T99z36: a camera widened for the wide screen (aspect %.3f) draws into a %gx viewport kept at the console's size: its widening is taken back (x %.3f)\n", a, g_rvp_w, f); } } } }
    if (f != 1.0f) { const float cc = raw_centre_ndc(); p[0] *= f; p[1] = p[1] * f + (type == 1 ? 1.0f : -1.0f) * (1.0f - f) * cc; }   /* T99z10: about the EFB centre (T99z24: also for a moved viewport) */
    if (redo) return;
    static int n; if (n++ < 6) fprintf(stderr, "[ws] raw XF projection (%s): x factor %.3f\n", type == 1 ? "ortho" : "persp", f);
    /* T79 (instrumented, no behaviour change): a game normally reaches the projection one way.  Both ways in one run means part of its GX
     * library was not recognised at conversion (Burnout converted without reference discs: GXSetProjection replaced, GXSetProjectionv
     * left as game code) and the picture can come out squeezed.  Since T79 the naming no longer depends on other discs; this line tells
     * us if a game still ends up mixed. */
    static int mixed; if (g_pkind && !mixed) { mixed = 1; fprintf(stderr, "[ws] note: this game sets projections both through GXSetProjection (host) and by writing the XF registers itself; if its picture is squeezed in widescreen, part of its GX library was not recognised at conversion (send this log)\n"); }
}
static bool ortho_kept();   /* T99z85 (after the render-to-texture cameras) */
static u64 g_cur_osig = 0;
static bool g_pan43 = false;   /* T99z89 gc2pc_pan43 (HLE(VIConfigurePan)) */
/* T99z94 gc2pc_pan43prog (Zelda Collector's Edition: Ocarina of Time and Majora's Mask stuck at 4:3 at 48:9 after a NES game had
 * run).  gc2pc_pan43 is decided once per run, but the Collector's Edition switches programs in place: the NES emulator's pan left
 * every later program (the menu, the N64 games) at 4:3.  A program switch now starts it afresh: the new program is shown at 4:3 only
 * if it uses such a pan itself.  GC2PC_NO_PAN43PROG=1: kept for the whole run, as T99z89. */
static void pan43_reset() {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_PAN43PROG") != NULL;
    if (off || !g_pan43) return;
    g_pan43 = false; g_papplied = -1;
    fprintf(stderr, "[vi] T99z94 gc2pc_pan43prog: program switch: the next program is not held at 4:3 unless it shows a small part of its frame itself\n");
}
static int proj_want_raw() { if (g_pan43 && g_portho && g_gx_xscale != 1.0f) return 1;   /* T99z89 */
    if ((g_sc_boxoff || g_sc_origin) && g_gx_xscale != 1.0f) return g_portho ? 1 : 2;   /* T97: an offset offscreen pass keeps the console's shape, 2D and 3D */
    return g_portho && g_gx_xscale != 1.0f && (!g_vp_full || g_sc_partial || copy_sampled() || ortho_kept()) ? 1 : 0; }   /* T99z85: + a kept 2D capture camera */   /* T86: g_sc_partial - 2D drawn inside an offscreen pass's box is part of the capture, not screen UI */
/* ---- T65: render-to-texture cameras keep the console's shape.  A shadow or light map is drawn with a camera of its own (Pokemon
 * Colosseum: square, aspect 1.0, into the full 640x480 EFB; Pokemon XD: aspect 0.66 into a 512x512 viewport), copied to a texture
 * with GXCopyTex and then projected onto the floor by texture matrices the game built for that camera.  Widescreen widened those
 * passes like scenery, so the copy held a squeezed picture and the floor lookup missed it (Colosseum's black floor at 48:9, fine at
 * 4:3).  The tex_sync correction below tried to undo that afterwards.  Now a perspective camera that is not screen-shaped (aspect
 * under 1.15 or over 1.85) and has only ever drawn passes that ended in a texture copy is not widened at all: the copy is then
 * exactly the console's picture and every lookup into it is right as the game wrote it.  Learned per camera (its projection
 * values) from the first frame it is seen; a camera that ever draws into a pass that is shown is widened as before.
 * GC2PC_NO_RTT43=1 turns it off. */
struct RttCam { u8 state = 0; float aspect = 0.0f; bool ortho = false; u16 streak = 0; };   /* T99z85: ortho = a 2D camera (gc2pc_orthocap); streak = texture-copy passes in a row */   /* state 1 = only texture copies so far, 2 = drawn into a shown frame */
static std::unordered_map<u64, RttCam> g_rtt;
static u64 g_pass_sig[16]; static int g_pass_n = 0; static u64 g_cur_psig = 0;
static int rtt_on() { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_RTT43") == NULL; return t; }
/* T65c: cameras are grouped by shape (aspect in 5% steps), not by their exact values: Colosseum's light cameras follow the
 * battle camera, so every move made a "new" camera that was widened for a frame (the floor went black whenever the view changed).
 * g_rtt_class: what is known about this game's non-screen-shaped cameras as a whole (0 nothing yet, 1 they only ever drew into
 * texture copies, 2 one of them drew into a shown frame); a shape not seen before follows the class. */
static int g_rtt_class = 0;
static u64 rtt_sig(float m00, float m02, float m11, float m12) {
    (void)m02; (void)m12;
    if (m00 == 0.0f) return 0;
    const float a = fabsf(m11 / m00); if (a >= 1.15f && a <= 1.85f) return 0;   /* screen-shaped: the scene camera, always widened */
    const u64 h = (u64)lroundf(a * 20.0f) + 1u;
    RttCam& c = g_rtt[h]; if (c.aspect == 0.0f) c.aspect = a;
    return h;
}
/* T99z44 gc2pc_rttcorner (Tiger Woods PGA Tour 2005: HUD stretched across a 48:9 screen in a match).  A pass in the EFB corner or at a
 * box offset keeps the console's shape by itself (T97, proj_want_raw), so the cameras it uses do not count as "drew into a texture
 * copy" (TW's 257x257 corner capture uses the same square camera shape as its HUD).  GC2PC_NO_RTTCORNER=1: off. */
static int rtt_corner_skip() { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_RTTCORNER") != NULL; return !off && (g_sc_origin || g_sc_boxoff); }
/* T99z45 gc2pc_rttvpkey (Tiger Woods PGA Tour 2005: HUD still stretched at 48:9 in a match after T99z44).  TW uses one square camera
 * shape (aspect 1.0) for two jobs: its HUD, drawn with the whole-screen viewport into the shown frame, and a capture drawn into a
 * 256x256 viewport in the EFB corner and copied to a texture (GXCopyTex 256x256 at 0,0) every frame.  Cameras were known by shape
 * alone, so each capture copy marked the HUD's camera "drew into a texture copy" (T99g) and the HUD was drawn at the console's shape,
 * i.e. stretched, until the display copy widened it again (rig log, every frame: "T99g ... kept at the console's shape again", then
 * "... draws into a shown frame: widened").  A camera is now known by its shape and by whether it draws with the whole-screen
 * viewport: the capture camera keeps the console's shape, the HUD's is widened.  Paper Mario TTYD's X-Naut captures (T99g, whole
 * screen viewport, small copies) and Pokemon XD's 512x512 shadow pass (part-screen viewport) are each one kind, as before.
 * GC2PC_NO_RTTVPKEY=1: by shape alone, as before. */
static int vp_whole();
static int rtt_vpkey_on() { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_RTTVPKEY") != NULL; return !off; }
static u64 rtt_key(u64 h) {
    if (!h || !rtt_vpkey_on() || vp_whole()) return h;
    const u64 k = h | (1ull << 40);
    RttCam& c = g_rtt[k]; if (c.aspect == 0.0f) { c.aspect = g_rtt[h].aspect; c.ortho = g_rtt[h].ortho; static unsigned nl; if (nl++ < 2) fprintf(stderr, "[ws] T99z45: camera with aspect %.3f also draws into a part-screen viewport: decided apart from its whole-screen use\n", c.aspect); }
    return k;
}
static void rtt_note(u64 s) { s = rtt_key(s); if (!s || rtt_corner_skip()) return; for (int i = 0; i < g_pass_n; i++) if (g_pass_sig[i] == s) return; if (g_pass_n < 16) g_pass_sig[g_pass_n++] = s; }
static bool rtt_keep(u64 s) {
    s = rtt_key(s);   /* T99z45 */
    if (!s || !rtt_on()) return false;
    auto it = g_rtt.find(s); const int st = it != g_rtt.end() ? it->second.state : 0;
    return st == 1 || (st == 0 && g_rtt_class == 1);
}
/* T99z85 gc2pc_orthocap (Game Boy Player at 48:9: the Game Boy picture far to the right, squeezed).  The Player draws each Game Boy
 * frame with a 2D camera of its own (0..608 x 0..448) into the EFB's top-left 240x160, copies that to a texture and then draws the
 * texture inside its frame.  The first draw was squeezed like screen UI (into x 228..288), so the copy held a sliver, and the draw of
 * the copy was sent with the game's projection (it samples a copy) across the wide screen.  A 2D camera (known by its exact
 * projection and by whether its viewport is the whole screen) that has only ever drawn into passes that end in a texture copy now
 * keeps the console's shape, as 3D render-to-texture cameras do (T65); once it draws into a shown frame it is squeezed for good.  A
 * copy made only with such cameras is a console-shaped picture: a 2D draw of it is squeezed like the rest of the 2D layer.
 * GC2PC_NO_ORTHOCAP=1: off. */
static u64 ortho_sig() {
    float a, b, cc, d;
    if (g_pkind == 1) { a = g_pm[0]; b = g_pm[3]; cc = g_pm[5]; d = g_pm[7]; }
    else if (g_pkind == 2) { a = g_pv[1]; b = g_pv[2]; cc = g_pv[3]; d = g_pv[4]; }
    else return 0;
    u64 h = 1469598103934665603ull;
    const float v[4] = {a, b, cc, d};
    for (float x : v) { h = (h ^ (u64)(int64_t)llroundf(x * 100000.0f)) * 1099511628211ull; }
    h = (h & 0xffffffffffull) | (1ull << 42);
    RttCam& c = g_rtt[h]; if (c.aspect == 0.0f) { c.aspect = a != 0.0f ? fabsf(cc / a) : 1.0f; c.ortho = true;
        static unsigned nl; if (nl++ < 8) fprintf(stderr, "[ws] T99z85: 2D camera %llx (x %g %+g, y %g %+g) first used\n", (unsigned long long)h, a, b, cc, d); }
    return h;
}
static bool ortho_kept() {
    if (!orthocap_on() || !rtt_on() || !g_cur_osig) return false;
    auto it = g_rtt.find(rtt_key(g_cur_osig)); return it != g_rtt.end() && it->second.state == 1;
}
/* T99z44 gc2pc_rttshowncopy (Tiger Woods PGA Tour 2005: HUD stretched across a 48:9 screen in a match).  TW copies each finished
 * frame, HUD included, to a texture (GXCopyTex of the whole EFB) and then shows it with GXCopyDisp, nothing drawn in between.  The
 * copy ended the pass, so its square HUD camera "drew into a texture copy" every frame (T99g put it back to the console's shape) and
 * the display copy that followed found an empty pass: the HUD was drawn with the game's projection over the whole wide window.  The
 * cameras of a pass that ends in a copy of the whole EFB are now decided by what comes next: shown if GXCopyDisp follows with no
 * draw in between, a texture copy otherwise (a light or shadow map that fills the EFB is still kept at the console's shape).
 * GC2PC_NO_RTTSHOWNCOPY=1: off. */
static u64 g_rtt_def[16]; static int g_rtt_ndef = 0; static bool g_copy_noclear = false;   /* T99z89: the current GXCopyTex keeps the EFB */
static void rtt_apply(const u64* sig, int n, bool shown);
static void rtt_end_pass(bool shown, bool fullcopy = false) {   /* GXCopyTex (shown = false) / GXCopyDisp (true): what the pass's cameras were used for */
    if (shown) g_pass_okept = g_pass_other = false;   /* T99z85 */
    if (g_rtt_ndef) { rtt_apply(g_rtt_def, g_rtt_ndef, shown); g_rtt_ndef = 0; }
    /* T99z94 gc2pc_fullkeep (Shadow the Hedgehog at 48:9: the whole game picture stretched four times as wide, Shadow flattened).
     * Its 3D camera has an unusual shape (aspect 1.136), so T65 decides from its passes whether it is a shadow/light-map camera: every
     * frame its scene pass ends in a copy of the whole EFB that leaves the EFB as it is (a grab for its blur/glow effects), and the
     * effects and the HUD are then drawn on top of that same picture before the display copy.  Something drawn after a whole-EFB copy
     * made T99z44 count the pass as texture work, so the scene camera was kept at the console's shape and the picture stretched.  A
     * copy of the whole EFB that does not clear it keeps the scene on the screen: its 3D cameras count as shown at once (2D cameras
     * are left to gc2pc_orthoshown).  GC2PC_NO_FULLKEEP=1: as before. */
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_FULLKEEP") != NULL;
      if (!shown && fullcopy && g_copy_noclear && !off && g_pass_n) {
          int k = 0, n3 = 0; u64 s3[16];
          for (int i = 0; i < g_pass_n; i++) { auto it = g_rtt.find(g_pass_sig[i]);
              if (it != g_rtt.end() && !it->second.ortho) s3[n3++] = g_pass_sig[i]; else g_pass_sig[k++] = g_pass_sig[i]; }
          if (n3) { static unsigned nl; if (nl++ < 2) fprintf(stderr, "[ws] T99z94 gc2pc_fullkeep: a copy of the whole EFB that keeps it ends a pass: its 3D cameras draw the shown picture\n");
              rtt_apply(s3, n3, true); }
          g_pass_n = k; } }
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_RTTSHOWNCOPY") != NULL;
      if (!shown && fullcopy && !off && g_pass_n) {
          memcpy(g_rtt_def, g_pass_sig, sizeof(u64) * (size_t)g_pass_n); g_rtt_ndef = g_pass_n; g_pass_n = 0; capsq_reset();
          static unsigned nl; if (nl++ < 2) fprintf(stderr, "[ws] T99z44: a copy of the whole EFB ends a pass: its cameras count as shown if the display copy follows next\n");
          return; } }
    /* T99z89 gc2pc_orthoshown (SSX Tricky at 48:9: after a second on the title screen its menu text and buttons spread over the wide
     * screen, the picture in pieces).  SSX ends every frame with a 256x256 texture copy (no clear) and then makes the display copy with
     * nothing drawn in between, so the frame's 2D camera only ever counted as drawing into texture copies; after 60 such frames T99z85
     * kept it at the console's shape and the whole 2D layer was drawn across the wide screen.  A display copy that follows a copy which
     * left the EFB as it was shows what that pass drew: the pass's 2D cameras wait for what comes next (a display copy: shown; a draw or
     * another copy: a texture pass, as before).  3D cameras are not changed.  GC2PC_NO_ORTHOSHOWN=1: off. */
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_ORTHOSHOWN") != NULL;
      if (!shown && !off && g_copy_noclear && g_pass_n) {
          int k = 0;
          for (int i = 0; i < g_pass_n; i++) { auto it = g_rtt.find(g_pass_sig[i]);
              if (it != g_rtt.end() && it->second.ortho && g_rtt_ndef < 16) g_rtt_def[g_rtt_ndef++] = g_pass_sig[i]; else g_pass_sig[k++] = g_pass_sig[i]; }
          if (k != g_pass_n) { static unsigned nl; if (nl++ < 2) fprintf(stderr, "[ws] T99z89: a texture copy that keeps the EFB ends a pass: its 2D cameras count as shown if the display copy follows next\n"); }
          g_pass_n = k; } }
    rtt_apply(g_pass_sig, g_pass_n, shown);
    g_pass_n = 0;
    capsq_reset();   /* T99z2 */
}
static void rtt_draw_seen() { if (g_rtt_ndef) { rtt_apply(g_rtt_def, g_rtt_ndef, false); g_rtt_ndef = 0; } }   /* T99z44: something was drawn after a whole-EFB copy */
static void rtt_apply(const u64* sig, int n, bool shown) {
    for (int i = 0; i < n; i++) {
        auto it = g_rtt.find(sig[i]); if (it == g_rtt.end()) continue;
        RttCam& c = it->second; static unsigned nl;
        if (c.ortho) {   /* T99z85: a 2D camera; the 3D cameras' class is not touched */
            /* shown: squeezed like the screen's 2D layer.  Kept at the console's shape: from its first texture-copy pass if it was never
             * shown, else after 60 texture-copy passes in a row (the Game Boy Player uses its capture camera once for a shown frame at
             * start-up); a camera that alternates between the two jobs stays squeezed */
            if (shown) { c.streak = 0; if (c.state == 1) { g_papplied = -1; static unsigned no; if (no++ < 6) fprintf(stderr, "[ws] T99z85: 2D camera (aspect %.3f) draws into a shown frame: squeezed like the screen's 2D layer\n", c.aspect); } c.state = 2; }
            else { if (c.streak < 1000) c.streak++;
                if (c.state == 0 || (c.state == 2 && c.streak >= 60)) { c.state = 1; g_papplied = -1; static unsigned no; if (no++ < 6 && orthocap_on()) fprintf(stderr, "[ws] T99z85: 2D camera (aspect %.3f) draws only into texture copies now: kept at the console's shape\n", c.aspect); } }
            continue; }
        if (shown) { if (c.state != 2 && nl++ < 12) fprintf(stderr, "[ws] camera with aspect %.3f draws into a shown frame: widened\n", c.aspect); if (c.state != 2) g_papplied = -1; c.state = 2; g_rtt_class = 2; }
        else if (c.state == 0) { c.state = 1; if (g_rtt_class == 0) g_rtt_class = 1; if (nl++ < 12 && rtt_on()) fprintf(stderr, "[ws] camera with aspect %.3f only draws into texture copies (shadow/light map): kept at the console's shape\n", c.aspect); }
        /* T99g: "drew into a shown frame" is no longer for good.  A camera shape whose last pass ended in a texture copy is kept at the
         * console's shape again until it next draws into a shown frame.  Paper Mario TTYD's prologue renders each X-Naut of the crowd
         * with a square camera into the middle of the screen and copies a small box (16x66) to a texture (40 copies); a square camera
         * had drawn into a shown frame at the title screen, so these were widened: every henchman came out squeezed and blurry.
         * The projection is sent again for the next draw (g_papplied).  GC2PC_NO_RTTRECENT=1 = T65 (once shown, always widened). */
        else if (c.state == 2 && !c.ortho) { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_RTTRECENT") != NULL;
            if (!off && rtt_on()) { c.state = 1; g_papplied = -1; static unsigned nk; if (nk++ < 6) fprintf(stderr, "[ws] T99g: camera with aspect %.3f drew into a texture copy since its last shown frame: kept at the console's shape again\n", c.aspect); } }
    }
}
static void proj_send(int raw) {
    if (raw == 3) {   /* T85: nothing drawn with it reaches the screen: every x lands far to the side (a letterbox bar that is not drawn) */
        if (g_pkind == 1) { float m[16]; memcpy(m, g_pm, sizeof m); m[0] = m[1] = m[2] = 0.0f; m[3] = g_portho ? 1e7f : 0.0f; if (!g_portho) m[2] = 1e7f; __atomic_add_fetch(&g_hle_proj_pending, 1, __ATOMIC_ACQ_REL); GXSetProjection(m, g_portho ? GX_ORTHOGRAPHIC : GX_PERSPECTIVE); }
        else if (g_pkind == 2) { float p[7]; memcpy(p, g_pv, sizeof p); p[1] = 0.0f; p[2] = g_portho ? 1e7f : 1e7f; __atomic_add_fetch(&g_hle_proj_pending, 1, __ATOMIC_ACQ_REL); GXSetProjectionv(p); }
        return;
    }
    if (g_pkind == 1) {
        float m[16]; memcpy(m, g_pm, sizeof m);
        if (g_portho) { g_cur_pf = 1.0f; if (!raw && g_gx_xscale != 1.0f) { m[0] *= g_gx_xscale; m[3] = m[3] * g_gx_xscale + (1.0f - g_gx_xscale) * efb_centre_ndc(); g_cur_pf = g_gx_xscale; } }   /* 2D layer: keep the 4:3 UI centred (T99z10: on the EFB centre) */
        else { g_cur_psig = rtt_sig(m[0], m[2], m[5], m[6]); if (!rtt_vpkey_on()) rtt_note(g_cur_psig);   /* T99z45: noted when drawn */
               float f = (rtt_keep(g_cur_psig) || raw == 2) ? 1.0f : persp_factor(m[0], m[5]); g_cur_pf = f; if (f != 1.0f) { m[0] *= f; m[2] = m[2] * f - (1.0f - f) * efb_centre_ndc(); } }           /* 3D: keep vertical FOV, widen horizontally */
        __atomic_add_fetch(&g_hle_proj_pending, 1, __ATOMIC_ACQ_REL); GXSetProjection(m, g_portho ? GX_ORTHOGRAPHIC : GX_PERSPECTIVE);
    } else if (g_pkind == 2) {
        float p[7]; memcpy(p, g_pv, sizeof p);
        if (!g_portho) { g_cur_psig = rtt_sig(p[1], p[2], p[3], p[4]); if (!rtt_vpkey_on()) rtt_note(g_cur_psig); }
        float f = g_portho ? (raw ? 1.0f : g_gx_xscale) : (rtt_keep(g_cur_psig) || raw == 2) ? 1.0f : persp_factor(p[1], p[3]);
        g_cur_pf = f;   /* T99z2 */
        if (f != 1.0f) { p[1] *= f; p[2] = p[2] * f + (g_portho ? 1.0f : -1.0f) * (1.0f - f) * efb_centre_ndc(); }   /* T99z10: about the EFB centre */
        __atomic_add_fetch(&g_hle_proj_pending, 1, __ATOMIC_ACQ_REL); GXSetProjectionv(p);
    }
}
/* Widescreen widens every 3D draw (and squeezes every full-width 2D one), so an EFB copy of such a pass holds the WIDENED picture.  A game
 * that samples a copy with a texture matrix of its own -- a projected shadow map, a reflection, a heat haze: Pokemon Colosseum's shadows,
 * which left the whole battle floor black -- built that matrix for the original (unwidened) projection, so its lookup lands beside the
 * image.  Dolphin's widescreen hack has the same flaw ("floor completely black").  The correction is the same x scale about the screen
 * centre, put into the last matrix of the tex coord (u' = f*u + (1-f)/2 on s/q), and only for perspective draws that sample a copy that was
 * drawn widened; orthographic captures (Melee's raw shadow map) are left alone.  GC2PC_NO_TEXGENFIX=1 turns it off. */
static void tex_apply(u32 id, int adj, float f) {
    TMtx& t = g_tm[id]; float a[12]; memcpy(a, t.m, sizeof a);
    if (adj) {
        const float k = 0.5f * (1.0f - f);
        if (t.type == (int)GX_MTX3x4) { for (int i = 0; i < 4; i++) a[i] = f * t.m[i] + k * t.m[8 + i]; }
        else { for (int i = 0; i < 4; i++) a[i] = f * t.m[i]; a[3] += k; }
    }
    GXLoadTexMtxImm(a, id, (GXTexMtxType)t.type); t.adj = adj;
}
/* T99k gc2pc_rtexgen: the correction is made by the renderer as each draw's matrices are packed (runtime/patches/rtexgen.inc), so it
 * also reaches matrices that display lists load and draws made with raw FIFO writes, which tex_sync never saw (Super Mario Sunshine:
 * squeezed copies of the scene in its heat-haze / water panels at 48:9).  The host only tells the renderer the factor for the current
 * camera (rtexgen_factor_send, extension command 0x7E05) and, for every EFB copy, whether it was drawn widened (HLE(GXCopyTex), 0x7E06).
 * tex_sync is then off.  GC2PC_NO_RTEXGENFIX=1: tex_sync as before. */
static int rtexgen_on() { static int on = -1; if (on < 0) { const char* e = getenv("GC2PC_NO_RTEXGENFIX"); on = !(e && *e == '1'); } return on; }
static void tex_sync() {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_TEXGENFIX") != NULL;
    if (off || rtexgen_on()) return;
    const float f = g_gx_pscale * g_gx_xscale;
    float pa = 0.0f;   /* T64c: the game projects wide itself (pop-in fix): its copies are not widened by us, nothing to correct */
    if (g_pkind == 1 && g_pm[0] != 0.0f) pa = fabsf(g_pm[5] / g_pm[0]); else if (g_pkind == 2 && g_pv[1] != 0.0f) pa = fabsf(g_pv[3] / g_pv[1]);
    const bool on = f != 1.0f && g_pkind && !g_portho && !g_gx_scan && !(ws_cull_k() > 1.001f && pa > 1.40f);
    bool need[128]; memset(need, 0, sizeof need); bool any = false;
    if (on) for (int st = 0; st < g_ntev && st < 16; st++) {
        u8 m = g_tev_map[st], tc = g_tev_coord[st]; if (m >= 8 || tc >= 8 || !g_map_cwide[m]) continue;
        u32 id = g_tcg_post[tc] != 125 ? g_tcg_post[tc] : g_tcg_mtx[tc];
        if (id < 128 && g_tm[id].valid && ((id >= 30 && id <= 57) || id >= 64)) { need[id] = true; any = true; }
    }
    for (u32 id = 30; id < 128; id++) if (g_tm[id].valid && (need[id] ? 1 : 0) != g_tm[id].adj) {
        tex_apply(id, need[id] ? 1 : 0, f);
        static int n; if (need[id] && n++ < 6) fprintf(stderr, "[ws] texgen of a copy-sampled coord (tex matrix %u) corrected for the widened copy, x factor %.3f\n", id, f);
    }
    (void)any;
}
static void rtexgen_factor_send() {   /* T99k: the factor tex_sync would use for this draw (1 = none), when it changes */
#ifndef TTYD_MOCK_GX
    if (!rtexgen_on() || g_in_dl_fwd()) return;
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_TEXGENFIX") != NULL;
    const float f = g_gx_pscale * g_gx_xscale;
    float pa = 0.0f;
    if (g_pkind == 1 && g_pm[0] != 0.0f) pa = fabsf(g_pm[5] / g_pm[0]); else if (g_pkind == 2 && g_pv[1] != 0.0f) pa = fabsf(g_pv[3] / g_pv[1]);
    const bool on = !off && f != 1.0f && f > 0.0f && g_pkind && !g_portho && !g_gx_scan && !(ws_cull_k() > 1.001f && pa > 1.40f);
    const u32 v = on ? (u32)lroundf(f * 65536.0f) : 65536u;
    static u32 last = 65536u;
    if (v == last) return;
    last = v;
    aurora::gx::fifo::write_u8(0x50); aurora::gx::fifo::write_u16(0x7E05); aurora::gx::fifo::write_u32(v);   /* GX_AURORA, gc2pc_rtexgen factor (16.16) */
    static unsigned n; if (on && n++ < 2) fprintf(stderr, "[gx] T99k: copy lookups of the widened picture are corrected by the renderer (factor %.3f), display lists included\n", f);
#endif
}
static void proj_sync() {   /* call after gx_pre(), before a draw is recorded */
    g_frame_drew = true;   /* T99i */
    rtt_draw_seen();   /* T99z44 */
    if (!g_pkind) return;
    g_cur_osig = g_portho && orthocap_on() ? ortho_sig() : 0;   /* T99z85 */
    int w = proj_want_raw();
    if (rtt_vpkey_on()) { static int lastwhole = -1; const int vw = vp_whole(); if (vw != lastwhole) { lastwhole = vw; if (!g_portho) g_papplied = -1; } }   /* T99z45: the camera's kind follows the viewport */
    if (w != g_papplied) { g_papplied = w; proj_send(w); }
    /* T99i: this draw reaches the wide sides: a full-screen viewport and any projection but the squeezed 2D layer (a widened 3D camera,
     * a camera kept at the console's shape, a 2D draw at the game's own projection) */
    if (g_gx_xscale != 1.0f && g_vp_full && !g_sc_boxoff && !g_sc_origin && !(g_portho && (w == 0 || g_sc_partial))) g_frame_wide = true;
    if (!g_portho) rtt_note(g_cur_psig);
    else if (g_cur_osig) rtt_note(g_cur_osig);   /* T99z85 */
    if (g_portho && w == 1 && ortho_kept() && !copy_sampled()) { if (!g_pass_okept) g_pass_other = false; g_pass_okept = true; }   /* T99z85: draws before a */
    else g_pass_other = true;                                                                                                     /* capture's first one do not count */
    capsq_note((g_sc_boxoff || g_sc_origin) ? 1.0f : g_cur_pf);   /* T99z2 */
    if ((g_gx_xscale != 1.0f || g_gx_pscale != 1.0f) && !g_sc_boxoff && !g_sc_origin) { if (!g_portho ? !rtt_keep(g_cur_psig) : !w) g_pass_wide = true; }   /* T65: a kept render-to-texture camera does not make the copy wide */
    tex_sync();
    rtexgen_factor_send();   /* T99k */
}

/* ---- EFB scratch rows.  The EFB is 640x528, but a game made for a 224- or 240-line field mode only displays the top rows
 * (Aurora's frame buffer is exactly that tall).  Dragon Ball Z Budokai 1/2 render into the rows below the visible ones
 * (viewport at y=304 or y=32) and copy them to textures with GXCopyTex: a ground texture mask, the bottom caption bar.  Those
 * draws and copies fell outside Aurora's frame buffer, so the textures were empty (black lines across the ground, a smeared
 * see-through bar at the bottom of the menus).  A viewport reaching below the visible EFB now opens one of Aurora's offscreen
 * framebuffers of the viewport's size; viewport, scissor and copy rectangle are moved up by the viewport's top so the game's own
 * coordinates still work, and the offscreen buffer is dropped when the game goes back to a normal viewport or copies the
 * display.  GC2PC_NOSCRATCH=1 turns it off. */
#ifndef TTYD_MOCK_GX
#include <dolphin/gx/GXAurora.h>
#endif
static u32 g_efb_w = 640, g_efb_h = 480;   /* the game's EFB size (VIConfigure) */
static void field_tall_check(f32 l, f32 t, f32 w, f32 h);   /* T99z77 gc2pc_fieldefb (after HLE(VIConfigure)) */
static void present_crop_latch();   /* T99z77 gc2pc_vipan / gc2pc_fieldefb */
static int g_scr_on = 0, g_scr_open = 0; static u32 g_scr_y0 = 0, g_scr_w = 0, g_scr_h = 0;
static int g_tall_inefb = 0;   /* T99z8 gc2pc_scrframe: this game's tall passes cross frame ends: drawn in the EFB (scr_frame_end) */
/* T89: the "this pass was drawn widened" flag (g_pass_wide) belongs to the target being drawn.  DBZ Budokai draws its characters into the
 * scene, then (at the end of the frame) its shadow casters into the scratch rows under an orthographic camera that is NOT squeezed
 * there, and copies that.  The flag still carried the scene's "widened", so the copy was recorded as widened and the floor's shadow lookup
 * was "corrected" by x0.25 for a squeeze that never happened: shadows stretched ~4x and thrown sideways.  An offscreen pass now starts
 * with a clean flag and the screen's value comes back when drawing returns to the screen.  GC2PC_SCR_WIDE_OLD=1 = T88 behaviour. */
static bool g_scr_wide_saved = false;
static int scr_wide_old() { static int e = -1; if (e < 0) { const char* s = getenv("GC2PC_SCR_WIDE_OLD"); e = s && *s && *s != '0'; } return e; }
static int scr_enabled() { static int e = -1; if (e < 0) { const char* s = getenv("GC2PC_NOSCRATCH"); e = !(s && *s && *s != '0'); } return e; }
static void scr_close() {
#ifndef TTYD_MOCK_GX
    if (g_scr_open) { GXRestoreFrameBuffer(); g_scr_open = 0; }
#endif
    g_scr_on = 0; g_scr_y0 = 0;
}
/* gc2pc_ztex: GXSetZTexture.  With op REPLACE the depth the pixel engine stores is the value of the texture bound by the last TEV
 * stage instead of the interpolated depth.  Mario Kart: Double Dash clears its depth buffer at the start of every frame this way
 * (a full-screen quad, depth test ALWAYS, depth write on, with a 4x4 Z24X8 texture holding 0xFFFFFF): the renderer ignored
 * the Z texture, the quad stored depth 0 (nearest) and every 3D draw after it failed the depth test (empty kart preview, no
 * track).  Emulated for textures that hold one value (a clear): the quad is drawn with the viewport's near and far depth both set
 * to that value, so every pixel stores it.  GC2PC_NO_ZTEX=1 switches it off. */
static f32 g_vp_cur[6] = {0, 0, 640, 480, 0, 1};
static int vp_whole() { return g_vp_cur[0] < 16.0f && g_vp_cur[1] < 16.0f && g_vp_cur[2] >= 0.9f * (float)g_efb_w && g_vp_cur[3] >= 0.9f * (float)g_efb_h; }   /* T99z45 */
/* T99z10 gc2pc_efbcentre: widescreen squeezes the 2D layer and widens 3D about x = 0 of the projection, the viewport's centre.  A game
 * whose viewport is wider than its EFB and covers all of it shows only the EFB, so the picture's centre is the EFB's: Call of Duty 2
 * keeps GXInit's 640x480 viewport (its only GXSetViewport call is inside the SDK's GXInit, which the runtime replaces) on a 512-wide
 * EFB, so everything was squeezed toward x = 320 instead of 256: the menu sat right of centre and its right side was cut off.  The
 * squeeze is now about the EFB centre in that case (the result, in viewport units: -1..1 over the viewport).  When the viewport is
 * the EFB (nearly every game) the two are the same and nothing changes.  GC2PC_NO_EFBCENTRE=1: as before. */
static float efb_centre_ndc() {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_EFBCENTRE") != NULL;
    /* T99z91 gc2pc_xfpartial: Call of Duty 2 does set its own 512x448 viewport, one XF register at a time, which Aurora used to drop;
     * now that it is loaded, it is the viewport in force, not GXInit's 640x480 that g_vp_cur still holds. */
    static int xpoff = -1; if (xpoff < 0) xpoff = getenv("GC2PC_NO_XFPARTIAL") != NULL;
    const bool gv = !xpoff && g_rvp_game && g_rvp_have;
    const float l = gv ? g_rvp_l : g_vp_cur[0], w = gv ? g_rvp_w : g_vp_cur[2], ew = (float)g_efb_w;
    if (off || !(w > 0.0f) || !(ew > 0.0f) || l > 0.5f || l + w < ew - 0.5f || w <= ew + 1.0f) return 0.0f;
    const float c = (0.5f * ew - (l + 0.5f * w)) / (0.5f * w);
    { static int said; if (!said) { said = 1; fprintf(stderr, "[ws] T99z10: the viewport (%g wide at %g) is wider than the %u-pixel EFB: widescreen squeezes about the EFB centre (%.3f of the viewport)\n", w, l, g_efb_w, c); } }
    return c;
}
/* T99z24 gc2pc_rawvpcentre (Mario Golf's main menu at 48:9).  A game that writes its own projections (Aurora's XF loader calls
 * gc2pc_raw_proj) and moves its viewport off the origin to shift a 3D layer (Golf's menu icons: a 640x448 viewport at -163,-102) had
 * that layer squeezed about the moved viewport's centre: the icons kept their distance from it and spread across the wide screen
 * instead of staying in the 4:3 middle.  Mario Power Tennis draws its screens into a 608-wide viewport at 2 (centre 306): its first
 * screen sat to the left.  A screen-sized viewport (90% of the EFB width or more) whose centre is not the EFB's is now squeezed about
 * the EFB centre, as a picture on the console's screen is; Aurora tells the runtime every viewport (gc2pc_raw_vp) and loads the last
 * projection again when the viewport changes after it.  Smaller viewports (texture work) are untouched.  GC2PC_NO_RAWVPCENTRE=1 = old. */
static float raw_efb_w() { return (float)g_efb_w; }
/* T99z24 gc2pc_tileext (Aurora command_processor.cpp): where the 4:3 picture sits on the EFB at the current widescreen setting.
 * 0 at 4:3 (nothing to extend) or with GC2PC_NO_TILEEXT=1. */
extern "C" int gc2pc_ws_area(float* l43, float* r43, float* sw, float* sh) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_TILEEXT") != NULL;
    if (off || !(g_gx_xscale > 0.0f) || !(g_gx_xscale < 0.999f) || g_efb_w == 0 || g_efb_h == 0) return 0;
    const float ew = raw_efb_w();
    *sw = ew; *sh = (float)g_efb_h; *l43 = 0.5f * ew * (1.0f - g_gx_xscale); *r43 = 0.5f * ew * (1.0f + g_gx_xscale);
    return 1;
}
static int rawvp_on() { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_RAWVPCENTRE") == NULL; return on; }
/* A part-screen viewport as tall as the EFB is a picture on the screen (Mario Power Tennis' court preview: 320x448 in the left half
 * of the match-settings screen): it is moved and narrowed into the 4:3 middle like the rest of the console's picture, and its
 * projection keeps the console's shape (gc2pc_raw_proj).  A shorter one (a shadow map drawn in the EFB corner and copied out)
 * stays as it is. */
/* T99z25 gc2pc_hlevp (Super Mario Sunshine: the goo on the ground vanished again at 48:9 after T99z24).  gc2pc_raw_vp is called by
 * Aurora's XF viewport loader for EVERY viewport, also the ones the runtime sets itself through GXSetViewport for an SDK game, and
 * those already get their widescreen handling in vp_set.  Sunshine draws its 512x512 goo map at 0,0 every frame and copies it back
 * to the map texture (the CPU reads it for slipping too); the T99z24 rule took that pass for a part-screen picture and drew it 128
 * wide at x 240, so the copy held almost no goo.  Now:
 *  - every viewport the runtime hands to Aurora is queued here (left, width, height) and gc2pc_raw_vp leaves it where it is;
 *  - a viewport taller than the shown EFB is never moved (EFB work: goo/shadow/scratch maps; T99l already sends it offscreen).
 * Only viewports a game writes to the FIFO itself (Mario Power Tennis' 320x448 court preview) are still moved.
 * GC2PC_NO_HLEVP=1: as T99z24. */
static int hlevp_on() { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_HLEVP") == NULL; return on; }
static float g_hvp_q[64][3]; static unsigned g_hvp_head = 0, g_hvp_tail = 0;
static void hle_vp(f32 l, f32 t, f32 w, f32 h, f32 n, f32 f) {
    const unsigned tl = __atomic_load_n(&g_hvp_tail, __ATOMIC_RELAXED);
    if (tl - __atomic_load_n(&g_hvp_head, __ATOMIC_ACQUIRE) >= 64u) __atomic_fetch_add(&g_hvp_head, 1u, __ATOMIC_ACQ_REL);   /* full: drop the oldest */
    g_hvp_q[tl & 63u][0] = l; g_hvp_q[tl & 63u][1] = w; g_hvp_q[tl & 63u][2] = h;
    __atomic_store_n(&g_hvp_tail, tl + 1u, __ATOMIC_RELEASE);
    GXSetViewport(l, t, w, h, n, f);
}
/* 1 when the viewport Aurora loads is one the runtime queued (taken off the queue, with any older entries that never arrived). */
static int hle_vp_take(float l, float w, float h) {
    const unsigned hd = __atomic_load_n(&g_hvp_head, __ATOMIC_ACQUIRE), tl = __atomic_load_n(&g_hvp_tail, __ATOMIC_ACQUIRE);
    for (unsigned i = hd; i != tl; i++) {
        const float* e = g_hvp_q[i & 63u];
        if (fabsf(e[0] - l) < 0.5f && fabsf(e[1] - w) < 0.5f && fabsf(e[2] - h) < 0.5f) {
            unsigned exp = hd; __atomic_compare_exchange_n(&g_hvp_head, &exp, i + 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            return 1;
        }
    }
    return 0;
}
/* T99z25 gc2pc_rawvpcopy (Mario Power Tennis' "Versus" screen at 48:9: Mario and Luigi squeezed thin, side by side in the middle).
 * A game that draws a picture into a part-screen viewport and then copies that corner of the EFB into a texture (a character
 * portrait: drawn in a 320x448 viewport at the left, copied as a 320-wide texture) had its viewport moved and narrowed into the 4:3
 * middle by gc2pc_rawvpcentre, but the copy still read the console's rectangle: it held a quarter-width picture at its right edge.
 * A texture copy taken while such a moved viewport is the current one, from inside the columns the viewport had on the console, now
 * reads the columns the viewport was moved to (Aurora copy_tex asks gc2pc_raw_copy_src), so the texture holds the console's picture.
 * Pictures shown directly (the court preview) are not copied and stay moved.  GC2PC_NO_RAWVPCOPY=1: as T99z24. */
static int g_mv_cur = 0; static float g_mv_ol = 0.0f, g_mv_ow = 0.0f, g_mv_f = 1.0f, g_mv_c = 0.0f;
static int rawvpcopy_on() { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_RAWVPCOPY") == NULL; return on; }
extern "C" int gc2pc_raw_copy_src(int l, int t, int w, int h, float* out) {
    if (!g_mv_cur || !rawvpcopy_on() || w <= 0 || h <= 0) return 0;
    if ((float)l < g_mv_ol - 4.0f || (float)(l + w) > g_mv_ol + g_mv_ow + 4.0f) return 0;
    out[0] = g_mv_c + ((float)l - g_mv_c) * g_mv_f; out[1] = (float)t; out[2] = (float)w * g_mv_f; out[3] = (float)h;
    static unsigned nl; if (nl++ < 3) fprintf(stderr, "[ws] T99z25: a texture copy %dx%d at %d,%d of a moved part-screen viewport reads the columns it was moved to (%.1f wide at %.1f)\n", w, h, l, t, out[2], out[0]);
    return 1;
}
extern "C" int gc2pc_raw_vp(float* pl, float* pw, float h) {
    const float l = *pl, w = *pw;
    g_rvp_l = l; g_rvp_w = w; g_rvp_have = 1;
    const int hle = hle_vp_take(l, w, h);
    g_rvp_game = !hle;   /* T99z91 gc2pc_xfpartial */
    g_mv_cur = 0;   /* T99z25 gc2pc_rawvpcopy: set again below when this viewport is moved */
    if (!rawvp_on() || g_gx_xscale == 1.0f) return 0;
    const float ew = raw_efb_w(), eh = (float)g_efb_h;
    if (hlevp_on() && ew > 0.0f && w > 0.0f && w < 0.9f * ew && h >= 0.9f * eh && (hle || h > eh + 1.0f)) {
        static unsigned nl; if (nl++ < 3) fprintf(stderr, "[ws] T99z25: a %gx%g viewport at %g is left where it is (%s): not moved into the 4:3 middle\n", w, h, l, hle ? "set through GXSetViewport, widescreen handled by the runtime" : "taller than the shown screen: EFB work");
    } else if (ew > 0.0f && w > 0.0f && w < 0.9f * ew && h >= 0.9f * eh) {
        const float c = 0.5f * ew, f = g_gx_xscale;
        *pl = c + (l - c) * f; *pw = w * f;
        g_mv_cur = 1; g_mv_ol = l; g_mv_ow = w; g_mv_f = f; g_mv_c = c;   /* T99z25 gc2pc_rawvpcopy */
        static int said; if (!said) { said = 1; fprintf(stderr, "[ws] T99z24: a %gx%g viewport at %g (part of the screen) is moved into the 4:3 middle: %g wide at %g\n", w, h, l, *pw, *pl); }
    }
    if (!g_rvp_raw_last) return 0;
    if (l == g_rvp_used_l && w == g_rvp_used_w) return 0;
    g_rvp_redo = 1; return 1;
}
static float raw_centre_ndc() {
    const float ew = (float)g_efb_w, l = g_rvp_l, w = g_rvp_w;
    if (rawvp_on() && g_rvp_have && ew > 0.0f && w >= 0.9f * ew && fabsf(l + 0.5f * w - 0.5f * ew) >= 1.0f) {
        const float c = (0.5f * ew - (l + 0.5f * w)) / (0.5f * w);
        { static int said; if (!said) { said = 1; fprintf(stderr, "[ws] T99z24: the game's viewport is at %g (%g wide): widescreen squeezes its own projections about the EFB centre (%.3f of the viewport)\n", l, w, c); } }
        return c;
    }
    return efb_centre_ndc();
}
static int g_vp_zt = 0; static u32 g_zt_op = 0, g_zt_fmt = 0;
static bool ztex_value(float* z);
static void ztex_apply();
static void ztex_set(u32 op, u32 fmt);
static void sc_apply();   /* T65: widescreen scissor (below, GXSetScissor) */
static void vp_set(f32 l, f32 t, f32 w, f32 h, f32 n, f32 f) {
    field_tall_check(l, t, w, h);   /* T99z77 */
    { static unsigned nl = 0; static f32 last[4] = {-1, -1, -1, -1};   /* T99z10: the first viewports a game sets, with the EFB it draws into (CoD 2's menu sits right of centre) */
      if (nl < 8 && (l != last[0] || t != last[1] || w != last[2] || h != last[3])) { nl++; last[0] = l; last[1] = t; last[2] = w; last[3] = h;
          fprintf(stderr, "[gx] T99z10: viewport %g,%g %gx%g (EFB %ux%u)%s\n", l, t, w, h, g_efb_w, g_efb_h, (l + w > (f32)g_efb_w + 1.0f) ? ": wider than the EFB" : ""); } }
    bool below = scr_enabled() && t > 0.0f && w > 0.0f && h > 0.0f && h <= 528.0f && t + h >= (f32)g_efb_h + 16.0f;
    /* T99l gc2pc_tallvp: a narrower-than-the-screen viewport at the TOP of the EFB that is taller than the lines the game shows is
     * EFB work too: the EFB has 528 lines, Aurora's frame buffer only the shown ones, so its bottom rows were drawn and copied out of
     * nothing.  Super Mario Sunshine renders its 512x512 goo ("pollution") map at 0,0 on a 448-line EFB every frame and copies it back
     * to the map texture, which the CPU also reads for slipping: rows 448..511 came back empty, so the goo in that part of each level
     * vanished from the ground and from the collision (it was only missing visually before T99c wrote copies back to game memory).
     * Such a viewport now opens the offscreen buffer like the scratch rows above (offset 0).  Full-width ones (SpongeBob's 640x528
     * clear of its capture corner, T91) stay as they were.  GC2PC_NO_TALLVP=1 = T99k. */
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_TALLVP") != NULL;
      if (!below && !off && !g_tall_inefb && scr_enabled() && t == 0.0f && l >= 0.0f && w > 0.0f && h <= 528.0f && h >= (f32)g_efb_h + 16.0f && w < 0.9f * (f32)g_efb_w) {
          below = true;
          static unsigned nl; if (nl++ < 3) fprintf(stderr, "[scratch] T99l: viewport %g,%g %gx%g is taller than the %u lines shown: drawn into an offscreen buffer so its bottom rows exist\n", l, t, w, h, g_efb_h);
      } }
#ifdef TTYD_MOCK_GX
    below = false;
#endif
    if (!below) {
        if (g_scr_on) { scr_close(); if (!scr_wide_old()) g_pass_wide = g_scr_wide_saved; }
        const int was_full = g_vp_full;
        vp_track(l, w); g_vp_cur[0] = l; g_vp_cur[1] = t; g_vp_cur[2] = w; g_vp_cur[3] = h; g_vp_cur[4] = n; g_vp_cur[5] = f; g_vp_zt = 0; hle_vp(l, t, w, h, n, f);
        /* T68: a viewport taller than the screen and narrower than it is offscreen work, not the picture (Pokemon XD's 512x512
         * shadow pass on a 640x480 screen counted as "full": its scissor was squeezed to 128 pixels and its orthographic
         * projection to a quarter of the width at 48:9). */
        if (h > (f32)g_efb_h + 16.0f && w < 0.9f * (f32)g_efb_w) g_vp_full = 0;
        /* T91: a viewport over the whole 528-line EFB while the game shows at most 480 of them is EFB work (clearing a capture area,
         * an offscreen pass), not the picture, even at full width.  SpongeBob: Battle for Bikini Bottom clears its 256x256 shadow
         * capture corner with a 2D quad drawn through a 640x528 viewport; counted as screen UI it was squeezed to the middle at
         * 48:9 and showed as a white bar there, and the corner it was meant to clear was not cleared.  GC2PC_NO_VPWHOLE=1 = T90. */
        { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_VPWHOLE") != NULL;
          if (!off && g_vp_full && g_efb_h <= 480 && h >= 500.0f && h > (f32)g_efb_h + 16.0f) { g_vp_full = 0; static unsigned nl; if (nl++ < 3) fprintf(stderr, "[ws] T91: viewport %gx%g covers the whole EFB (%u lines shown): offscreen work, not squeezed\n", w, h, g_efb_h); } }
        if (was_full != g_vp_full) sc_apply();   /* the scissor follows the picture only for full-screen viewports */
        return;
    }
#ifndef TTYD_MOCK_GX
    if (!g_scr_on) {
        g_scr_on = 1; g_scr_y0 = (u32)t; g_scr_w = (u32)w; g_scr_h = (u32)h;
        if (!scr_wide_old()) { static unsigned nw; if (g_pass_wide && nw++ < 4) fprintf(stderr, "[ws] T89: offscreen pass starts with a clean 'widened' flag (the scene's was set)\n"); g_scr_wide_saved = g_pass_wide; g_pass_wide = false; }
        GXCreateFrameBuffer(g_scr_w, g_scr_h); g_scr_open = 1;
        static unsigned nlog; if (nlog++ < 8) fprintf(stderr, "[scratch] viewport %g,%g %gx%g reaches below the %u-line EFB: drawing into an offscreen %ux%u buffer (EFB rows %u..%u)\n", l, t, w, h, g_efb_h, g_scr_w, g_scr_h, g_scr_y0, g_scr_y0 + g_scr_h);
    }
    f32 vt = t - (f32)g_scr_y0; if (vt < 0.0f) vt = 0.0f;
    vp_track(l, w); g_vp_full = 0;   /* offscreen work: never squeezed for widescreen */
    g_vp_cur[0] = l; g_vp_cur[1] = vt; g_vp_cur[2] = w; g_vp_cur[3] = h; g_vp_cur[4] = n; g_vp_cur[5] = f; g_vp_zt = 0;
    hle_vp(l, vt, w, h, n, f);
#endif
}
/* T99z8 gc2pc_scrframe (Pokemon XD aborts as a battle starts: "[renderer FATAL] finish called while offscreen rendering is active").
 * The renderer's offscreen buffers live for one frame, and its frame end refuses an open one.  XD starts the next frame's 512x512
 * shadow / light-map pass (T99l: a tall viewport at the top of the EFB, drawn offscreen) before the retrace that presents the
 * previous frame, and it returns to its scene viewport through its own register writes, which the runtime does not see.  So an
 * offscreen pass can still be open at a frame end.  It is closed there, and the pass goes on in the EFB with the same viewport.
 * A tall pass (T99l) that crosses a frame end means this game's tall passes do not fit one frame: from then on they are drawn in
 * the EFB as before T99l (T68: the viewport is offscreen work, never squeezed; rows past the shown lines are not kept).  Super
 * Mario Sunshine's goo pass opens and closes inside one frame and keeps T99l.  GC2PC_NO_SCRFRAME=1 = old (renderer abort). */
static void scr_frame_end() {
#ifndef TTYD_MOCK_GX
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_SCRFRAME") != NULL;
    if (off || !g_scr_open) return;
    const bool tall = g_scr_y0 == 0;
    scr_close(); if (!scr_wide_old()) g_pass_wide = g_scr_wide_saved;
    hle_vp(g_vp_cur[0], g_vp_cur[1], g_vp_cur[2], g_vp_cur[3], g_vp_cur[4], g_vp_cur[5]);
    if (tall) g_tall_inefb = 1;
    static unsigned nl; if (nl++ < 3) fprintf(stderr, "[scratch] T99z8: an offscreen %ux%u pass was still open at the frame end: closed there and continued in the EFB%s\n", g_scr_w, g_scr_h, tall ? "; this game's tall passes are drawn in the EFB from now on (as before T99l)" : "");
#endif
}
static bool ztex_value(float* z) {
    static int off = -1; if (off < 0) { const char* e = getenv("GC2PC_NO_ZTEX"); off = e && *e && *e != '0'; } if (off) return false;
    /* T99z4: the renderer now does the Z texture per pixel (CMakeLists gc2pc_ztexpx); this one-value stand-in only with GC2PC_NO_ZTEXPX=1 */
    { static int px = -1; if (px < 0) px = getenv("GC2PC_NO_ZTEXPX") == NULL; if (px) return false; }
    int map = -1;
    if (g_ntev && g_ntev <= 16 && g_tev_map[g_ntev - 1] < 8) map = g_tev_map[g_ntev - 1];
    for (int i = 0; map < 0 && i < 16; i++) if (g_tev_map[i] < 8) map = g_tev_map[i];
    if (map < 0) return false;
    const MapZ& m = g_map_z[map]; if (!m.data || (m.data & 0x03ffffffu) >= ram_end()) return false;
    const u32 a = m.data; float v;
    switch (m.fmt) {
    case 0x16: v = (float)((LD8(a + 1) << 16) | (LD8(a + 32) << 8) | LD8(a + 33)) / 16777215.0f; break;   /* Z24X8: R, G, B of the first texel (RGBA8 tile layout) */
    case 0x13: v = (float)LD16(a) / 65535.0f; break;                                                       /* Z16 */
    case 0x11: v = (float)LD8(a) / 255.0f; break;                                                          /* Z8 */
    default: return false;
    }
    *z = v; return true;
}
static void ztex_apply() {   /* before a draw: with Z texture REPLACE active, store the texture's depth */
#ifndef TTYD_MOCK_GX
    if (g_zt_op != 2) return;
    float z; if (!ztex_value(&z)) return;
    static unsigned nl = 0; if (!g_vp_zt && nl++ < 5) fprintf(stderr, "[ztex] Z texture REPLACE: depth %g stored for the draws that follow (fmt %x)\n", z, g_zt_fmt);
    g_vp_zt = 1; hle_vp(g_vp_cur[0], g_vp_cur[1], g_vp_cur[2], g_vp_cur[3], z, z);
#endif
}
static void ztex_set(u32 op, u32 fmt) {
#ifndef TTYD_MOCK_GX
    if (g_zt_op == 2 && op != 2 && g_vp_zt) { g_vp_zt = 0; hle_vp(g_vp_cur[0], g_vp_cur[1], g_vp_cur[2], g_vp_cur[3], g_vp_cur[4], g_vp_cur[5]); }
#endif
    g_zt_op = op; g_zt_fmt = fmt;
}
HLE(GXSetZTexture) { gx_pre(); ztex_set(ARG(0), ARG(1)); GXSetZTexture((GXZTexOp)ARG(0), (GXTexFmt)ARG(1), (u32)ARG(2)); }
HLE(GXSetViewport) { gx_pre(); vp_set((f32)FARG(0), (f32)FARG(1), (f32)FARG(2), (f32)FARG(3), (f32)FARG(4), (f32)FARG(5)); }
HLE(GXSetViewportJitter) { gx_pre(); vp_set((f32)FARG(0), (f32)FARG(1), (f32)FARG(2), (f32)FARG(3), (f32)FARG(4), (f32)FARG(5)); }   /* no field jitter: output is progressive */
HLE(GXSetProjection) {
    gx_pre(); rd_floats(ARG(0), g_pm, 16); g_pkind = 1; g_portho = (GXProjectionType)ARG(1) == GX_ORTHOGRAPHIC;
    if (!g_portho) aspect_scan_observe(g_pm[0], g_pm[5]);
    g_papplied = proj_want_raw(); proj_send(g_papplied);
}
HLE(GXSetProjectionv) {
    gx_pre(); rd_floats(ARG(0), g_pv, 7); g_pkind = 2; g_portho = g_pv[0] != 0.0f;   /* p[0]: 0 = perspective, 1 = orthographic */
    if (!g_portho) aspect_scan_observe(g_pv[1], g_pv[3]);
    g_papplied = proj_want_raw(); proj_send(g_papplied);
}
HLE(GXSetTevOrder) {
    gx_pre(); u32 st = ARG(0); if (st < 16) { u32 m = ARG(2); g_tev_map[st] = ((m & 0xff) == 0xff || (m & 0x100)) ? 0xff : (u8)(m & 0xff); u32 tc = ARG(1); g_tev_coord[st] = (tc & 0x100) || (tc & 0xff) >= 8 ? 0xff : (u8)(tc & 0xff); }  /* GX_TEXMAP_NULL / GX_TEX_DISABLE: no texture */
    GXSetTevOrder((GXTevStageID)ARG(0), (GXTexCoordID)ARG(1), (GXTexMapID)ARG(2), (GXChannelID)ARG(3));
}
HLE(GXSetNumTevStages) { gx_pre(); g_ntev = (u8)ARG(0); GXSetNumTevStages((u8)ARG(0)); }
/* ------------------------------------------------------------------ memcpy
 * Host memcpy.  It also handles a pattern the GPU-side EFB copies cannot follow by themselves: a game duplicating a
 * GXCopyTex result with the CPU (Paper Mario's imgCapture: memcpy(new, copyDest, size), then a texture object on `new`).
 * On hardware the copy's texels are in RAM; here they only exist on the GPU, so the new buffer is registered with the
 * renderer as an alias of the same copy (no readback, no stall).  A later memcpy of ordinary data into it drops the alias. */
/* Each EFB copy also gets a 32-byte marker written at its destination in guest RAM (where the hardware would put the
 * texels).  The marker travels with the data when the game moves it with memcpy/memmove (Paper Mario's heap compactor
 * moves its page-turn capture), and anything else written there (a DVD read, a decompressor, a reused heap block)
 * destroys it - so "is this still the copy?" is answered by the data itself, not by remembering addresses. */
struct CopyInfo { u32 size, serial; u64 wb_sig = 0; u64 wb_sig2 = 0; u32 wb_len = 0; };   /* wb_sig: T99c, the copy's texels were written to RAM; signature of its first 32 bytes.  wb_sig2 / wb_len: T99z5, a sample over all of them */
static std::unordered_map<u32, CopyInfo> g_copy_info;   /* physical address -> the copy whose marker should be there */
static std::unordered_map<u32, u32> g_copy_alias;       /* physical dest -> physical copy source (moved/duplicated copies) */
static std::deque<u32> g_alias_order;                   /* aliases, oldest first */
static u32 g_copy_serial = 0;
static bool g_in_dl = false;
static const u32 COPY_MAGIC0 = 0x47433250u, COPY_MAGIC1 = 0x434f5059u;   /* "GC2P" "COPY" */
static void aurora_copy_alias(u32 src, u32 dst) {
#ifndef TTYD_MOCK_GX
    aurora::gx::fifo::write_u8(0x50); aurora::gx::fifo::write_u16(0x7E01);   /* GX_AURORA, gc2pc copy alias (CMakeLists "gc2pc_copyalias") */
    aurora::gx::fifo::write_u64(src ? reinterpret_cast<uint64_t>(gptr(src)) : 0); aurora::gx::fifo::write_u64(reinterpret_cast<uint64_t>(gptr(dst)));
#else
    (void)src; (void)dst;
#endif
}
static void copy_mark(u32 pa, u32 size) {
    CopyInfo ci{size, ++g_copy_serial}; g_copy_info[pa] = ci;
    u32 a = pa | 0x80000000u;
    ST32(a + 0, COPY_MAGIC0); ST32(a + 4, COPY_MAGIC1); ST32(a + 8, ci.serial); ST32(a + 12, size); ST32(a + 16, ci.serial ^ 0xa5a5a5a5u);
}
static u64 copy_head_sig(u32 pa) { u64 h = 1469598103934665603ull; const u32 a = pa | 0x80000000u; for (u32 i = 0; i < 32; i += 4) { h ^= LD32(a + i); h *= 1099511628211ull; } return h | 1u; }
/* T99z5 gc2pc_copywidesig: a copy whose texels were written to RAM (T99c) was recognised by its first 32 bytes only.  Super Mario
 * Sunshine's goo map (512x512, copied back to itself every frame) has no goo in its top-left corner, so those bytes are zero; when a
 * stage loads its starting map into the same memory the corner is zero again, the old copy still "matched", and the renderer went on
 * drawing the previous scene's empty map from the GPU - and copying it back each frame, so the stage's goo never appeared (shown
 * only after a later scene change; the CPU, which reads the map for slipping, saw it empty too).  The check now also samples one word
 * in every 64 bytes over the whole copy: any change the game made there means the memory holds something else now (as on the
 * console, the RAM is what a texture read sees).  GC2PC_NO_COPYWIDESIG=1: first 32 bytes only, as T99c. */
static int copy_widesig_on() { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_COPYWIDESIG") == NULL; return t; }
static u64 copy_wide_sig(u32 pa, u32 len) {
    u64 h = 1469598103934665603ull; const u32 a = pa | 0x80000000u;
    if (len < 4) return h;
    for (u32 i = 0; i + 4 <= len; i += 64) { h ^= LD32(a + i); h *= 1099511628211ull; }
    h ^= LD32(a + ((len - 4) & ~3u)); h *= 1099511628211ull;
    return h | 1u;
}
static bool copy_marker_ok(u32 pa, const CopyInfo& ci) {
    u32 a = pa | 0x80000000u;
    if (ci.wb_sig) {   /* T99c: the texels themselves are there now */
        if (copy_head_sig(pa) != ci.wb_sig) return false;
        if (ci.wb_len && copy_widesig_on() && copy_wide_sig(pa, ci.wb_len) != ci.wb_sig2) {
            static unsigned nl; if (nl++ < 6) fprintf(stderr, "[copy] T99z5: copy %08x was written to game memory and the game has changed that memory since: plain texture memory again\n", pa | 0x80000000u);
            return false;
        }
        return true;
    }
    return LD32(a) == COPY_MAGIC0 && LD32(a + 4) == COPY_MAGIC1 && LD32(a + 8) == ci.serial && LD32(a + 12) == ci.size && LD32(a + 16) == (ci.serial ^ 0xa5a5a5a5u);
}
static void copy_drop(u32 pa) {   /* the copy (or alias) at pa was overwritten: plain RAM again */
    Ctx* c = nullptr; g_copy_info.erase(pa); g_copy_alias.erase(pa); g_copy_dst.erase(pa); gx_pre(); aurora_copy_alias(0, pa | 0x80000000u);
}
/* is the texture data at physical address pa (still) an EFB copy?  Copies without a marker (display copies, tiny
 * copies) keep the old address-only answer. */
/* gc2pc_xfbtex: a display copy (GXCopyDisp) has no marker (it would corrupt the visible XFB), so its address stayed a "copy
 * target" for ever.  The Incredibles reuses its XFB buffers as plain CPU-written RGBA8 textures (its Bink movie frames are
 * converted by the CPU into the buffer and drawn as textures): the texture was taken from the stale GPU copy (white frames,
 * the title drawn twice).  Remember a signature of the buffer's memory at the copy; if the CPU changed the memory afterwards
 * the buffer is plain RAM again.  GC2PC_NO_XFBTEX=1 switches this off. */
static std::unordered_map<u32, u64> g_disp_sig;
static u64 disp_sig(u32 pa) {
    u64 h = 1469598103934665603ull; u32 a = pa | 0x80000000u;
    for (u32 i = 0; i < 256; i++) { h ^= LD32(a + i * 768u); h *= 1099511628211ull; }
    return h;
}
static bool copy_live(u32 pa) {
    if (!g_copy_dst.count(pa)) return false;
    auto it = g_copy_info.find(pa);
    if (it == g_copy_info.end()) {
        static int off = -1; if (off < 0) off = getenv("GC2PC_NO_XFBTEX") != NULL;
        auto ds = g_disp_sig.find(pa);
        if (!off && ds != g_disp_sig.end() && disp_sig(pa) != ds->second) {
            static unsigned nl = 0; if (nl++ < 20) fprintf(stderr, "[copy] display copy buffer %08x was overwritten by the CPU: plain texture memory again\n", pa | 0x80000000u);
            g_disp_sig.erase(ds); copy_drop(pa); return false;
        }
        return true;
    }
    if (copy_marker_ok(pa, it->second)) return true;
    copy_drop(pa); return false;
}
/* Once per frame: every copy whose marker is gone (its buffer was freed and reused) is released on the GPU too.  Each
 * copy is kept by the renderer under its RAM address; without this, a game that copies into freshly allocated buffers
 * every frame (Mario Strikers: ~4 per frame in a match) grows video memory without bound.  The oldest are dropped
 * beyond 512 live copies or 32 MB of them. */
static void copy_sweep() {
    std::vector<u32> dead;
    for (auto& kv : g_copy_info) if (!copy_marker_ok(kv.first, kv.second)) dead.push_back(kv.first);
    u64 bytes = 0; for (auto& kv : g_copy_info) bytes += kv.second.size;
    const u64 kMaxBytes = 32ull << 20;   /* guest-size bytes; the GPU copies are this times the render scale squared */
    if (g_copy_info.size() - dead.size() > 512 || bytes > kMaxBytes) {
        std::vector<std::pair<u32, u32>> age;   /* serial, address */
        for (auto& kv : g_copy_info) age.push_back({kv.second.serial, kv.first});
        std::sort(age.begin(), age.end());
        size_t n = age.size();
        for (size_t i = 0; i < age.size() && (n > 512 || bytes > kMaxBytes); i++) {
            dead.push_back(age[i].second); bytes -= g_copy_info[age[i].second].size; n--;
        }
    }
    for (u32 pa : dead) if (g_copy_info.count(pa)) copy_drop(pa);
}
/* memcpy / memmove: a move of a whole live copy carries it (on the GPU) to the destination */
static void guest_move(u32 d, u32 s, u32 n) {
    Ctx* c = nullptr;
    u32 dp = d & 0x03ffffffu, sp = s & 0x03ffffffu;
    const CopyInfo* src = nullptr; CopyInfo sci{};
    if (!g_in_dl && !g_in_begin && n >= 32) {
        auto it = g_copy_info.find(sp);
        if (it != g_copy_info.end() && n >= it->second.size && copy_marker_ok(sp, it->second)) { sci = it->second; src = &sci; }
    }
    { static unsigned nl = 0; auto it = g_copy_info.find(sp);
      if (nl < 60 && (it != g_copy_info.end() || n >= 0x40000u)) { nl++;
          fprintf(stderr, "[copy] move %08x -> %08x n=%x: %s\n", s, d, n, it == g_copy_info.end() ? "not a copy" :
                  (src ? "copy carried along" : (n < it->second.size ? "copy, but only part of it moved" : "copy marker gone"))); } }
    if (n && n < 0x02000000u && d != s) memmove(MP(d), MP(s), n);
    if (g_in_dl || g_in_begin) return;
    if (src) {
        u32 root = g_copy_alias.count(sp) ? g_copy_alias[sp] : sp;   /* chains of moves point at the original copy */
        gx_pre(); if (!g_copy_alias.count(dp)) g_alias_order.push_back(dp);
        g_copy_alias[dp] = root; g_copy_dst.insert(dp); g_copy_info[dp] = sci; aurora_copy_alias(s, d);
        while (g_alias_order.size() > 256) {   /* every alias pins a GPU texture: keep only the most recent ones */
            u32 old = g_alias_order.front(); g_alias_order.pop_front();
            if (g_copy_alias.count(old)) copy_drop(old);
        }
        return;
    }
    if (n >= 20 && g_copy_info.count(dp)) copy_drop(dp);   /* ordinary data moved over a copy */
}
HLE(memcpy) { u32 d = ARG(0); guest_move(d, ARG(1), ARG(2)); RET(d); }    /* void* memcpy(void* dst, const void* src, size_t n) */
HLE(memmove) { u32 d = ARG(0); guest_move(d, ARG(1), ARG(2)); RET(d); }   /* void* memmove(void* dst, const void* src, size_t n) */

/* ------------------------------------------------------------------ THP movies
 * Host decoder (Aurora's THP library, the SDK's API).  The game's own decoder relies on the locked cache and paired-single
 * quantisation and is slow translated, so every game uses this one.  Decoded planes are written straight into the game's
 * buffers (GX-tiled I8, like the real decoder), and reported as changed so the texture cache picks up every frame. */
extern "C" uint64_t rt_tb_real_now(void);
HLE(THPInit) { RET(1); }
HLE(THPVideoDecode) {   /* file, tileY, tileU, tileV, work */
#ifdef TTYD_MOCK_GX
    { static unsigned n; if (n++ < 6) { const u8* p = (const u8*)gptr(ARG(0)); fprintf(stderr, "[thp] decode file %08x: %02x%02x%02x%02x %02x%02x%02x%02x lr=%08x\n", ARG(0), p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], c->lr); } }
    RET(0);
#else
    { static int tr = -1; static unsigned n; if (tr < 0) tr = getenv("GC2PC_THPTRACE") != NULL; if (tr && (n++ % 30) == 0) fprintf(stderr, "[thp] VideoDecode #%u file %08x lr=%08x t=%.0fms\n", n, ARG(0), c->lr, (double)rt_tb_real_now() / 40500.0); }
    s32 r = THPVideoDecode(gptr(ARG(0)), gptr(ARG(1)), gptr(ARG(2)), gptr(ARG(3)), nullptr);
    gx_notify_flush(ARG(1), 640 * 480); gx_notify_flush(ARG(2), 320 * 240); gx_notify_flush(ARG(3), 320 * 240);
    { static unsigned n, bad; n++; if (r != 0 && bad++ < 8) { fprintf(stderr, "[thp] THPVideoDecode frame %u failed: %d (lr=%08x) file %08x\n", n, (int)r, c->lr, ARG(0)); if (getenv("GC2PC_THPDUMP")) { FILE* o = fopen(getenv("GC2PC_THPDUMP"), "wb"); if (o) { fwrite(gptr(ARG(0)), 1, 0x20000, o); fclose(o); } } } if (n == 1 || n == 30 || n == 90) { const uint8_t* y = (const uint8_t*)gptr(ARG(1)); unsigned long sy = 0; for (int k = 0; k < 640 * 480; k++) sy += y[k]; fprintf(stderr, "[thp] decoded %u frames (Y %08x avg %lu, file %08x) at presented frame %ld\n", n, ARG(1), sy / (640 * 480), ARG(0), (long)g_heartbeat); } }
    RET((u32)r);
#endif
}
HLE(THPAudioDecode) {   /* s16* audioBuffer, const u8* audioFrame, s32 flag(1 = planar) -> samples per channel */
#ifdef TTYD_MOCK_GX   /* headless tests: the frame's sample count, as silence (a frame that decoded to 0 samples was never used up) */
    if (!ARG(0) || !ARG(1)) { RET(0); return; }
    { u32 ns = LD32(ARG(1) + 4); if (ns > 0x4000) ns = 0x4000; memset(gptr(ARG(0)), 0, ns * 4); RET(ns); }
#else
    if (!ARG(0) || !ARG(1)) { RET(0); return; }
    { static int tr = -1; static unsigned k; if (tr < 0) tr = getenv("GC2PC_THPTRACE") != NULL; if (tr && (k++ % 30) == 0) fprintf(stderr, "[thp] AudioDecode #%u lr=%08x t=%.0fms\n", k, c->lr, (double)rt_tb_real_now() / 40500.0); }
    u32 n = THPAudioDecode((s16*)gptr(ARG(0)), (const u8*)gptr(ARG(1)), (s32)ARG(2));
    u8* o = (u8*)gptr(ARG(0));
    for (u32 i = 0; i < 2 * n; i++) { u8 t = o[2 * i]; o[2 * i] = o[2 * i + 1]; o[2 * i + 1] = t; }   /* host -> big-endian samples */
    RET(n);
#endif
}

/* The game must read back what IT set, not Aurora's copy: the widescreen squeeze (g_gx_xscale) is applied on the way to
 * Aurora (proj_send), so handing that back made a game that does GetProjectionv -> SetProjectionv (Harvest Moon, Pac-Man
 * World Rally) squeeze twice and come out far too thin at 48:9.  Opt out with GC2PC_PROJ_READBACK_RAW=1 (old behaviour). */
HLE(GXGetProjectionv) {
    float p[7];
    static int raw = -1; if (raw < 0) { const char* e = getenv("GC2PC_PROJ_READBACK_RAW"); raw = e && *e == '1'; }
    if (!raw && g_pkind == 2) memcpy(p, g_pv, sizeof p);
    else if (!raw && g_pkind == 1) {   /* matrix form -> v form: type, m00, m02|m03, m11, m12|m13, m22, m23 */
        p[0] = g_portho ? 1.0f : 0.0f; p[1] = g_pm[0]; p[2] = g_portho ? g_pm[3] : g_pm[2]; p[3] = g_pm[5];
        p[4] = g_portho ? g_pm[7] : g_pm[6]; p[5] = g_pm[10]; p[6] = g_pm[11];
    } else GXGetProjectionv(p);
    for (int i = 0; i < 7; i++) wr_f32(ARG(0) + 4 * i, p[i]);
}
HLE(GXGetViewportv) { float v[6]; GXGetViewportv(v); for (int i = 0; i < 6; i++) wr_f32(ARG(0) + 4 * i, v[i]); }
HLE(GXGetScissor) {
    u32 l, t, w, h; GXGetScissor(&l, &t, &w, &h);
    ST32(ARG(0), l); ST32(ARG(1), t); ST32(ARG(2), w); ST32(ARG(3), h);
}
HLE(GXGetCullMode) { GXCullMode m; GXGetCullMode(&m); ST32(ARG(0), m); }
HLE(GXProject) {   /* x y z (f1-3) ; mtx r3 pm r4 vp r5 sx r6 sy r7 sz r8 */
    float m[12], pm[7], vp[6], sx, sy, sz;
    rd_floats(ARG(0), m, 12); rd_floats(ARG(1), pm, 7); rd_floats(ARG(2), vp, 6);
    GXProject((f32)FARG(0), (f32)FARG(1), (f32)FARG(2), (const f32(*)[4])m, pm, vp, &sx, &sy, &sz);
    if (g_gx_pscale != 1.0f) { float cx = vp[0] + vp[2] * 0.5f; sx = cx + (sx - cx) * g_gx_pscale; }   /* screen position in the centred 4:3 UI space */
    wr_f32(ARG(3), sx); wr_f32(ARG(4), sy); wr_f32(ARG(5), sz);
}
HLE(GXSetIndTexMtx) { gx_pre(); float o[6]; rd_floats(ARG(1), o, 6); GXSetIndTexMtx((GXIndTexMtxID)ARG(0), o, (s8)ARG(2)); }

/* ----------------------------------------------------------- geometry/vertex */
/* Vertex arrays are read by Aurora when the frame is processed, but the game reuses scratch buffers (sprite batches) within a frame.
 * So the array state is shadowed here, and each immediate draw (GXBegin..) is deferred until its vertex data is complete: the
 * indices it uses are decoded and exactly that part of every indexed array is snapshotted before the draw is handed to Aurora. */
extern "C" u32 hle_block_end(u32 addr);
struct VAttr { u8 cnt = 0, type = 0, frac = 0; };
static u8 g_vdesc[26];                 /* GXAttrType per GXAttr: 0 none, 1 direct, 2 index8, 3 index16 */
static VAttr g_vfmt[8][26];
struct ArrSh { u32 addr = 0; u32 stride = 0; };
static ArrSh g_arr[26];
struct ArrFwd { u32 addr = 0, size = 0, stride = 0, hash = 0; bool snap = false, valid = false; unsigned frame = 0; };
extern "C" unsigned gc2pc_frame_no;
extern "C" unsigned long long g_stat_arrbytes;   /* T63: vertex-array bytes handed to the renderer for display lists (shown in the [frame] log line) */
extern "C" unsigned long long g_stat_arrbytes = 0;
static ArrFwd g_fwd[26];
static u32 g_dl_recmask = 0;   /* T64: indexed vertex arrays read by the draws of the display list being recorded */
static std::unordered_map<u32, u32> g_dl_arrmask;
/* T99d: the vertex arrays each recorded list sets itself (T99 GXSetArray while recording), by the list's address, and those of the list
 * being recorded.  A list's own arrays are not handed over from the host's before it is called, and only they are taken back from the
 * renderer after it.  T99 took back every array any list had ever set after every list call, so the host's arrays went to the renderer
 * again before each of Tiger Woods PGA Tour 2005's hundreds of course lists, each time resetting what the renderer had already copied:
 * its per-frame upload buffer overflowed (100 MB), draws were dropped (glitchy course, rainbow sky).  GC2PC_NO_DLSETMASK=1 = T99. */
static std::unordered_map<u32, u32> g_dl_setmask; static u32 g_dl_set_cur;
static int dlsetmask_on() { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_DLSETMASK") == NULL; return t; }
static u32 dl_setmask_of(u32 addr) { auto it = g_dl_setmask.find(addr & 0x3fffffffu); return it == g_dl_setmask.end() ? 0u : it->second; }
static std::vector<std::vector<uint8_t>> g_snap[3];
static u32 g_bprim, g_bfmt, g_bn;
static unsigned g_stat_snaps = 0, g_stat_snapbytes = 0;

static char g_vring[16][96]; static unsigned g_vri;
static void vtx_ring(const char* k, u32 a, u32 b, u32 lr) { snprintf(g_vring[g_vri++ & 15], 96, "%s %u %u lr=%08x", k, a, b, lr); }
static void vtx_ring_dump() { for (unsigned i = 0; i < 16; i++) { const char* s = g_vring[(g_vri + i) & 15]; if (*s) fprintf(stderr, "    ring: %s\n", s); } }
/* T99z45 gc2pc_nbtarray (Pokemon XD: Claydol and other models with bump-mapped skin drawn with wrong lighting and a hard
 * pattern over them; Melee's barrel the same).  Models with binormals and tangents name their vertex data GX_VA_NBT (25),
 * not GX_VA_NRM (10).  On the console these are one and the same: the SDK writes GX_VA_NBT's descriptor, format and array
 * into the normal's slot (lib/dolphin/gx/GXGeometry.cpp does the same).  The host's own record kept them apart, and every
 * place that walks the vertex attributes stops at 20, so the NBT array was never handed to the renderer: those draws read
 * the normal array of whatever model came before (XD trace: NBT array 812c3b20 stride 36 set, renderer still on 810dc120
 * stride 12), giving wrong normals, binormals and tangents.  Now GX_VA_NBT also sets the normal's slot here.
 * GC2PC_NO_NBTARRAY=1: as before. */
static int nbt_on() { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_NBTARRAY") == NULL; return on; }
static u8 g_nrm_t, g_nbt_t, g_nrm_type;   /* the SDK's hasNrms / hasBiNrms / nrmType */
static void nbt_desc(u32 a, u32 t) {
    if (a == 10) g_nrm_t = t != 0; else g_nbt_t = t != 0;
    if (t) g_nrm_type = (u8)t;
    g_vdesc[10] = (g_nrm_t || g_nbt_t) ? g_nrm_type : 0;
    if (a == 25) { static unsigned nl; if (nl++ < 1) fprintf(stderr, "[gx] T99z45: vertex data with binormals and tangents (GX_VA_NBT) uses the normal's slot\n"); }
}
HLE(GXClearVtxDesc) { vtx_ring("Clear", 0, 0, c->lr); gx_pre(); memset(g_vdesc, 0, sizeof g_vdesc); g_nrm_t = g_nbt_t = g_nrm_type = 0; GXClearVtxDesc(); }
static void vtx_seen(const char* k, u32 a, u32 b, u32 cc, u32 d) { static int dbg = -1; if (dbg < 0) dbg = getenv("GC2PC_VTXDBG") != NULL; if (!dbg) return; static std::unordered_set<u64> seen; u64 key = ((u64)(k[8]) << 56) ^ ((u64)a << 40) ^ ((u64)b << 24) ^ ((u64)cc << 12) ^ d; if (seen.insert(key).second) fprintf(stderr, "[vtx] %s %u %u %u %u\n", k, a, b, cc, d); }
HLE(GXSetVtxDesc) { vtx_ring("Desc", ARG(0), ARG(1), c->lr); vtx_seen("GXSetVtxDesc", ARG(0), ARG(1), 0, 0); gx_pre(); u32 a = ARG(0); if (a < 26) g_vdesc[a] = (u8)ARG(1); if ((a == 10 || a == 25) && nbt_on()) nbt_desc(a, ARG(1)); GXSetVtxDesc((GXAttr)a, (GXAttrType)ARG(1)); }
HLE(GXSetVtxAttrFmt) {
    vtx_seen("GXSetVtxAttrFmt", ARG(0), ARG(1), ARG(2), (ARG(3) << 8) | (ARG(4) & 0xff)); gx_pre(); u32 f = ARG(0), a = ARG(1); if (f < 8 && a < 26) { g_vfmt[f][a].cnt = (u8)ARG(2); g_vfmt[f][a].type = (u8)ARG(3); g_vfmt[f][a].frac = (u8)ARG(4); if (a == 25 && nbt_on()) g_vfmt[f][10] = g_vfmt[f][a]; }
    GXSetVtxAttrFmt((GXVtxFmt)f, (GXAttr)a, (GXCompCnt)ARG(2), (GXCompType)ARG(3), (u8)ARG(4));
}
/* The getters answer from the state the host setters keep.  A game that kept the SDK's own getters (they are tiny and
 * often not named, or named while their setters are host code) read the SDK's shadow copy in its GXData, which the host
 * setters never update, and rebuilt its vertex state from stale values (Fairly OddParents writes CP vertex registers
 * itself from what GXGetVtxDesc / GXGetVtxAttrFmt report). */
HLE(GXGetVtxDesc) { u32 a = ARG(0); ST32(ARG(1), a < 26 ? g_vdesc[a] : 0); }
HLE(GXGetVtxDescv) {   /* GXVtxDescList {attr, type}[] terminated by GX_VA_NULL */
    u32 l = ARG(0);
    for (u32 a = 0; a <= 20; a++, l += 8) { ST32(l, a); ST32(l + 4, g_vdesc[a]); }
    ST32(l, 25); ST32(l + 4, g_vdesc[25]); l += 8;   /* GX_VA_NBT */
    ST32(l, 0xff);
}
HLE(GXGetVtxAttrFmt) {   /* (fmt, attr, GXCompCnt*, GXCompType*, u8* frac) */
    u32 f = ARG(0) & 7, a = ARG(1); VAttr v = a < 26 ? g_vfmt[f][a] : VAttr{};
    if (ARG(2)) ST32(ARG(2), v.cnt); if (ARG(3)) ST32(ARG(3), v.type); if (ARG(4)) ST8(ARG(4), v.frac);
}
HLE(GXGetVtxAttrFmtv) {   /* GXVtxAttrFmtList {attr, cnt, type, frac}[] for POS..TEX7, terminated by GX_VA_NULL */
    u32 f = ARG(0) & 7, l = ARG(1);
    for (u32 a = 9; a <= 20; a++, l += 16) { ST32(l, a); ST32(l + 4, g_vfmt[f][a].cnt); ST32(l + 8, g_vfmt[f][a].type); ST8(l + 12, g_vfmt[f][a].frac); }
    ST32(l, 0xff);
}
static u32 direct_size(int a, const VAttr& v) {
    static const u8 ts[5] = {1, 1, 2, 2, 4}, cs[6] = {2, 3, 4, 2, 3, 4};
    if (a <= 8) return 1;
    if (a == 9) return (v.cnt ? 3 : 2) * ts[v.type > 4 ? 4 : v.type];
    if (a == 10) return (v.cnt ? 9 : 3) * ts[v.type > 4 ? 4 : v.type];
    if (a == 11 || a == 12) return cs[v.type > 5 ? 5 : v.type];
    return (v.cnt ? 2 : 1) * ts[v.type > 4 ? 4 : v.type];
}
/* The renderer copies a vertex array into its per-frame buffer once per frame for each array the game points at, and
 * copies as many bytes as it is told the array has.  Without more to go on that was everything from the array to the end
 * of the heap block holding it (up to 8 MB).  Games that keep their models in one big heap block of their own (most
 * engines do) were thought to have several MB copied per model; that was wrong (the renderer patch array_scan.inc already
 * copies only the indices a draw reads), so this mainly saves re-copies within a frame.  T63: for a display list the highest index
 * it uses for each array is read from the list (dl_max_indices), and only that much is handed over ('need'; 0 = unknown:
 * the whole block, as before).  Within a frame an array is never shrunk, so lists drawing from the same array do not make
 * the renderer copy it again.  GC2PC_NO_DLSPAN=1 restores the old behaviour. */
/* T99z29 gc2pc_dlarrown (The Wind Waker: Aryll and other characters drawn cyan with patches of skin, Test 153).  A display list can
 * set vertex arrays itself (CP registers 0xA0+n base, 0xB0+n stride: JSystem's GDSetArray).  The GPU then reads that array until
 * something sets it again.  The host only knew the arrays set through GXSetArray and handed its own record to the renderer before
 * every list call, so a list that only draws undid the arrays an earlier list had set: Aryll's 16-bit texture coordinates were
 * replaced by another model's float array (stride 8) and every triangle sampled the wrong part of its texture.  Now an array a list
 * set stays the list's until the game calls GXSetArray for it again.  GC2PC_NO_DLARROWN=1: as before. */
/* gc2pc_cpusplit (T99z35, instrumentation): host time spent replaying the game's own graphics stream (gx_play_fifo), handing
 * vertex arrays to the renderer and mixing the DSP's audio, added up per frame and shown in the log's "[frame N] cpu split" line
 * (Pokemon XD battles at 6-8 fps: which part of "game+gx cpu" is it). */
#include <chrono>
extern "C" unsigned long long gc2pc_now_ns(void) { return (unsigned long long)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
extern "C" unsigned long long g_cs_fifo_ns = 0, g_cs_arr_ns = 0, g_cs_dsp_ns = 0, g_cs_present_ns = 0;
/* the game's stream can show a finished frame part-way through (platform_present): that time (waiting for the GPU, the menu)
 * is left out of the stream's share */
/* what the game's host thread is doing right now, for the slow-frame sampler (platform_aurora.cpp): 0 game code, 1 the game's own
 * graphics stream, 2 showing a frame (incl. waiting for the GPU), 3 sleeping until the next retrace, 4 audio mix, 5 handing vertex
 * arrays to the renderer, 6 display lists */
extern "C" volatile int g_cs_where = 0;
struct CsWhere { int prev; explicit CsWhere(int w) : prev(g_cs_where) { g_cs_where = w; } ~CsWhere() { g_cs_where = prev; } };
struct CsFifoTimer { unsigned long long t0, p0; CsWhere w{1}; CsFifoTimer() : t0(gc2pc_now_ns()), p0(g_cs_present_ns) {} ~CsFifoTimer() { g_cs_fifo_ns += gc2pc_now_ns() - t0 - (g_cs_present_ns - p0); } };
struct CsTimer { unsigned long long* acc; unsigned long long t0; explicit CsTimer(unsigned long long* a) : acc(a), t0(gc2pc_now_ns()) {} ~CsTimer() { *acc += gc2pc_now_ns() - t0; } };
static u32 g_dl_arrowned;
static int dlarrown_on() { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_DLARROWN") == NULL; return on; }
static void forward_guest_array(int a, u32 need = 0) {
    if (a < 9 || a > 20 || !g_arr[a].addr) return;
    CsTimer cst(&g_cs_arr_ns); CsWhere csw(5);   /* gc2pc_cpusplit */
    if ((g_dl_arrowned >> a & 1) && dlarrown_on()) return;
    u32 sz = hle_block_end(g_arr[a].addr); if (sz > 0x800000u) sz = 0x800000u;
    if (need && need < sz) sz = need;
    ArrFwd& f = g_fwd[a];
    if (f.valid && !f.snap && f.addr == g_arr[a].addr && f.stride == g_arr[a].stride && (f.size == sz || (f.size > sz && f.frame == gc2pc_frame_no))) return;
    GXSetArray((GXAttr)a, gptr(g_arr[a].addr), sz, (u8)g_arr[a].stride, false);
    f = {g_arr[a].addr, sz, g_arr[a].stride, 0, false, true, gc2pc_frame_no}; g_stat_arrbytes += sz;
}
/* the highest index each indexed vertex array is read at by a display list, from its draw commands; false when the list
 * holds something that could change the vertex layout or that is not understood (then the whole array is handed over) */
/* the bytes of a display list the game calls: its own memory, or, for a stub (T99b), the full recording it calls */
static const uint8_t* dl_bytes(u32 addr, u32* size) {
    const uint8_t* b = (const uint8_t*)gptr(addr);
    if (b && *size >= 9 && b[0] == 0x40) {
        const u32 a = ((u32)b[1] << 24) | ((u32)b[2] << 16) | ((u32)b[3] << 8) | b[4]; u32 n;
        const uint8_t* h = dl_ext_get(a, &n); if (h) { *size = n; return h; }
    }
    return b;
}
static bool dl_max_indices(u32 addr, u32 size, u32 mx[26]) {
    const uint8_t* b = dl_bytes(addr, &size); u32 i = 0;
    for (int a = 0; a < 26; a++) mx[a] = 0;
    while (i < size) {
        u8 op = b[i];
        if (op == 0x00 || op == 0x48) { i++; continue; }   /* NOP, invalidate vertex cache */
        if (op == 0x08) { if (i + 6 > size) return false; u8 r = b[i + 1]; if (r >= 0x50 && r < 0xc0) return false; i += 6; continue; }   /* CP register: vertex descriptor, formats or arrays -> give up */
        if (op == 0x10) { if (i + 5 > size) return false; u32 nn = (((u32)b[i + 1] << 8) | b[i + 2]) + 1; i += 5 + 4 * nn; continue; }   /* XF registers */
        if (op == 0x20 || op == 0x28 || op == 0x30 || op == 0x38 || op == 0x61) { i += 5; continue; }   /* indexed XF loads, BP register */
        if (op >= 0x80 && op < 0xc0) {   /* a draw: count, then the vertices in GXAttr order */
            if (i + 3 > size) return false;
            const u32 n = ((u32)b[i + 1] << 8) | b[i + 2], fmt = op & 7;
            u32 vsz = 0, off[21], w[21], k3[21];
            for (int a = 0; a < 21; a++) {
                off[a] = vsz; w[a] = 0; k3[a] = 1;
                if (g_vdesc[a] == 1) vsz += direct_size(a, g_vfmt[fmt][a]);
                else if (g_vdesc[a] >= 2) { w[a] = g_vdesc[a] == 2 ? 1 : 2; if (a == 10 && g_vfmt[fmt][a].cnt == 2) k3[a] = 3; vsz += w[a] * k3[a]; }
            }
            const u32 body = i + 3;
            if (!vsz || (u64)body + (u64)n * vsz > size) return false;
            for (int a = 9; a < 21; a++) if (w[a]) for (u32 v = 0; v < n; v++) for (u32 k = 0; k < k3[a]; k++) {
                const uint8_t* p = b + body + (size_t)v * vsz + off[a] + k * w[a];
                const u32 idx = w[a] == 1 ? p[0] : (((u32)p[0] << 8) | p[1]); if (idx > mx[a]) mx[a] = idx;
            }
            i = body + n * vsz; continue;
        }
        return false;
    }
    return true;
}
/* T72: the vertex attributes a display list itself switches to indexed (one bit per GXAttr 9..20).  A list the game
 * recorded carries the vertex descriptor it was recorded with: recording flushes the pending state into the list before
 * its first draw (CP 0x50 / 0x60 writes), as the SDK does and as the renderer does for HLE(GXBeginDisplayList).  The
 * host's own record (g_vdesc) is the descriptor of the game's last SDK call, which can be anything by the time the list
 * is called, and T64's map of recorded lists (g_dl_arrmask) is keyed by the address the list was recorded at.  A game
 * that records into a scratch buffer and then copies the finished list elsewhere never matches that map: Tony Hawk's Pro
 * Skater 3 records every mesh into a 32 KB buffer, copies it to a right-sized block and frees the buffer (game code
 * 0x800aa10c -> 0x800ab114), so the renderer was never handed the level's position and colour arrays and the level
 * and the menu's 3D background drew nothing.  Reading the list's own descriptor writes needs no address.
 * The walk stops at anything it cannot size (a nested call, a renderer command, a draw after the list changed a vertex
 * format); what was found up to there stands.  A wrong guess only hands over an array the list does not read, which
 * costs nothing (the renderer copies only the indices its draws read).  GC2PC_NO_DLVCD=1 turns this off. */
/* T76: the length of one Aurora command (GX_AURORA, 0x50) in a recorded display list, or 0 when it cannot be sized (strings,
 * draws with their own vertex data).  Aurora writes it as 0x50, a 16-bit sub-command and a payload (lib/gx/command_processor.cpp
 * handle_aurora).  Tiger Woods PGA Tour 2005 records a texture load (sub-command 0x0030, 37 bytes with its opcode) at the start
 * of nearly every list, in front of the list's vertex-descriptor writes and its draw: T72's walk below stopped at it, found no
 * indexed attribute, and the list drew with the position / colour / texture arrays of whatever the renderer held last (a
 * course made of triangles fanning out of one point, flat colours). */
static u32 aurora_cmd_len(const uint8_t* b, u32 left) {
    if (left < 3) return 0;
    const u32 sub = ((u32)b[1] << 8) | b[2]; u32 n;
    if (sub >= 0x0010 && sub <= 0x001f) n = 13;      /* array base: pointer, size, endianness */
    else switch (sub) {
        case 0x0001: n = 24; break;                    /* render viewport: 6 floats */
        case 0x0002: n = 16; break;                    /* render scissor */
        case 0x0003: n = 64; break;                    /* full projection */
        case 0x0021: n = 0; break;                     /* debug group pop */
        case 0x0030: n = 34; break;                    /* texture object: map, pointer, width, height, format, tlut, flag, id, version */
        case 0x0031: n = 23; break;                    /* tlut */
        case 0x0032: case 0x0033: n = 4; break;        /* destroy texture object / tlut */
        case 0x0034: n = 8; break;                     /* destroy copy texture */
        case 0x0035: n = 16; break;                    /* copy source */
        case 0x0036: n = 13; break;                    /* copy destination */
        case 0x0037: n = 8; break;                     /* copy destination address */
        case 0x0039: n = 8; break;                     /* begin offscreen */
        case 0x003a: n = 0; break;                     /* end offscreen */
        case 0x0042: n = 1; break;                     /* draws blocking */
        case 0x1000: n = 20; break;                    /* polygon offset */
        default: return 0;
    }
    return 3 + n <= left ? 3 + n : 0;
}
static u32 dl_vcd_indexed(u32 addr, u32 size, u32* arrset = nullptr) {
    const uint8_t* b = dl_bytes(addr, &size); u32 i = 0, mask = 0; u8 vd[21]; bool vat_changed = false;
    if (arrset) *arrset = 0;
    for (int a = 0; a < 21; a++) vd[a] = g_vdesc[a];
    while (i < size) {
        const u8 op = b[i];
        if (op == 0x00 || op == 0x48) { i++; continue; }   /* NOP, invalidate vertex cache */
        if (op == 0x08) {   /* CP register */
            if (i + 6 > size) break;
            const u8 r = b[i + 1]; const u32 v = ((u32)b[i + 2] << 24) | ((u32)b[i + 3] << 16) | ((u32)b[i + 4] << 8) | b[i + 5];
            if (r == 0x50) {   /* VCD lo: matrix indices (1 bit each), POS, NRM, CLR0, CLR1 (2 bits each) */
                for (int a = 0; a <= 8; a++) vd[a] = (u8)((v >> a) & 1);
                vd[9] = (u8)((v >> 9) & 3); vd[10] = (u8)((v >> 11) & 3); vd[11] = (u8)((v >> 13) & 3); vd[12] = (u8)((v >> 15) & 3);
            } else if (r == 0x60) {   /* VCD hi: TEX0..TEX7 (2 bits each) */
                for (int t = 0; t < 8; t++) vd[13 + t] = (u8)((v >> (2 * t)) & 3);
            } else if (r >= 0x70 && r < 0xa0) vat_changed = true;   /* vertex formats A/B/C */
            else if (r >= 0xa0 && r < 0xac && arrset) *arrset |= 1u << (r - 0xa0 + 9);   /* T99z29: array base set by the list */
            if (r == 0x50 || r == 0x60) for (int a = 9; a < 21; a++) if (vd[a] >= 2) mask |= 1u << a;
            i += 6; continue;
        }
        if (op == 0x10) { if (i + 5 > size) break; const u32 nn = (((u32)b[i + 1] << 8) | b[i + 2]) + 1; i += 5 + 4 * nn; continue; }   /* XF registers */
        if (op == 0x20 || op == 0x28 || op == 0x30 || op == 0x38 || op == 0x61) { i += 5; continue; }   /* indexed XF loads, BP register */
        if (op == 0x50) {   /* T76: a renderer (Aurora) command the recording put between the SDK's own commands */
            const u32 n = aurora_cmd_len(b + i, size - i); if (!n) break;
            i += n; continue;
        }
        if (op >= 0x80 && op < 0xc0) {   /* a draw: skip its vertices */
            if (vat_changed || i + 3 > size) break;
            const u32 n = ((u32)b[i + 1] << 8) | b[i + 2], fmt = op & 7; u32 vsz = 0;
            for (int a = 0; a < 21; a++) {
                if (vd[a] == 1) vsz += direct_size(a, g_vfmt[fmt][a]);
                else if (vd[a] >= 2) vsz += (vd[a] == 2 ? 1u : 2u) * ((a == 10 && g_vfmt[fmt][a].cnt == 2) ? 3u : 1u);
            }
            if (!vsz) break;
            i += 3 + n * vsz; continue;
        }
        break;
    }
    return mask;
}
/* T99h: where a display list stops being a sequence of GPU commands: the offset of the first byte that is no command (an opcode the GPU
 * does not have, a renderer command of unknown size, a command running past the end), or -1 when the list reads as commands (as far as
 * it can be followed: a draw after the list changed a vertex format, or one whose vertex size is unknown, ends the walk with -1). */
static long dl_first_bad(const uint8_t* b, u32 size) {
    u32 i = 0; u8 vd[21]; for (int a = 0; a < 21; a++) vd[a] = g_vdesc[a];
    while (i < size) {
        const u8 op = b[i];
        if (op == 0x00 || op == 0x48) { i++; continue; }
        if (op == 0x08) { if (i + 6 > size) return (long)i;
            const u8 r = b[i + 1]; const u32 v = ((u32)b[i + 2] << 24) | ((u32)b[i + 3] << 16) | ((u32)b[i + 4] << 8) | b[i + 5];
            if (r == 0x50) { for (int a = 0; a <= 8; a++) vd[a] = (u8)((v >> a) & 1); vd[9] = (u8)((v >> 9) & 3); vd[10] = (u8)((v >> 11) & 3); vd[11] = (u8)((v >> 13) & 3); vd[12] = (u8)((v >> 15) & 3); }
            else if (r == 0x60) { for (int t = 0; t < 8; t++) vd[13 + t] = (u8)((v >> (2 * t)) & 3); }
            else if (r >= 0x70 && r < 0xa0) return -1;   /* the list sets its own vertex format: not followed further */
            i += 6; continue; }
        if (op == 0x10) { if (i + 5 > size) return (long)i; const u32 nn = (((u32)b[i + 1] << 8) | b[i + 2]) + 1; if (i + 5 + 4 * nn > size) return (long)i; i += 5 + 4 * nn; continue; }
        if (op == 0x20 || op == 0x28 || op == 0x30 || op == 0x38 || op == 0x61) { if (i + 5 > size) return (long)i; i += 5; continue; }
        if (op == 0x40) { if (i + 9 > size) return (long)i; i += 9; continue; }
        if (op == 0x50) { const u32 n = aurora_cmd_len(b + i, size - i); if (!n) return -1; i += n; continue; }   /* unknown renderer command: not followed */
        if (op >= 0x80 && op < 0xc0) {
            if (i + 3 > size) return (long)i;
            const u32 n = ((u32)b[i + 1] << 8) | b[i + 2], fmt = op & 7; u32 vsz = 0;
            for (int a = 0; a < 21; a++) {
                if (vd[a] == 1) vsz += direct_size(a, g_vfmt[fmt][a]);
                else if (vd[a] >= 2) vsz += (vd[a] == 2 ? 1u : 2u) * ((a == 10 && g_vfmt[fmt][a].cnt == 2) ? 3u : 1u);
            }
            if (!vsz) return -1;
            if (i + 3 + (u64)n * vsz > size) return (long)i;
            i += 3 + n * vsz; continue;
        }
        return (long)i;
    }
    return -1;
}
/* ---- T75: full-screen fills cover the whole wide screen.  At a wide window every full-width 2D (orthographic) draw is squeezed
 * into the centred 4:3 area, so menus and HUDs keep their shape.  A flat full-screen fill is not a picture to keep in shape: it is a
 * fade, a flash, a tint or a pass that works on the whole frame.  Squeezed, it only reached the middle 4:3 of the wide picture: Dave
 * Mirra Freestyle BMX 2 darkens its shadows with two untextured 640x480 quads at the end of every frame (a logic AND on the frame's
 * alpha, then a black quad blended by it), which left a dark 4:3 band in the middle of a 48:9 screen.  An orthographic draw (or a
 * small display list) that samples no texture and whose vertices reach both the left and the right edge of the game's own screen
 * is now drawn with the game's projection, so it spans the window.  Textured full-width pictures (backgrounds, title screens) keep
 * their shape as before.  GC2PC_NO_FSFILL=1 turns it off. */
static inline u32 be16p(const uint8_t* p) { return ((u32)p[0] << 8) | p[1]; }
static inline u32 be32p(const uint8_t* p) { return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3]; }
static int fs_fill_on() { static int on = -1; if (on < 0) { const char* e = getenv("GC2PC_NO_FSFILL"); on = !(e && *e == '1'); } return on; }
/* T84: an untextured fill drawn with a PERSPECTIVE camera counts too, when every vertex is at one depth and the draw reaches exactly the
 * left and right edges of the game's screen: a screen-aligned bar or curtain placed in front of the camera.  Paper Mario TTYD draws its
 * cut-scene letterbox bars that way; widened like scenery they stayed in the 4:3 middle of a 48:9 screen. */
static float g_fs_wlo, g_fs_whi, g_fs_ylo, g_fs_yhi; static bool g_fs_tex, g_fs_black; static bool g_fs_cw, g_fs_cwhit;   /* T99z17 gc2pc_copypass: every sampled map is a copy of the widened picture; this draw was taken as such a pass */   /* T91: the draw samples a texture; all its vertex colours are opaque black */   /* T85: depth range and screen-y range of the draw being looked at */
static bool fs_fill_eligible() {
    if (!fs_fill_on() || !g_pkind || g_gx_xscale == 1.0f || g_papplied != 0 || g_in_dl) return false;
    if (!g_portho) { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_FSFILL3D") != NULL; if (off) return false; }
    g_fs_wlo = 1e30f; g_fs_whi = -1e30f; g_fs_ylo = 1e30f; g_fs_yhi = -1e30f;
    g_fs_tex = false; g_fs_cw = true; g_fs_cwhit = false;
    for (int i = 0; i < g_ntev && i < 16; i++) if (g_tev_map[i] < 8) { if (!g_portho) return false; g_fs_tex = true; if (!g_map_cwide[g_tev_map[i]]) g_fs_cw = false; }   /* samples a texture: a picture, keep its shape (T91: unless it is a black letterbox bar, see fs_cover) */
    return true;
}
/* one vertex's screen x (-1 left edge .. +1 right edge) under the game's own projection; false when it cannot be read */
static bool fs_vtx_x(const uint8_t* v, u32 fmt, const u8* vd, float* x) {
    u32 off = 0, mi = g_curmtx / 3;
    if (vd[0] == 1) mi = v[0] / 3;   /* per-vertex position matrix index */
    for (int a = 0; a <= 8; a++) if (vd[a] == 1) off++;
    const VAttr& f = g_vfmt[fmt][9]; const uint8_t* p;
    if (vd[9] == 1) p = v + off;
    else if (vd[9] >= 2) {
        const u32 idx = vd[9] == 2 ? v[off] : be16p(v + off);
        if (!g_arr[9].addr) return false;
        const u32 a = (g_arr[9].addr & 0x03ffffffu) + idx * g_arr[9].stride;
        if (a + 12 > ram_end()) return false;
        p = (const uint8_t*)MP(0x80000000u | a);
    } else return false;
    const int n = f.cnt ? 3 : 2; float c[3] = {0, 0, 0}; const float sc = 1.0f / (float)(1u << (f.frac & 31));
    for (int k = 0; k < n; k++) switch (f.type) {
        case 0: c[k] = p[k] * sc; break;
        case 1: c[k] = (int8_t)p[k] * sc; break;
        case 2: c[k] = be16p(p + 2 * k) * sc; break;
        case 3: c[k] = (int16_t)be16p(p + 2 * k) * sc; break;
        case 4: { u32 b = be32p(p + 4 * k); memcpy(&c[k], &b, 4); break; }
        default: return false;
    }
    float w[3] = {c[0], c[1], c[2]};
    if (mi < 10 && g_posm_ok[mi]) { const float* m = g_posm[mi]; for (int r = 0; r < 3; r++) w[r] = m[4 * r] * c[0] + m[4 * r + 1] * c[1] + m[4 * r + 2] * c[2] + m[4 * r + 3]; }
    if (g_portho) {
        if (g_pkind == 1) *x = g_pm[0] * w[0] + g_pm[1] * w[1] + g_pm[2] * w[2] + g_pm[3];
        else *x = g_pv[1] * w[0] + g_pv[2];
        { const float y = g_pkind == 1 ? g_pm[4] * w[0] + g_pm[5] * w[1] + g_pm[6] * w[2] + g_pm[7] : g_pv[3] * w[1] + g_pv[4];   /* T86: screen y (see fs_cover) */
          g_fs_ylo = y < g_fs_ylo ? y : g_fs_ylo; g_fs_yhi = y > g_fs_yhi ? y : g_fs_yhi; }
    } else {   /* T84: perspective: clip x over clip w (w = -z in GX) */
        const float cw = -w[2]; if (!(cw > 1e-6f)) return false;
        *x = (g_pkind == 1 ? g_pm[0] * w[0] + g_pm[1] * w[1] + g_pm[2] * w[2] + g_pm[3] : g_pv[1] * w[0] + g_pv[2] * w[2]) / cw;
        { const float y = (g_pkind == 1 ? g_pm[4] * w[0] + g_pm[5] * w[1] + g_pm[6] * w[2] + g_pm[7] : g_pv[3] * w[1] + g_pv[4] * w[2]) / cw;   /* T85: screen y, to tell a bar from a full-screen fade */
          g_fs_ylo = y < g_fs_ylo ? y : g_fs_ylo; g_fs_yhi = y > g_fs_yhi ? y : g_fs_yhi; }
        g_fs_wlo = cw < g_fs_wlo ? cw : g_fs_wlo; g_fs_whi = cw > g_fs_whi ? cw : g_fs_whi;
    }
    return *x == *x;
}
static bool fs_is_bar();
/* T99z17 gc2pc_copypass (Madagascar at 48:9: blurry picture, a line down the middle).  Its depth of field works on the frame a quarter
 * at a time: copy a quarter of the EFB out (320x240 at 320,0 ...), draw it back half size and blurred with 2D quads over that quarter
 * (x 320..640 = the right half of the screen), mix by depth.  The copies hold the widened picture (each quarter of the EFB is a
 * quarter of the wide frame), but the 2D quads that put them back were squeezed into the middle 4:3 like screen UI, so the blurred
 * quarters landed in the middle, over the wrong part of the scene, meeting at the centre line.  A 2D draw whose textures are all copies
 * of the widened picture, and which spans from a side edge or from the centre line of the screen, is now a pass over the picture: it
 * is drawn with the game's projection across the wide screen, like a full-screen fill (T75), so it lands where its copies came from.
 * HUD pictures that show a captured scene in a small window away from those lines keep their shape.  GC2PC_NO_COPYPASS=1: off. */
static bool fs_copypass(float lo, float hi) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_COPYPASS") != NULL;
    if (off || !g_fs_tex || !g_fs_cw || !g_portho) return false;
    if (!(lo > -1.02f && hi < 1.02f && hi - lo > 0.2f)) return false;
    return lo <= -0.98f || hi >= 0.98f || fabsf(lo) < 0.02f || fabsf(hi) < 0.02f;
}
static bool fs_cover(float lo, float hi) {
    if (fs_copypass(lo, hi)) { g_fs_cwhit = true; return true; }
    if (g_fs_tex) return g_fs_black && lo <= -0.98f && hi >= 0.98f && lo > -64.0f && hi < 64.0f && fs_is_bar();   /* T91: a textured 2D draw only ever counts as a letterbox bar */
    if (!g_portho)   /* T84: a perspective draw only when it is a flat screen-aligned fill: one depth, edges at the screen's edges */
        return lo <= -0.98f && lo >= -1.25f && hi >= 0.98f && hi <= 1.25f && g_fs_whi - g_fs_wlo <= 1e-3f * g_fs_whi;
    /* T86: a 2D fill as wide as the screen but only a band of its height is part of the game's 2D layout (a bar behind a HUD, a text
     * band, a letterbox), not a fade or a whole-frame pass: it stays with the 2D layer in the middle instead of being stretched over
     * the wide screen (Dragon Ball Z Budokai 2: "some UI elements are stretched out in 48:9").  GC2PC_FSFILL_BANDS=1: as T75. */
    { static int bands = -1; if (bands == -1) bands = getenv("GC2PC_FSFILL_BANDS") != NULL;
      if (!bands && g_fs_ylo <= g_fs_yhi && g_fs_yhi - g_fs_ylo < 1.8f && !fs_is_bar()) return false; }   /* T91: letterbox bars go on to fs_fill_apply */
    return lo <= -0.98f && hi >= 0.98f && lo > -64.0f && hi < 64.0f;
}
/* T85: a flat untextured perspective fill that reaches both side edges of the screen but NOT the top and bottom is a letterbox bar: the
 * cut-scene bars that hide the unused strips of a 4:3 picture.  At a wide screen the picture has no such strips; stretched across three
 * monitors the bars only cover the scene, and left at 4:3 they sit in the middle of it.  They are not drawn (a fade over the whole
 * screen is still drawn across it).  GC2PC_KEEP_LETTERBOX=1 draws them across the screen instead (T84). */
static bool fs_is_bar() {
    static int keep = -1; if (keep < 0) { const char* e = getenv("GC2PC_KEEP_LETTERBOX"); keep = e && *e == '1'; }
    if (keep) return false;
    if (!(g_fs_ylo <= g_fs_yhi) || g_fs_yhi - g_fs_ylo > 1e6f) return false;   /* no y read: leave it a fill */
    if (g_portho) {
        /* T91: a 2D strip as wide as the screen that sits on its top or bottom edge and is at most 15% of its height is a
         * cinematic letterbox bar too (Metroid Prime's and Paper Mario's cut-scene bars are 2D quads).  T86 kept every 2D band
         * in the squeezed 2D layer, so at 48:9 the bars showed as black blocks in the middle of the top and bottom edges.  Bands
         * away from the edges (a bar behind a HUD, DBZ2's UI) stay as T86 left them.  GC2PC_KEEP_LETTERBOX=1 keeps them. */
        const float h = g_fs_yhi - g_fs_ylo;
        const bool top = g_fs_yhi >= 0.97f && g_fs_ylo > -0.5f, bottom = g_fs_ylo <= -0.97f && g_fs_yhi < 0.5f;
        return h > 0.0f && h <= 0.3f && (top || bottom);
    }
    return (g_fs_yhi - g_fs_ylo) < 1.8f;   /* a fade or a curtain over the whole height is 2 tall (-1..+1); a bar is a strip of it */
}
static void fs_fill_apply(const char* what, u32 a, float lo, float hi) {
    if (g_fs_cwhit) {   /* T99z17 gc2pc_copypass */
        proj_send(1); g_papplied = 1; g_frame_wide = true;
        static unsigned nc; if (nc++ < 6) fprintf(stderr, "[ws] T99z17: 2D pass over copies of the widened picture (%s %08x, x %.2f..%.2f): drawn where its copies came from, across the wide screen\n", what, a, lo, hi);
        return;
    }
    if (fs_is_bar()) {
        proj_send(3); g_papplied = 3;   /* 3: the next draw's proj_sync always sends its own projection again */
        static unsigned nb; if (nb++ < 6) fprintf(stderr, "[ws] T85: letterbox bar (%s %08x, x %.2f..%.2f, y %.2f..%.2f, no texture) not drawn: the wide picture needs no bars\n", what, a, lo, hi, g_fs_ylo, g_fs_yhi);
        return;
    }
    proj_send(g_portho ? 1 : 2); g_papplied = 1;   /* the next draw's proj_sync puts the squeezed projection back (2: perspective, unwidened) */
    g_frame_wide = true;   /* T99i: drawn across the whole wide screen */
    static unsigned nl; if (nl++ < 6) fprintf(stderr, "[ws] T75: full-screen fill (%s %08x, x %.2f..%.2f, no texture) drawn across the whole wide screen\n", what, a, lo, hi);
}
/* an immediate draw (GXBegin..), bytes as the game wrote them */
static void fullpic_note(const uint8_t* vb, u32 n, u32 vsz, u32 fmt);   /* T99z91 gc2pc_pillarblack, after HLE(GXSetColorUpdate) state */
static void fs_fill_begin(const uint8_t* vb, u32 n, u32 vsz, u32 fmt) {
    if (!fs_fill_eligible() || !n || n > 8 || !vsz) return;
    u8 vd[21]; for (int a = 0; a < 21; a++) vd[a] = g_vdesc[a];
    float lo = 1e9f, hi = -1e9f;
    for (u32 i = 0; i < n; i++) { float x; if (!fs_vtx_x(vb + (size_t)i * vsz, fmt, vd, &x)) return; lo = x < lo ? x : lo; hi = x > hi ? x : hi; }
    g_fs_black = false;
    if (g_fs_tex && vd[11] == 1) {   /* T91: colour 0 sent with each vertex: are they all opaque black? (RGB8/RGBX8/RGBA8 only) */
        const VAttr& cf = g_vfmt[fmt][11]; u32 off = 0;
        for (int a = 0; a < 11; a++) { if (vd[a] == 1) off += direct_size(a, g_vfmt[fmt][a]); else if (vd[a] >= 2) off += vd[a] == 2 ? 1 : 2; }
        if (cf.type == 1 || cf.type == 2 || cf.type == 5) {
            bool blk = true;
            for (u32 i = 0; i < n && blk; i++) { const uint8_t* q = vb + (size_t)i * vsz + off;
                if (q[0] || q[1] || q[2]) blk = false; else if (cf.type == 5 && q[3] != 0xff) blk = false; }
            g_fs_black = blk;
        }
    }
    if (fs_cover(lo, hi)) fs_fill_apply("draw", g_bprim, lo, hi);
}
/* T99z7 gc2pc_cornerclear (SpongeBob BfBB's grey shadow boxes at 48:9).  A game that renders a texture in the top-left corner of the
 * EFB first copies that corner out (to put the picture back afterwards), then clears it with a plain 2D quad drawn under the
 * full-screen viewport and scissor, then sets a corner scissor for the texture itself (T97).  BfBB: copy 256x256 from 0,0 to
 * 809d5e00, quad 0..255 x 0..255 in ChanMatColor 803d8850, shadow casters under scissor 0,0 256x256, copy to the shadow texture
 * 809b5da0, then the saved corner drawn back.  The clear quad looked like screen UI, so widescreen squeezed it into the middle of
 * the picture: the corner was never cleared and the shadow texture held a piece of the scene (grey boxes with scenery in them
 * around every shadow).  Now, after a copy out of a corner box, 2D draws that lie wholly inside that box keep the console's shape,
 * until the first draw that does not (or the next copy or display list).  At 4:3 nothing changes.  GC2PC_NO_CORNERCLEAR=1 = old. */
static int g_cc_open = 0; static float g_cc_w = 0.0f, g_cc_h = 0.0f;
static int cornerclear_on() { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_CORNERCLEAR") == NULL; return on; }
static void cornerclear_begin(const uint8_t* vb, u32 n, u32 vsz, u32 fmt) {
    if (!g_cc_open) return;
    if (!g_pkind || !g_portho || g_papplied != 0 || g_sc_origin || g_sc_boxoff || g_scr_on || !n || n > 8 || !vsz) { g_cc_open = 0; return; }
    u8 vd[21]; for (int a = 0; a < 21; a++) vd[a] = g_vdesc[a];
    float xlo = 1e9f, xhi = -1e9f, ylo = 1e9f, yhi = -1e9f;
    for (u32 i = 0; i < n; i++) {
        float x; g_fs_ylo = 1e30f; g_fs_yhi = -1e30f;
        if (!fs_vtx_x(vb + (size_t)i * vsz, fmt, vd, &x) || !(g_fs_ylo == g_fs_ylo)) { g_cc_open = 0; return; }
        const float px = g_vp_cur[0] + (x + 1.0f) * 0.5f * g_vp_cur[2], py = g_vp_cur[1] + (1.0f - g_fs_ylo) * 0.5f * g_vp_cur[3];
        xlo = px < xlo ? px : xlo; xhi = px > xhi ? px : xhi; ylo = py < ylo ? py : ylo; yhi = py > yhi ? py : yhi;
    }
    if (!(xlo >= -1.0f && ylo >= -1.0f && xhi <= g_cc_w + 1.0f && yhi <= g_cc_h + 1.0f)) { g_cc_open = 0; return; }
    proj_send(1); g_papplied = 1;   /* the next draw's proj_sync puts the squeezed projection back */
    capsq_reset(); capsq_note(1.0f); g_pass_wide = false;   /* every draw since the corner copy was one of these: none of them was widened */
    static unsigned nl; if (nl++ < 4) fprintf(stderr, "[ws] T99z7: 2D draw %.0f..%.0f x %.0f..%.0f lies inside the EFB corner box just copied out (%.0fx%.0f): drawn at the console's shape, as part of the game's corner texture work\n", xlo, xhi, ylo, yhi, g_cc_w, g_cc_h);
}
/* a display list: at most 8 vertices in all, with no matrix or vertex-format changes inside */
static void fs_fill_dl(u32 addr, u32 size) {
    if (!fs_fill_eligible() || size > 0x200) return;
    const uint8_t* b = (const uint8_t*)gptr(addr); if (!b) return;
    u8 vd[21]; for (int a = 0; a < 21; a++) vd[a] = g_vdesc[a];
    u32 i = 0, tot = 0; float lo = 1e9f, hi = -1e9f;
    while (i < size) {
        const u8 op = b[i];
        if (op == 0x00 || op == 0x48) { i++; continue; }
        if (op == 0x08) {
            if (i + 6 > size) return;
            const u8 r = b[i + 1]; const u32 v = be32p(b + i + 2);
            if (r == 0x50) { for (int a = 0; a <= 8; a++) vd[a] = (u8)((v >> a) & 1); vd[9] = (u8)((v >> 9) & 3); vd[10] = (u8)((v >> 11) & 3); vd[11] = (u8)((v >> 13) & 3); vd[12] = (u8)((v >> 15) & 3); }
            else if (r == 0x60) { for (int t = 0; t < 8; t++) vd[13 + t] = (u8)((v >> (2 * t)) & 3); }
            else if (r < 0x50 && r >= 0x30) return;   /* matrix index registers */
            else if (r >= 0x70) return;                /* vertex formats or array bases */
            i += 6; continue;
        }
        if (op == 0x61) { i += 5; continue; }   /* BP register */
        if (op >= 0x80 && op < 0xc0) {
            if (i + 3 > size) return;
            const u32 n = be16p(b + i + 1), fmt = op & 7; u32 vsz = 0;
            for (int a = 0; a < 21; a++) {
                if (vd[a] == 1) vsz += direct_size(a, g_vfmt[fmt][a]);
                else if (vd[a] >= 2) vsz += (vd[a] == 2 ? 1u : 2u) * ((a == 10 && g_vfmt[fmt][a].cnt == 2) ? 3u : 1u);
            }
            if (!vsz || (tot += n) > 8 || i + 3 + (u64)n * vsz > size) return;
            for (u32 k = 0; k < n; k++) { float x; if (!fs_vtx_x(b + i + 3 + (size_t)k * vsz, fmt, vd, &x)) return; lo = x < lo ? x : lo; hi = x > hi ? x : hi; }
            i += 3 + n * vsz; continue;
        }
        return;   /* XF writes (matrices), indexed loads, nested calls: not a plain fill */
    }
    if (tot && fs_cover(lo, hi)) fs_fill_apply("display list", addr, lo, hi);
}
static void forward_dl_arrays(u32 addr, u32 size) {
    static int off = -1; if (off < 0) { const char* e = getenv("GC2PC_DLSPAN"); off = !(e && *e == '1'); }   /* T71: off by default (was on since T63; GC2PC_DLSPAN=1 turns the limit back on): a list's array size came from reading its commands with the vertex layout the host had on record, and a wrong guess made vertices read past the copy: spikes (Dave Mirra, Backyard Baseball). The renderer already copies only the indices each draw reads. */
    static int vcdoff = -1; if (vcdoff == -1) { const char* e = getenv("GC2PC_NO_DLVCD"); vcdoff = (e && *e == '1') ? 1 : 0; }   /* T72 off switch */
    u32 mx[26];
    const bool ok = !off && dl_max_indices(addr, size, mx);
    u32 recmask = 0; { auto it = g_dl_arrmask.find(addr & 0x3fffffffu); if (it != g_dl_arrmask.end()) recmask = it->second; }
    u32 listarr = 0;
    const u32 vcdmask0 = dl_vcd_indexed(addr, size, &listarr);
    const u32 vcdmask = vcdoff ? 0u : vcdmask0;
    { static unsigned nl; u32 extra = 0; for (int a = 9; a < 21; a++) if (g_vdesc[a] < 2 && (vcdmask >> a & 1) && !(recmask >> a & 1) && g_arr[a].addr) extra |= 1u << a;
      if (extra && nl < 6) { nl++; fprintf(stderr, "[gx] T72: display list %08x (%u bytes) sets its own vertex layout; handing over the arrays it reads (mask %05x)\n", addr, size, extra); } }
    recmask |= vcdmask;
    const u32 own = dlsetmask_on() ? dl_setmask_of(addr) : 0u;   /* T99d */
    for (int a = 9; a < 21; a++) {
        if (own >> a & 1) continue;
        if (g_vdesc[a] < 2 && (recmask >> a & 1)) { forward_guest_array(a); continue; }   /* T64: the list's own draws read it (its descriptor may be set inside the list); T72: also when the list's own descriptor says so */
        /* T64: an array the renderer still reads from a snapshot of an earlier immediate draw goes back to guest memory
         * even when the current descriptor does not use it: the list may switch the descriptor itself, and snapshots are
         * freed after 3 frames (Tiger Woods PGA Tour 2005 crashed reading a freed one when a match started). */
        if (g_vdesc[a] < 2) { if (g_fwd[a].valid && g_fwd[a].snap) forward_guest_array(a); continue; }
        const u32 st = g_arr[a].stride;
        forward_guest_array(a, ok && st ? (mx[a] + 1) * st + 32 : 0);   /* + 32: room for the last element's reads */
    }
    if (listarr && dlarrown_on()) {   /* T99z29 gc2pc_dlarrown: these arrays are the list's from now on */
        const u32 newly = listarr & ~g_dl_arrowned;
        { static unsigned nl; if (newly && nl < 3) { nl++; fprintf(stderr, "[gx] T99z29: display list %08x sets vertex arrays itself (mask %05x): they stay the list's until GXSetArray\n", addr, listarr); } }
        g_dl_arrowned |= listarr; for (int a = 9; a < 21; a++) if (listarr >> a & 1) g_fwd[a].valid = false;
    }
}
static u32 begin_vsz() {   /* bytes per vertex of the draw being recorded (current descriptor + format) */
    const u32 fmt = g_bfmt < 8 ? g_bfmt : 0; u32 vsz = 0;
    for (int a = 0; a < 21; a++) {
        if (g_vdesc[a] == 1) vsz += direct_size(a, g_vfmt[fmt][a]);
        else if (g_vdesc[a] >= 2) vsz += (g_vdesc[a] == 2 ? 1 : 2) * ((a == 10 && g_vfmt[fmt][a].cnt == 2) ? 3 : 1);
    }
    return vsz;
}
static void dl_trace_boxes(const uint8_t* b, u32 size);   /* T99z10, below */
static void gx_flush_begin() {
    g_in_begin = false;
    const u32 fmt = g_bfmt < 8 ? g_bfmt : 0, n = g_bn;
    u32 vsz = 0, off[26], w[26], cnt3[26];
    for (int a = 0; a < 21; a++) {
        off[a] = vsz; w[a] = 0; cnt3[a] = 1;
        if (g_vdesc[a] == 1) vsz += direct_size(a, g_vfmt[fmt][a]);
        else if (g_vdesc[a] >= 2) { w[a] = g_vdesc[a] == 2 ? 1 : 2; if (a == 10 && g_vfmt[fmt][a].cnt == 2) cnt3[a] = 3; vsz += w[a] * cnt3[a]; }
    }
    bool ok = vsz && g_vbuf.size() == (size_t)vsz * n;
    { static int dbg = -1; static unsigned nlog; if (dbg < 0) dbg = getenv("GC2PC_VTXDBG") != NULL;
      if ((dbg || nlog < 10) && !ok && nlog++ < 60) { fprintf(stderr, "[vtx] draw %u fmt %u n=%u: expected %u bytes/vertex, got %zu bytes, ended by %s (thread %d, irq %d) (desc", g_bprim, fmt, n, vsz, g_vbuf.size(), g_flush_by ? g_flush_by : g_last_gx, hle_thread_index(), hle_in_irq());   /* T95: which call cut the draw short */
        for (int a = 0; a < 21; a++) if (g_vdesc[a]) fprintf(stderr, " %d:%d/%d,%d", a, g_vdesc[a], g_vfmt[fmt][a].cnt, g_vfmt[fmt][a].type); fprintf(stderr, ")\n"); if (nlog < 4) vtx_ring_dump(); } }
    if (g_trf) {   /* frame trace: the vertex bytes of this draw (positions, colours...) */
        fprintf(g_trf, "  vertices: %u x %u bytes (got %zu):", n, vsz, g_vbuf.size());
        for (size_t k = 0; k < g_vbuf.size() && k < 96; k++) fprintf(g_trf, "%s%02x", k % 4 ? "" : " ", g_vbuf[k]);
        fprintf(g_trf, "\n");
    }
    if (g_trf && ok && n <= 0xffffu) {   /* T99z10 gc2pc_dlbox: where this immediate draw lands on the screen */
        std::vector<uint8_t> fake(3 + g_vbuf.size()); fake[0] = (uint8_t)((g_bprim & 0xf8u) | fmt); fake[1] = (uint8_t)(n >> 8); fake[2] = (uint8_t)n;
        memcpy(fake.data() + 3, g_vbuf.data(), g_vbuf.size()); dl_trace_boxes(fake.data(), (u32)fake.size());
    }
    /* T64: while a display list is being recorded, the arrays are not written into it.  On the console a list only holds the
     * indices; the arrays are the ones set when the list is called (HLE(GXCallDisplayList) hands them over then).  A list
     * that carried an array command pointed the renderer at a per-frame copy of the array as it was when recorded: every
     * later call drew that stale copy instead of the game's current vertices, and once the copy was freed (3 frames later)
     * the renderer read freed memory (NFL Blitz 2003 / Tiger Woods PGA Tour 2005 crashes in the renderer's vertex upload). */
    if (ok && !g_in_dl) cornerclear_begin(g_vbuf.data(), n, vsz, fmt);   /* T99z7 */
    else g_cc_open = 0;
    if (ok && !g_in_dl) fs_fill_begin(g_vbuf.data(), n, vsz, fmt);
    if (ok && !g_in_dl) fullpic_note(g_vbuf.data(), n, vsz, fmt);   /* T99z91 gc2pc_pillarblack */   /* T75: before the indices below are rebased to the copied span */
    if (g_in_dl) for (int a = 9; a < 21; a++) if (g_vdesc[a] >= 2) g_dl_recmask |= 1u << a;
    for (int a = 9; a < 21 && !g_in_dl; a++) {
        if (g_vdesc[a] < 2) continue;
        if (!ok || !g_arr[a].addr) { forward_guest_array(a); continue; }
        u32 mx = 0, mn = 0xffffffffu;
        for (u32 v = 0; v < n; v++) for (u32 k = 0; k < cnt3[a]; k++) {
            const uint8_t* p = &g_vbuf[(size_t)v * vsz + off[a] + k * w[a]];
            u32 idx = w[a] == 1 ? p[0] : ((u32)p[0] << 8) | p[1]; if (idx > mx) mx = idx; if (idx < mn) mn = idx;
        }
        u32 stride = g_arr[a].stride ? g_arr[a].stride : 1;
        u32 cap = hle_block_end(g_arr[a].addr);
        /* Only the span of the array this draw reads is copied (indices rebased to it): the whole prefix up to the highest index was copied
         * for every draw, so a skinned mesh of many draws out of one big pool copied the pool again and again (Fairly OddParents: 100 MB of
         * staging per frame, "staging buffer overflow ... draw dropped", then a renderer reader overrun).  GC2PC_NO_ARRSPAN=1 restores the old copy. */
        static int nospan = -1; if (nospan < 0) { const char* e = getenv("GC2PC_NO_ARRSPAN"); nospan = e && *e == '1'; }
        if (nospan || g_arr[a].stride == 0 || mn == 0xffffffffu || (u64)mn * stride >= cap) mn = 0;
        if (mn) for (u32 v = 0; v < n; v++) for (u32 k = 0; k < cnt3[a]; k++) {
            uint8_t* p = &g_vbuf[(size_t)v * vsz + off[a] + k * w[a]];
            if (w[a] == 1) p[0] = (uint8_t)(p[0] - mn); else { u32 idx = (((u32)p[0] << 8) | p[1]) - mn; p[0] = (uint8_t)(idx >> 8); p[1] = (uint8_t)idx; }
        }
        if (mn) { static unsigned nl; if (nl++ < 3) fprintf(stderr, "[gx] array %d: draw reads indices %u..%u only; copying that span instead of the prefix\n", a, mn, mx); }
        const u32 base_addr = g_arr[a].addr + mn * stride, base_cap = cap - mn * stride;
        u32 need = (mx - mn + 1) * stride; if (need > base_cap) need = base_cap;
        u32 h = 2166136261u; const uint8_t* src = (const uint8_t*)gptr(base_addr);
        for (u32 i = 0; i < need; i += 4) { u32 x = 0; memcpy(&x, src + i, need - i >= 4 ? 4 : need - i); h = (h ^ x) * 16777619u; }
        ArrFwd& f = g_fwd[a];
        if (f.valid && f.snap && f.addr == base_addr && f.size == need && f.stride == stride && f.hash == h) continue;
        auto& gen = g_snap[g_snap_gen % 3]; gen.emplace_back(src, src + need);
        GXSetArray((GXAttr)a, gen.back().data(), need, (u8)stride, false);
        f = {base_addr, need, stride, h, true, true}; g_stat_snaps++; g_stat_snapbytes += need;
    }
    /* The bytes go to the renderer as written, as on the console: vertex data and any commands written after it are one
     * stream.  (T63b dropped a draw whose bytes were not whole vertices; NBA Street V3 writes a 0-vertex draw followed by
     * ordinary commands, and dropping those broke its stream at the first frame.  Damaged streams are now caught in the
     * renderer instead: CMakeLists.txt gc2pc_xfoverrun.) */
    const u32 nd = n;
    GXBegin((GXPrimitive)g_bprim, (GXVtxFmt)g_bfmt, (u16)nd);
#ifndef TTYD_MOCK_GX
    if (!g_vbuf.empty()) aurora::gx::fifo::write_data(g_vbuf.data(), (uint32_t)g_vbuf.size());   /* T99z48: one copy (was a call per byte) */
#endif
    g_vbuf.clear();
    GXEnd();
    g_flush_by = nullptr;
}
static void copy_sweep();   /* drop EFB copies whose memory now holds other data (HLE(memcpy) section) */
extern "C" unsigned gc2pc_frame_no = 1;   /* frames handed to the renderer */
/* Version of the guest memory behind a texture the game set by raw register writes (CMakeLists "gc2pc_rawtex"): it changes
 * when the game flushed (DCFlushRange/DCStoreRange, DMA) part of that memory since the last call, and every 120 frames as
 * a safety net.  Re-hashing every raw texture every frame cost Super Mario Sunshine most of its frame rate. */
static bool flushed_since(u64 seq, u32 lo, u32 hi);
extern "C" unsigned gc2pc_raw_version(const void* p, unsigned bytes) {
    struct V { u64 seq; unsigned ver; unsigned frame; };
    static std::unordered_map<const void*, V> m;
    if (m.size() > 65536) m.clear();
    auto it = m.find(p);
    const u32 lo = (u32)((const uint8_t*)p - (const uint8_t*)MP(0x80000000u)) & 0x03ffffffu, hi = lo + bytes;
    if (it == m.end()) { m[p] = {g_flush_seq, 1, gc2pc_frame_no}; return 1; }
    V& v = it->second;
    if (flushed_since(v.seq, lo, hi) || gc2pc_frame_no - v.frame >= 120) { v.ver++; v.frame = gc2pc_frame_no; }
    v.seq = g_flush_seq;
    return v.ver;
}
extern "C" void gx_snap_next_frame() {
    gc2pc_frame_no++;
    tlut_refill();
    copy_sweep();
    static unsigned fr; if (++fr % 600 == 0) fprintf(stderr, "[tex] snapshot=%d recheck=%d: %u texture refreshes, %u snapshots in the last 600 frames\n", g_tex_snapshot, g_tex_recheck, g_stat_texrefresh, g_stat_texsnap), g_stat_texrefresh = g_stat_texsnap = 0; g_snap_gen++; g_snap[(g_snap_gen + 1) % 3].clear(); g_tex_dead[(g_snap_gen + 1) % 3].clear(); g_tlut_dead[(g_snap_gen + 1) % 3].clear(); for (auto& f : g_fwd) f.valid = false; }
static void dbg_force(void) {   /* GC2PC_DBG_FORCE=noblend,noalpha,noz,nocull,tex (diagnostics): override state at every draw */
#ifndef TTYD_MOCK_GX
    static const char* e = getenv("GC2PC_DBG_FORCE"); if (!e) return;
    if (strstr(e, "noblend")) GXSetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
    if (strstr(e, "noalpha")) GXSetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
    if (strstr(e, "noz")) GXSetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
    if (strstr(e, "nocull")) GXSetCullMode(GX_CULL_NONE);
    if (strstr(e, "chan1")) { GXSetNumChans(1); GXSetChanCtrl(GX_COLOR0A0, GX_FALSE, GX_SRC_REG, GX_SRC_REG, 0, GX_DF_NONE, GX_AF_NONE); }
    if (strstr(e, "mtx")) { float m[12] = {1,0,0,0, 0,1,0,0, 0,0,1,-100}; GXLoadPosMtxImm(m, GX_PNMTX0); GXSetCurrentMtx(GX_PNMTX0); }
    if (strstr(e, "vp")) { GXSetViewport(0, 0, 640, 480, 0, 1); GXSetScissor(0, 0, 640, 480); GXSetScissorBoxOffset(0, 0); GXSetColorUpdate(GX_TRUE); GXSetAlphaUpdate(GX_TRUE); GXSetDstAlpha(GX_FALSE, 0); GXSetClipMode(GX_CLIP_DISABLE); }
    if (strstr(e, "tex0")) { GXSetNumTexGens(0); GXSetNumIndStages(0); }
    if (strstr(e, "white")) { GXSetNumTevStages(1); GXSetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD_NULL, GX_TEXMAP_NULL, GX_COLOR_NULL);
        GXSetTevColor(GX_TEVREG2, GXColor{255, 0, 0, 255}); GXSetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_C2); GXSetTevAlphaIn(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO);
        GXSetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV); }
#endif
}
/* T96 (trial): GXBegin with 0 vertices is a complete (empty) draw on the console: the SDK writes the opcode and a count of 0, and
 * the GPU's next byte is a new command.  NBA Street V3 calls GXBegin(GX_TRIANGLES, 0, 0) only to flush its state, then writes its
 * own draw header and indices (802472d0).  The host kept such a draw "open" and gathered everything written after it until the next
 * GX call, then sent it as one block, outside the FIFO journal's order and after any raw display-list calls the game made in
 * between: the renderer got float vertices without their header and read them as commands (unknown opcode 0xFF, display-list calls
 * to 04000042), and the game hung on its 4th frame.  The empty draw is now sent at once, with the arrays the game's own draw will
 * read, and what follows goes on as ordinary commands.  GC2PC_NO_EMPTYBEGIN=1 = old. */
HLE(GXBegin) { vtx_ring("Begin", ARG(1), ARG(2), c->lr); g_stat_draws++; gx_pre();
    if (g_in_begin) { g_flush_by = "a draw begun on another thread or interrupt level"; gx_flush_begin(); }   /* T99w: a draw left open by another context finishes first */
    g_begin_irq = hle_in_irq(); g_begin_thr = hle_thread_index(); g_ended_by_size = 0;
    proj_sync(); dbg_force(); ztex_apply(); blitclamp_apply(); g_bprim = ARG(0); g_bfmt = ARG(1); g_bn = (u16)ARG(2); g_vbuf.clear(); g_in_begin = true; g_bexpect = (size_t)begin_vsz() * g_bn;
    static int eb = -1; if (eb < 0) eb = getenv("GC2PC_NO_EMPTYBEGIN") == NULL;
    if (eb && g_bn == 0 && !g_in_dl) {
        { static unsigned nl; if (nl++ < 3) fprintf(stderr, "[gx] T96: GXBegin with 0 vertices (lr %08x) sent as an empty draw; what the game writes next goes on as commands\n", c->lr); }
        g_in_begin = false; g_bexpect = 0;
        for (int a = 9; a < 21; a++) if (g_vdesc[a] >= 2) forward_guest_array(a);
        GXBegin((GXPrimitive)g_bprim, (GXVtxFmt)g_bfmt, 0); GXEnd();
    } }
extern "C" u32 hle_block_end(u32 addr);   /* size helper from os.c: bytes from addr to end of its heap block */
/* T99: GXSetArray while a display list is being recorded.  On the console it writes the CP array registers (0xA0 + n: the array's
 * physical address, 0xB0 + n: its stride) into the list, so every call of that list draws from the arrays it was recorded with.
 * Here it only changed the host's record and nothing went into the list, so a list drew from whatever arrays were set when it
 * was called.  Tiger Woods PGA Tour 2005 records each piece of the course into its own list with its own position / colour /
 * texture arrays: every piece was drawn from the last arrays set (a 10-vertex 2D quad), the course a fan of huge triangles.
 * Now the two register writes go into the list (the renderer maps such raw array registers onto game memory: CMake block
 * gc2pc_arraybase), and after any list holding them is called the host's arrays are handed over again before the next draw
 * (the list changed the renderer's arrays, as it changes the GPU's on the console).  GC2PC_NO_DLARRAY=1 = old. */
static u32 g_dl_arrset_any = 0;   /* attributes some recorded list sets its own array for */
static int dlarray_on() { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_DLARRAY") == NULL; return t; }
HLE(GXSetArray) {
    gx_pre(); u32 a = ARG(0); if (a == 25 && nbt_on()) a = 10;   /* gc2pc_nbtarray */ if (a < 26) { g_arr[a].addr = ARG(1); g_arr[a].stride = ARG(2) & 0xff; if (!g_in_dl) g_dl_arrowned &= ~(1u << a); }
#ifndef TTYD_MOCK_GX
    if (g_in_dl && a >= 9 && a <= 20 && ARG(1) && dlarray_on()) {
        const u32 idx = a - 9;
        aurora::gx::fifo::write_u8(0x08); aurora::gx::fifo::write_u8((uint8_t)(0xa0 + idx)); aurora::gx::fifo::write_u32(ARG(1) & 0x03ffffffu);
        aurora::gx::fifo::write_u8(0x08); aurora::gx::fifo::write_u8((uint8_t)(0xb0 + idx)); aurora::gx::fifo::write_u32(ARG(2) & 0xffu);
        g_dl_arrset_any |= 1u << a; g_dl_set_cur |= 1u << a;
        static unsigned nl; if (nl++ == 0) fprintf(stderr, "[gx] T99: GXSetArray(%u, %08x) while recording a display list: written into the list, as on the console\n", a, ARG(1));
    }
#endif
    /* matrix / light arrays (GX_POS_MTX_ARRAY..GX_LIGHT_ARRAY) are read by indexed XF loads (GXLoadPosMtxIndx,
     * GXLoadLightObjIndx ...) on the GPU side, so the renderer needs the guest array itself, not a per-draw snapshot */
    if (a >= 21 && a <= 24 && ARG(1)) {
        u32 sz = hle_block_end(ARG(1)); if (!sz || sz > 0x400000u) sz = 0x400000u;
        GXSetArray((GXAttr)a, gptr(ARG(1)), sz, (u8)(ARG(2) & 0xff), false);
    }
}
HLE(GXSetVtxAttrFmtv) {
    gx_pre(); u32 l = ARG(1);
    for (; LD32(l) != (u32)GX_VA_NULL; l += 16) { if (ARG(0) < 8 && LD32(l) < 26) { g_vfmt[ARG(0)][LD32(l)].cnt = (u8)LD32(l + 4); g_vfmt[ARG(0)][LD32(l)].type = (u8)LD32(l + 8); g_vfmt[ARG(0)][LD32(l)].frac = LD8(l + 12); if (LD32(l) == 25 && nbt_on()) g_vfmt[ARG(0)][10] = g_vfmt[ARG(0)][25]; } } for (l = ARG(1); LD32(l) != (u32)GX_VA_NULL; l += 16) GXSetVtxAttrFmt((GXVtxFmt)ARG(0), (GXAttr)LD32(l), (GXCompCnt)LD32(l + 4), (GXCompType)LD32(l + 8), LD8(l + 12));
}
HLE(GXSetCopyFilter) {  /* aa, sample_pattern*, vf, vfilter* */
    gx_pre(); GXSetCopyFilter((GXBool)ARG(0), (u8(*)[2])gptr(ARG(1)), (GXBool)ARG(2), (u8*)gptr(ARG(3)));
}
/* The display copy parameters.  Aurora ignores GXSetDispCopySrc/Dst/YScale (it presents the whole EFB); record them (diagnostics
 * GC2PC_DISPLOG). */
static u32 g_dsp_src[4], g_dsp_dst[2]; static float g_dsp_yscale = 1.0f; static bool g_dsp_dst_set = false;
static bool g_onepass_on = false;   /* T99z61: gc2pc_onepass made the program's two-pass mode one pass (see HLE(VIConfigure), HLE(GXCopyDisp)) */
static u32 g_pm_minrow = 0; static bool g_pm_held = false; static void pm_scissor_apply();   /* T99z62 gc2pc_passmerge (HLE(GXCopyDisp)) */   /* T99j: the game called GXSetDispCopyDst */
static void disp_src_apply(u32 w, u32 h);   /* a game that never calls VIConfigure (writes the VI registers itself: Tony Hawk's Pro Skater 3) */
HLE(GXSetDispCopySrc) { static int lg = -1; if (lg < 0) lg = getenv("GC2PC_DISPLOG") != NULL; for (int i = 0; i < 4; i++) g_dsp_src[i] = ARG(i) & 0xffff;
    if (lg) fprintf(stderr, "[disp] GXSetDispCopySrc(%u, %u, %u, %u) lr=%08x\n", g_dsp_src[0], g_dsp_src[1], g_dsp_src[2], g_dsp_src[3], c->lr);
    disp_src_apply(g_dsp_src[2], g_dsp_src[3]); }
HLE(GXSetDispCopyDst) { static int lg = -1; if (lg < 0) lg = getenv("GC2PC_DISPLOG") != NULL; g_dsp_dst[0] = ARG(0) & 0xffff; g_dsp_dst[1] = ARG(1) & 0xffff; g_dsp_dst_set = true;
    if (lg) fprintf(stderr, "[disp] GXSetDispCopyDst(%u, %u) lr=%08x\n", g_dsp_dst[0], g_dsp_dst[1], c->lr); }
/* T95: GXSetDispCopyYScale returns the number of XFB lines the display copy will write, computed as the SDK does
 * (__GXGetNumXfbLines on the copy source height with the 9-bit scale 256/vscale).  It returned 0 (Aurora's stub; an older
 * version here computed it with the scale inverted).  Games use the answer as their screen height: Digimon World 4 clamps
 * its scissor to it (800f9134: height = min(viewport, lines - top), at least 1), so with 0 every draw was cut to the top
 * line - a black screen with "a small long line at the top".  Aurora's GXGetYScaleFactor already follows the SDK, so the
 * pair is now consistent, as on the console.  GC2PC_YSCALE_ZERO=1: return 0 as before. */
static u32 sdk_num_xfb_lines(u32 ht, u32 scale) {
    if (!ht || !scale) return 0;
    u32 real = (ht - 1) * 0x100u / scale + 1, s = scale;
    if (s > 0x80 && s < 0x100) { while (!(s % 2)) s /= 2; if (ht % s == 0) real++; }
    return real > 0x400 ? 0x400 : real;
}
HLE(GXSetDispCopyYScale) { static int lg = -1; if (lg < 0) lg = getenv("GC2PC_DISPLOG") != NULL; g_dsp_yscale = (float)FARG(0);
    static int zero = -1; if (zero < 0) zero = getenv("GC2PC_YSCALE_ZERO") != NULL;
    const u32 sc = g_dsp_yscale > 0.0f ? ((u32)(256.0f / g_dsp_yscale) & 0x1ffu) : 0;
    const u32 ht = g_dsp_src[3] ? g_dsp_src[3] : (g_efb_h ? g_efb_h : 480u);
    const u32 r = sdk_num_xfb_lines(ht, sc);
    if (lg) fprintf(stderr, "[disp] GXSetDispCopyYScale(%g) -> xfb lines %u (src ht %u) lr=%08x\n", g_dsp_yscale, r, ht, c->lr);
    { static unsigned nl; if (!zero && nl++ < 3) fprintf(stderr, "[gx] T95: GXSetDispCopyYScale(%g) returns %u XFB lines (copy source height %u)\n", g_dsp_yscale, r, ht); }
    RET(zero ? 0 : r); }
static u32 g_cpy_src[4], g_cpy_dst[4];   /* last GXSetTexCopySrc / GXSetTexCopyDst, for the [copy] log */
static void copysrc_apply(u16 l, u16 t, u16 w, u16 h) {
    g_cpy_src[0] = l; g_cpy_src[1] = t; g_cpy_src[2] = w; g_cpy_src[3] = h;   /* the game's own coordinates */
    if (g_scr_on && t >= g_scr_y0) { t = (u16)(t - g_scr_y0); if ((u32)t + h > g_scr_h) h = (u16)(t < g_scr_h ? g_scr_h - t : 1); }   /* rows of the offscreen scratch buffer */
    GXSetTexCopySrc(l, t, w, h);
}
HLE(GXSetTexCopySrc) { gx_pre(); copysrc_apply((u16)ARG(0), (u16)ARG(1), (u16)ARG(2), (u16)ARG(3)); }
extern "C" void hle_vi_frame_ready(void);
/* GC2PC_SHOT="300,600": write the EFB as the game showed it on those display copies to shot_<n>.ppm (diagnostics:
 * the image is read back through a texture copy of the whole EFB, so it is what the game drew, before upscaling). */
#ifndef TTYD_MOCK_GX
#include <dolphin/gx/GXAurora.h>
#endif
extern "C" volatile long g_heartbeat;   /* presented frames (platform_aurora.cpp) */
static void shot_poll() {
#ifdef TTYD_MOCK_GX
    return;
#else
    static AuroraReadbackStream st; static unsigned pending[8], pw[8], ph[8]; static int npend; static unsigned char* buf;
    static const char* env = getenv("GC2PC_SHOT"); static unsigned nshot;
    static int f12_was = 0; bool f12 = false;   /* F12 (frame trace) also saves the picture */
    if (g_gx_trace && !f12_was) f12 = true; f12_was = g_gx_trace != 0;
    if (!env && !f12 && !npend) return;
    if (!st) { st = AuroraReadbackCreateStream(); buf = (unsigned char*)malloc(640 * 528 * 4); }
    if ((unsigned)g_heartbeat == nshot) return; nshot = (unsigned)g_heartbeat;   /* presented-frame number, as GC2PC_PRESS */
    for (int i = 0; i < npend; ) {
        const u32 W = pw[i], H = ph[i]; AuroraReadbackDest d = {pending[i], buf, W * H * 4u, GX_FALSE};
        bool got = AuroraReadbackGet(st, &d, 1); if (getenv("GC2PC_SHOTDBG")) { static unsigned q; if (q++ < 30) fprintf(stderr, "[shotpre] get %u -> %d found=%d\n", pending[i], (int)got, (int)d.found); }
        if (got && d.found) {
            char nm[64]; snprintf(nm, sizeof nm, "shot_%u.ppm", pending[i]); FILE* f = fopen(nm, "wb");
            unsigned shot_nz = 0; if (f) { fprintf(f, "P6\n%u %u\n255\n", W, H);
                for (u32 y = 0; y < H; y++) for (u32 x = 0; x < W; x++) {   /* RGBA8: 4x4 tiles, 32 bytes AR then 32 bytes GB */
                    const unsigned char* t = buf + ((y / 4) * ((W + 3) / 4) + x / 4) * 64; int o = ((y & 3) * 4 + (x & 3)) * 2;
                    unsigned char px[3] = {t[o + 1], t[32 + o], t[32 + o + 1]}; shot_nz |= px[0] | px[1] | px[2]; fwrite(px, 1, 3, f); }   /* gc2pc_shotnote */
                fclose(f); fprintf(stderr, "[shot] wrote %s\n", nm);
                { if (!shot_nz) fprintf(stderr, "[shot] %s is all black. With msaa=4 in the .ini the capture can read back empty: set msaa=1 for screenshots.\n", nm); } }
            --npend; pending[i] = pending[npend]; pw[i] = pw[npend]; ph[i] = ph[npend];
        } else i++;
    }
    char f12buf[16]; if (f12) snprintf(f12buf, sizeof f12buf, "%u", nshot);
    for (const char* p = f12 ? f12buf : env ? env : ""; *p; ) { unsigned v = (unsigned)strtoul(p, (char**)&p, 10); if (!v) break; while (*p == ',') p++;
        if (v == nshot) { static const char* dm = getenv("GC2PC_DUMPMEM");   /* diagnostics: GC2PC_DUMPMEM=80e29a20:4b000,804ff940:40 writes those guest memory ranges (hex address:length) with each shot, as mem_<addr>_<frame>.bin */
            for (const char* q = dm ? dm : ""; *q; ) { char* en; unsigned long a = strtoul(q, &en, 16); if (*en != ':') break; unsigned long n = strtoul(en + 1, &en, 16); if (a >= 0x80000000ul && n && (a & 0x03fffffful) + n <= (unsigned long)ram_end()) { char nm[64]; snprintf(nm, sizeof nm, "mem_%lx_%u.bin", a, v); if (FILE* f = fopen(nm, "wb")) { fwrite(gptr((u32)a), 1, n, f); fclose(f); } } if (*en == ',') en++; q = en; } }
        if (v == nshot && npend < 8) {
            GXSetTexCopySrc(0, 0, (u16)g_efb_w, (u16)g_efb_h); GXSetTexCopyDst((u16)g_efb_w, (u16)g_efb_h, GX_TF_RGBA8, GX_FALSE);
            GXCopyTex(buf, GX_FALSE);
            AuroraReadbackCopySrc s = {v, buf}; bool cap_ok = AuroraReadbackCaptureCopies(st, &s, 1); if (getenv("GC2PC_SHOTDBG")) fprintf(stderr, "[shotpre] capture %u -> %d\n", v, (int)cap_ok); if (cap_ok) { pw[npend] = g_efb_w; ph[npend] = g_efb_h; pending[npend++] = v; } else fprintf(stderr, "[shot] readback unavailable\n");
            GXSetTexCopySrc((u16)g_cpy_src[0], (u16)g_cpy_src[1], (u16)g_cpy_src[2], (u16)g_cpy_src[3]);
            GXSetTexCopyDst((u16)g_cpy_dst[0], (u16)g_cpy_dst[1], (GXTexFmt)g_cpy_dst[2], (GXBool)g_cpy_dst[3]);
        } }
#endif
}
/* T94: EFB peeks.  GXPeekZ / GXPeekARGB were stubs that always answered "far" / 0 (extra.c, here), so a game that asks the depth buffer
 * whether the sun or a light is hidden (lens flare, sun glare, light-shaft fades) always saw it visible: the flare shone through walls.
 * Aurora reads single EFB pixels back asynchronously (AuroraReadbackCapturePeeks / AuroraReadbackGet, a few frames late).  So a peek
 * answers with the newest value Aurora has delivered for that point and asks for a fresh one; the first answers (and any point with no
 * result yet) are the old fixed values.  The requests of a frame are sent together just before its display copy (the finished depth
 * buffer / picture), one capture for depth and one for colour (a stream keeps only its latest capture).  If Aurora refuses (MSAA on, or
 * the GPU cannot read back) three times, peeks fall back to the old values for good.  Widescreen: the game's x is in 4:3 picture
 * coordinates, the 3D scene is squeezed about the centre by g_gx_xscale, so x is mapped the same way (UNVERIFIED - see the log lines).
 * GC2PC_NO_PEEK=1 restores the old answers. */
#include <mutex>
namespace {
struct PeekSys {
    std::mutex mu; std::unordered_map<unsigned long long, u32> val;   /* key -> newest value delivered */
    std::vector<unsigned long long> want; std::unordered_set<unsigned long long> wantset;   /* asked for since the last flush */
    std::vector<unsigned long long> known[2];   /* keys a capture was sent for (results may arrive) */
    bool off = false; unsigned fails = 0, nlog = 0, nsent = 0, ngot = 0;
#ifndef TTYD_MOCK_GX
    AuroraReadbackStream st[2] = {0, 0};
#endif
};
PeekSys g_pk;
}
static bool peek_disabled() { static int o = -1; if (o < 0) o = getenv("GC2PC_NO_PEEK") != NULL; return o != 0; }
static u32 peek_get(int kind, u32 x, u32 y, u32 dflt) {
#ifdef TTYD_MOCK_GX
    (void)kind; (void)x; (void)y; return dflt;
#else
    if (peek_disabled()) return dflt;
    std::lock_guard<std::mutex> lk(g_pk.mu);
    if (g_pk.off) return dflt;
    const unsigned long long key = ((unsigned long long)kind << 32) | ((unsigned long long)(y & 0xffff) << 16) | (x & 0xffff);
    if (g_pk.wantset.size() < 128 && g_pk.wantset.insert(key).second) g_pk.want.push_back(key);
    auto it = g_pk.val.find(key);
    return it != g_pk.val.end() ? it->second : dflt;
#endif
}
static void peek_flush() {   /* once per display copy */
#ifndef TTYD_MOCK_GX
    if (peek_disabled()) return;
    std::lock_guard<std::mutex> lk(g_pk.mu);
    if (g_pk.off) return;
    for (int k = 0; k < 2; k++) {   /* 1. collect what the earlier captures delivered */
        if (!g_pk.st[k] || g_pk.known[k].empty()) continue;
        static u32 res[256]; AuroraReadbackDest d[256]; u32 n = 0;
        for (unsigned long long key : g_pk.known[k]) { if (n >= 256) break; d[n] = AuroraReadbackDest{key, &res[n], 4u, GX_FALSE}; n++; }
        if (AuroraReadbackGet(g_pk.st[k], d, n))
            for (u32 i = 0; i < n; i++) if (d[i].found) { g_pk.val[d[i].key] = res[i]; g_pk.ngot++;
                if (g_pk.nlog < 12) { g_pk.nlog++; fprintf(stderr, "[gx] T94: EFB peek %s (%u,%u) = %08x (frame %ld)\n", k ? "ARGB" : "Z", (unsigned)((d[i].key >> 0) & 0xffff), (unsigned)((d[i].key >> 16) & 0xffff), (unsigned)res[i], (long)g_heartbeat); } }
    }
    /* T99z8 gc2pc_peekgiveup: the renderer accepts a peek capture and only fails it later ("capture failed: EFB readback is
     * unavailable with MSAA"), so the three-refusals rule above never fired: Super Mario Sunshine asked again on every frame
     * (1,474 failed captures in one run).  After 120 display copies with peeks sent and none answered, peeks stop: GXPeekZ /
     * GXPeekARGB keep their fixed answers, as with a refusal.  GC2PC_NO_PEEKGIVEUP=1 = keep asking. */
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_PEEKGIVEUP") != NULL; static unsigned silent;
      if (!off && g_pk.nsent && !g_pk.ngot && ++silent >= 120) { g_pk.off = true; fprintf(stderr, "[gx] T99z8: %u EFB peeks were sent to the renderer and none came back (MSAA on?): GXPeekZ / GXPeekARGB keep their fixed answers\n", g_pk.nsent); return; } }
    for (int k = 0; k < 2; k++) {   /* 2. send this frame's requests */
        AuroraReadbackPeekRequest rq[128]; u32 n = 0;
        for (unsigned long long key : g_pk.want) {
            if (((int)(key >> 32)) != k || n >= 128) continue;
            u32 x = (u32)(key & 0xffff), y = (u32)((key >> 16) & 0xffff), mx = x, my = y;
            if (g_gx_xscale != 1.0f && g_efb_w) { const float c = 0.5f * (float)g_efb_w; const float f = c + ((float)x + 0.5f - c) * g_gx_xscale; mx = f < 0.f ? 0u : (u32)f; }
            if (mx >= g_efb_w) mx = g_efb_w - 1; if (my >= g_efb_h) my = g_efb_h - 1;
            rq[n++] = AuroraReadbackPeekRequest{key, k ? AURORA_READBACK_PEEK_ARGB : AURORA_READBACK_PEEK_Z, (u16)mx, (u16)my};
        }
        if (!n) continue;
        if (!g_pk.st[k]) g_pk.st[k] = AuroraReadbackCreateStream();
        if (AuroraReadbackCapturePeeks(g_pk.st[k], rq, n)) {
            g_pk.nsent += n;
            for (u32 i = 0; i < n; i++) { auto& kn = g_pk.known[k]; bool have = false; for (auto q : kn) if (q == rq[i].key) { have = true; break; }
                if (!have) { if (kn.size() >= 256) { kn.clear(); g_pk.val.clear(); } kn.push_back(rq[i].key); } }
            if (g_pk.nlog < 12 && g_pk.nsent == n) { g_pk.nlog++; fprintf(stderr, "[gx] T94: EFB peeks are asked for from the renderer (%u %s peek(s), first at game (%u,%u) -> EFB (%u,%u), xscale %.3f)\n", n, k ? "ARGB" : "Z", (unsigned)(rq[0].key & 0xffff), (unsigned)((rq[0].key >> 16) & 0xffff), (unsigned)rq[0].x, (unsigned)rq[0].y, g_gx_xscale); }
        } else if (++g_pk.fails >= 3) { g_pk.off = true; fprintf(stderr, "[gx] T94: the renderer refuses EFB peeks (MSAA on, or no GPU readback): GXPeekZ / GXPeekARGB keep their old fixed answers\n"); }
    }
    g_pk.want.clear(); g_pk.wantset.clear();
#endif
}
extern "C" void hle_vi_copydisp_done(Ctx* c);
/* The game's own GXCopyDisp (one the tool could not name) writes the copy as raw BP registers; the renderer sees that
 * when it processes the command stream and calls this: the frame is finished, so it is shown at the next retrace. */
extern "C" void gx_publish_stream(void) {
#ifndef TTYD_MOCK_GX
    if (!g_in_begin_fwd() && !hle_fifo_ram_active()) aurora::gx::fifo::publish();   /* gc2pc_bppublish */
#endif
}
/* gc2pc_rawpresent: a game's own (translated) GXCopyDisp.  The renderer used to notice the copy only when its worker thread
 * processed the command, and the frame was then shown at the next retrace or main-thread turn - by which time the game had
 * already issued the clear and first draws of its NEXT frame, so about every fifth frame was presented as that cleared or
 * half-drawn picture (Pokemon XD's logos flickered between the image and black).  Aurora's GXCopyDisp does nothing; the
 * picture shown is whatever the render target holds when the frame is ended.  So the frame has to be ended at the moment the
 * game writes the copy, exactly as the host GXCopyDisp does (hle_vi_copydisp_done).  GC2PC_NO_RAWPRESENT restores the old way. */
extern "C" Ctx* hle_cur_ctx(void);
static std::atomic<int> g_raw_handled{0};
extern "C" void gx_raw_xfb_copy_written(void) {   /* the game thread, in stream order: BP 0x52 with the copy-to-XFB bit */
#ifndef TTYD_MOCK_GX
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_RAWPRESENT") != NULL;
    if (off || g_in_begin_fwd() || hle_fifo_ram_active()) return;
    Ctx* c = hle_cur_ctx(); if (!c) return;
    shot_poll();   /* diagnostics only (GC2PC_SHOT / F12); with GC2PC_SHOTNOCLEAR the copy did not clear the EFB */
    g_raw_handled++; hle_vi_frame_ready(); g_stat_copydisp++;
    hle_vi_copydisp_done(c);
#endif
}
extern "C" void gc2pc_raw_copydisp(int clear) { { static int dump = -1; static unsigned dn, last; if (dump < 0) dump = getenv("GC2PC_FIFODUMP") != NULL; if (dump && dn < 4000) { dn++; fprintf(stderr, "[rawcopy] frame %ld: display copy (clear=%d)\n", (long)g_heartbeat, clear); (void)last; } } if (g_raw_handled.load() > 0) { g_raw_handled--; return; } hle_vi_frame_ready(); g_stat_copydisp++; }
/* GC2PC_SCRATCHTEST=1: every frame, before the display copy, draw a red quad into the rows below the EFB, copy them to a
 * texture, and show that texture as a quad in the top right corner (checks the scratch-row path without a game that uses it). */
static void scr_selftest() {
#ifndef TTYD_MOCK_GX
    static int e = -1; if (e < 0) e = getenv("GC2PC_SCRATCHTEST") != NULL; if (!e) return;
    static void* buf = nullptr; if (!buf) buf =
#ifdef _WIN32
        _aligned_malloc(64 * 64 * 4 * 2, 32);   /* MSVC's C library has no aligned_alloc */
#else
        aligned_alloc(32, 64 * 64 * 4 * 2);
#endif
    { static unsigned n; if (n++ < 3) fprintf(stderr, "[scratch] self-test frame (efb %ux%u)\n", g_efb_w, g_efb_h); }
    const float sh = 48.0f;
    auto ortho = [&](float w, float h) { float m[16] = {2.f/w,0,0,-1, 0,-2.f/h,0,1, 0,0,-1.f/100,-1, 0,0,0,1}; GXSetProjection(m, GX_ORTHOGRAPHIC); g_papplied = -1; g_pkind = 0; };
    float id[12] = {1,0,0,0, 0,1,0,0, 0,0,1,0};
    GXLoadPosMtxImm(id, GX_PNMTX0); GXSetCurrentMtx(GX_PNMTX0); GXSetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE); GXSetCullMode(GX_CULL_NONE);
    GXSetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR); GXSetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
    GXSetNumChans(1); GXSetChanCtrl(GX_COLOR0A0, GX_FALSE, GX_SRC_REG, GX_SRC_REG, 0, GX_DF_NONE, GX_AF_NONE);
    GXSetNumIndStages(0);
    /* 1. scratch pass: viewport and scissor below the EFB, in the game's own coordinates */
    vp_set(0, (f32)g_efb_h, 640, sh, 0, 1); GXSetScissor(0, (u32)((int)g_efb_h - (int)g_scr_y0), 640, (u32)sh);
    ortho(640, sh);
    GXClearVtxDesc(); GXSetVtxDesc(GX_VA_POS, GX_DIRECT); GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
    GXSetNumTexGens(0); GXSetNumTevStages(1); GXSetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD_NULL, GX_TEXMAP_NULL, GX_COLOR_NULL);
    GXSetTevColor(GX_TEVREG2, GXColor{255, 0, 0, 255}); GXSetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_C2); GXSetTevAlphaIn(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO);
    GXSetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
    GXBegin(GX_QUADS, GX_VTXFMT0, 4); GXPosition3f32(0, 0, -10); GXPosition3f32(640, 0, -10); GXPosition3f32(640, sh, -10); GXPosition3f32(0, sh, -10); GXEnd();
    copysrc_apply(0, (u16)g_efb_h, 64, 32); GXSetTexCopyDst(64, 32, GX_TF_RGBA8, GX_FALSE); GXCopyTex(buf, GX_FALSE);
    /* 2. back to the normal EFB: show the copy */
    vp_set(0, 0, (f32)g_efb_w, (f32)g_efb_h, 0, 1); GXSetScissor(0, 0, g_efb_w, g_efb_h);
    ortho((float)g_efb_w, (float)g_efb_h);
    GXTexObj to; GXInitTexObj(&to, buf, 64, 32, GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_FALSE); GXLoadTexObj(&to, GX_TEXMAP0);
    GXSetNumTexGens(1); GXSetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);
    GXSetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR_NULL); GXSetTevOp(GX_TEVSTAGE0, GX_REPLACE);
    GXSetVtxDesc(GX_VA_TEX0, GX_DIRECT); GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
    float x0 = g_efb_w - 200.f, y0 = 20.f;
    GXBegin(GX_QUADS, GX_VTXFMT0, 4); GXPosition3f32(x0, y0, -10); GXTexCoord2f32(0, 0); GXPosition3f32(x0 + 160, y0, -10); GXTexCoord2f32(1, 0);
    GXPosition3f32(x0 + 160, y0 + 80, -10); GXTexCoord2f32(1, 1); GXPosition3f32(x0, y0 + 80, -10); GXTexCoord2f32(0, 1); GXEnd();
    GXSetVtxDesc(GX_VA_TEX0, GX_NONE);
#endif
}
static void dbg_probe() {   /* GC2PC_DBG_FORCE=...probe: a red square drawn with known state just before each display copy */
#ifndef TTYD_MOCK_GX
    static const char* e = getenv("GC2PC_DBG_FORCE"); if (!e || !strstr(e, "probe")) return;
    float m[16] = {2.f/640,0,0,-1, 0,-2.f/480,0,1, 0,0,-1.f/100,-1, 0,0,0,1}; GXSetProjection(m, GX_ORTHOGRAPHIC); g_papplied = -1;
    float id[12] = {1,0,0,0, 0,1,0,0, 0,0,1,0}; GXLoadPosMtxImm(id, GX_PNMTX0); GXSetCurrentMtx(GX_PNMTX0);
    GXClearVtxDesc(); GXSetVtxDesc(GX_VA_POS, GX_DIRECT); GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
    dbg_force(); GXSetNumTexGens(0); GXSetNumTevStages(1);
    GXBegin(GX_QUADS, GX_VTXFMT0, 4);
    GXPosition3f32(100, 100, -10); GXPosition3f32(300, 100, -10); GXPosition3f32(300, 300, -10); GXPosition3f32(100, 300, -10);
    GXEnd();
#endif
}
/* T63: what the console's display copy does to the picture afterwards.  With "clear" it clears only what the colour /
 * depth update switches allow (GXSetColorUpdate / GXSetZMode); without it nothing.  The next frame used to start from a
 * fully cleared picture regardless, so a game that leaves its picture in place between frames and draws only some of
 * them flashed black (Capcom vs. SNK 2: frames with nothing drawn, after a copy with colour updates off).  The renderer
 * now keeps the colour and/or depth of the previous frame in those cases (gc2pc_efb_keep, read by the patched
 * gfx/recording.cpp at the start of each frame).  GC2PC_NO_EFBKEEP=1: always clear, as before. */
static bool g_upd_color = true, g_upd_z = true;
/* T99z91 gc2pc_pillarblack (Call of Duty: Finest Hour at 48:9: white bars beside every movie).  The game clears its screen to white
 * and then covers all of it with the movie, so on the console the white never shows.  At a wide window only the 4:3 middle is
 * covered: the sides kept the clear colour.  A frame whose 2D pictures together cover the whole 4:3 screen and that draws nothing
 * across the sides now gets black sides (the renderer paints them at the start of each frame, gc2pc_sides_black), as a 4:3 picture
 * on a wide screen has.  Frames that leave part of the 4:3 screen to the clear colour keep it on the sides too.
 * GC2PC_NO_PILLARBLACK=1: off. */
extern "C" { int gc2pc_sides_black = 0; }
static float g_fp_xlo = 1e9f, g_fp_xhi = -1e9f, g_fp_ylo = 1e9f, g_fp_yhi = -1e9f;
static int pillarblack_on() { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_PILLARBLACK") == NULL; return on; }
static void fullpic_note(const uint8_t* vb, u32 n, u32 vsz, u32 fmt) {
    if (!pillarblack_on() || g_gx_xscale == 1.0f || !g_pkind || !g_portho || !g_upd_color || !g_vp_full || !n || !vsz || n > 4096) return;
    bool tex = false; for (int i = 0; i < g_ntev && i < 16; i++) if (g_tev_map[i] < 8) tex = true;
    if (!tex) return;
    u8 vd[21]; for (int a = 0; a < 21; a++) vd[a] = g_vdesc[a];
    float xlo = 1e9f, xhi = -1e9f, ylo = 1e9f, yhi = -1e9f;
    for (u32 i = 0; i < n; i++) {
        float x; g_fs_ylo = 1e30f; g_fs_yhi = -1e30f;
        if (!fs_vtx_x(vb + (size_t)i * vsz, fmt, vd, &x) || !(g_fs_ylo == g_fs_ylo) || g_fs_ylo > 1e29f) return;
        xlo = x < xlo ? x : xlo; xhi = x > xhi ? x : xhi; ylo = g_fs_ylo < ylo ? g_fs_ylo : ylo; yhi = g_fs_ylo > yhi ? g_fs_ylo : yhi;
    }
    g_fp_xlo = xlo < g_fp_xlo ? xlo : g_fp_xlo; g_fp_xhi = xhi > g_fp_xhi ? xhi : g_fp_xhi;
    g_fp_ylo = ylo < g_fp_ylo ? ylo : g_fp_ylo; g_fp_yhi = yhi > g_fp_yhi ? yhi : g_fp_yhi;
}
static void fullpic_frame_end(bool drew, bool wide) {   /* at each display copy */
    if (drew) {
        const bool pic = g_fp_xlo <= -0.98f && g_fp_xhi >= 0.98f && g_fp_ylo <= -0.98f && g_fp_yhi >= 0.98f;
        const int want = pillarblack_on() && g_gx_xscale != 1.0f && pic && !wide ? 1 : 0;
        if (want && !gc2pc_sides_black) { static unsigned nl; if (nl++ < 4) fprintf(stderr, "[ws] T99z91 gc2pc_pillarblack: a 4:3 picture covers the whole screen and nothing is drawn beside it: black sides from the next frame\n"); }
        gc2pc_sides_black = want;
    }
    g_fp_xlo = g_fp_ylo = 1e9f; g_fp_xhi = g_fp_yhi = -1e9f;
}
extern "C" int hle_vi_fb_shown(u32 a);
static bool efbkeep_on() { static int on = -1; if (on < 0) { const char* e = getenv("GC2PC_NO_EFBKEEP"); on = !(e && *e == '1'); } return on != 0; }
/* T63: a display copy into memory the VI never shows (hle_vi_fb_shown) is not a frame: Digimon World 4 draws an offscreen
 * texture, then copies the picture into a spare buffer only to clear it, every other frame, and each of those blank
 * copies was presented (black and white flashing).  It is not presented; its clear is done with a texture copy of the
 * whole picture, which clears the same way.  GC2PC_NO_HIDDENCOPY=1: present every display copy, as before. */
static bool hidden_on() { static int on = -1; if (on < 0) { const char* e = getenv("GC2PC_NO_HIDDENCOPY"); on = !(e && *e == '1'); } return on != 0; }
/* T99j: a display copy made after GXSetDispCopyDst(0, ...) writes every line of the picture onto the same zero-length row: it is a
 * way to clear the EFB (with GXSetCopyClear's colour/depth), never a picture the console shows.  Tak and the Power of Juju does this
 * after each frame (80188044..801880c8: GXSetDispCopyDst(0, 0), then GXCopyDisp with clear into a one-line scratch buffer; the VI
 * only ever shows its single XFB, named once at boot, so T63's VI check, which waits for 60 VISetNextFrameBuffer calls, never
 * applied).  Every one of those clears was presented as a frame: a white or black picture with the shadow capture in its corner,
 * every second frame, in the boot logos, menus and gameplay.  Such a copy is not presented; it clears as T63's hidden copies do.
 * GC2PC_NO_CLEARCOPY=1: present it, as before. */
static bool clearcopy_on() { static int on = -1; if (on < 0) { const char* e = getenv("GC2PC_NO_CLEARCOPY"); on = !(e && *e == '1'); } return on != 0; }
static void hidden_copy_clear(bool clear) {
    if (!clear) return;
    static uint8_t s_key[64];   /* the renderer keys copy textures by destination; this one is never sampled */
    u32 w = g_dsp_src[2] ? g_dsp_src[2] : 640, h = g_dsp_src[3] ? g_dsp_src[3] : 480;
    u32 os[4] = {g_cpy_src[0], g_cpy_src[1], g_cpy_src[2], g_cpy_src[3]}, od[4] = {g_cpy_dst[0], g_cpy_dst[1], g_cpy_dst[2], g_cpy_dst[3]};
    copysrc_apply((u16)g_dsp_src[0], (u16)g_dsp_src[1], (u16)w, (u16)h); GXSetTexCopyDst((u16)w, (u16)h, GX_TF_RGBA8, GX_FALSE);   /* T99j: at the copy source's own position */
    GXCopyTex(s_key, GX_TRUE);
    copysrc_apply((u16)os[0], (u16)os[1], (u16)os[2], (u16)os[3]);
    if (od[0] && od[1]) GXSetTexCopyDst((u16)od[0], (u16)od[1], (GXTexFmt)od[2], (GXBool)(od[3] != 0));
}
extern "C" void hle_frec_barrier(int before);
HLE(GXCopyDisp) {
    g_cc_open = 0;   /* T99z7 gc2pc_cornerclear */
    struct VgCopy { ~VgCopy() { if (hle_vgpu()) { hle_vgpu_written(4); hle_vgpu_event(4 /* VG_COPY */, 0); } } } vg_copy;   /* T99p: after the copy (and the journal barrier) */
    /* T65c: a display copy made with the GX call while the CPU records into a FIFO (hle/extra.c): what was recorded is drawn
     * first, then the copy, then recording goes on */
    struct FrecBarrier { FrecBarrier() { hle_frec_barrier(1); } ~FrecBarrier() { hle_frec_barrier(0); } } frec_barrier;
    const u32 dst = ARG(0) & 0x03ffffffu;
    static unsigned s_hidden_run; static bool s_hide_off;   /* 8 hidden copies in a row: the game shows its frames some other way; stop hiding for good */
    if (!s_hide_off && s_hidden_run >= 8) { s_hide_off = true; fprintf(stderr, "[vi] display copies go to buffers the VI does not name: presenting every copy\n"); }
    if (clearcopy_on() && g_dsp_dst_set && g_dsp_dst[0] == 0) {   /* T99j */
        static unsigned n; if (n++ < 4) fprintf(stderr, "[vi] T99j: GXCopyDisp to %08x with a destination width of 0 (a copy that only clears the picture): not presented (clear=%u)\n", ARG(0), ARG(1) & 0xff);
        g_pass_wide = false; rtt_end_pass(true); scr_close(); g_stat_copydisp++; gx_pre(); hidden_copy_clear((ARG(1) & 0xff) != 0); return;
    }
    if (hidden_on() && !s_hide_off && !hle_vi_fb_shown(dst)) {
        s_hidden_run++;
        static unsigned n; if (n++ < 4) fprintf(stderr, "[vi] GXCopyDisp to %08x, a buffer the VI never shows: not presented (clear=%u)\n", ARG(0), ARG(1) & 0xff);
        g_pass_wide = false; rtt_end_pass(true); scr_close(); g_stat_copydisp++; gx_pre(); hidden_copy_clear((ARG(1) & 0xff) != 0); return;
    }
    /* T99z61 gc2pc_secondpass (launcher only, with gc2pc_onepass): the GameCube menu still draws each frame twice after its mode was made
     * one pass.  It copies the whole picture (source from line 0), then draws its "bottom half" pass and copies lines 2..448 below it,
     * then copies 2 lines into a scratch buffer to clear.  Each of those copies was shown as a frame and waited for its own retrace:
     * the menu ran at 30 frames a second and flashed between the picture and the empty second pass (worst in the opening animation and
     * the Game Start screen, where the second pass is black).  A display copy that does not start at line 0 or covers less than half of
     * the EFB is not shown; it only clears, as the console's copy does.  GC2PC_NO_SECONDPASS=1: show them all, as before. */
    /* T99z62 gc2pc_passmerge (launcher only, with gc2pc_onepass).  The menu's two passes are not the same picture twice: the first
     * pass draws what lies in the top half of the screen, the second what lies in the bottom half (things that cross the middle are
     * drawn in both).  T99z61 showed only the first pass, so everything that sits in the bottom half alone was missing: the time on
     * the Calendar screen, the lower line of "Press START" on Game Play.  Now the first pass's copy is held (not shown), the bottom
     * half of the picture is cleared, and the second pass draws only into the bottom half; its copy then shows the whole picture:
     * top half from the first pass, bottom half from the second, as the console's two copies fill one frame.  If a frame has no
     * second pass, its first copy is shown as before.  GC2PC_NO_PASSMERGE=1: T99z61 (the second pass is dropped). */
    if (g_onepass_on) {
        static int off = -1; if (off < 0) off = getenv("GC2PC_NO_PASSMERGE") != NULL || getenv("GC2PC_NO_SECONDPASS") != NULL;
        const u32 h = g_dsp_src[3] ? g_dsp_src[3] : g_efb_h, w = g_dsp_src[2] ? g_dsp_src[2] : g_efb_w;
        const bool whole = g_dsp_src[1] == 0 && 2u * h >= g_efb_h, second = g_dsp_src[1] != 0 && 2u * h >= g_efb_h;
        if (!off && whole && !g_pm_held) {   /* the first pass: held */
            static unsigned n; if (n++ < 1) fprintf(stderr, "[vi] T99z62: the menu draws each frame in two halves: the first is kept, the second fills the bottom half\n");
            g_pass_wide = false; scr_close(); g_stat_copydisp++; gx_pre();
            const u32 split = g_efb_h / 2, sv[4] = {g_dsp_src[0], g_dsp_src[1], g_dsp_src[2], g_dsp_src[3]};
            g_dsp_src[0] = 0; g_dsp_src[1] = split; g_dsp_src[2] = w; g_dsp_src[3] = g_efb_h - split;
            hidden_copy_clear((ARG(1) & 0xff) != 0);   /* the bottom half only */
            for (int i = 0; i < 4; i++) g_dsp_src[i] = sv[i];
            g_pm_held = true; g_pm_minrow = split; pm_scissor_apply();
            return;
        }
        if (g_pm_held) {   /* the second pass (or a frame without one): the whole picture is shown */
            g_pm_held = false; g_pm_minrow = 0; pm_scissor_apply();
            if (!off && second) { g_dsp_src[3] = g_efb_h; g_dsp_src[1] = 0; g_dsp_src[0] = 0; }
        }
    }
    if (g_onepass_on) {
        static int off = -1; if (off < 0) off = getenv("GC2PC_NO_SECONDPASS") != NULL;
        if (!off && (g_dsp_src[1] != 0 || (g_dsp_src[3] && 2u * g_dsp_src[3] < g_efb_h))) {
            static unsigned n; if (n++ < 2) fprintf(stderr, "[vi] T99z61: the menu's second-pass copy (lines %u..%u to %08x) only clears, it is not a frame\n", g_dsp_src[1], g_dsp_src[1] + g_dsp_src[3], ARG(0));
            g_pass_wide = false; rtt_end_pass(true); scr_close(); g_stat_copydisp++; gx_pre(); hidden_copy_clear((ARG(1) & 0xff) != 0); return;
        }
    }
    s_hidden_run = 0;
    /* T99z6 gc2pc_zclearcopy: a display copy made while colour updates are off.  On the console the copy's clear then leaves the picture
     * in the EFB (only depth is cleared).  Two kinds of game do this.  Capcom vs. SNK 2 clears depth three times a frame (f_8001f91c:
     * GXSetColorUpdate(0), GXSetAlphaUpdate(0), GXCopyDisp(xfb, clear), colour back on), draws on and copies the frame for real
     * (f_8001102c) before it flips; each of those copies was presented as a frame and waited for its own retrace: four presents per
     * game frame (logic at a quarter of the speed, pad read 7-8 times per 30 frames) and the half-drawn pictures flashed.  Other games
     * (G5TE69, GJUE78, GWMP8P) turn colour updates off only so the frame's one copy does not wipe the picture: that copy IS the frame
     * and the game flips (VIFlush / VISetNextFrameBuffer / VIWaitForRetrace) right after it.  So each call site is learned: a colour-off
     * copy followed by another copy to the same buffer before the game flips counts as a mid-frame clear, one followed by a flip as a
     * frame.  From a site with at least 2 clears and more than 8 times as many clears as frames, a colour-off copy is not presented; it
     * clears as T63's hidden copies do (the renderer honours the update switches).  After 16 such copies in a row with no other copy the
     * rule is switched off and every copy is presented again.  GC2PC_NO_ZCLEARCOPY=1: present them all, as before. */
    {
        static int zoff = -1; static unsigned zrun, zflips; static u32 zpend, zdst;
        struct ZSite { u32 lr; unsigned clr, frm; bool said; }; static ZSite zs[16]; static int nzs;
        if (zoff < 0) zoff = getenv("GC2PC_NO_ZCLEARCOPY") != NULL;
        auto site = [&](u32 lr) -> ZSite* { for (int i = 0; i < nzs; i++) if (zs[i].lr == lr) return &zs[i];
                                             if (nzs < 16) { zs[nzs] = {lr, 0, 0, false}; return &zs[nzs++]; } return nullptr; };
        if (!zoff && zpend) {   /* what followed the last colour-off copy: a flip (a frame) or this copy into the same buffer (a clear) */
            ZSite* p = site(zpend);
            if (p) {
                if (g_vi_game_flips != zflips) { if (!p->frm++) fprintf(stderr, "[vi] T99z6: the display copy with colour updates off from %08x is a frame (the game flips after it): presented\n", zpend); }
                else if (zdst == ARG(0)) p->clr++;
            }
            zpend = 0;
        }
        if (!zoff && !g_upd_color) {
            ZSite* p = site(c->lr);
            if (p && p->clr >= 2 && p->clr > 8u * p->frm) {
                if (++zrun > 16) { zoff = 1; fprintf(stderr, "[vi] T99z6: 16 display copies in a row were made with colour updates off and no other copy: the game shows its frames that way, every copy is presented again\n"); }
                else {
                    if (!p->said) { p->said = true; fprintf(stderr, "[vi] T99z6: display copies with colour updates off from %08x are followed by more drawing and another copy before the game flips: mid-frame clears, not presented (clear=%u)\n", c->lr, ARG(1) & 0xff); }
                    zpend = c->lr; zflips = g_vi_game_flips; zdst = ARG(0);
                    g_pass_wide = false; rtt_end_pass(true); scr_close(); g_stat_copydisp++; gx_pre(); hidden_copy_clear((ARG(1) & 0xff) != 0); return;
                }
            } else { zrun = 0; zpend = c->lr; zflips = g_vi_game_flips; zdst = ARG(0); }
        } else zrun = 0;
    }
    { static int goff = -1; if (goff < 0) goff = getenv("GC2PC_NO_COPYGAMMA") != NULL; gc2pc_copy_gamma = goff ? 0 : gc2pc_gamma_req; }   /* T94 */
    present_crop_latch();   /* T99z77 */
    gc2pc_efb_keep = efbkeep_on() ? (((ARG(1) & 0xff) && g_upd_color ? 0 : 1) | ((ARG(1) & 0xff) && g_upd_z ? 0 : 2)) : 0;
    /* T99i: T64 clears the wide sides of a picture kept for the next frame, because a game that redraws only its 4:3 area left old
     * menus there for good (Backyard Baseball 2007).  That is only right when this frame drew something but nothing across the sides.
     * When it drew across them, or drew nothing at all, the sides are as current as the 4:3 area and the console would show them unchanged.
     * Tak and the Power of Juju's menus and boot logos draw a frame, copy it without clearing, then copy it again with nothing drawn:
     * every second frame lost its sides (white, black, white, black at 48:9: rapid flashing). */
    if ((gc2pc_efb_keep & 1) && sideskeep_on() && g_gx_xscale != 1.0f && (g_frame_wide || !g_frame_drew)) {
        gc2pc_efb_keep |= 4;
        static unsigned nk; if (nk++ < 4) fprintf(stderr, "[ws] T99i: the picture kept for the next frame keeps its wide sides (this frame %s)\n", g_frame_drew ? "drew across them" : "drew nothing");
    }
    fullpic_frame_end(g_frame_drew, g_frame_wide);   /* T99z91 gc2pc_pillarblack */
    g_frame_drew = g_frame_wide = false;
    g_pass_wide = false; rtt_end_pass(true); scr_close(); hle_vi_frame_ready(); g_stat_copydisp++; g_copy_dst.insert(dst); g_disp_sig[dst] = disp_sig(dst); gx_pre(); dbg_probe(); scr_selftest(); shot_poll(); peek_flush(); GXCopyDisp(gptr(ARG(0)), (GXBool)ARG(1)); hle_vi_copydisp_done(c); }
/* T99c: EFB copies reach game memory.  On the console GXCopyTex writes the texels to RAM, and some games read them with the CPU
 * (Super Mario Sunshine's graffiti / goo and water maps: Dolphin keeps "EFB copies to RAM" on for it).  Here a copy only lived on
 * the GPU, with a 32-byte marker at its destination, so the CPU read the marker and old bytes.  Now the copies of each frame are
 * read back from the renderer at the end of the frame (Aurora encodes them as the hardware would) and, a frame or two later, written
 * to their destination - only if the marker of that same copy is still there (nothing else wrote there meanwhile, no newer copy).
 * The copy keeps being drawn from the GPU (the written texels count as the marker from then on).  Copies over 1 MB and more than 6 MB
 * per frame are skipped.  GC2PC_NO_COPYRAM=1 = old. */
struct CopyRam { u32 pa, serial, size, gdst, cisz; u64 rawsig = 0; bool raw = false; std::vector<u8> snap; };   /* cisz: T99d, the copy's size when noted; raw: T99z22; snap: T99z68 */
/* T99z68 gc2pc_copyramsafe: a copy's texels are written to game memory a frame or two after GXCopyTex (T99c), and before only its
 * first 32 bytes (the marker) were checked.  Super Smash Bros. Melee copies the screen (640x480 RGB5A3, 600 KB at 80dc7d40), frees
 * that buffer at a scene change and puts new objects in it; the late write then filled a live object (a GObj proc at 80dedb20) with
 * pixels and the game called through them (rt_call 0x9d299d09 / NULL, after a few matches).  The destination's bytes past the marker
 * are now kept when the copy is made, and the texels are written only if all of them are still the same (the game has not reused
 * the memory).  GC2PC_NO_COPYRAMSAFE=1: the marker only, as before. */
static int copyramsafe_on() { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_COPYRAMSAFE") == NULL; return t; }
static std::vector<CopyRam> g_cr_frame, g_cr_wait;
/* T99z22 gc2pc_rawcopytex (Mario Power Tennis: TV-static noise over the screen during menu transitions).  A game with its own GX
 * code sets up texture copies with raw register writes; the renderer now makes those copies (CMakeLists gc2pc_rawcopytex) and
 * reports each one here, from its own thread.  Their texels reach game memory like the SDK path's (T99c): read back at the end
 * of the frame and written a frame or two later - only if that memory still holds what it held when the copy was made (nothing
 * else wrote there meanwhile).  Tennis copies the screen and compresses it with the CPU into the transition picture; that read
 * memory nothing had written to, and the picture was noise.  GC2PC_NO_RAWCOPYRAM=1: the copies stay on the GPU, as before. */
struct RawCopyNote { u32 pa, size; };
static std::mutex g_rcn_m; static std::vector<RawCopyNote> g_rcn;
extern "C" void gc2pc_rawcopy_note(unsigned addr, unsigned w, unsigned h, unsigned fmt, int mip) {
    (void)mip; static int off = -1; if (off < 0) off = getenv("GC2PC_NO_RAWCOPYRAM") != NULL; if (off) return;
    const u32 pa = addr & 0x01ffffe0u; const u32 size = GXGetTexBufferSize((u16)w, (u16)h, fmt, GX_FALSE, 0);
    if (size < 32 || size > (2u << 20) || pa + size > ram_end()) return;
    std::lock_guard<std::mutex> lk(g_rcn_m);
    for (auto& r : g_rcn) if (r.pa == pa) { r.size = size; return; }
    if (g_rcn.size() < 32) g_rcn.push_back({pa, size});
}
static int copyram_on() { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_COPYRAM") == NULL; return t; }
static void copyram_note(u32 pa, u32 serial, u32 size, u32 gdst, u32 cisz) {
    if (!copyram_on() || size < 32 || size > (1u << 20)) return;
    const auto keep = [&](CopyRam& r) {   /* T99z68: the destination past the marker, as it is now */
        if (!copyramsafe_on() || size <= 32 || pa + size > ram_end()) { r.snap.clear(); return; }
        const u8* m = (const u8*)gptr(0x80000000u | pa); r.snap.assign(m + 32, m + size); };
    u32 tot = 0; for (auto& r : g_cr_frame) { if (r.pa == pa) { r.serial = serial; r.size = size; r.cisz = cisz; keep(r); return; } tot += r.size; }
    if (tot + size > (6u << 20) || g_cr_frame.size() >= 64) return;
    g_cr_frame.push_back({pa, serial, size, gdst, cisz}); keep(g_cr_frame.back());
}
static void copyram_frame() {
#ifndef TTYD_MOCK_GX
    if (!copyram_on()) return;
    static AuroraReadbackStream st; static std::vector<uint8_t> buf; static int dead, got_ever;
    if (dead) { g_cr_frame.clear(); return; }
    if (!st) st = AuroraReadbackCreateStream();
    if (!g_cr_wait.empty()) {   /* the previous capture: write what has arrived */
        u32 tot = 0; for (auto& r : g_cr_wait) tot += r.size; buf.resize(tot);
        std::vector<AuroraReadbackDest> d; d.reserve(g_cr_wait.size()); u32 off = 0;
        for (auto& r : g_cr_wait) { d.push_back(AuroraReadbackDest{((u64)r.serial << 32) | r.pa, buf.data() + off, r.size, GX_FALSE}); off += r.size; }
        if (AuroraReadbackGet(st, d.data(), (u32)d.size())) {
            off = 0; unsigned nw = 0;
            for (size_t i = 0; i < g_cr_wait.size(); off += g_cr_wait[i].size, i++) {
                if (!d[i].found) continue;
                const CopyRam& r = g_cr_wait[i];
                if (r.raw) {   /* T99z22: a raw copy: only where its memory is unchanged since it was noted */
                    if (r.pa + r.size > ram_end() || copy_wide_sig(r.pa, r.size) != r.rawsig) continue;
                    if (!r.snap.empty() && (r.snap.size() != r.size || memcmp(gptr(0x80000000u | r.pa), r.snap.data(), r.size) != 0)) continue;   /* T99z68: every byte, not a sample */
                    memcpy(gptr(0x80000000u | r.pa), buf.data() + off, r.size); nw++; got_ever = 1;
                    static unsigned nr; if (nr++ < 3) fprintf(stderr, "[copy] T99z22: a texture copy the game set up itself (%08x, %u bytes) was written to game memory\n", 0x80000000u | r.pa, r.size);
                    continue;
                }
                auto it = g_copy_info.find(r.pa);
                /* T99d: a game that copies to the same place every frame (Super Mario Sunshine: its water / goo maps) had a newer copy there
                 * by the time the readback arrived, so nothing was ever written (one write in a whole session).  The texels of the copy
                 * one or two frames before now go there when the newer copy has the same size and nothing else wrote there; drawing still
                 * uses the newest copy on the GPU.  GC2PC_NO_COPYRAMSTALE=1 = T99c. */
                static int nostale = -1; if (nostale < 0) nostale = getenv("GC2PC_NO_COPYRAMSTALE") != NULL;
                if (it == g_copy_info.end() || it->second.wb_sig || !copy_marker_ok(r.pa, it->second) || r.pa + r.size > ram_end()) continue;
                if (it->second.serial != r.serial && (nostale || it->second.size != r.cisz)) continue;
                if (!r.snap.empty() && (r.snap.size() != r.size - 32 || memcmp((const u8*)gptr(0x80000000u | r.pa) + 32, r.snap.data(), r.snap.size()) != 0)) {   /* T99z68 */
                    static unsigned ns; if (ns++ < 8) fprintf(stderr, "[copy] T99z68: copy %08x (%u bytes) not written to game memory: the game has used that memory since the copy\n", 0x80000000u | r.pa, r.size);
                    continue; }
                memcpy(gptr(0x80000000u | r.pa), buf.data() + off, r.size);
                for (auto& q : g_cr_frame) if (!q.raw && q.pa == r.pa && q.snap.size() + 32 == q.size && q.size <= r.size) {   /* T99z68: a newer copy to the same place noted the bytes this write just replaced */
                    const u8* m = (const u8*)gptr(0x80000000u | q.pa); q.snap.assign(m + 32, m + q.size); }
                it->second.wb_sig = copy_head_sig(r.pa); it->second.wb_sig2 = copy_wide_sig(r.pa, r.size); it->second.wb_len = r.size; nw++; got_ever = 1;
            }
            static unsigned nl; if (nw && nl++ < 3) fprintf(stderr, "[copy] T99c: %u EFB copies written to game memory (as the console's GXCopyTex does)\n", nw);
            g_cr_wait.clear(); got_ever = 1;
        } else { static unsigned misses; if (++misses > 240 && !got_ever) { dead = 1; fprintf(stderr, "[copy] T99c: the renderer gives no copy readbacks: EFB copies stay GPU-only\n"); } }
    }
    {   /* T99z22: the raw copies the renderer reported since the last frame */
        std::vector<RawCopyNote> rn; { std::lock_guard<std::mutex> lk(g_rcn_m); rn.swap(g_rcn); }
        static u32 rserial = 0x40000000u; u32 tot = 0; for (auto& r : g_cr_frame) tot += r.size;
        for (auto& n : rn) {
            if (tot + n.size > (8u << 20) || g_cr_frame.size() >= 64) break;
            CopyRam r{}; r.pa = n.pa; r.serial = ++rserial; r.size = n.size; r.gdst = 0x80000000u | n.pa; r.cisz = n.size; r.raw = true; r.rawsig = copy_wide_sig(n.pa, n.size);
            if (copyramsafe_on()) { const u8* m = (const u8*)gptr(0x80000000u | n.pa); r.snap.assign(m, m + n.size); }   /* T99z68 */
            g_cr_frame.push_back(r); tot += n.size;
        }
    }
    if (!g_cr_frame.empty() && g_cr_wait.empty()) {
        std::vector<AuroraReadbackCopySrc> src; src.reserve(g_cr_frame.size());
        for (auto& r : g_cr_frame) src.push_back(AuroraReadbackCopySrc{((u64)r.serial << 32) | r.pa, gptr(r.gdst)});
        if (AuroraReadbackCaptureCopies(st, src.data(), (u32)src.size())) g_cr_wait = g_cr_frame;
        else { static unsigned fails; if (++fails >= 30) { dead = 1; fprintf(stderr, "[copy] T99c: the renderer refuses copy readbacks: EFB copies stay GPU-only\n"); } }
    }
    g_cr_frame.clear();
#else
    g_cr_frame.clear();
#endif
}
/* T99z89 gc2pc_cornerkeep (Madagascar at 48:9: a bright see-through glow over the left of the picture).  Its glow pass backs up the
 * EFB's top-left 320x240, copies the whole EFB at half size, clears that corner with a plain 2D quad (writing the alpha its next
 * draws test) and then shrinks the half-size copy into the corner step by step (320x240, 160x120, 80x60).  The whole-EFB copy closed
 * the T99z7 corner window, so the clear quad was squeezed into the middle like screen UI (x 240..320 at 48:9) while the draws that
 * sample the copy fill the whole corner: only the right quarter of each step was processed, the rest kept the unprocessed scene, and
 * the glow added it over the left of the screen.  A copy of the whole EFB that does not clear it leaves the EFB as it was, so it no
 * longer closes a corner window opened by the copy before it.  GC2PC_NO_CORNERKEEP=1: off. */
static int cornerkeep_on() { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_CORNERKEEP") == NULL; return on; }
HLE(GXCopyTex) {
    if (g_cc_open && cornerkeep_on() && !(ARG(1) & 0xff) && !g_cpy_src[0] && !g_cpy_src[1] && (float)g_cpy_src[2] >= 0.9f * (float)g_efb_w
        && (float)g_cpy_src[3] >= 0.9f * (float)g_efb_h) {
        static unsigned nl; if (nl++ < 3) fprintf(stderr, "[ws] T99z89: a copy of the whole EFB (no clear) after a corner copy keeps the %.0fx%.0f corner window open\n", g_cc_w, g_cc_h);
    } else
    { g_cc_open = 0;   /* T99z7 gc2pc_cornerclear: a copy out of a small box at the EFB's top-left corner opens the window */
      if (cornerclear_on() && g_gx_xscale != 1.0f && !g_in_dl && !g_sc_origin && !g_sc_boxoff && !g_scr_on && !g_cpy_src[0] && !g_cpy_src[1]
          && g_cpy_src[2] && g_cpy_src[3] && (float)g_cpy_src[2] < 0.9f * (float)g_efb_w && (float)g_cpy_src[3] < 0.9f * (float)g_efb_h) {
          g_cc_open = 1; g_cc_w = (float)g_cpy_src[2]; g_cc_h = (float)g_cpy_src[3]; } }
    float capsq[4]; bool capsq_do = false;   /* T99z2: a small capture of the widened picture is copied from where the picture really is */
    if (capsq_on() && g_capsq_n && !g_capsq_mixcx && g_capsq_fmax == g_capsq_fmin && g_capsq_fmax < 0.999f && g_capsq_fmax > 0.01f
        && !g_sc_boxoff && !g_sc_origin && !(g_scr_on && g_cpy_src[1] >= g_scr_y0) && g_cpy_src[2] && g_cpy_src[2] * 8u <= g_efb_w && !g_in_dl) {
        const float f = g_capsq_fmax, cx = g_capsq_cx;
        capsq[0] = cx + ((float)g_cpy_src[0] - cx) * f; capsq[1] = (float)g_cpy_src[1]; capsq[2] = (float)g_cpy_src[2] * f; capsq[3] = (float)g_cpy_src[3];
        capsq_do = true;
        static unsigned nl; if (nl++ < 8) fprintf(stderr, "[ws] T99z2: capture %ux%u at %u,%u was drawn widened (x %.3f about %.1f, %u draws): copied from %.2f..%.2f so the texture holds the console's picture\n",
            g_cpy_src[2], g_cpy_src[3], g_cpy_src[0], g_cpy_src[1], f, cx, g_capsq_n, capsq[0], capsq[0] + capsq[2]);
    } else if (g_capsq_n && g_cpy_src[2] && g_cpy_src[2] * 8u <= g_efb_w && g_capsq_fmin < 0.999f) {
        static unsigned nl; if (nl++ < 6) fprintf(stderr, "[ws] T99z2: capture %ux%u at %u,%u was drawn with mixed widening (x %.3f..%.3f, centre %s, %u draws): copied as it is\n",
            g_cpy_src[2], g_cpy_src[3], g_cpy_src[0], g_cpy_src[1], g_capsq_fmin, g_capsq_fmax, g_capsq_mixcx ? "varies" : "same", g_capsq_n);
    }
    /* T99z10 gc2pc_captrace: the first time a capture of the widened picture is re-aimed (T99z2), the GX calls of the NEXT capture pass
     * (from this copy to the next one) are written to gxtrace_capture.txt, once per run, with where each draw lands on the screen:
     * Paper Mario's X-Naut crowd comes out cut off, and its 40 captures happen in one frame when the scene starts, too early for F12.
     * GC2PC_NO_CAPTRACE=1: off. */
    { static int cst = 0; static int off = -1; if (off < 0) off = getenv("GC2PC_NO_CAPTRACE") != NULL;
      if (cst == 1 && g_trf) {
          fprintf(g_trf, "=== copy: src %ux%u at %u,%u -> dst %ux%u fmt %u%s, capture re-aimed: %s", g_cpy_src[2], g_cpy_src[3], g_cpy_src[0], g_cpy_src[1],
                  g_cpy_dst[0], g_cpy_dst[1], g_cpy_dst[2], g_cpy_dst[3] ? " (half size)" : "", capsq_do ? "yes" : "no");
          if (capsq_do) fprintf(g_trf, " (x %.2f..%.2f, y %.2f..%.2f)", capsq[0], capsq[0] + capsq[2], capsq[1], capsq[1] + capsq[3]);
          fprintf(g_trf, "; viewport %g %g %g %g\n", g_vp_cur[0], g_vp_cur[1], g_vp_cur[2], g_vp_cur[3]);
          fclose(g_trf); g_trf = nullptr; g_gx_trace = 0; g_rawcap.clear(); cst = 2;
          fprintf(stderr, "[ws] T99z10: one capture pass written to gxtrace_capture.txt\n");
      } else if (cst == 0 && !off && capsq_do && g_gx_trace == 0 && !g_trf) {
          if ((g_trf = fopen("gxtrace_capture.txt", "w")) != nullptr) {
              g_gx_trace = 2; cst = 1;
              fprintf(g_trf, "gc2pc capture trace (T99z10): the GX calls between two captures of the widened picture; first capture src %ux%u at %u,%u, re-aimed to x %.2f..%.2f\n",
                      g_cpy_src[2], g_cpy_src[3], g_cpy_src[0], g_cpy_src[1], capsq[0], capsq[0] + capsq[2]);
          } else cst = 2;
      } }
    g_cwide[ARG(0) & 0x03ffffffu] = !capsq_do && g_pass_wide && !g_sc_boxoff && !g_sc_origin; g_pass_wide = false;
    if (!g_pass_okept) g_cokept[ARG(0) & 0x03ffffffu] = false; else if (!g_pass_other) g_cokept[ARG(0) & 0x03ffffffu] = true;   /* T99z85 (mixed: as before) */
    if (g_pass_okept) { static unsigned nk; if (nk++ < 3) fprintf(stderr, "[ws] T99z85: capture %08x drawn with a kept 2D camera%s\n", ARG(0), g_pass_other ? " and other draws (not a console-shaped picture)" : ": a console-shaped picture"); }
    g_pass_okept = g_pass_other = false;   /* T97: a capture made in an offset or corner box is at the console's shape */
    g_copy_noclear = !(ARG(1) & 0xff); rtt_end_pass(false, g_cpy_src[0] == 0 && g_cpy_src[1] == 0 && (float)g_cpy_src[2] >= 0.9f * (float)g_efb_w && (float)g_cpy_src[3] >= 0.9f * (float)g_efb_h); g_stat_copytex++; gx_trace("hle_GXCopyTex", c);   /* T99z44: a copy of the whole EFB */
    /* diagnostics: the first few small cleared copies (offscreen captures of a character/object) get the following frame
     * recorded to gxtrace_copy_N.txt, so how the capture is made and drawn can be read without pressing F12 at the moment */
    if (ARG(1) && g_cpy_dst[0] * g_cpy_dst[1] <= 160u * 160u) g_trb_hit = true; { static std::unordered_set<u32> seen; static unsigned n; u32 d = ARG(0) & 0x03ffffffu; if (n < 80 && seen.insert(d).second) { n++;
      fprintf(stderr, "[copy] GXCopyTex -> %08x  src %ux%u at %u,%u  dst %ux%u fmt %u%s clear=%u (frame stat copytex=%u)\n", ARG(0),
              g_cpy_src[2], g_cpy_src[3], g_cpy_src[0], g_cpy_src[1], g_cpy_dst[0], g_cpy_dst[1], g_cpy_dst[2], g_cpy_dst[3] ? " box-filtered (half size)" : "", ARG(1), g_stat_copytex); } } g_copy_dst.insert(ARG(0) & 0x03ffffffu);
    { u32 sz = GXGetTexBufferSize((u16)g_cpy_dst[0], (u16)g_cpy_dst[1], g_cpy_dst[2], (GXBool)(g_cpy_dst[3] != 0), 0);
      u32 pa = ARG(0) & 0x03ffffffu; g_copy_alias.erase(pa);
      if (sz >= 32 && pa + sz <= ram_end()) copy_mark(pa, sz); else g_copy_info.erase(pa);
      gx_pre();
#ifndef TTYD_MOCK_GX
      if (capsq_do) {   /* T99z2: renderer extension 0x7E07: the next copy's source rectangle in 1/65536 game pixels (CMakeLists gc2pc_capsq) */
          aurora::gx::fifo::write_u8(0x50); aurora::gx::fifo::write_u16(0x7E07);
          for (int k = 0; k < 4; k++) aurora::gx::fifo::write_u32((u32)(s32)lroundf(capsq[k] * 65536.0f)); }
#endif
      GXCopyTex(gptr(ARG(0)), (GXBool)ARG(1));
#ifndef TTYD_MOCK_GX
      if (rtexgen_on() && !g_in_dl) {   /* T99k gc2pc_rtexgen: the renderer learns this copy and whether it holds the widened picture */
          aurora::gx::fifo::write_u8(0x50); aurora::gx::fifo::write_u16(0x7E06);
          aurora::gx::fifo::write_u64(reinterpret_cast<uint64_t>(gptr(ARG(0)))); aurora::gx::fifo::write_u8(g_cwide[pa] ? 1 : 0); }
#endif
      /* T99z85 gc2pc_orthocap: a capture drawn at the console's shape covers more of the wide EFB than the screen's 2D layer later
       * draws over (the Game Boy Player's 240x160 Game Boy picture stayed visible at the top left of a 48:9 screen).  On the console
       * the frame drawn next covers it, so it is cleared once copied (with the game's copy-clear colour). */
      if (!ARG(1) && g_gx_xscale != 1.0f && orthocap_on() && g_cokept[pa]) {
          static uint8_t s_ckey[64];
          GXSetTexCopyDst((u16)g_cpy_dst[0], (u16)g_cpy_dst[1], GX_TF_RGBA8, (GXBool)(g_cpy_dst[3] != 0)); GXCopyTex(s_ckey, GX_TRUE);
          GXSetTexCopyDst((u16)g_cpy_dst[0], (u16)g_cpy_dst[1], (GXTexFmt)g_cpy_dst[2], (GXBool)(g_cpy_dst[3] != 0));
          static unsigned nl; if (nl++ < 2) fprintf(stderr, "[ws] T99z85: a console-shaped capture (%ux%u) is cleared from the wide EFB once copied\n", g_cpy_src[2], g_cpy_src[3]); }
      if (sz >= 32 && pa + sz <= ram_end()) { const u32 rb = GXGetTexBufferSize((u16)g_cpy_dst[0], (u16)g_cpy_dst[1], g_cpy_dst[2], GX_FALSE, 0); copyram_note(pa, g_copy_info[pa].serial, rb, ARG(0), g_copy_info[pa].size); } } }
/* g_in_dl: a display list is being recorded (renderer extension commands must not go into it).
 * T64: a list is recorded in the renderer's own command format, which can be longer than the console's (for example its
 * texture and vertex-array commands carry host addresses).  The renderer silently dropped whatever did not fit in the
 * game's buffer, so a list sized for the console lost its last vertices and the rest of the frame's commands were read out
 * of step (NFL Blitz 2003: "draw vertex data overrun ... have 14661", giant polygons on the team-select screen).  The list
 * is now recorded into a host buffer; the part that fits goes into the game's buffer as before, and when the whole list did
 * not fit, the full recording is kept and played instead when the game calls that buffer unchanged. */
struct DlRec { u32 size; u32 hash; std::vector<uint8_t> bytes; };
static std::unordered_map<u32, DlRec> g_dl_full;     /* guest list address -> complete recording (only lists that overflowed) */
/* T99h: every recording that fits the game's buffer is kept too (by its guest address), with the hash of what was put there.  Tiger
 * Woods PGA Tour 2005 (Test 109): lists in game memory no longer held what was recorded when the game called them.  In list
 * 80932aa0 the second texture load (its six BP writes and the head of the renderer's texture command, 36 bytes) read as 12 zero
 * bytes followed by the rest of the texture command (a host pointer, then its sizes): the renderer took the pointer bytes as commands
 * ("could not decode a command list", badlist_1/3.bin, the same place in both) and drew the rest of the frame from the wrong bytes:
 * stretched see-through sheets across the course and a rainbow sky.  What changes the bytes is not known yet (the log line names the
 * first changed byte and the list).  When a list the game calls differs from its recording, no longer reads as GPU commands, and the
 * recording does, the recording is drawn.  A list the game edits on purpose still reads as commands and is drawn as it is now.
 * GC2PC_NO_DLKEEP=1 = old. */
struct DlKeep { u32 size, hash; std::vector<uint8_t> bytes; };
static std::unordered_map<u32, DlKeep> g_dl_keep; static size_t g_dl_keep_total;
static int dl_keep_on() { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_DLKEEP") == NULL; return on; }
static std::vector<uint8_t> g_dl_host; static u32 g_dl_addr, g_dl_size;
static u32 dl_hash(const uint8_t* p, u32 n) { u32 h = 2166136261u; for (u32 i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u; return h; }
/* T99z37 gc2pc_dlconsize (Tiger Woods PGA Tour 2005: going back to the main menu from the tutorial closed the game).  A display
 * list is recorded in the renderer's format, which is longer than the console's: texture loads, vertex arrays and a few other
 * commands carry an extra renderer command with host pointers.  GXEndDisplayList answered with that longer size.  Tiger Woods
 * builds each model's list in a scratch buffer and copies it into the room the model file reserves for it; a list longer than
 * that room gets a heap block of its own, noted in a list the game frees when a round ends.  On the console its lists always fit,
 * so the note list stayed empty; here the front end's lists went into it, the heap was reset when the tutorial started, and
 * leaving the tutorial freed those stale blocks: the game's heap code then filled most of memory with 0x11 (stack included) and
 * jumped to 0x11111111.  Now the console's size of the recording is worked out (the same commands without the renderer's
 * extra ones, vertex sizes from the list's own descriptor / format writes); when the recording is longer than that, the game's
 * buffer gets T99b's 32-byte call to the full recording and GXEndDisplayList answers 32, which fits wherever the game puts it.
 * A list holding a command not understood here is left as before.  GC2PC_NO_DLCONSIZE=1: as before. */
static long dl_console_size(const uint8_t* b, u32 n) {
    u32 i = 0; unsigned long cn = 0;
    auto be16 = [&](u32 o) { return (u32)b[o] << 8 | b[o + 1]; };
    u8 vd[26]; VAttr vf[8][26]; memcpy(vd, g_vdesc, sizeof vd); for (int f = 0; f < 8; f++) for (int a = 0; a < 26; a++) vf[f][a] = g_vfmt[f][a];
    auto cp_write = [&](u8 r, u32 v) {   /* the list sets the vertex descriptor / formats itself (the renderer starts each list with them) */
        if (r == 0x50) { vd[0] = v & 1; for (int k = 0; k < 8; k++) vd[1 + k] = (v >> (1 + k)) & 1; vd[9] = (v >> 9) & 3; vd[10] = (v >> 11) & 3; vd[11] = (v >> 13) & 3; vd[12] = (v >> 15) & 3; }
        else if (r == 0x60) { for (int k = 0; k < 8; k++) vd[13 + k] = (v >> (2 * k)) & 3; }
        else if (r >= 0x70 && r < 0x78) { VAttr* q = vf[r & 7];
            q[9] = {(u8)(v & 1), (u8)((v >> 1) & 7), (u8)((v >> 4) & 31)};
            q[10] = {(u8)((v >> 9) & 1 ? ((v >> 31) & 1 ? 2 : 1) : 0), (u8)((v >> 10) & 7), 0};
            q[11] = {(u8)((v >> 13) & 1), (u8)((v >> 14) & 7), 0}; q[12] = {(u8)((v >> 17) & 1), (u8)((v >> 18) & 7), 0};
            q[13] = {(u8)((v >> 21) & 1), (u8)((v >> 22) & 7), (u8)((v >> 25) & 31)}; }
        else if (r >= 0x80 && r < 0x88) { VAttr* q = vf[r & 7];
            q[14] = {(u8)(v & 1), (u8)((v >> 1) & 7), (u8)((v >> 4) & 31)}; q[15] = {(u8)((v >> 9) & 1), (u8)((v >> 10) & 7), (u8)((v >> 13) & 31)};
            q[16] = {(u8)((v >> 18) & 1), (u8)((v >> 19) & 7), (u8)((v >> 22) & 31)}; q[17].cnt = (u8)((v >> 27) & 1); q[17].type = (u8)((v >> 28) & 7); }
        else if (r >= 0x90 && r < 0x98) { VAttr* q = vf[r & 7];
            q[17].frac = (u8)(v & 31); q[18] = {(u8)((v >> 5) & 1), (u8)((v >> 6) & 7), (u8)((v >> 9) & 31)};
            q[19] = {(u8)((v >> 14) & 1), (u8)((v >> 15) & 7), (u8)((v >> 18) & 31)}; q[20] = {(u8)((v >> 23) & 1), (u8)((v >> 24) & 7), (u8)((v >> 27) & 31)}; }
    };
    while (i < n) {
        const u8 op = b[i];
        if (op == 0x00 || op == 0x48 || op == 0x44) { i++; cn++; continue; }
        if (op == 0x08) { if (i + 6 > n) return -1; cp_write(b[i + 1], (u32)b[i + 2] << 24 | (u32)b[i + 3] << 16 | (u32)b[i + 4] << 8 | b[i + 5]); i += 6; cn += 6; continue; }
        if (op == 0x10) { if (i + 5 > n) return -1; const u32 k = (be16(i + 1) & 0xfff) + 1; i += 5 + 4 * k; cn += 5 + 4 * k; continue; }
        if (op == 0x20 || op == 0x28 || op == 0x30 || op == 0x38 || op == 0x61) { i += 5; cn += 5; continue; }
        if (op == 0x40) { i += 9; cn += 9; continue; }
        if (op == 0x50) {   /* the renderer's own command: none on the console */
            if (i + 3 > n) return -1; const u32 sub = be16(i + 1); u32 pl;
            if (sub == 0x0001) pl = 24; else if (sub == 0x0002) pl = 16; else if (sub == 0x0003) pl = 64;
            else if (sub >= 0x0010 && sub <= 0x001f) pl = 13; else if (sub == 0x0030) pl = 34; else if (sub == 0x0031) pl = 23;
            else if (sub == 0x1000) pl = 20; else if (sub == 0x0042) pl = 1; else return -1;
            i += 3 + pl; continue;
        }
        if (op >= 0x80 && op < 0xc0) {
            if (i + 3 > n) return -1;
            const u32 cnt = be16(i + 1), fmt = op & 7; u32 vsz = 0;
            for (int a = 0; a < 21; a++) {
                if (vd[a] == 1) vsz += direct_size(a, vf[fmt][a]);
                else if (vd[a] >= 2) vsz += (vd[a] == 2 ? 1u : 2u) * ((a == 10 && vf[fmt][a].cnt == 2) ? 3u : 1u);
            }
            if (!vsz) return -1;
            const unsigned long body = 3ul + (unsigned long)cnt * vsz;
            if (i + body > n) return -1;
            i += (u32)body; cn += body; continue;
        }
        return -1;
    }
    return i == n ? (long)cn : -1;
}
static int dlconsize_on() { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_DLCONSIZE") == NULL; return on; }
HLE(GXBeginDisplayList) {
    gx_pre(); if (g_in_begin) { g_flush_by = "GXBeginDisplayList"; gx_flush_begin(); } if (g_rk_state) rk_lose();   /* T99w: nothing held may move into the list */
    g_in_dl = true; g_dl_recmask = 0; g_dl_set_cur = 0;
    for (auto& f : g_fwd) f.valid = false;   /* array commands written while recording go into the list, not to the renderer */
    g_dl_addr = ARG(0) & 0x3fffffffu; g_dl_size = ARG(1);
    u32 cap = g_dl_size * 2 + 0x4000u; if (cap > 0x2000000u) cap = 0x2000000u; if (cap < g_dl_size) cap = g_dl_size;
    g_dl_host.assign(cap, 0);
    GXBeginDisplayList(g_dl_host.data(), cap);
}
HLE(GXEndDisplayList) {
    gx_pre(); if (g_in_begin) { g_flush_by = "GXEndDisplayList"; gx_flush_begin(); } if (g_rk_state) rk_lose();   /* T99w: what was written while recording stays in the list */
    g_in_dl = false;
    for (auto& f : g_fwd) f.valid = false;
    u32 n = GXEndDisplayList();
    if (n > g_dl_host.size()) n = (u32)g_dl_host.size();
    const u32 a = g_dl_addr, cap = g_dl_size;
    { if (g_dl_setmask.size() > 200000) g_dl_setmask.clear(); if (g_dl_set_cur) g_dl_setmask[a] = g_dl_set_cur; else g_dl_setmask.erase(a); }   /* T99d */
    if (a < ram_end()) {
        const u32 room = cap <= ram_end() - a ? cap : ram_end() - a, put = n < room ? n : room;
        memcpy(gptr(0x80000000u | a), g_dl_host.data(), put);
        if (g_dl_arrmask.size() > 65536) g_dl_arrmask.clear();
        if (g_dl_recmask) g_dl_arrmask[a] = g_dl_recmask; else g_dl_arrmask.erase(a);
        static int extoff = -1; if (extoff < 0) extoff = getenv("GC2PC_NO_DLEXT") != NULL;
        long conN = -1; const bool conShort = !extoff && dlconsize_on() && n <= room && n > 32 && (conN = dl_console_size(g_dl_host.data(), n)) >= 0 && (u32)conN < n;
        if (conShort) { static unsigned nl; if (nl++ < 6) fprintf(stderr, "[gx] T99z37: display list at %08x: %u bytes recorded, %ld on the console: the game gets a 32-byte call to the recording (fits wherever it copies the list)\n", 0x80000000u | a, n, conN); }
        if ((n > room || conShort) && room >= 32 && !extoff) {
            /* T99b: the recording does not fit the game's buffer.  T64 put the part that fits there and played the full recording only
             * when the game called that buffer unchanged; a game that moves or copies its finished lists (Tiger Woods PGA Tour 2005's
             * course pieces, THPS3's meshes) called the cut list instead, which stopped in the middle of a command, and the renderer
             * read the rest of the frame out of step (garbled or missing course, "unknown opcode 0x73").  The buffer now holds a call
             * (0x40) to the full recording, which lives here under its own number: it works wherever the game copies it.
             * GC2PC_NO_DLEXT=1 = T64. */
            /* recordings are kept while they are called (copies of the stub can be anywhere: THPS3 records every mesh into the same scratch
             * buffer and copies it out); identical recordings share one number; when they take more than 256 MB, the ones not called
             * for 600 frames are freed (the renderer runs a frame behind, so nothing it may still read is freed) */
            static std::unordered_multimap<u32, u32> byhash; static size_t total; static std::vector<u32> freeids;
            const u32 h = dl_hash(g_dl_host.data(), n); u32 id = 0xffffffffu;
            { auto r = byhash.equal_range(h); for (auto q = r.first; q != r.second; ++q) { std::vector<uint8_t>* v = g_dl_ext[q->second]; if (v && v->size() == n && !memcmp(v->data(), g_dl_host.data(), n)) { id = q->second; break; } } }
            if (id == 0xffffffffu && (total > (256u << 20) || g_dl_ext_n >= DLEXT_MAX)) {
                for (u32 k = 0; k < g_dl_ext_n; k++) { std::vector<uint8_t>* v = g_dl_ext[k]; if (v && g_heartbeat - g_dl_ext_used[k] > 600) {
                    for (auto q = byhash.begin(); q != byhash.end(); ++q) if (q->second == k) { byhash.erase(q); break; }
                    total -= v->size(); g_dl_ext[k] = nullptr; delete v; freeids.push_back(k); } }
            }
            if (id == 0xffffffffu && (g_dl_ext_n < DLEXT_MAX || !freeids.empty())) {
                if (!freeids.empty()) { id = freeids.back(); freeids.pop_back(); } else id = g_dl_ext_n++;
                g_dl_ext[id] = new std::vector<uint8_t>(g_dl_host.begin(), g_dl_host.begin() + n); total += n; byhash.insert({h, id});
            }
            if (id != 0xffffffffu) {
                g_dl_ext_used[id] = g_heartbeat;
                uint8_t* gb = (uint8_t*)gptr(0x80000000u | a); const u32 fa = DLEXT_BASE | id;
                memset(gb, 0, room); gb[0] = 0x40;   /* the rest: NOPs, for a game that calls the buffer with its own size */
                gb[0] = 0x40; gb[1] = (uint8_t)(fa >> 24); gb[2] = (uint8_t)(fa >> 16); gb[3] = (uint8_t)(fa >> 8); gb[4] = (uint8_t)fa;
                gb[5] = (uint8_t)(n >> 24); gb[6] = (uint8_t)(n >> 16); gb[7] = (uint8_t)(n >> 8); gb[8] = (uint8_t)n;
                g_dl_full.erase(a);
                static unsigned nl; if (nl++ < 10) fprintf(stderr, "[gx] T99b: display list at %08x: %u bytes recorded, the game's buffer holds %u: the buffer calls the full recording\n", 0x80000000u | a, n, room);
                std::vector<uint8_t>().swap(g_dl_host);
                RET(32); return;
            }
        }
        if (n > room) {
            if (g_dl_full.size() > 4096) g_dl_full.clear();
            g_dl_full[a] = DlRec{room, dl_hash((const uint8_t*)gptr(0x80000000u | a), room), std::vector<uint8_t>(g_dl_host.begin(), g_dl_host.begin() + n)};
            static unsigned nl; if (nl++ < 20) fprintf(stderr, "[gx] display list at %08x: %u bytes recorded, the game's buffer holds %u; the full list is kept\n", 0x80000000u | a, n, room);
            n = room;
        } else g_dl_full.erase(a);
        if (dl_keep_on() && n <= room) {   /* T99h */
            if (g_dl_keep_total > (64u << 20)) { g_dl_keep.clear(); g_dl_keep_total = 0; }
            auto& k = g_dl_keep[a]; g_dl_keep_total -= k.bytes.size();
            k.size = n; k.bytes.assign(g_dl_host.begin(), g_dl_host.begin() + n); k.hash = dl_hash(k.bytes.data(), n); g_dl_keep_total += n;
            { const long bad = dl_first_bad(k.bytes.data(), n); static unsigned nl;
              if (bad >= 0 && nl++ < 5) fprintf(stderr, "[gx] T99h: display list %08x (%u bytes) as recorded does not read as GPU commands at +%ld (byte %02x)\n", 0x80000000u | a, n, bad, k.bytes[bad]); }
        } else if (!g_dl_keep.empty()) { auto it = g_dl_keep.find(a); if (it != g_dl_keep.end()) { g_dl_keep_total -= it->second.bytes.size(); g_dl_keep.erase(it); } }
    }
    std::vector<uint8_t>().swap(g_dl_host);
    RET(n);
}
/* T99j: while the game records a display list, the console's CPU FIFO is the list itself: GXGetFifoPtrs on it answers where in the
 * list the next byte goes, and GXFlush pads the write-gather pipe so that place is a 32-byte boundary.  Tiger Woods PGA Tour 2005
 * records each course piece into a scratch buffer and measures its texture sections that way (80096974 / 80096524..80096578:
 * GXFlush, GXGetFifoPtrs, write pointer minus the list's start = the section's offset and length, kept by 80097624), then builds
 * the finished list from those sections.  The host answered with an unrelated object's words (the game's GXGetCPUFifo, 801c5cc4,
 * is recognised as GXGetCurrentGXThread and returns the thread), so the sections were measured wrong and the finished list lost
 * bytes: list 80932aa0's second texture load became 10 zero bytes followed by the tail of the renderer's texture command, which
 * the renderer read as garbage ("could not decode a command list", stretched sheets and a rainbow sky over the course).  Now,
 * while a list is recorded, GXGetFifoPtrs answers the list's address plus the bytes recorded so far, and GXFlush first writes
 * the pending state and then pads the recording with no-op bytes to the next 32-byte boundary, as the console's GXFlush does.
 * GC2PC_NO_DLFIFOPOS=1: as before. */
static int dlpos_on() { static int on = -1; if (on < 0) { const char* e = getenv("GC2PC_NO_DLFIFOPOS"); on = !(e && *e == '1'); } return on; }
extern "C" int gx_dl_record_pos(u32* list, u32* pos) {
#ifdef TTYD_MOCK_GX
    (void)list; (void)pos; return 0;
#else
    if (!g_in_dl || !dlpos_on() || !aurora::gx::fifo::in_display_list()) return 0;
    *list = 0x80000000u | g_dl_addr; *pos = aurora::gx::fifo::detail::sDlWritePos;
    static unsigned nl; if (nl++ < 4) fprintf(stderr, "[gx] T99j: GXGetFifoPtrs while display list %08x is recorded: write position +%u\n", *list, *pos);
    return 1;
#endif
}
extern "C" void gx_dl_flush_pad(void) {
#ifndef TTYD_MOCK_GX
    if (!g_in_dl || !dlpos_on() || !aurora::gx::fifo::in_display_list()) return;
    gx_pre_impl(); GXFlush();   /* pending state into the list first, as the SDK's GXFlush does */
    while (aurora::gx::fifo::in_display_list() && (aurora::gx::fifo::detail::sDlWritePos & 31u)) {
        const u32 before = aurora::gx::fifo::detail::sDlWritePos;
        aurora::gx::fifo::write_u8(0);
        if (aurora::gx::fifo::detail::sDlWritePos == before) break;   /* the recording buffer is full */
    }
#endif
}
/* GC2PC_VTXDBG: walk a display list with the current vertex descriptor/format (as the renderer will) and report where it
 * goes off the rails - a draw whose vertex size does not match the data the list holds. */
static void dl_check(u32 addr, u32 size) {
    static int dbg = -1; static unsigned nlog; if (dbg < 0) dbg = getenv("GC2PC_VTXDBG") != NULL; if (!dbg || nlog >= 30) return;
    const uint8_t* b = (const uint8_t*)gptr(addr); u32 i = 0;
    while (i < size) {
        u8 c = b[i];
        if (c == 0) { i++; continue; }
        if (c == 0x08) { i += 6; continue; }
        if (c == 0x61) { i += 5; continue; }
        if (c == 0x10) { u32 nn = ((b[i + 1] << 8) | b[i + 2]) + 1; i += 5 + 4 * nn; continue; }
        if (c == 0x20 || c == 0x28 || c == 0x30 || c == 0x38) { i += 5; continue; }
        if (c == 0x48) { i++; continue; }
        if (c >= 0x80 && c < 0xc0) { u32 n = (b[i + 1] << 8) | b[i + 2]; u32 sv = g_bfmt; g_bfmt = c & 7; u32 vsz = begin_vsz(); g_bfmt = sv; i += 3 + n * vsz; continue; }
        nlog++; fprintf(stderr, "[vtx] DL %08x size %u: bad opcode %02x at %u (vsz state:", addr, size, c, i);
        for (int a = 0; a < 21; a++) if (g_vdesc[a]) fprintf(stderr, " %d:%d", a, g_vdesc[a]);
        fprintf(stderr, ") bytes:"); for (u32 k = 0; k < 48 && k < size; k++) fprintf(stderr, "%s%02x", k % 4 ? "" : " ", b[k]); fprintf(stderr, "\n");
        return;
    }
}
/* A display list must lie in main RAM: the renderer reads it (and the arrays it indexes) after the call returns, so a
 * list outside RAM or running past its end read host memory that is not the game's (NFL Blitz 2003: an access violation
 * in memcpy at GXCopyDisp while loading a match).  Such a list is cut at the end of RAM or skipped, and reported. */
/* T75 (diagnostics): the F12 frame trace also shows what each display list holds: its first bytes, the vertex layout and array
 * registers it writes itself (CP 0x50/0x60 descriptor, 0x70-0x9f formats, 0xa0/0xb0 array base and stride) and the first bytes
 * of each array it points at, so a list that draws wrongly (Tiger Woods PGA Tour 2005: stretched, flat-coloured course) can be
 * read without the game's memory. */
/* T99z10 gc2pc_dlbox (F12 trace only): where each draw of a called display list lands on the screen, worked out from the game's
 * own arrays, matrices and projection as they are when the list is called: screen x / y range (-1..1 is the screen), the camera
 * depth range, how many vertices are behind the camera, and the first positions read.  Super Mario Sunshine's FLUDD stream is a
 * list of quads whose positions the CPU writes each frame; the trace showed only the first 4 array entries, so it could not say
 * whether the stream is placed on screen at all. */
static void dl_trace_boxes(const uint8_t* b, u32 size) {
    u32 i = 0; unsigned ndraw = 0;
    while (i < size && ndraw < 16) {
        const u8 op = b[i];
        if (op == 0x00 || op == 0x48) { i++; continue; }
        if (op == 0x08) { i += 6; continue; }
        if (op == 0x10) { if (i + 5 > size) return; i += 5 + 4 * ((be16p(b + i + 1)) + 1u); continue; }
        if (op == 0x20 || op == 0x28 || op == 0x30 || op == 0x38 || op == 0x61) { i += 5; continue; }
        if (op < 0x80 || op >= 0xc0 || i + 3 > size) return;
        const u32 n = be16p(b + i + 1), fmt = op & 7;
        u32 vsz = 0, poff = 0, mtxoff = 0xffffffffu;
        for (int a = 0; a < 21; a++) {
            if (a == 9) poff = vsz;
            if (a == 0 && g_vdesc[0] == 1) mtxoff = vsz;
            if (g_vdesc[a] == 1) vsz += direct_size(a, g_vfmt[fmt][a]);
            else if (g_vdesc[a] >= 2) vsz += (g_vdesc[a] == 2 ? 1u : 2u) * ((a == 10 && g_vfmt[fmt][a].cnt == 2) ? 3u : 1u);
        }
        const u32 body = i + 3;
        if (!vsz || (u64)body + (u64)n * vsz > size) { fprintf(g_trf, "  dl box: draw %02x at +%x: layout does not fit the list\n", op, i); return; }
        float xlo = 1e30f, xhi = -1e30f, ylo = 1e30f, yhi = -1e30f, zlo = 1e30f, zhi = -1e30f; unsigned behind = 0, bad = 0;
        char first[200]; int fl = 0; first[0] = 0;
        const VAttr& f = g_vfmt[fmt][9];
        for (u32 v = 0; v < n; v++) {
            const uint8_t* vp = b + body + (size_t)v * vsz; const uint8_t* p = nullptr;
            if (g_vdesc[9] == 1) p = vp + poff;
            else if (g_vdesc[9] >= 2) {
                const u32 idx = g_vdesc[9] == 2 ? vp[poff] : be16p(vp + poff);
                if (!g_arr[9].addr) { bad++; continue; }
                const u32 a = (g_arr[9].addr & 0x03ffffffu) + idx * g_arr[9].stride;
                if (a + 12 > ram_end()) { bad++; continue; }
                p = (const uint8_t*)MP(0x80000000u | a);
            } else { bad++; continue; }
            const int nc = f.cnt ? 3 : 2; float c[3] = {0, 0, 0}; const float sc = 1.0f / (float)(1u << (f.frac & 31));
            for (int k = 0; k < nc; k++) switch (f.type) {
                case 0: c[k] = p[k] * sc; break;
                case 1: c[k] = (int8_t)p[k] * sc; break;
                case 2: c[k] = be16p(p + 2 * k) * sc; break;
                case 3: c[k] = (int16_t)be16p(p + 2 * k) * sc; break;
                case 4: { u32 bb = be32p(p + 4 * k); memcpy(&c[k], &bb, 4); break; }
                default: break;
            }
            u32 mi = g_curmtx / 3; if (mtxoff != 0xffffffffu) mi = vp[mtxoff] / 3;
            float w[3] = {c[0], c[1], c[2]};
            if (mi < 10 && g_posm_ok[mi]) { const float* m = g_posm[mi]; for (int r = 0; r < 3; r++) w[r] = m[4 * r] * c[0] + m[4 * r + 1] * c[1] + m[4 * r + 2] * c[2] + m[4 * r + 3]; }
            if (v < 6 && fl < 170) fl += snprintf(first + fl, sizeof first - fl, " (%.0f %.0f %.0f)", w[0], w[1], w[2]);
            float x, y;
            if (g_portho) {
                x = g_pkind == 1 ? g_pm[0] * w[0] + g_pm[1] * w[1] + g_pm[2] * w[2] + g_pm[3] : g_pv[1] * w[0] + g_pv[2];
                y = g_pkind == 1 ? g_pm[4] * w[0] + g_pm[5] * w[1] + g_pm[6] * w[2] + g_pm[7] : g_pv[3] * w[1] + g_pv[4];
            } else {
                const float cw = -w[2]; if (!(cw > 1e-6f)) { behind++; continue; }
                x = (g_pkind == 1 ? g_pm[0] * w[0] + g_pm[1] * w[1] + g_pm[2] * w[2] + g_pm[3] : g_pv[1] * w[0] + g_pv[2] * w[2]) / cw;
                y = (g_pkind == 1 ? g_pm[4] * w[0] + g_pm[5] * w[1] + g_pm[6] * w[2] + g_pm[7] : g_pv[3] * w[1] + g_pv[4] * w[2]) / cw;
            }
            xlo = x < xlo ? x : xlo; xhi = x > xhi ? x : xhi; ylo = y < ylo ? y : ylo; yhi = y > yhi ? y : yhi;
            zlo = w[2] < zlo ? w[2] : zlo; zhi = w[2] > zhi ? w[2] : zhi;
        }
        fprintf(g_trf, "  dl box: draw %02x n=%u (%s): screen x %.2f..%.2f y %.2f..%.2f, camera z %.1f..%.1f, %u behind the camera, %u unreadable; first%s\n",
                op, n, g_portho ? "2D" : "3D", xlo, xhi, ylo, yhi, zlo, zhi, behind, bad, first);
        ndraw++; i = body + n * vsz;
    }
}
static void dl_trace(u32 addr, u32 size) {
    if (!g_trf) return;
    const uint8_t* b = dl_bytes(addr, &size); if (!b) return;
    fprintf(g_trf, "  dl %08x bytes:", addr);
    for (u32 k = 0; k < size && k < 0x180; k++) fprintf(g_trf, "%s%02x", k % 4 ? "" : " ", b[k]);
    fprintf(g_trf, "%s\n", size > 0x180 ? " ..." : "");
    fprintf(g_trf, "  dl state: desc"); for (int a = 0; a < 21; a++) if (g_vdesc[a]) fprintf(g_trf, " %d:%d", a, g_vdesc[a]);
    fprintf(g_trf, " | arrays"); for (int a = 9; a < 21; a++) if (g_arr[a].addr) fprintf(g_trf, " %d:%08x/%u", a, g_arr[a].addr, g_arr[a].stride);
    fprintf(g_trf, "\n");
    u32 i = 0; int shown = 0;
    while (i + 6 <= size && shown < 24) {
        const u8 op = b[i];
        if (op == 0x00 || op == 0x48) { i++; continue; }
        if (op == 0x08) {
            const u8 r = b[i + 1]; const u32 v = be32p(b + i + 2);
            fprintf(g_trf, "  dl cp %02x = %08x", r, v); shown++;
            if (r >= 0xa0 && r < 0xb0) { const u32 a = v & 0x03ffffffu; if (a + 32 <= ram_end()) { const uint8_t* d = (const uint8_t*)MP(0x80000000u | a); fprintf(g_trf, " data:"); for (int k = 0; k < 32; k++) fprintf(g_trf, "%s%02x", k % 4 ? "" : " ", d[k]); } }
            fprintf(g_trf, "\n"); i += 6; continue;
        }
        if (op == 0x10) { const u32 nn = (be16p(b + i + 1)) + 1; fprintf(g_trf, "  dl xf %04x x%u\n", be16p(b + i + 3), nn); shown++; i += 5 + 4 * nn; continue; }
        if (op == 0x20 || op == 0x28 || op == 0x30 || op == 0x38 || op == 0x61) { i += 5; continue; }
        if (op >= 0x80 && op < 0xc0) { fprintf(g_trf, "  dl draw %02x n=%u at +%x\n", op, be16p(b + i + 1), i); break; }
        fprintf(g_trf, "  dl stop: opcode %02x at +%x\n", op, i); break;
    }
    dl_trace_boxes(b, size);   /* T99z10 */
    /* T99k: every texture image and texture / post matrix the list sets (the walk above stops after 24 commands and does not show BP
     * writes); a list that sets a texture matrix or reads an EFB copy is also dumped whole, up to 16 KB */
    { bool texm = false, cpy = false; u32 j = 0; unsigned nshow = 0;
      while (j + 5 <= size) {
          const u8 op = b[j];
          if (op == 0x00 || op == 0x48) { j++; continue; }
          if (op == 0x61) {
              const u8 r = b[j + 1]; const u32 v = ((u32)b[j + 2] << 16) | ((u32)b[j + 3] << 8) | b[j + 4];
              if ((r >= 0x94 && r <= 0x97) || (r >= 0xb4 && r <= 0xb7)) {
                  const u32 map = r <= 0x97 ? r - 0x94u : r - 0xb4u + 4u, pa = (v & 0x1fffffu) << 5;
                  const bool isc = g_copy_dst.count(pa) != 0; if (isc) cpy = true;
                  const auto wit = g_cwide.find(pa);
                  if (nshow++ < 32) fprintf(g_trf, "  dl tex map %u image %08x%s\n", map, 0x80000000u | pa, isc ? (wit != g_cwide.end() && wit->second ? " (EFB copy, drawn widened)" : " (EFB copy)") : "");
              }
              j += 5; continue;
          }
          if (op == 0x08) { j += 6; continue; }
          if (op == 0x10) {
              const u32 nn = (u32)be16p(b + j + 1) + 1, xa = be16p(b + j + 3);
              if (j + 5 + 4 * nn > size) break;
              if ((xa >= 0x78 && xa < 0xf0) || (xa >= 0x500 && xa < 0x5f0)) {
                  texm = true;
                  if (nshow++ < 32) {
                      fprintf(g_trf, "  dl xf %s matrix %u (at %04x) x%u:", xa < 0xf0 ? "texture" : "post", xa < 0xf0 ? xa / 4 : 64 + (xa - 0x500) / 4, xa, nn);
                      for (u32 q = 0; q < nn && q < 12; q++) { const u32 w = be32p(b + j + 5 + 4 * q); float fv; memcpy(&fv, &w, 4); fprintf(g_trf, " %g", fv); }
                      fprintf(g_trf, "\n");
                  }
              }
              j += 5 + 4 * nn; continue;
          }
          if (op == 0x20 || op == 0x28 || op == 0x30 || op == 0x38) { j += 5; continue; }
          break;   /* a draw (its vertex size is not known here) or an unknown byte */
      }
      if ((texm || cpy) && size > 0x180) {
          fprintf(g_trf, "  dl %08x full (%u bytes):", addr, size);
          for (u32 k = 0; k < size && k < 0x4000; k++) fprintf(g_trf, "%s%02x", k % 4 ? "" : " ", b[k]);
          fprintf(g_trf, "%s\n", size > 0x4000 ? " ..." : "");
      }
    }
}
/* T99z21 gc2pc_cparrinval (Test 148, Super Mario Sunshine's FLUDD water): a display list or FIFO block the game built itself can point
 * the renderer's vertex arrays elsewhere with its own commands (CP registers 0xA0-0xAB, array bases: the game's model lists do).  The
 * host's record of which guest array it last handed the renderer for each attribute (g_fwd) did not see that, so the next draw that
 * used the host's array again was not handed it: forward_guest_array found its record unchanged and skipped the hand-over, and the
 * draw read the model's array instead.  The FLUDD water's droplets (texture coordinates 0..1 from a small static table) read a
 * model's texture coordinates: every droplet sampled the black edge of its mask, highlight and refraction textures, and the spray
 * was invisible (only the glow at the nozzle was left).  After a list or block, the attributes whose array base it may set (any
 * byte pair 08 Ax with x < 12 in it; a pair that is really vertex data only costs one more hand-over) are handed over again by the
 * next draw that uses them.  GC2PC_NO_CPARRINVAL=1 turns it off. */
static void cparr_forget(const uint8_t* b, u32 n) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_CPARRINVAL") != NULL;
    if (off || !b || n < 2) return;
    u32 m = 0;
    for (const uint8_t* p = b; (p = (const uint8_t*)memchr(p, 0x08, (size_t)(b + n - 1 - p))) != NULL; p++)
        if ((p[1] & 0xf0u) == 0xa0u && (p[1] & 0x0fu) < 12u) m |= 1u << (9 + (p[1] & 0x0fu));
    if (!m) return;
    u32 stale = 0;
    for (int a = 9; a < 21; a++) if ((m >> a & 1) && g_fwd[a].valid) { g_fwd[a].valid = false; stale |= 1u << a; }
    static unsigned nl; if (stale && nl++ < 3) fprintf(stderr, "[gx] T99z21: a display list sets its own vertex array bases (attributes %05x): the host's arrays are handed over again before the next draw that uses them\n", stale);
}
static u32 g_dl_call_n;   /* size of the list HLE(GXCallDisplayList) is calling (for dl_after_call) */
static void dl_after_call(u32 addr) {   /* T99 / T99d: the arrays a list set itself are no longer the host's in the renderer */
    const u32 m = dlsetmask_on() ? dl_setmask_of(addr) : g_dl_arrset_any;
    if (m) for (int a = 9; a < 21; a++) if (m >> a & 1) g_fwd[a].valid = false;
    { u32 n = g_dl_call_n; const uint8_t* b = dl_bytes(addr, &n); if (b && n && (addr & 0x3fffffffu) < ram_end()) cparr_forget(b, n); }   /* T99z21 */
}
/* T99z26 gc2pc_gxshadow (F-Zero GX: menus with large grey shapes, the machine-select screen as a cloud of loose triangles, a list
 * "could not decode" at a 17-byte vertex).  The SDK keeps the vertex descriptor, vertex formats and other state in a shadow and
 * writes it to the GPU only when a draw starts (__GXSetDirtyState, __GXSetVCD, __GXSetVAT).  The public GX calls run on the host
 * and keep the renderer's shadow; these internal flushes were the game's own code, working on the game's copy of the shadow,
 * which those host calls never update.  F-Zero's model code sets the descriptor (position, normal, texture coordinate) through
 * GXSetVtxDesc and then calls __GXSetDirtyState itself before sending a display list: the game's stale copy (position only) was
 * written and the list was read with 6-byte vertices.  Now the internal flushes write the renderer's shadow, which holds what the
 * game set.  GC2PC_NO_GXSHADOW=1: these calls write nothing (the game's own copies of them are not converted any more). */
extern "C" void __GXSetDirtyState(); extern "C" void __GXSetVCD(); extern "C" void __GXSetVAT();
static int gxshadow_on() { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_GXSHADOW") == NULL; return on; }
static void gxshadow_note(const char* n, u32 lr) { static unsigned k; if (k++ < 3) fprintf(stderr, "[gx] T99z26: the game calls the SDK's internal %s itself (lr %08x): the renderer's state is written\n", n, lr); }
HLE(__GXSetDirtyState) { gxshadow_note("__GXSetDirtyState", c->lr); if (!gxshadow_on()) return; gx_pre(); __GXSetDirtyState(); }
HLE(__GXSetVCD) { gxshadow_note("__GXSetVCD", c->lr); if (!gxshadow_on()) return; gx_pre(); __GXSetVCD(); }
HLE(__GXSetVAT) { gxshadow_note("__GXSetVAT", c->lr); if (!gxshadow_on()) return; gx_pre(); __GXSetVAT(); }
HLE(GXCallDisplayList) {
    CsWhere gc2pcCsw(6);   /* gc2pc_cpusplit */
    for (u32 m = 0; m < 8; m++) blitclamp_forget(m);   /* T99z7: the list may bind its own textures */
    g_cc_open = 0;   /* T99z7 gc2pc_cornerclear: a display list ends the corner window */
    { static int on = -1; static long from; static int per; static long lastf = -1; static int idx;   /* diagnostics: GC2PC_ONLYDL=<first frame> shows, from that frame on, only the display list whose per-frame number equals (frame - first frame); lists numbered from 0; frames past 12 show none */
      if (on < 0) { const char* e = getenv("GC2PC_ONLYDL"); on = e != NULL; from = e ? atol(e) : 0; }
      if (on && g_heartbeat >= from) { if (g_heartbeat != lastf) { lastf = g_heartbeat; idx = 0; } int k = idx++; per = (int)(g_heartbeat - from); if (k != per) return; } }
    g_fr_dl_n++; g_fr_dl_bytes += ARG(1);   /* T99t: what filled the renderer's upload buffer (gx_stage_report) */
    { u32 a = ARG(0) & 0x3fffffffu, n = ARG(1);
      if (a >= ram_end() || !n) { static unsigned k; if (k++ < 8) fprintf(stderr, "[gx] GXCallDisplayList(%08x, %u) outside main RAM - skipped (lr=%08x)\n", ARG(0), n, c->lr); return; }
      if (n > ram_end() - a) { static unsigned k; if (k++ < 8) fprintf(stderr, "[gx] GXCallDisplayList(%08x, %u) runs past main RAM - cut (lr=%08x)\n", ARG(0), n, c->lr); c->r[4] = ram_end() - a; } }
    g_dl_call_n = ARG(1);   /* T99z21 */
    dl_check(ARG(0), ARG(1)); gx_pre(); proj_sync(); fs_fill_dl(ARG(0), ARG(1)); dl_trace(ARG(0), ARG(1)); forward_dl_arrays(ARG(0), ARG(1)); if (ARG(1) > 0x80000) fprintf(stderr, "[ttyd] GXCallDisplayList big list: %u bytes\n", ARG(1));
    if (!g_dl_full.empty()) {   /* a list the game recorded that did not fit its buffer in the renderer's format (see HLE(GXBeginDisplayList)) */
        auto it = g_dl_full.find(ARG(0) & 0x3fffffffu);
        if (it != g_dl_full.end() && ARG(1) == it->second.size && dl_hash((const uint8_t*)gptr(ARG(0)), ARG(1)) == it->second.hash) { GXCallDisplayList(it->second.bytes.data(), (u32)it->second.bytes.size()); dl_after_call(ARG(0)); return; }
    }
    if (!g_dl_keep.empty()) {   /* T99h: a list whose bytes changed since it was recorded */
        auto it = g_dl_keep.find(ARG(0) & 0x3fffffffu);
        if (it != g_dl_keep.end() && ARG(1) >= it->second.size) {
            const uint8_t* gb = (const uint8_t*)gptr(ARG(0)); const DlKeep& k = it->second;
            if (dl_hash(gb, k.size) != k.hash) {
                const long bad = dl_first_bad(gb, ARG(1));
                if (bad >= 0 && dl_first_bad(k.bytes.data(), k.size) < 0) {
                    static unsigned nl; if (nl++ < 8) { u32 d = 0; while (d < k.size && gb[d] == k.bytes[d]) d++;
                        fprintf(stderr, "[gx] T99h: display list %08x was changed since it was recorded (first changed byte +%u: %02x, was %02x) and no longer reads as GPU commands (+%ld): the recording is drawn (lr=%08x)\n",
                                ARG(0), d, d < k.size ? gb[d] : 0, d < k.size ? k.bytes[d] : 0, bad, c->lr); }
                    GXCallDisplayList(k.bytes.data(), k.size); dl_after_call(ARG(0)); return;
                }
                static unsigned nm; if (nm++ < 3) fprintf(stderr, "[gx] T99h: display list %08x was changed since it was recorded and still reads as GPU commands: drawn as it is now (lr=%08x)\n", ARG(0), c->lr);
            }
        }
    }
    GXCallDisplayList(gptr(ARG(0)), ARG(1));
    dl_after_call(ARG(0));   /* T99: the list may have set its own arrays */
}

/* Guest command bytes a game wrote to memory and gave to the GPU through the GP FIFO (runtime/hle/extra.c GXSetGPFifo) */
extern "C" void gx_raw_xfb_copy_written(void);
extern "C" void gx_publish_stream(void);
extern "C" void gx_play_fifo(u32 addr, u32 n) {
    CsFifoTimer gc2pcCst;   /* gc2pc_cpusplit */
    u32 a = addr & 0x3fffffffu;
    if (!n || a >= ram_end() || n > ram_end() - a || n > 0x200000u) return;
    gx_pre_impl(); proj_sync(); for (int k = 9; k < 21; k++) if (g_vdesc[k] >= 2 || (g_fwd[k].valid && g_fwd[k].snap)) forward_guest_array(k);   /* T64: snapshots too (see forward_dl_arrays) */
    { static int dump = -1; static unsigned dn; if (dump < 0) dump = getenv("GC2PC_FIFODUMP") != NULL;   /* diagnostics: the guest command bytes of each replayed block, with the frame number */
      if (dump && dn < 4000 && n <= 512) { dn++; const u8* b = (const u8*)gptr(addr); fprintf(stderr, "[fifodump] frame %ld raw writes so far %u, %u bytes:", (long)g_heartbeat, g_rawwrites, n); for (u32 i = 0; i < n; i++) fprintf(stderr, " %02x", b[i]); fprintf(stderr, "\n"); } }
    shot_poll();   /* such a block usually holds the display copy: F12 / GC2PC_SHOT capture the frame it shows */
    g_rawwrites_at_block = g_rawwrites;
    { static int bt = -1; static unsigned lo, hi, dn; extern void rt_guest_backtrace(FILE*, const Ctx*, const char*); extern Ctx* hle_cur_ctx(void);
      if (bt < 0) { const char* e = getenv("GC2PC_FIFOBT"); bt = e != NULL; if (e) { lo = (unsigned)atoi(e); hi = strchr(e, ',') ? (unsigned)atoi(strchr(e, ',') + 1) : lo; if (!strcmp(e, "partial")) { lo = 0; hi = 0xfffffffeu; } } }
      if (bt && (unsigned)g_heartbeat >= lo && (unsigned)g_heartbeat <= hi && (hi != 0xfffffffeu || (g_rawwrites - g_rawwrites_prev < 400 && g_rawwrites - g_rawwrites_prev != 225 && g_rawwrites - g_rawwrites_prev != 325 && g_heartbeat > 800)) && dn++ < 400) { fprintf(stderr, "[fifobt] frame %ld, %u raw writes since the last block, guest stack:\n", (long)g_heartbeat, g_rawwrites - g_rawwrites_prev); rt_guest_backtrace(stderr, hle_cur_ctx(), "    "); } }
    g_rawwrites_prev = g_rawwrites;
    { static int xl = -1; static unsigned xn; if (xl < 0) xl = getenv("GC2PC_XFBLOG") != NULL;   /* diagnostics: which XFB each copy block writes */
      if (xl && xn < 3000) { const u8* b = (const u8*)gptr(addr); for (u32 i = 0; i + 5 <= n; i++) if (b[i] == 0x61 && b[i + 1] == 0x4b) { xn++; fprintf(stderr, "[xfb] copy block: %u words since the last block -> XFB %08x (thread %d, frame %ld)\n", g_rawwrites - g_rawwrites_at_block_prev, (((u32)b[i + 2] << 16 | b[i + 3] << 8 | b[i + 4]) << 5), 0, (long)g_heartbeat); break; } } }
    g_rawwrites_at_block_prev = g_rawwrites;
    GXCallDisplayList(gptr(addr), n);
    cparr_forget((const uint8_t*)gptr(addr), n);   /* T99z21: the block may point the renderer's vertex arrays elsewhere */
    { /* gc2pc_rawpresent: the block holds the game's copy-to-XFB (BP 0x52 with bit 14): the frame ends here */
      const u8* p = (const u8*)gptr(addr); bool xfb = false;
      for (u32 i = 0; i + 5 <= n && !xfb; i++) if (p[i] == 0x61 && p[i + 1] == 0x52 && (p[i + 3] & 0x40)) xfb = true;
      if (xfb) { g_gx_rawcopy_seen = 1; g_gx_frame_open = 0; g_gx_main_yielded = 0; gx_publish_stream(); gx_raw_xfb_copy_written(); } }
}
/* ----------------------------------------------------------- fifo / status */
/* (FIFO objects: runtime/hle/extra.c) */

extern "C" void hle_gx_init_fifo(u32 base, u32 size);
extern "C" u32 hle_gx_cpu_fifo(void);
static void gx_auto_init() {
    g_gx_inited = true;
    fprintf(stderr, "[ttyd] GX used before a recognised GXInit: initialising the renderer's GX state\n");
    GXInit(nullptr, 0);
}
/* T99z91 gc2pc_gxshadow (Resident Evil 4: the boot logos and the title came out black or one flat grey).  The SDK's GX library keeps a copy
 * of the GPU registers it writes (the shadow registers in __GXData): each copy carries its register number in its top byte, which
 * GXInit puts there.  The host replaces GXInit, so the game's own copies stayed 0.  A game that writes GPU registers with its own code
 * (Capcom's RE4 inlines GXSetTevColorIn, GXSetBlendMode, GXSetZMode and the like) took a copy, changed some fields and wrote it to
 * the FIFO: every such write went to register 0 (the general mode) instead of its own register, so the TEV, blend and depth state
 * were never set and the general mode was garbage.  Now:
 *  - after the host GXInit, the game's __GXData (found by hle_gxdata_find) gets the host's initial shadow registers, if they are still
 *    all 0 there (a fresh, never-initialised copy);
 *  - once the game has written a register to the FIFO itself, the two copies are kept the same: what a host GX function changes is
 *    copied into the game's __GXData after the call, and what the game writes is copied into the host's.
 * Only the register copies of the SDK's __GXData layout are touched (0x7C..0x207; checked against RE4's own GX code).
 * GC2PC_NO_GXSHADOW=1: off. */
#include "dolphin/gx/__gx.h"
extern "C" u32 hle_gxdata_find(Ctx* c);
static u32 g_gxs_ptr;          /* the game's __GXData (0: none) */
static bool g_gxs_sync;        /* the game has written a register itself: keep the copies the same */
struct GxsMap { u32 off; u32* host; };
static GxsMap g_gxs_map[96]; static int g_gxs_n; static int g_gxs_byreg[256]; static u32 g_gxs_last[96];
static u32 g_gxs_mask = 0xffffffu;
static void gxs_add(u32 off, u32* host, int reg) { if (g_gxs_n < 96) { if (reg >= 0 && reg < 256) g_gxs_byreg[reg] = g_gxs_n; g_gxs_map[g_gxs_n++] = {off, host}; } }
static void gxs_build() {
    for (int i = 0; i < 256; i++) g_gxs_byreg[i] = -1;
    g_gxs_n = 0;
    gxs_add(0x07c, &__gx->lpSize, 0x22);
    for (u32 i = 0; i < 8; i++) { gxs_add(0x0b8 + 4 * i, &__gx->suTs0[i], (int)(0x30 + 2 * i)); gxs_add(0x0d8 + 4 * i, &__gx->suTs1[i], (int)(0x31 + 2 * i)); }
    gxs_add(0x0f8, &__gx->suScis0, 0x20); gxs_add(0x0fc, &__gx->suScis1, 0x21);
    for (u32 i = 0; i < 8; i++) gxs_add(0x100 + 4 * i, &__gx->tref[i], (int)(0x28 + i));
    gxs_add(0x120, &__gx->iref, 0x27); gxs_add(0x124, &__gx->bpMask, 0x0f);
    gxs_add(0x128, &__gx->IndTexScale0, 0x25); gxs_add(0x12c, &__gx->IndTexScale1, 0x26);
    for (u32 i = 0; i < 16; i++) { gxs_add(0x130 + 4 * i, &__gx->tevc[i], (int)(0xc0 + 2 * i)); gxs_add(0x170 + 4 * i, &__gx->teva[i], (int)(0xc1 + 2 * i)); }
    for (u32 i = 0; i < 8; i++) gxs_add(0x1b0 + 4 * i, &__gx->tevKsel[i], (int)(0xf6 + i));
    gxs_add(0x1d0, &__gx->cmode0, 0x41); gxs_add(0x1d4, &__gx->cmode1, 0x42); gxs_add(0x1d8, &__gx->zmode, 0x40); gxs_add(0x1dc, &__gx->peCtrl, 0x43);
    gxs_add(0x204, &__gx->genMode, 0x00);
}
static bool gxs_off() { static int o = -1; if (o < 0) o = getenv("GC2PC_NO_GXSHADOW") != nullptr; return o != 0; }
static void gxs_init(Ctx* c) {
    if (gxs_off() || !__gx) return;
    const u32 g = hle_gxdata_find(c);
    if (!g) { fprintf(stderr, "[gx] T99z91: the game's __GXData was not found: its register copies are left as they are (gc2pc_gxshadow)\n"); return; }
    for (u32 o = 0x7c; o < 0x208; o += 4) if (LD32(g + o)) { fprintf(stderr, "[gx] T99z91: the game's __GXData at %08x already holds register copies: left as it is (gc2pc_gxshadow)\n", g); return; }
    gxs_build();
    for (int i = 0; i < g_gxs_n; i++) { ST32(g + g_gxs_map[i].off, *g_gxs_map[i].host); g_gxs_last[i] = *g_gxs_map[i].host; }
    g_gxs_ptr = g;
    fprintf(stderr, "[gx] T99z91: the game's __GXData at %08x got the host's initial register copies (gc2pc_gxshadow)\n", g);
}
static void gxs_post() {   /* after a host GX function: what it changed goes into the game's copies */
    if (!g_gxs_sync) return;
    for (int i = 0; i < g_gxs_n; i++) { const u32 v = *g_gxs_map[i].host; if (v != g_gxs_last[i]) { g_gxs_last[i] = v; ST32(g_gxs_ptr + g_gxs_map[i].off, v); } }
}
extern "C" void gc2pc_gxshadow_bp(u32 v) {   /* the game wrote BP register v>>24 itself (runtime/hw.c, game thread, stream order) */
    if (!g_gxs_ptr) return;
    const u32 reg = v >> 24;
    if (reg == 0xfe) { g_gxs_mask = v & 0xffffffu; return; }
    const u32 m = g_gxs_mask; g_gxs_mask = 0xffffffu;
    if (!g_gxs_sync) { g_gxs_sync = true; fprintf(stderr, "[gx] T99z91: the game writes GPU registers itself: its register copies and the host's are kept the same (gc2pc_gxshadow)\n"); }
    const int i = g_gxs_byreg[reg]; if (i < 0) return;
    const u32 nv = (reg << 24) | (((*g_gxs_map[i].host & ~m) | (v & m)) & 0xffffffu);
    *g_gxs_map[i].host = nv; g_gxs_last[i] = nv;
    if (m != 0xffffffu) ST32(g_gxs_ptr + g_gxs_map[i].off, nv);
}
HLE(GXInit) { g_gx_inited = true; gx_pre(); GXInit(gptr(ARG(0)), ARG(1)); hle_gx_init_fifo(ARG(0), ARG(1)); gxs_init(c); RET(hle_gx_cpu_fifo()); }   /* FIFO objects/registers: runtime/hle/extra.c */
HLE(GXGetFifoBase) { RET(LD32(ARG(0))); }
HLE(GXGetFifoSize) { RET(LD32(ARG(0) + 4)); }
/* T86: the last flag is "the GPU is stopped at the breakpoint".  The host GPU has always consumed everything up to an enabled breakpoint,
 * so it is at the breakpoint whenever one is enabled.  It was always 0: a game that drives its frame queue by polling this flag
 * (Spider-Man 2, Call of Duty 2: Big Red One - poll readIdle and brkpt, then read the token and move the breakpoint on) only ever left
 * its wait loop through its half-second timeout: 2 fps.  GC2PC_NO_BPSTATUS=1 reports 0 as before. */
extern "C" int hle_bp_armed(void);
HLE(GXGetGPStatus) { static int off = -1; if (off == -1) off = getenv("GC2PC_NO_BPSTATUS") != NULL;
    if (hle_vgpu()) hle_vgpu_status_spin();   /* T99z6 */
    ST8(ARG(0), 0); ST8(ARG(1), 0); ST8(ARG(2), 1); ST8(ARG(3), 1); ST8(ARG(4), (!off && (hle_vgpu() ? hle_vgpu_bp_reached() : hle_bp_armed())) ? 1 : 0); }   /* T99p: the GPU has met the breakpoint */
#ifndef TTYD_MOCK_GX
#include <dolphin/vi.h>
static GXRenderModeObj g_vi_mode; static int g_vi_cropped, g_scissor_below, g_vi_called; static unsigned g_scissor_frame;
static u32 g_pan[4]; static bool g_pan_on = false;   /* T99z77 gc2pc_vipan (HLE(VIConfigurePan)) */
static bool g_ft_on = false, g_ft_seen = false; static u32 g_ft_h = 0;   /* T99z77 gc2pc_fieldefb (field_tall_check) */
static int ft_enabled(); static bool ft_field(const GXRenderModeObj& m);
/* T65: a scissor box narrower than the screen follows the picture in widescreen.  The game gives it in its 4:3 coordinates, but in
 * widescreen everything drawn through the full screen is placed in the middle (2D squeezed by xscale, 3D widened), so a box
 * around a menu panel no longer covered the panel: Pokemon Colosseum's pop-up windows at 48:9 (scissor 52,114 199x211) clipped
 * their own dark background away, and the text was left over the cards behind it (fine at 4:3).  Such a box is now moved and
 * narrowed the same way (x' = centre + (x - centre) * xscale).  A box (nearly) as wide as the screen, offscreen work
 * (scratch rows) and partial viewports (captures) keep the game's values.  GC2PC_NO_WSSCISSOR=1 turns it off. */
static u32 g_sc_game[4] = {0, 0, 640, 480}; static int g_sc_have = 0;
/* T86: a box the game set while its viewport was a partial one belongs to that offscreen pass (a shadow or reflection capture) and keeps
 * the game's values until the game sets a scissor again, even after the viewport goes back to full screen.  SpongeBob Battle for Bikini
 * Bottom keeps its 256x256 capture scissor while it draws the last layers of a capture through a 640x480 viewport and copies 256x256;
 * moved to the middle (240,0 64x256), those layers landed outside the copied and cleared area: a black box on the picture at 48:9. */
static void sc_apply() {
    if (!g_sc_have) return;
    u32 l = g_sc_game[0], t = g_sc_game[1], w = g_sc_game[2], ht = g_sc_game[3];
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_WSSCISSOR") != NULL;
    if (!off && g_gx_xscale != 1.0f && !g_scr_on && g_vp_full && !g_sc_partial && !g_sc_boxoff && !g_sc_origin && w > 0 && (float)w < 0.9f * (float)g_efb_w) {
        const float cx = 0.5f * (float)g_efb_w, xs = g_gx_xscale;
        const float nl = cx + ((float)l - cx) * xs, nr = cx + ((float)(l + w) - cx) * xs;
        int il = (int)floorf(nl + 0.5f), ir = (int)floorf(nr + 0.5f); if (il < 0) il = 0; if (ir <= il) ir = il + 1;
        static unsigned nlog; if (nlog++ < 6) fprintf(stderr, "[ws] scissor %u,%u %ux%u follows the widescreen picture: %d,%u %dx%u\n", l, t, w, ht, il, t, ir - il, ht);
        l = (u32)il; w = (u32)(ir - il);
    }
    if (g_pm_minrow && t < g_pm_minrow) { const u32 b = t + ht; t = g_pm_minrow; ht = b > t ? b - t : 0; }   /* T99z62: the second pass draws into the bottom half */
    GXSetScissor(l, t, w, ht);
}
static void pm_scissor_apply() {
    if (g_sc_have) { sc_apply(); return; }
    GXSetScissor(0, g_pm_minrow, g_efb_w, g_efb_h - g_pm_minrow);
}
/* GXSetScissor: see VIConfigure (a cropped frame is uncropped once the game draws below the TV's lines in 30 frames). */
HLE(GXSetScissor) {
    gx_pre(); u32 l = ARG(0), t = ARG(1), w = ARG(2), ht = ARG(3);
    if (g_scr_on) {   /* scratch rows: the scissor is in EFB rows too */
        int nt = (int)t - (int)g_scr_y0, nh = (int)ht; if (nt < 0) { nh += nt; nt = 0; }
        if (nh <= 0 || nt >= (int)g_scr_h) { l = 0; w = g_scr_w; nt = 0; nh = (int)g_scr_h; } else if (nt + nh > (int)g_scr_h) nh = (int)g_scr_h - nt;
        t = (u32)nt; ht = (u32)nh;
    }
    if (g_vi_cropped && t + ht > g_vi_mode.viHeight && g_scissor_frame != g_stat_copydisp) {
        g_scissor_frame = g_stat_copydisp;
        if (++g_scissor_below >= 30) {
            g_vi_cropped = 0; fprintf(stderr, "[ttyd] VIConfigure: the game draws below line %u; showing all %u lines\n", g_vi_mode.viHeight, g_vi_mode.efbHeight);
            GXRenderModeObj m = g_vi_mode; VIConfigure(&m);
        }
    }
    g_sc_game[0] = l; g_sc_game[1] = t; g_sc_game[2] = w; g_sc_game[3] = ht; g_sc_have = 1; g_sc_partial = !g_vp_full && w > 0 && (float)w < 0.9f * (float)g_efb_w;
    /* T97: a box in the top-left corner of the EFB, narrower AND shorter than the screen, is where a game renders a texture before copying it
     * (Tiger Woods PGA Tour 2005: scissor 0,0 257x257 under a full-screen viewport, then GXCopyTex 256x256 from 0,0; its camera "draws into a
     * shown frame" too, so the render-to-texture rule did not keep it).  Widescreen moved that box to the middle (192,0 64x257) and widened its
     * 3D: the copied textures held a sliver of the scene (the glitchy, brightly coloured course).  Such a box now keeps the console's shape for
     * 2D and 3D, like an offscreen pass (see gc2pc_scissor_boxoff).  GC2PC_NO_SCORIGIN=1 = old. */
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_SCORIGIN") != NULL;
      const int was = g_sc_origin;
      g_sc_origin = !off && !g_scr_on && l == 0 && t == 0 && w > 0 && ht > 0 && (float)w < 0.9f * (float)g_efb_w && (float)ht < 0.9f * (float)g_efb_h;
      if (g_sc_origin && !was) { static unsigned nl; if (nl++ < 3) fprintf(stderr, "[ws] T97: scissor 0,0 %ux%u in the EFB corner: texture capture, drawn at the console's shape\n", w, ht); } }
    sc_apply();
}
extern "C" int hle_launcher_mode(void);   /* T99z58 (vi_dvd_pad.c): the GameCube menu launcher is running */

/* The game's GXRenderModeObj (608 px wide EFB etc.): Aurora must know it or the picture is mapped onto a 640-wide target. */
HLE(VIConfigure) {
    u32 rm = ARG(0);
    g_pan_on = false; g_ft_on = false;   /* T99z77: a new mode shows its whole frame (the SDK resets the pan) */
    if (!rm) { VIConfigure(nullptr); return; }
    g_vi_called = 1;
    GXRenderModeObj h; memset(&h, 0, sizeof h);
    h.fbWidth = LD16(rm + 4); h.efbHeight = LD16(rm + 6); h.xfbHeight = LD16(rm + 8);
    h.viXOrigin = LD16(rm + 10); h.viYOrigin = LD16(rm + 12); h.viWidth = LD16(rm + 14); h.viHeight = LD16(rm + 16);
    /* T99z58 gc2pc_onepass (launcher only: the empty-drive folder of the GameCube boot ROM's menu): an anti-aliased mode draws each
     * frame in two halves (EFB 226 lines, XFB 448) and copies them to two places of the XFB.  The renderer shows each display copy
     * as a whole frame, so the menu showed its top half, stretched, and a black frame in turn.  The mode is made one-pass (AA off,
     * EFB = XFB height) in the program's own GXRenderModeObj, so its own code draws whole frames.  GC2PC_NO_ONEPASS=1: off. */
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_ONEPASS") != NULL;
      if (!off && hle_launcher_mode() && LD8(rm + 0x19) && h.efbHeight < h.xfbHeight && h.xfbHeight <= 528) {
          fprintf(stderr, "[ttyd] T99z58: the anti-aliased two-pass mode (EFB %u of %u lines) is drawn in one pass\n", h.efbHeight, h.xfbHeight);
          ST8(rm + 0x19, 0); ST16(rm + 6, h.xfbHeight); h.efbHeight = h.xfbHeight; g_onepass_on = true;
      } }
    fprintf(stderr, "[ttyd] VIConfigure: fb %ux%u (xfb height %u, vi %ux%u at x %u)\n", h.fbWidth, h.efbHeight, h.xfbHeight, h.viWidth, h.viHeight, h.viXOrigin);
    if (h.fbWidth && h.efbHeight && h.fbWidth <= 640 && h.efbHeight <= 528) { g_efb_w = h.fbWidth; g_efb_h = h.efbHeight; }
    /* The TV shows only viHeight lines of the frame: a 480-line frame on a 448-line VI has 32 lines the TV never shows.
     * Games made for that (Strikers scissors every frame to 448 lines) leave them undrawn, and showing them would add a
     * bar, so the renderer is told the frame is viHeight lines tall.  Games that do draw there (scissor reaching below
     * viHeight: Mario Superstar Baseball, Godzilla, Harvest Moon, Star Fox cutscenes) lost their bottom 32 lines that
     * way, so once a game keeps drawing below the VI height the whole frame is shown again, as Dolphin does. */
    g_vi_mode = h; g_vi_cropped = 0; g_scissor_below = 0;
    if (h.viHeight && h.xfbHeight > h.viHeight && h.viHeight != 2 * h.xfbHeight && h.efbHeight == h.xfbHeight) {
        fprintf(stderr, "[ttyd] VIConfigure: showing the top %u of %u lines (what the TV shows)\n", h.viHeight, h.efbHeight);
        h.efbHeight = h.viHeight; h.xfbHeight = h.viHeight; g_vi_cropped = 1;
    }
    if (g_ft_seen && ft_enabled() && ft_field(g_vi_mode) && g_ft_h > h.efbHeight) {   /* T99z77 gc2pc_fieldefb: this game draws below its field */
        h.efbHeight = (u16)g_ft_h; g_efb_h = g_ft_h; g_ft_on = true;
        fprintf(stderr, "[gx] T99z77: field mode %ux%u: the renderer's EFB is %u lines tall (this game draws below its lines)\n", g_vi_mode.fbWidth, g_vi_mode.efbHeight, g_ft_h);
    }
    VIConfigure(&h);
}
/* T99z77 gc2pc_vipan: VIConfigurePan(x, y, w, h) makes the video interface show only that part of the frame buffer, stretched over the
 * screen (its horizontal scaler widens it to the screen width; the lines keep their height).  The runtime ran the SDK's own version,
 * which only set registers nothing reads, and the whole frame was shown.  The Zelda: Collector's Edition NES games draw their
 * 256x228 picture at 34,14 of a 640x240 frame and show it with VIConfigurePan(32, 8, 256, 232): the picture sat small in the
 * top-left corner.  The part the VI shows is now what is presented (gc2pc_presentcrop in the renderer).  VIConfigure shows the
 * whole frame again, as on the console.  GC2PC_NO_VIPAN=1: the whole frame, as before. */
HLE(VIConfigurePan) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_VIPAN") != NULL;
    const u32 x = ARG(0) & 0xffffu, y = ARG(1) & 0xffffu, w = ARG(2) & 0xffffu, h = ARG(3) & 0xffffu;
    const u32 fw = g_vi_mode.fbWidth ? g_vi_mode.fbWidth : 640u, fh = g_vi_mode.xfbHeight ? g_vi_mode.xfbHeight : 480u;
    const bool on = !off && w >= 16u && h >= 16u && x + w <= fw && y + h <= fh && (x || y || w < fw || h < fh);
    if (on != g_pan_on || (on && (g_pan[0] != x || g_pan[1] != y || g_pan[2] != w || g_pan[3] != h))) {
        static unsigned nl; if (nl++ < 8) fprintf(stderr, "[vi] T99z77: VIConfigurePan(%u, %u, %u, %u) on a %ux%u frame: %s\n", x, y, w, h, fw, fh, on ? "that part is shown, stretched over the screen" : "the whole frame is shown");
    }
    g_pan_on = on; g_pan[0] = x; g_pan[1] = y; g_pan[2] = w; g_pan[3] = h;
    /* T99z89 gc2pc_pan43 (Zelda Collector's Edition: the NES games broken at 48:9).  A game that shows only a small part of its frame
     * through the VI pan (at most three quarters of its width; the NES emulator draws the 256-wide NES picture and shows that part) is
     * a framebuffer picture, not a screen with a 2D layer: widescreen squeezed its 2D draws into the middle of the EFB (some of them;
     * captures kept the console's shape), while the shown part was taken where it would be on the console, so the screen showed the
     * wrong part.  From the first such pan on, its 2D draws keep the console's shape and the shown part is presented at 4:3 in the
     * middle of the window.  GC2PC_NO_PAN43=1: off. */
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_PAN43") != NULL;
      if (on && !off && !g_pan43 && (u32)w * 4u <= fw * 3u) { g_pan43 = true; g_papplied = -1;
          fprintf(stderr, "[vi] T99z89: the game shows a %ux%u part of its %ux%u frame: its 2D picture keeps the console's shape and is shown at 4:3\n", w, h, fw, fh); } }
}
/* T99z77 gc2pc_fieldefb: a field mode (each of its 240 lines shown twice: 640x240 on a 480-line VI) gives the renderer a 240-line EFB,
 * but the console's EFB always has 528 lines and a game may draw below its frame there.  The CE NES games draw each scanline of the
 * NES picture into EFB rows 136..364 (through a 640x480 viewport from row 0) and copy that area to a texture: every row past 240 was
 * lost (dotted letters, sprites as streaks).  Once a field-mode game sets a full-width viewport from row 0 that reaches past its
 * lines, the renderer's EFB gets that viewport's height (at most 528) in this game's field modes, and only the display copy's lines
 * are presented, stretched over the screen as the VI does (gc2pc_presentcrop).  GC2PC_NO_FIELDEFB=1: as before. */
static int ft_enabled() { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_FIELDEFB") == NULL; return on; }
static bool ft_field(const GXRenderModeObj& m) { return m.fbWidth && m.efbHeight && m.efbHeight == m.xfbHeight && m.efbHeight <= 288u && m.viHeight >= 2u * m.xfbHeight; }
static void field_tall_check(f32 l, f32 t, f32 w, f32 h) {
    if (g_ft_on || !g_vi_called || !ft_enabled() || !ft_field(g_vi_mode)) return;
    if (t != 0.0f || l > 0.5f || w < 0.9f * (f32)g_efb_w || h > 528.0f || h < (f32)g_vi_mode.efbHeight + 16.0f) return;
    g_ft_seen = true; g_ft_h = (u32)ceilf(h); g_ft_on = true; g_efb_h = g_ft_h;
    GXRenderModeObj m = g_vi_mode; m.efbHeight = (u16)g_ft_h; VIConfigure(&m);
    fprintf(stderr, "[gx] T99z77: field mode %ux%u: the game draws below its lines (viewport %gx%g from row 0): the renderer's EFB is %u lines tall; the display copy's lines are shown\n", g_vi_mode.fbWidth, g_vi_mode.efbHeight, w, h, g_ft_h);
}
/* T99z77: at each display copy that is shown, the part of the EFB the console would show (the display copy's source, then the VI's
 * pan of it) goes to the present pass.  Only with a pan or a tall field EFB; otherwise the whole EFB, as before.  In widescreen the
 * 2D picture is squeezed into the middle (g_gx_xscale), so the part is taken there and shown over the middle of the screen. */
static void present_crop_latch() {
    float c[6] = {0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
    if (g_pan43 && g_gx_xscale > 0.1f && g_gx_xscale < 0.999f) { c[4] = 0.5f - 0.5f * g_gx_xscale; c[5] = 0.5f + 0.5f * g_gx_xscale; }   /* T99z89: at 4:3 */
    if ((g_pan_on || g_ft_on) && g_efb_w && g_efb_h) {
        const float W = (float)g_efb_w, H = (float)g_efb_h, ys = g_dsp_yscale > 0.01f ? g_dsp_yscale : 1.0f;
        const float sx = (float)g_dsp_src[0], sy = (float)g_dsp_src[1];
        const float sw = (float)(g_dsp_src[2] ? g_dsp_src[2] : g_vi_mode.fbWidth), sh = (float)(g_dsp_src[3] ? g_dsp_src[3] : g_vi_mode.efbHeight);
        float x0 = sx, y0 = sy, x1 = sx + sw, y1 = sy + sh;
        if (g_pan_on) { x0 = sx + (float)g_pan[0]; x1 = x0 + (float)g_pan[2]; y0 = sy + (float)g_pan[1] / ys; y1 = y0 + (float)g_pan[3] / ys; }
        if (x1 > sx + sw) x1 = sx + sw;
        if (y1 > sy + sh) y1 = sy + sh;
        if (x1 > W) x1 = W;
        if (y1 > H) y1 = H;
        if (x1 - x0 >= 8.0f && y1 - y0 >= 8.0f) {
            c[0] = x0 / W; c[1] = y0 / H; c[2] = x1 / W; c[3] = y1 / H;
            if (g_gx_xscale > 0.1f && g_gx_xscale < 0.999f && !g_pan43) {
                const float xs = g_gx_xscale; c[0] = 0.5f + (c[0] - 0.5f) * xs; c[2] = 0.5f + (c[2] - 0.5f) * xs; c[4] = 0.5f - 0.5f * xs; c[5] = 0.5f + 0.5f * xs;
            }
        }
        static float last[4] = {-1, -1, -1, -1};
        if (c[0] != last[0] || c[1] != last[1] || c[2] != last[2] || c[3] != last[3]) {
            static unsigned nl; if (nl++ < 8) fprintf(stderr, "[vi] T99z77: shown part of the %gx%g EFB: x %g..%g, y %g..%g\n", W, H, x0, x1, y0, y1);
            memcpy(last, c, sizeof last);
        }
    }
    /* T99z89: with no part chosen, the renderer only moves the picture when a crop is set: a crop starting 0.1% in shows the whole EFB
     * at 4:3 in the middle (the NES emulator's own messages before its pan). */
    if (g_pan43 && g_gx_xscale > 0.1f && g_gx_xscale < 0.999f && c[0] <= 0.001f && c[1] <= 0.001f && c[2] >= 0.999f && c[3] >= 0.999f) c[0] = 0.0011f;
    memcpy(gc2pc_present_crop, c, sizeof c);
}
/* The picture size of a game that sets up the VI itself: the display copy says how many lines the picture has (THPS3 copies 640x448
 * and 640x240 frames into a 480-line EFB; the bottom 32 lines stayed black).  GC2PC_NO_DISPSIZE switches it off. */
static void disp_src_apply(u32 w, u32 h) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_DISPSIZE") != NULL;
    if (off || g_vi_called || !w || !h || w > 640 || h > 528 || (w == g_efb_w && h == g_efb_h)) return;
    fprintf(stderr, "[ttyd] display copy %ux%u and the game never called VIConfigure: the picture is %ux%u\n", w, h, w, h);
    GXRenderModeObj m; memset(&m, 0, sizeof m); m.fbWidth = (u16)w; m.efbHeight = (u16)h; m.xfbHeight = (u16)h; m.viWidth = 640; m.viHeight = (u16)h;
    g_efb_w = w; g_efb_h = h; g_vi_mode = m; g_vi_cropped = 0; g_scissor_below = 0; VIConfigure(&m);
}
extern "C" void gx_xfb_dims(unsigned* w, unsigned* h) { *w = g_vi_mode.fbWidth ? g_vi_mode.fbWidth : 640; *h = g_vi_mode.xfbHeight ? g_vi_mode.xfbHeight : 480; }
#else
HLE(VIConfigure) {}
HLE(VIConfigurePan) {}
static void field_tall_check(f32, f32, f32, f32) {}
static void present_crop_latch() {}
static void sc_apply() {}
static void disp_src_apply(u32, u32) {}
HLE(GXSetScissor) { gx_pre(); GXSetScissor(ARG(0), ARG(1), ARG(2), ARG(3)); }
#endif
HLE(GXAbortFrame) { /* Aurora has no equivalent; nothing to abort */ }
/* Destination alpha: with it enabled every written pixel gets this constant in its alpha channel (Sunshine uses it to reset the
 * shadow-volume alpha before the shadow passes).  Was an empty stub before. */
HLE(GXSetDstAlpha) { gx_pre(); GXSetDstAlpha(ARG(0) & 0xff ? true : false, (u8)ARG(1)); }
HLE(GXSetBlendMode) {
    gx_pre(); GXBlendMode t = (GXBlendMode)ARG(0); GXBlendFactor sf = (GXBlendFactor)ARG(1), df = (GXBlendFactor)ARG(2); GXLogicOp op = (GXLogicOp)ARG(3);
    if (t == GX_BM_LOGIC) {   /* Aurora implements only CLEAR/COPY/NOOP: approximate OR as additive, others as COPY */
        if (op == GX_LO_OR) { t = GX_BM_BLEND; sf = GX_BL_ONE; df = GX_BL_ONE; }
        else if (op != GX_LO_CLEAR && op != GX_LO_NOOP) op = GX_LO_COPY;
    }
    GXSetBlendMode(t, sf, df, op);
}
HLE(GXReadXfRasMetric) { for (int i = 0; i < 4; i++) ST32(ARG(i), 0); }
/* GXAdjustForOverscan, exactly as the SDK computes it (the earlier version only moved the VI window, so a game that shrinks
 * its picture for overscan - Strikers and Mario Superstar Baseball call it with hor=30, ver=16 - kept an EFB/XFB of 480 lines
 * under a 448-line VI window: the picture was cut or got a black bar, and the games laid out their screens for 480 lines).
 * GC2PC_OLD_OVERSCAN=1 restores the old behaviour. */
HLE(GXAdjustForOverscan) {  /* GXRenderModeObj* in, out, u16 hor, u16 ver */
    static int old = -1; if (old < 0) old = getenv("GC2PC_OLD_OVERSCAN") != NULL;
    u32 in = ARG(0), out = ARG(1); u16 hor = (u16)ARG(2), ver = (u16)ARG(3);
    u16 hor2 = (u16)(hor * 2), ver2 = (u16)(ver * 2);
    u32 tv = LD32(in), xmode = LD32(in + 0x14); u16 fbw = LD16(in + 4), efbh = LD16(in + 6), xfbh = LD16(in + 8);
    u16 vx = LD16(in + 10), vy = LD16(in + 12), vw = LD16(in + 14), vh = LD16(in + 16);
    if (in != out) memcpy(MP(out), MP(in), 0x3c);
    fprintf(stderr, "[ttyd] GXAdjustForOverscan(hor=%u, ver=%u): in fb %ux%u xfb %u vi %ux%u at (%u,%u)\n", hor, ver, fbw, efbh, xfbh, vw, vh, vx, vy);
    if (!old && xfbh) {
        u32 verf = ((u32)ver2 * efbh) / xfbh;
        ST16(out + 4, (u16)(fbw - hor2)); ST16(out + 6, (u16)(efbh - verf));
        ST16(out + 8, (xmode == 0 /* VI_XFBMODE_SF */ && !(tv & 2)) ? (u16)(efbh - verf) : (u16)(xfbh - ver2));
    }
    ST16(out + 0x0a, (u16)(vx + hor)); ST16(out + 0x0c, (u16)(vy + ver));
    ST16(out + 0x0e, (u16)(vw - hor2)); ST16(out + 0x10, (u16)(vh - ver2));
}

/* ----------------------------------- functions absent from Aurora (no-ops) */
static u32 g_draw_sync = 0;
extern "C" void hle_gx_token_reached(u32 token); extern "C" void hle_gx_draw_done_reached(void);
static int sync_trace(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_SYNCTRACE") != 0; return t; }
/* The host renderer has consumed every command already, so a token is reached as soon as it is set - except for the
 * first read right after: on the console the CPU reads the token register while the GPU is still drawing, and sees
 * the previous token.  Games pace themselves on that: Tak and the Power of Juju waits until the token of the frame
 * before is read back and calls its "Graphics FIFO hang" handler when only the new one ever shows.  A game that spins
 * until its new token appears reads it one poll later. */
static u32 g_draw_sync_prev = 0; static int g_draw_sync_fresh = 0;
extern "C" int g_host_drawdone;   /* T62: hle/extra.c (runtime/hw.c pe_irq_on) */
/* T90: the graphics chip's token register.  A token is a PE register write (BP 0x47/0x48) in the command stream; the register
 * changes when the GPU reaches it.  Only tokens set with the host GXSetDrawSync were known here, so a game that writes its tokens
 * itself - into its FIFO, into display lists, or through GX code the tool did not name - always read back 0 through the host
 * GXReadDrawSync.  Call of Duty 2: Big Red One waits for its token after every part of a frame (f_8023b830: GPU idle at the
 * breakpoint, then the token, whose low byte says how far through its command table the GPU is); it never matched, so every
 * wait ended on the game's own half-second timeout: 2 fps and a green screen.  Aurora's command processor runs on its own
 * thread like the real GPU, and now reports every token write it carries out (CMakeLists patch gc2pc_petoken ->
 * gc2pc_gpu_pe), so the register holds what the GPU has really reached, whichever way the token got into the stream.
 * GXReadDrawSync returns it when a stream token came after the last host GXSetDrawSync.  GC2PC_NO_GPUTOKEN=1 = old. */
static std::atomic<u32> g_gpu_tok{0}, g_gpu_tok_seq{0}, g_gpu_finish_seq{0}; static u32 g_hle_tok_at = 0;
extern "C" void gc2pc_gpu_pe(unsigned int reg, unsigned int value) {   /* Aurora's command thread (regs.cpp) */
    if (reg == 0x47 || reg == 0x48) { g_gpu_tok.store(value & 0xffffu, std::memory_order_relaxed); g_gpu_tok_seq.fetch_add(1, std::memory_order_release); }
    else if (reg == 0x45 && (value & 2u)) g_gpu_finish_seq.fetch_add(1, std::memory_order_release);
}
extern "C" unsigned gc2pc_gpu_token(int* valid) {   /* (for other host code) the token the GPU has reached; valid = a stream token was seen */
    if (valid) *valid = g_gpu_tok_seq.load(std::memory_order_acquire) != 0;
    return g_gpu_tok.load(std::memory_order_relaxed);
}
static int gputok_on() { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_GPUTOKEN") == NULL; return t; }
extern "C" int hle_host_token_hold(u32 token);   /* T99h: hle/extra.c */
HLE(GXSetDrawSync) { g_host_drawdone = 1;
    if (sync_trace()) fprintf(stderr, "[sync] GXSetDrawSync(%04x) lr=%08x\n", ARG(0) & 0xffff, c->lr);
    g_draw_sync_prev = g_draw_sync;
    g_draw_sync = ARG(0) & 0xffff; g_draw_sync_fresh = 1; g_hle_tok_at = g_gpu_tok_seq.load(std::memory_order_acquire);
    if (hle_vgpu()) { hle_vgpu_written(4); hle_vgpu_event(0 /* VG_TOK_HOST */, ARG(0) & 0xffff); hle_vgpu_flush(); }   /* T99p: reached when the GPU gets there; T99x: GXFlush after it, as the SDK's */
    else if (!hle_host_token_hold(ARG(0))) hle_gx_token_reached(ARG(0));   /* T99h: behind an armed breakpoint it waits (hle/extra.c) */
}
extern "C" int hle_bp_tokmode(void); extern "C" int hw_pe_token_reached(u16* t);
HLE(GXReadDrawSync) {
    { unsigned short t, p; if (hle_vgpu_token(&t, &p)) {   /* T99p: the token register holds what the GPU has got to */
        hle_vgpu_read_spin(); hle_vgpu_token(&t, &p);
        u32 v = (g_draw_sync_fresh && t == g_draw_sync) ? p : t; g_draw_sync_fresh = 0;   /* the first read right after a GXSetDrawSync: the previous one (see above) */
        static unsigned n; if (sync_trace() && n++ < 40) fprintf(stderr, "[sync] GXReadDrawSync -> %04x (GPU model) lr=%08x\n", v, c->lr);
        RET(v); return; } }
    /* T99: a game whose tokens wait behind its GPU breakpoint (hle/extra.c hle_bp_holding) reads the last token the GPU got past,
     * not the last one the renderer processed (that one can be behind the breakpoint). */
    if (hle_bp_tokmode()) { u16 t; if (hw_pe_token_reached(&t)) { RET(t); return; } }
    if (gputok_on()) { const u32 sq = g_gpu_tok_seq.load(std::memory_order_acquire);
        if (sq != g_hle_tok_at) { const u32 v = g_gpu_tok.load(std::memory_order_relaxed);
            static unsigned nl; if (nl++ == 0) fprintf(stderr, "[sync] T90: the game writes its own sync tokens: GXReadDrawSync returns the token the GPU has reached (%04x)\n", v);
            if (sync_trace() && nl < 40) fprintf(stderr, "[sync] GXReadDrawSync -> %04x (GPU) lr=%08x\n", v, c->lr);
            RET(v); return; } }
    u32 v = g_draw_sync_fresh ? g_draw_sync_prev : g_draw_sync; g_draw_sync_fresh = 0;
    static unsigned n; if (sync_trace() && n++ < 40) fprintf(stderr, "[sync] GXReadDrawSync -> %04x lr=%08x\n", v, c->lr);
    RET(v);
}
HLE(GXDrawDone) { g_host_drawdone = 1; gx_pre(); tlut_refill(); GXDrawDone();
    if (hle_vgpu()) { hle_vgpu_written(4); hle_vgpu_event(1 /* VG_DD_HOST */, 0); hle_vgpu_sync_wait(); } else hle_gx_draw_done_reached(); }   /* T99p */
HLE(GXPeekARGB) { if (ARG(2)) ST32(ARG(2), peek_get(1, ARG(0) & 0xffff, ARG(1) & 0xffff, 0)); }   /* T94: see peek_get */
HLE(GXPeekZ) { if (ARG(2)) ST32(ARG(2), peek_get(0, ARG(0) & 0xffff, ARG(1) & 0xffff, 0x00ffffffu)); }
/* bounding box: computed by the renderer from the transformed geometry of every draw since the last clear
 * (runtime/patches/bbox.inc).  void GXReadBoundingBox(u16* left, u16* top, u16* right, u16* bottom) */
#ifdef TTYD_MOCK_GX
extern "C" void gx_sync_drain(void) {}   /* T99z92 gc2pc_syncdrain: nothing to catch up without a renderer */
#endif
#ifndef TTYD_MOCK_GX
extern "C" void gc2pc_bbox_clear(void); extern "C" void gc2pc_bbox_read(unsigned short out[4]);
namespace aurora::gx::fifo { void drain(); }
/* T99z92 gc2pc_syncdrain (Pokemon XD battles: Pokemon models "exploding" into huge flat shapes and thin streaks running the whole
 * height of the screen during move animations, at every aspect ratio).  The renderer reads the game's memory - vertex arrays, display
 * lists, textures - on its own FIFO thread, a little after the game hands it the commands.  The modelled GPU (T99p) told the game that
 * a token, a draw-done or a breakpoint had been reached as soon as the commands before it were handed over, so the game, believing the
 * GPU had finished with them, rewrote those buffers (next model's vertices, next effect's strips) while the renderer's thread was still
 * reading them: some vertices of a draw came from the new data.  Now the renderer's thread catches up (fifo::drain) before the game is
 * told the GPU reached such a point, as the console's GPU had finished reading by then.  GC2PC_NO_SYNCDRAIN=1: as before. */
namespace aurora::gfx { bool gc2pc_recording_active() noexcept; }
extern "C" void gx_sync_drain(void) {
    static int off = -1;
    if (off < 0) { off = getenv("GC2PC_NO_SYNCDRAIN") != NULL;
        fprintf(stderr, "[gpu] T99z92 gc2pc_syncdrain: the renderer finishes reading the game's memory before the game is told the GPU reached a token, draw-done or breakpoint%s\n", off ? " (off: GC2PC_NO_SYNCDRAIN)" : ""); }
    if (off || g_in_begin || g_in_dl) return;
    if (!aurora::gfx::gc2pc_recording_active()) return;
    /* T99z94 gc2pc_drainsafe (Mario Power Tennis: black boot logos, squashed players, flashing shadows; the renderer log full of
     * "needs 4 more bytes, 0 left in its command list" and "unknown opcode").  The catch-up could come while the game was writing a
     * GPU command itself, byte by byte (a BP register write is 0x61 and then 4 bytes): the renderer was handed the stream up to
     * the middle of that command, so the command was cut in two, both halves were read as garbage and the rest of each command list
     * was skipped.  The GXFlush before it also put the host's pending GX state in between the game's own register writes, in a
     * different order than the console sends them.  Now the catch-up (GXFlush and drain, as T99z92) only happens while the stream
     * ends at a command boundary: not while the game's raw bytes went to the renderer with their boundaries unknown since its last
     * GX call (its own draws, unknown bytes).  Then the game is told as before, without the catch-up.  GC2PC_NO_DRAINSAFE=1: as
     * T99z92 (GXFlush and drain at every such point). */
    static int unsafe_ok = -1; if (unsafe_ok < 0) unsafe_ok = getenv("GC2PC_NO_DRAINSAFE") != NULL;
    if (!unsafe_ok && g_rk_state == 0 && g_raw_open) {
        static unsigned long long nskip = 0;
        if (nskip++ == 0) fprintf(stderr, "[gpu] T99z94 gc2pc_drainsafe: the game is writing GPU commands itself with their boundaries unknown: the renderer is not caught up in the middle of them\n");
        return;
    }
    static unsigned long long n = 0, ns = 0; const unsigned long long t0 = gc2pc_now_ns();
    GXFlush();
    aurora::gx::fifo::drain();
    ns += gc2pc_now_ns() - t0; n++;
    if ((n & 0x3fff) == 0) fprintf(stderr, "[gpu] T99z92: %llu catch-ups so far, %.2f ms waited on average\n", n, (double)ns / (double)n / 1e6);
}
HLE(GXClearBoundingBox) {   /* the SDK's PE register writes, in command order: the box is armed when the renderer reaches them (no stall) */
    gx_pre();
    aurora::gx::fifo::write_u8(0x61); aurora::gx::fifo::write_u32(0x550003ffu);   /* BP 0x55: left 1023, right 0 */
    aurora::gx::fifo::write_u8(0x61); aurora::gx::fifo::write_u32(0x560003ffu);   /* BP 0x56: top 1023, bottom 0 */
}
HLE(GXReadBoundingBox) {
    gx_pre(); tlut_refill(); GXFlush(); aurora::gx::fifo::drain();   /* every draw issued so far has been processed */
    unsigned short b[4]; gc2pc_bbox_read(b);
    /* T99z17 gc2pc_bboxwide (Paper Mario TTYD: the X-Naut crowd shows only the middle of each henchman, arms and the sides of the head cut
     * off).  The renderer measures the box in the game's pixels but with the projection the draws were really made with, so at a wide
     * window every draw since the clear is squeezed by the widescreen factor about the screen centre (2D layer) or widened the same way
     * (3D).  TTYD draws each henchman from ~15 sprite pieces (game x 264..340), reads the box (296..311: the squeezed figure) and copies
     * that rectangle; T99z2 then re-aims the copy at where a console rectangle lies in the wide picture, squeezing it a second time
     * (x 302..306), so only the middle quarter of the figure was captured.  The box is now given back in the console's terms, with the
     * same rule T99z2 uses for the copy (all draws since the last copy at one factor about one centre).  GC2PC_NO_BBOXWIDE=1: off. */
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_BBOXWIDE") != NULL;
      if (!off && capsq_on() && b[2] >= b[0] && b[3] >= b[1] && g_capsq_n && !g_capsq_mixcx && g_capsq_fmax == g_capsq_fmin && g_capsq_fmax < 0.999f && g_capsq_fmax > 0.01f) {
          const float f = g_capsq_fmax, cx = g_capsq_cx;
          const float l = cx + ((float)b[0] - cx) / f, r = cx + ((float)b[2] + 1.0f - cx) / f - 1.0f;
          const float lim = (float)(g_efb_w ? g_efb_w - 1 : 1023);
          const unsigned short nl = (unsigned short)fmaxf(0.0f, floorf(l)), nr = (unsigned short)fminf(lim, ceilf(r));
          static unsigned nlog; if (nlog++ < 4) fprintf(stderr, "[ws] T99z17: bounding box x %u..%u of draws squeezed by %.3f about %.1f: given as %u..%u (the console's)\n", b[0], b[2], f, cx, nl, nr);
          b[0] = nl; b[2] = nr;
      } }
    for (int i = 0; i < 4; i++) if (ARG(i)) ST16(ARG(i), b[i]);
    if ((g_trf && g_gx_trace == 2) || (g_gx_trace == 0 && g_trb_on)) { g_tro = g_gx_trace == 2 ? g_trf : nullptr; tpf("  bbox = %u %u %u %u\n", b[0], b[1], b[2], b[3]); }
}
#else
HLE(GXClearBoundingBox) {}
HLE(GXReadBoundingBox) { for (int i = 0; i < 4; i++) if (ARG(i)) ST16(ARG(i), i < 2 ? 1023 : 0); }
#endif
HLE(GXSetGPMetric) {} HLE(GXClearGPMetric) {} HLE(GXReadGP0Metric) { RET(0); } HLE(GXReadGP1Metric) { RET(0); }
HLE(GXSetVCacheMetric) {} HLE(GXClearVCacheMetric) {} HLE(GXReadVCacheMetric) { RET(0); }
HLE(GXReadMemMetric) { RET(0); } HLE(GXClearMemMetric) {} HLE(GXReadPixMetric) { RET(0); } HLE(GXClearPixMetric) {}
HLE(GXGetOverflowCount) { RET(0); } HLE(GXResetOverflowCount) {} HLE(GXResetWriteGatherPipe) {}
HLE(GXSetZScaleOffset) {} HLE(__GXSetIndirectMask) {} HLE(__GXShutdown) {}

/* ------------------------------------------------- generated simple wrappers */
/* the generated GXInvalidateTexAll also tells the texture cache (gc2pc_tex_invalidate) */
#define GXInvalidateTexAll() (gc2pc_tex_invalidate(), GXInvalidateTexAll())
/* The texture-coordinate scale setter was an empty stub (hle/extra.c), so a game that sets the scale itself
 * never reached Aurora's SU scale: Tiger Woods 2005's intro movie gives U16 texcoords in whole texels (scale 1), which then clamped to one
 * edge texel (a flat-colour movie).  They go to Aurora now.  GC2PC_NO_TCSCALE=1 restores the old behaviour. */
static bool tcs_off() { static int off = -1; if (off < 0) { const char* e = getenv("GC2PC_NO_TCSCALE"); off = e && *e == '1'; } return off != 0; }
HLE(GXSetTexCoordScaleManually) { if (tcs_off() || ARG(0) >= 8) return; gx_pre(); u32 en = ARG(1) & 0xff; GXSetTexCoordScaleManually((GXTexCoordID)ARG(0), (GXBool)en, (u16)ARG(2), (u16)ARG(3));
    static unsigned n; if (n++ < 16) fprintf(stderr, "[gx] GXSetTexCoordScaleManually(coord %u, %s, ss %u, ts %u)\n", ARG(0), en ? "on" : "off", ARG(2), ARG(3)); }
#define hle_GXSetTexCoordGen2 hle_GXSetTexCoordGen2_gen   /* hand-written wrapper below records which matrices each tex coord ends in */
#define hle_GXSetColorUpdate hle_GXSetColorUpdate_gen     /* T63: the wrappers below remember what a display copy's clear may touch */
#define hle_GXSetZMode hle_GXSetZMode_gen
#define impl_GXSetTexCoordGen2 impl_GXSetTexCoordGen2_gen   /* (T66: the HLE macro also makes impl_<name>) */
#define impl_GXSetColorUpdate impl_GXSetColorUpdate_gen
#define impl_GXSetZMode impl_GXSetZMode_gen
static void gc2pc_cur_mtx(u32 id) { g_curmtx = id; ::GXSetCurrentMtx(id); }   /* T75: remember the current position matrix (fs_fill_check) */
/* T97: a scissor box offset other than (0,0) moves the drawing into another corner of the EFB: a game renders a texture there and copies it
 * (Tony Hawk's Pro Skater 3 builds its skater and level-preview textures this way: box offset (192,96), scissor 192,96 256x256, a full-screen
 * 2D projection, then GXCopyTex from (0,0) 256x256).  Widescreen treated that 2D as screen UI: squeezed to the middle and its scissor
 * narrowed to 64 px ("[ws] scissor 192,96 256x256 follows the widescreen picture: 288,96 64x256"), so the copied textures were mostly empty
 * or garbage: the wrong textures on every skater and no level picture in the menu.  While the offset is not (0,0) the pass now keeps the
 * console's shape (2D not squeezed, 3D not widened, scissor as the game set it, the copy not marked widened).  GC2PC_NO_BOXOFF=1 = old. */
static void gc2pc_scissor_boxoff(s32 x, s32 y) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_BOXOFF") != NULL;
    const int was = g_sc_boxoff; g_sc_boxoff = !off && (x != 0 || y != 0);
    if (g_sc_boxoff && !was) { static unsigned nl; if (nl++ < 3) fprintf(stderr, "[ws] T97: scissor box offset (%d,%d): offscreen pass drawn at the console's shape\n", (int)x, (int)y); }
    GXSetScissorBoxOffset(x, y);
#ifndef TTYD_MOCK_GX
    if (g_sc_boxoff != was) sc_apply();
#endif
}
#define GXSetCurrentMtx(id) gc2pc_cur_mtx(id)
#define GXSetScissorBoxOffset(x, y) gc2pc_scissor_boxoff(x, y)
#include "gx_wrap_gen.inc"
#undef GXSetScissorBoxOffset
#undef GXSetCurrentMtx
#undef impl_GXSetTexCoordGen2
#undef impl_GXSetColorUpdate
#undef impl_GXSetZMode
#undef hle_GXSetTexCoordGen2
#undef hle_GXSetColorUpdate
#undef hle_GXSetZMode
HLE(GXSetColorUpdate) { g_upd_color = (ARG(0) & 0xff) != 0; hle_GXSetColorUpdate_gen(c); }
HLE(GXSetZMode) { g_upd_z = (ARG(2) & 0xff) != 0; hle_GXSetZMode_gen(c); }
#undef GXInvalidateTexAll
HLE(GXSetTexCoordGen2) { u32 d = ARG(0); if (d < 8) { g_tcg_mtx[d] = ARG(3); g_tcg_post[d] = ARG(5); } hle_GXSetTexCoordGen2_gen(c); }

/* HD texture packs: dir == nullptr/"" disables; enable toggles replacement at runtime */
static int g_hd_n = 0;
extern "C" int gx_hd_configure(const char* dir) {
    g_hd_n = (dir && dir[0]) ? hdtex_init(dir) : 0; g_hd_have = g_hd_n > 0; g_tex_cache.clear(); return g_hd_have;
}
extern "C" int gx_hd_count(void) { return g_hd_n; }
extern "C" int gx_hd_toggle(void) { g_hd_on = !g_hd_on; g_tex_cache.clear(); return g_hd_on; }
extern "C" void gx_hd_set(int on) { if ((on != 0) != g_hd_on) { g_hd_on = on != 0; g_tex_cache.clear(); } }

/* ============================================================================================================
 * T66: FIFO pass journal.  Pokemon XD draws each part of its picture (background, models, menus, text...) into its own
 * CPU FIFO while the GPU reads another one, and later hands the parts to the GPU in its own order (hle/extra.c).  Drawn the
 * moment they were written, the parts came out in writing order: the main menu first, then the background over it.
 * T65c stored the renderer's command bytes and replayed them in the game's order; that broke the game (your log: "draw
 * vertex data overrun", "Reader overrun"), because this file and the renderer skip commands that repeat the current state,
 * and "current" was the state in writing order, not in drawing order.
 * Now the calls themselves are written down - which GX function, its arguments, and the memory its pointer arguments
 * point at (matrices, texture objects and colours live on the stack) - plus the raw FIFO writes between them, each with the
 * FIFO position the console would have put it at.  When the game gives a stretch of a FIFO to the GPU the calls in it are
 * carried out, in order, through the ordinary code paths: all state tracking then sees them in drawing order, as the GPU
 * does.  Functions that answer the game (GXGet..., GXInit..., GXRead...) are never deferred; the ones that read back state
 * a deferred call sets (vertex descriptor/format, projection, viewport) answer from a copy kept at call time. */
enum { JR_DEFER = 1, JR_NOSNAP = 2, JR_DRAW = 8, JR_SH_SHIFT = 4 };
enum { SH_NONE, SH_VDESC, SH_VCLEAR, SH_VFMT, SH_VFMTV, SH_PROJ, SH_PROJV, SH_VP, SH_GET_SWAP, SH_GET_VP };
/* gc2pc_jrfast (T99z38): an entry is small (FIFO position, retrace, raw write or the number of a recorded call); a recorded call's
 * registers and memory snapshots live in g_jr_calls, numbered from g_jr_call_base.  Raw write-gather writes, most of the journal
 * in Pokemon XD's battles, used to carry an unused 300-byte call record each. */
enum : u32 { JR_RAWW = 0xffffffffu };
struct JrEntry { u32 addr; unsigned at; int width; u32 call; uint64_t v; };
struct JrCall { void (*impl)(Ctx*); u32 r[32]; double f[14]; u32 lr; u32 snap, nsnap; };
struct JrSnap { u32 a, n, off; };
static std::deque<JrEntry> g_jr; static std::vector<JrSnap> g_jr_snaps; static std::vector<uint8_t> g_jr_bytes;
static std::deque<JrCall> g_jr_calls; static u32 g_jr_call_base = 0;
static inline const JrCall& jr_call(const JrEntry& e) { return g_jr_calls[e.call - g_jr_call_base]; }
static void jr_storage_reset() { g_jr_call_base += (u32)g_jr_calls.size(); g_jr_calls.clear(); g_jr_snaps.clear(); g_jr_bytes.clear(); }
static bool g_jr_ever = false;
static u8 cs_vdesc[sizeof g_vdesc]; static decltype(g_vfmt) cs_vfmt; static float cs_pm[16], cs_pv[7], cs_vp[6]; static int cs_pkind, cs_portho;
extern "C" u32 hle_frec_advance(u32 n); extern "C" unsigned hle_vi_retrace_count(void);
static bool g_in_dl_fwd() { return g_in_dl; }
extern "C" int gx_wg_dest(void) { return g_in_dl ? 2 : (g_jr_on && !g_jr_replay) ? 1 : 0; }   /* T99p: where a raw write-gather write goes (runtime/hw.c) */
static int jr_classify(const char* n) {
    auto is = [&](const char* s) { return !strcmp(n, s); };
    auto pre = [&](const char* s) { return !strncmp(n, s, strlen(s)); };
    if (!pre("GX")) return 0;                                   /* THP, VI, memcpy... */
    int sh = SH_NONE, d = 0;
    if (is("GXGetVtxDesc") || is("GXGetVtxDescv") || is("GXGetVtxAttrFmt") || is("GXGetVtxAttrFmtv") || is("GXGetProjectionv")) return SH_GET_SWAP << JR_SH_SHIFT;
    if (is("GXGetViewportv")) return SH_GET_VP << JR_SH_SHIFT;
    if (strstr(n, "Callback") || strstr(n, "Metric") || is("GXSetDispCopyYScale") || is("GXSetDrawSync")) return 0;   /* answer or act at once */
    if (pre("GXSet") || pre("GXLoad") || is("GXBegin") || is("GXCallDisplayList") || is("GXCopyTex") || is("GXClearVtxDesc") ||
        is("GXClearBoundingBox") || pre("GXInvalidate") || is("GXPixModeSync") || is("GXTexModeSync") || pre("GXDraw") && !is("GXDrawDone") ||
        is("GXPreLoadEntireTexture")) d = JR_DEFER;
    if (is("GXCopyTex") || is("GXCallDisplayList") || is("GXSetArray") || is("GXPreLoadEntireTexture")) d |= JR_NOSNAP;
    if (is("GXBegin") || is("GXCallDisplayList")) d |= JR_DRAW;   /* T99p */   /* their pointers name buffers, read when drawn */
    if (is("GXSetVtxDesc")) sh = SH_VDESC; else if (is("GXClearVtxDesc")) sh = SH_VCLEAR; else if (is("GXSetVtxAttrFmt")) sh = SH_VFMT;
    else if (is("GXSetVtxAttrFmtv")) sh = SH_VFMTV; else if (is("GXSetProjection")) sh = SH_PROJ; else if (is("GXSetProjectionv")) sh = SH_PROJV;
    else if (is("GXSetViewport") || is("GXSetViewportJitter")) sh = SH_VP;
    return d | (sh << JR_SH_SHIFT);
}
static void jr_shadow(int sh, Ctx* c) {   /* the CPU-side copy of state the game can read back */
    switch (sh) {
    case SH_VDESC: if (ARG(0) < sizeof cs_vdesc) cs_vdesc[ARG(0)] = (u8)ARG(1); break;
    case SH_VCLEAR: memset(cs_vdesc, 0, sizeof cs_vdesc); break;
    case SH_VFMT: { u32 f = ARG(0), a = ARG(1); if (f < 8 && a < 26) { cs_vfmt[f][a].cnt = (u8)ARG(2); cs_vfmt[f][a].type = (u8)ARG(3); cs_vfmt[f][a].frac = (u8)ARG(4); } break; }
    case SH_VFMTV: { u32 f = ARG(0), l = ARG(1); for (int k = 0; k < 32 && l >= 0x80000000u && l + 16 <= (0x80000000u | ram_end()) && LD32(l) != (u32)GX_VA_NULL; k++, l += 16)
                         if (f < 8 && LD32(l) < 26) { cs_vfmt[f][LD32(l)].cnt = (u8)LD32(l + 4); cs_vfmt[f][LD32(l)].type = (u8)LD32(l + 8); cs_vfmt[f][LD32(l)].frac = LD8(l + 12); } break; }
    case SH_PROJ: rd_floats(ARG(0), cs_pm, 16); cs_pkind = 1; cs_portho = (GXProjectionType)ARG(1) == GX_ORTHOGRAPHIC; break;
    case SH_PROJV: rd_floats(ARG(0), cs_pv, 7); cs_pkind = 2; cs_portho = cs_pv[0] != 0.0f; break;
    case SH_VP: for (int i = 0; i < 6; i++) cs_vp[i] = (float)FARG(i); break;
    default: break;
    }
}
static void jr_swap_shadow() {
    u8 t[sizeof g_vdesc]; memcpy(t, g_vdesc, sizeof t); memcpy(g_vdesc, cs_vdesc, sizeof t); memcpy(cs_vdesc, t, sizeof t);
    for (int f = 0; f < 8; f++) for (int a = 0; a < 26; a++) std::swap(g_vfmt[f][a], cs_vfmt[f][a]);
    for (int i = 0; i < 16; i++) std::swap(g_pm[i], cs_pm[i]); for (int i = 0; i < 7; i++) std::swap(g_pv[i], cs_pv[i]);
    std::swap(g_pkind, cs_pkind); std::swap(g_portho, cs_portho);
}
static bool jr_enter(const char* name, int* cls, Ctx* c, void (*impl)(Ctx*)) {
    if (*cls < 0) *cls = jr_classify(name);
    const int k = *cls; if (!k) return false;
    const int sh = k >> JR_SH_SHIFT;
    if (g_jr_replay) return false;
    if (sh == SH_GET_SWAP) { if (!g_jr_ever) return false; jr_swap_shadow(); impl(c); jr_swap_shadow(); return true; }
    if (sh == SH_GET_VP) { if (!g_jr_ever) return false; for (int i = 0; i < 6; i++) wr_f32(ARG(0) + 4 * i, cs_vp[i]); return true; }
    if (sh) jr_shadow(sh, c);
    if ((k & JR_DEFER) && !g_in_dl) {   /* T99p: a GPU command goes into the FIFO (4 bytes; while recording, hle_frec_advance counts it) */
        if (k & JR_DRAW) hle_vgpu_draw();
        if (!g_jr_on) hle_vgpu_written(4);
    }
    if (!(k & JR_DEFER) || !g_jr_on || g_in_dl) return false;
    JrEntry e{}; e.call = g_jr_call_base + (u32)g_jr_calls.size(); e.addr = hle_frec_advance(4); e.at = hle_vi_retrace_count();
    g_jr_calls.emplace_back(); JrCall& jc = g_jr_calls.back();
    jc.impl = impl; memcpy(jc.r, c->r, sizeof jc.r); for (int i = 0; i < 14; i++) jc.f[i] = c->f[i]; jc.lr = c->lr;
    jc.snap = (u32)g_jr_snaps.size();
    /* T99z46 gc2pc_jrlcsnap (Super Monkey Ball: models and HUD drawn far too big or too small, the stage missing).  SMB builds every
     * matrix in the locked cache (the 16 KB scratchpad at 0xE0000000) and passes that one address to GXLoadPosMtxImm for each object.
     * A deferred call keeps a copy of the memory its pointer arguments name, but only in main RAM, so at replay every matrix load read
     * the scratchpad as it was at the end of the frame: one matrix (the last 2D sprite's, scale 0.09375) for every model (F12 trace:
     * all GXLoadPosMtxImm(e0000000) the same).  Pointers into the locked cache are copied too now.  GC2PC_NO_JRLCSNAP=1: as before. */
    static int lcsnap = -1; if (lcsnap < 0) lcsnap = getenv("GC2PC_NO_JRLCSNAP") == NULL;
    auto in_lc = [&](u32 a) { return lcsnap && a >= 0xE0000000u && a < 0xE0004000u; };
    auto snap = [&](u32 a, u32 n) {
        if (in_lc(a)) { if (n > 0xE0004000u - a) n = 0xE0004000u - a;
            { static unsigned nl; if (nl++ < 1) fprintf(stderr, "[gx] T99z46: a GX call deferred with a pointer into the locked cache (%08x) keeps a copy of it\n", a); }
            JrSnap s{a, n, (u32)g_jr_bytes.size()}; g_jr_bytes.insert(g_jr_bytes.end(), (const uint8_t*)gptr(a), (const uint8_t*)gptr(a) + n); g_jr_snaps.push_back(s); return; }
        if (a < 0x80000000u) return; u32 pa = a & 0x3fffffffu; if (pa >= ram_end()) return; if (n > ram_end() - pa) n = ram_end() - pa;
        JrSnap s{a, n, (u32)g_jr_bytes.size()}; g_jr_bytes.insert(g_jr_bytes.end(), (const uint8_t*)gptr(a), (const uint8_t*)gptr(a) + n); g_jr_snaps.push_back(s); };
    snap(c->r[1] + 8, 48);                                       /* arguments passed on the stack */
    if (!(k & JR_NOSNAP)) for (int i = 3; i <= 10; i++) if ((c->r[i] >= 0x80000000u && c->r[i] < 0x81800000u) || in_lc(c->r[i])) snap(c->r[i], 256);
    jc.nsnap = (u32)g_jr_snaps.size() - jc.snap;
    g_jr.push_back(e);
    return true;
}
static void jr_raw(int width, uint64_t v) {
    JrEntry e{}; e.call = JR_RAWW; e.width = width; e.v = v; e.addr = hle_frec_advance((u32)width); e.at = hle_vi_retrace_count();
    g_jr.push_back(e);
}
extern "C" Ctx* hle_cur_ctx(void);
/* T97: the renderer met a command list it cannot decode (Aurora patch gc2pc_badlist, called on the renderer's thread): the first 3 are
 * written to badlist_N.bin with where they live and the game's last draws, so the place their missing header went can be found. */
extern "C" void gc2pc_badlist(const unsigned char* data, unsigned int size, unsigned int pos) {
    static std::atomic<unsigned> cnt{0}; const unsigned n = ++cnt; if (n > 3) return;
    if (n == 1) g_rs_until.store((long)gc2pc_frame_no + 3);   /* T99t: trace who writes the next 3 frames' raw GPU commands */
    const uint8_t* ram = (const uint8_t*)gptr(0x80000000u); const u32 re = ram_end();
    const bool guest = data >= ram && data < ram + re;
    fprintf(stderr, "[gx] T97: renderer could not decode a command list (%u bytes, bad byte at %u): %s %08x; written to badlist_%u.bin\n", size, pos,
            guest ? "a display list in game memory at" : "the runtime's own command stream (host buffer)", guest ? 0x80000000u + (u32)(data - ram) : 0u, n);
    char nm[64]; snprintf(nm, sizeof nm, "badlist_%u.bin", n);
    if (FILE* f = fopen(nm, "wb")) { fwrite(data, 1, size < 0x40000u ? size : 0x40000u, f); fclose(f); }
    vtx_ring_dump();
    /* T99u: the vertex layout the game last set through the host (GXSetVtxDesc / GXSetVtxAttrFmt) for the vat of the first draw
     * in the list (descriptor: 1 direct, 2 index8, 3 index16; format count/type/frac), to compare with badlist_N.bin.
     * A game that sets the layout by writing CP registers itself is not seen here. */
    const int lim = (int)(pos < size ? pos : size); int k = 0; while (k < lim && !(data[k] >= 0x80 && data[k] < 0xc0)) k++;
    if (k < lim) {
        const unsigned vat = data[k] & 7u;
        fprintf(stderr, "[gx] T99u: first draw in it at byte %d: %02x (vat %u, %u vertices); layout the game last set for vat %u:", k, data[k], vat,
                k + 2 < (int)size ? (unsigned)((data[k + 1] << 8) | data[k + 2]) : 0u, vat);
        static const char* an[] = {"pnmi", "t0mi", "t1mi", "t2mi", "t3mi", "t4mi", "t5mi", "t6mi", "t7mi", "pos", "nrm", "clr0", "clr1", "tex0", "tex1", "tex2", "tex3", "tex4", "tex5", "tex6", "tex7"};
        for (int a = 0; a < 21; a++) { int d = (int)g_vdesc[a]; if (!d) continue; const VAttr& f = g_vfmt[vat][a];
            fprintf(stderr, " %s=%d(%d/%d/%u)", an[a], d, (int)f.cnt, (int)f.type, (unsigned)f.frac); }
        fprintf(stderr, "\n");
    }
}
extern "C" void hw_pe_token_replayed(u32 v);   /* T97: runtime/hw.c */
extern "C" int gx_jr_recording(void) { return g_jr_on && !g_jr_replay && !g_in_dl_fwd(); }   /* T97: raw writes go to the journal now */
/* gc2pc_jrfast (T99z38, Pokemon XD battles dropping to 15-20 fps during move animations).  A game that records into a FIFO and hands
 * it to the GPU in parts (XD: about 20 parts a frame, T66 journal) has its recorded GX calls carried out part by part.  Each hand-over
 * copied the whole journal twice (the part, and everything kept for later), each write-pointer move-back (gx_jr_drop) copied all of
 * it even when nothing was dropped, every entry was about 300 bytes, and the memory snapshots of calls already carried out were kept
 * until the journal was empty (up to 140 MB in the rig).  In XD's menus this was a quarter of the game thread's time (Linux rig);
 * battles record many more entries (move effects), so more.  Now entries are small, only the entries carried out or dropped are
 * moved (a part is one run of entries: taken out in one piece), the replay reuses one buffer, and call records and snapshots no
 * entry needs any more are freed.  The same calls are carried out in the same order.  GC2PC_NO_JRFAST=1: the old way of taking
 * entries out (copying the whole journal each time). */
static int jrfast_on() { static int on = -1; if (on < 0) { on = getenv("GC2PC_NO_JRFAST") == NULL; if (on) fprintf(stderr, "[fifo] T99z38 gc2pc_jrfast: recorded GX calls handed to the GPU are taken out of the journal without copying the rest\n"); } return on; }
/* call records (and their snapshot bytes) no journal entry uses any more are freed: they are at the front, as records are added in order */
static void jr_storage_trim() {
    if (g_jr.empty()) { jr_storage_reset(); return; }
    if (g_jr_calls.size() < 4096) return;
    u32 lo = g_jr_call_base + (u32)g_jr_calls.size();
    for (const auto& e : g_jr) if (e.call != JR_RAWW && e.call - g_jr_call_base < lo - g_jr_call_base) lo = e.call;
    const u32 drop = lo - g_jr_call_base;
    if (drop < g_jr_calls.size() / 2) return;   /* little to gain yet */
    const u32 s0 = drop < g_jr_calls.size() ? g_jr_calls[drop].snap : (u32)g_jr_snaps.size();
    const u32 b0 = s0 < g_jr_snaps.size() ? g_jr_snaps[s0].off : (u32)g_jr_bytes.size();
    g_jr_calls.erase(g_jr_calls.begin(), g_jr_calls.begin() + drop); g_jr_call_base = lo;
    for (auto& jc : g_jr_calls) jc.snap -= s0;
    g_jr_snaps.erase(g_jr_snaps.begin(), g_jr_snaps.begin() + s0);
    for (auto& s : g_jr_snaps) s.off -= b0;
    g_jr_bytes.erase(g_jr_bytes.begin(), g_jr_bytes.begin() + b0);
}
/* the entries pred picks are moved, in order, into 'out' (if given) and taken out of the journal; the rest keep their order.
 * Returns how many; *last = the index the last picked one had. */
template <class P> static size_t jr_take(P pred, std::vector<JrEntry>* out, size_t* last) {
    size_t i0 = SIZE_MAX, i1 = 0, cnt = 0, idx = 0;
    for (const auto& e : g_jr) { if (pred(e)) { if (i0 == SIZE_MAX) i0 = idx; i1 = idx; cnt++; } idx++; }
    if (!cnt) return 0;
    *last = i1;
    if (cnt == i1 - i0 + 1) {   /* one run of entries */
        if (out) out->assign(g_jr.begin() + (std::ptrdiff_t)i0, g_jr.begin() + (std::ptrdiff_t)i1 + 1);
        g_jr.erase(g_jr.begin() + (std::ptrdiff_t)i0, g_jr.begin() + (std::ptrdiff_t)i1 + 1);
        return cnt;
    }
    if (out) out->reserve(cnt);
    size_t w = i0;
    for (size_t r = i0; r < g_jr.size(); ++r) {
        if (pred(g_jr[r])) { if (out) out->push_back(g_jr[r]); }
        else { if (w != r) g_jr[w] = g_jr[r]; ++w; }
    }
    g_jr.resize(w);
    return cnt;
}
static void jr_run(const JrEntry& e) {
    static bool bp_next = false;   /* T97: the previous raw byte was a BP-register prefix (0x61) */
    if (e.call == JR_RAWW) {
        gx_wgpipe_write(e.width, e.v);
        if (bp_next && e.width == 4) { const u32 r = (u32)(e.v >> 24) & 0xffu; if (r == 0x47 || r == 0x48) hw_pe_token_replayed((u32)e.v); }
        bp_next = e.width == 1 && (e.v & 0xffu) == 0x61u;
        return;
    }
    bp_next = false;
    const JrCall jc = jr_call(e);   /* a copy: the call may record nothing, but the storage is not to be relied on across it */
    Ctx* live = hle_cur_ctx(); static Ctx fallback; Ctx tmp = live ? *live : fallback;
    memcpy(tmp.r, jc.r, sizeof jc.r); for (int i = 0; i < 14; i++) tmp.f[i] = jc.f[i]; tmp.lr = jc.lr;
    /* the memory behind the pointer arguments as it was at the call, for the length of the call (only where it changed) */
    static std::vector<uint8_t> s_cur; static int s_depth; std::vector<uint8_t> nested;   /* gc2pc_jrfast: one reused buffer */
    struct Depth { int& d; explicit Depth(int& x) : d(x) { ++d; } ~Depth() { --d; } } dep(s_depth);
    std::vector<uint8_t>& cur = (s_depth > 1 || !jrfast_on()) ? nested : s_cur; cur.clear();
    for (u32 i = 0; i < jc.nsnap; i++) { const JrSnap& s = g_jr_snaps[jc.snap + i]; uint8_t* m = (uint8_t*)gptr(s.a);
        size_t o = cur.size(); cur.insert(cur.end(), m, m + s.n); (void)o;
        if (memcmp(m, &g_jr_bytes[s.off], s.n)) memcpy(m, &g_jr_bytes[s.off], s.n); }
    jc.impl(&tmp);
    size_t o = cur.size();
    for (u32 i = jc.nsnap; i-- > 0;) { const JrSnap& s = g_jr_snaps[jc.snap + i]; uint8_t* m = (uint8_t*)gptr(s.a); o -= s.n;
        const uint8_t* rec = &g_jr_bytes[s.off];
        for (u32 b = 0; b < s.n; b++) if (m[b] == rec[b]) m[b] = cur[o + b]; }   /* bytes the call itself wrote stay */
}
static int jr_play_if(bool (*pred)(const JrEntry&, u32, u32), u32 x, u32 y) {
    if (g_jr_replay || g_jr.empty()) return 0;
    std::vector<JrEntry> run; size_t last = 0;
    if (jrfast_on()) { if (!jr_take([&](const JrEntry& e) { return pred(e, x, y); }, &run, &last)) return 0; }   /* gc2pc_jrfast */
    else {
        std::deque<JrEntry> keep; size_t idx = 0;
        for (auto& e : g_jr) { if (pred(e, x, y)) { run.push_back(e); last = idx; } else keep.push_back(e); idx++; }
        if (run.empty()) return 0;
        g_jr.swap(keep);
    }
    /* T99z14 gc2pc_jrdraw: the part handed to the GPU can end inside a draw (the game's breakpoints sit on 32-byte FIFO boundaries;
     * on the console the GPU stops there in the middle of the vertex data and goes on with the same draw when the breakpoint moves).
     * The draw was cut at the end of the part (a partial draw: "vertex data not evenly divisible") and the rest of its vertex bytes
     * began the next part, where they read as commands ("unknown opcode", the rest of that list skipped): two lost draws, which in
     * Pokemon XD's battles showed as black flashes during move animations.  Now the draw's remaining vertex bytes, which the journal
     * holds right after the part, are taken along with it.  GC2PC_NO_JRDRAW=1: cut as before. */
    static int jd = -1; if (jd < 0) jd = getenv("GC2PC_NO_JRDRAW") == NULL;
    g_jr_replay = true;
    for (auto& e : run) jr_run(e);
    if (jd && g_in_begin) {   /* the journal entries right after the part's last one: none of them is in the part, so they start at pos */
        const size_t pos = last + 1 - run.size(); size_t n = 0;
        while (g_in_begin && pos + n < g_jr.size() && g_jr[pos + n].call == JR_RAWW && n < 65536) { jr_run(g_jr[pos + n]); n++; }
        if (n) g_jr.erase(g_jr.begin() + (std::ptrdiff_t)pos, g_jr.begin() + (std::ptrdiff_t)(pos + n));
        static unsigned nl; if (n && nl++ < 4) fprintf(stderr, "[fifo] T99z14: a part handed to the GPU ended inside a draw: its remaining %zu vertex writes were taken along (the draw is no longer cut)\n", n);
    }
    if (g_in_begin) { g_flush_by = "the FIFO journal"; gx_flush_begin(); }
    g_jr_replay = false;
    jr_storage_trim();   /* empty: everything freed, as before */
    return (int)run.size();
}
extern "C" int gx_jr_set(int on) {
    if (on && !g_jr_ever) {   /* first time: the readable state as it is now */
        g_jr_ever = true; memcpy(cs_vdesc, g_vdesc, sizeof cs_vdesc); for (int f = 0; f < 8; f++) for (int a = 0; a < 26; a++) cs_vfmt[f][a] = g_vfmt[f][a];
        memcpy(cs_pm, g_pm, sizeof cs_pm); memcpy(cs_pv, g_pv, sizeof cs_pv); cs_pkind = g_pkind; cs_portho = g_portho;
        float v[6] = {0, 0, 640, 480, 0, 1}; GXGetViewportv(v); if (cs_vp[2] == 0.0f && cs_vp[3] == 0.0f) memcpy(cs_vp, v, sizeof v);
        fprintf(stderr, "[fifo] the game records into a FIFO the GPU is not reading: its GX calls are carried out when it hands that part to the GPU (T66)\n");
    }
    if (on) gx_pre_impl();   /* a draw begun before recording is finished first */
    g_jr_on = on != 0; return 1;
}
extern "C" int gx_jr_pending(void) { return (int)g_jr.size(); }
extern "C" int gx_jr_play(u32 lo, u32 n) { return jr_play_if([](const JrEntry& e, u32 a, u32 len) { return e.addr >= a && e.addr - a < len; }, lo & 0x3fffffffu, n); }
extern "C" int gx_jr_drop(u32 lo, u32 n) {   /* the game moved a FIFO's write pointer back over these: never drawn */
    if (g_jr_replay || g_jr.empty() || !n) return 0;
    lo &= 0x3fffffffu;
    if (jrfast_on()) { size_t last = 0; const int k = (int)jr_take([&](const JrEntry& e) { return e.addr >= lo && e.addr - lo < n; }, nullptr, &last);   /* gc2pc_jrfast */
                       if (k) jr_storage_trim(); return k; }
    std::deque<JrEntry> keep; int k = 0;
    for (auto& e : g_jr) { if (e.addr >= lo && e.addr - lo < n) k++; else keep.push_back(e); }
    if (k) { g_jr.swap(keep); jr_storage_trim(); }
    return k;
}
extern "C" int gx_jr_play_all(void) { return jr_play_if([](const JrEntry&, u32, u32) { return true; }, 0, 0); }
extern "C" int gx_jr_play_old(unsigned now, unsigned age) { return jr_play_if([](const JrEntry& e, u32 nw, u32 ag) { return nw - e.at >= ag; }, now, age); }
