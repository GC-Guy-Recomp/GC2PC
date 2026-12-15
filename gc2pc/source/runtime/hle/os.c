/* OS layer: heap, arena, time, reporting, interrupts, module linking. */
#include "hle.h"
#include "progsw_rt.h"   /* T99z17: per-program tables and values through the current program */
#include <stdarg.h>
#include <time.h>

/* ---------------------------------------------------------------- printf */
int hle_format(Ctx* c, u32 fmt, int gpr, char* out, int outsz) {
    int fpr = 1; u32 stack = c->r[1] + 8;   /* overflow args live on the caller's stack frame */
    char* o = out; char* end = out + outsz - 1; const char* f = gstr(fmt);
    #define NEXT_I() ((gpr <= 10) ? c->r[gpr++] : (stack += 4, LD32(stack - 4)))
    while (*f && o < end) {
        if (*f != '%') { *o++ = *f++; continue; }
        char spec[32]; int n = 0; spec[n++] = *f++;
        while (*f && strchr("-+ #0123456789.", *f) && n < 28) spec[n++] = *f++;
        int lng = 0;
        while (*f == 'l' || *f == 'h' || *f == 'z' || *f == 'L') { if (*f == 'l') lng++; f++; }
        char t = *f ? *f++ : 0; char tmp[512];
        if (t == '%') { *o++ = '%'; continue; }
        spec[n] = 0;
        if (t == 'd' || t == 'i') { strcat(spec, "d"); snprintf(tmp, sizeof tmp, spec, (int)NEXT_I()); }
        else if (t == 'u' || t == 'x' || t == 'X' || t == 'o') { spec[n] = t; spec[n + 1] = 0; snprintf(tmp, sizeof tmp, spec, NEXT_I()); }
        else if (t == 'c') { strcat(spec, "c"); snprintf(tmp, sizeof tmp, spec, (int)NEXT_I()); }
        else if (t == 'p') { snprintf(tmp, sizeof tmp, "%08x", NEXT_I()); }
        else if (t == 's') { u32 p = NEXT_I(); strcat(spec, "s"); snprintf(tmp, sizeof tmp, spec, p ? gstr(p) : "(null)"); }
        else if (t == 'f' || t == 'g' || t == 'e' || t == 'G' || t == 'E') {
            double d = fpr <= 8 ? c->f[fpr++] : 0.0; spec[n] = t; spec[n + 1] = 0; snprintf(tmp, sizeof tmp, spec, d);
        } else { tmp[0] = 0; }
        for (char* p = tmp; *p && o < end; ) *o++ = *p++;
        (void)lng;
    }
    *o = 0; return (int)(o - out);
}

HLE(OSReport) { char b[1024]; hle_format(c, ARG(0), 4, b, sizeof b); fputs(b, stderr); fflush(stderr); }
HLE(OSPanic) { char b[1024]; hle_format(c, ARG(2), 6, b, sizeof b);
    fprintf(stderr, "OSPanic %s:%d: %s\n", gstr(ARG(0)), SARG(1), b); fflush(stderr); abort(); }
HLE(OnReset) { RET(1); }
HLE(OSSetErrorHandler) { RET(0); }
HLE(OSResetSystem) { fprintf(stderr, "OSResetSystem(%d)\n", SARG(0)); fflush(stderr);
    { extern int rt_prog_reset_to_first(Ctx* c); rt_prog_reset_to_first(c); }   /* T99z17: an inner program goes back to the disc's own (returns when there is none) */
    exit(0); }
HLE(OSGetResetCode) { RET(0); }
u64 rt_tb_real_now(void);
void rt_backedge_poll(Ctx* c);
/* gc2pc_spinpoll: a thread that spins on a status call (the SDK's disc/card/reset checks) polls like a loop back-edge does.
 * Back-edges only poll every 16384 iterations; Tiger Woods' disc-state loop (f_80170a44) makes ~2 host calls per
 * iteration, and with the call trace on the PC ran at about 1800 iterations/s, so the stream thread's disc completion
 * and its turn on the CPU came once per several seconds and the game never got past its first load. */
int g_spin_polling;   /* T82: set while a status-call spin polls (hle_preempt hands over to equal priority only then) */
void hle_spin_poll(Ctx* c) {
    static THREAD_LOCAL unsigned n; static THREAD_LOCAL u64 last;
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_SPINPOLL") != NULL;
    if (off || g_legacy_sched || ++n < 32) return;
    n = 0; u64 now = rt_tb_real_now(); if (now - last < 20000u) return;   /* at most every 0.5 ms */
    last = now; g_spin_polling = 1; rt_backedge_poll(c); g_spin_polling = 0;
}
HLE(OSGetResetButtonState) { hle_spin_poll(c); RET(0); }
HLE(OSGetConsoleType) { RET(0x10000002); }

/* T64: the trace switch is read once.  getenv takes the environment lock and scans every variable; it was called on
 * every heap allocation, disc read and audio call while tracing (which is always on), thousands of times a frame. */
int hle_trace_on(void) { static int on = -1; if (on < 0) on = getenv("TTYD_TRACE") != NULL; return on; }
static int heaptrace_on(void) { static int on = -1; if (on < 0) on = getenv("GC2PC_HEAPTRACE") != NULL; return on; }
/* log each stubbed (unimplemented, default-return-0) host function once, to ease debugging */
void hle_note_stub(const char* name) {
    static const char* seen[512]; static int n;
    for (int i = 0; i < n; i++) if (seen[i] == name) return;
    if (n < 512) seen[n++] = name;
    static int stublog = -1; if (stublog < 0) stublog = getenv("TTYD_STUBLOG") != NULL;
    if (stublog) { fprintf(stderr, "[stub] %s\n", name); fflush(stderr); }
}

/* ------------------------------------------------------------------ time */
static u64 tbnow(void) { return ((u64)rt_mftb_hi() << 32) | rt_mftb_lo(); }
/* A thread that spins reading the clock also takes pending interrupts (disc completions, audio and retrace callbacks),
 * like hle_spin_poll does for status calls; on the console they arrive while it spins.  Tony Hawk's Pro Skater 3's movie
 * player (lowest priority, thread 3) spins on OSGetTime until the movie's audio clock moves, and that clock is moved by
 * interrupts: the movie advanced only about every 10 s, with a black picture and "not responding".  T60 added this as an
 * opt-in; T63 turns it on (rate-limited in hle_spin_poll: after 32 calls and at most every 0.5 ms).  GC2PC_NO_TIMEPOLL=1: off. */
HLE(OSGetTime) {
    static int tp = -1; if (tp < 0) { const char* e = getenv("GC2PC_NO_TIMEPOLL"); tp = !(e && *e == '1'); }
    if (tp) hle_spin_poll(c);
    u64 t = tbnow(); RET((u32)(t >> 32)); c->r[4] = (u32)t;
}
HLE(OSGetTick) { RET(rt_mftb_lo()); }
HLE(OSTicksToCalendarTime) {
    /* void OSTicksToCalendarTime(OSTime ticks, OSCalendarTime* td): ticks in r3:r4, td in r5 */
    u64 t = ((u64)ARG(0) << 32) | ARG(1); u32 td = ARG(2);
    time_t secs = (time_t)(t / 40500000ull) + 946684800; struct tm tmv;
#ifdef _WIN32
    gmtime_s(&tmv, &secs);
#else
    gmtime_r(&secs, &tmv);
#endif
    ST32(td + 0, tmv.tm_sec); ST32(td + 4, tmv.tm_min); ST32(td + 8, tmv.tm_hour); ST32(td + 12, tmv.tm_mday);
    ST32(td + 16, tmv.tm_mon); ST32(td + 20, tmv.tm_year + 1900); ST32(td + 24, tmv.tm_wday); ST32(td + 28, tmv.tm_yday);
    ST32(td + 32, (u32)((t / 40500ull) % 1000)); ST32(td + 36, (u32)((t / 40ull) % 1000));
}

void gx_notify_flush(u32 addr, u32 len);
/* ------------------------------------------------------ interrupts / misc */
static u32 g_int_enabled = 1;
u32 hle_int_get(void) { return g_int_enabled; }
void hle_int_set(u32 v) { g_int_enabled = v; }   /* per guest thread (MSR[EE] is part of each thread context) */
void hle_dvd_irq_point(Ctx* c);
HLE(OSDisableInterrupts) { if (g_int_enabled) hle_dvd_irq_point(c); RET(g_int_enabled); g_int_enabled = 0; }
void hle_audio_pending(Ctx* c);
static void irqoff_flush(Ctx* c);   /* T99z42 gc2pc_irqonpoll, below */
HLE(OSRestoreInterrupts) { u32 old = g_int_enabled, a = ARG(0); g_int_enabled = a != 0; if (g_int_enabled) { hle_audio_pending(c); hle_dvd_irq_point(c); irqoff_flush(c); } RET(old); }
HLE(OSEnableInterrupts) { u32 old = g_int_enabled; g_int_enabled = 1; hle_audio_pending(c); hle_dvd_irq_point(c); irqoff_flush(c); RET(old); }
u32 g_rt_tick;
void hle_audio_poll(Ctx* c);
void hle_preempt(Ctx* c);
/* T99z41 gc2pc_irqoffpoll (Super Smash Bros. Melee crashed loading the second match of Classic mode).  The poll below ran
 * interrupt callbacks wherever the 16384th loop back-edge happened to fall, also inside code that had turned interrupts off
 * and inside another interrupt callback.  Melee's disc loader (HSD_DevComDVDWakeUp) picks a free 16 KB relay buffer and
 * starts the next read with interrupts off; a poll inside it ran the ARAM-copy callback that frees the other buffer, which
 * started the same read into that buffer too.  The file position was then advanced once for two reads: a 16 KB piece of
 * the fighter file never reached ARAM, one relay buffer stayed taken for good, and the fighter's data was garbage
 * (OSPanic in ftdata.c).  On the console nothing interrupts such code.  The poll now waits while interrupts are off or an
 * interrupt callback is running; after 20 ms of that on one thread it polls anyway (as before), so a game whose interrupt
 * state the host cannot see never hangs.  GC2PC_NO_IRQOFFPOLL=1: off. */
/* T99z42 gc2pc_irqonpoll (Pokemon XD and others: every third frame took ~67 ms after T99z41).  A held poll waited for the next
 * back-edge poll, 16384 loop iterations later.  A game that waits in a loop which turns interrupts off and on each time round
 * (Pokemon XD: ~800,000 OSDisableInterrupts/OSRestoreInterrupts a second) mostly met the poll in its interrupts-off half, so
 * what it waited for came 20 ms or more late.  On the console a pending interrupt is taken the moment interrupts are turned
 * back on: a held poll now runs right there (OSRestoreInterrupts / OSEnableInterrupts, outside interrupt callbacks).
 * GC2PC_NO_IRQONPOLL=1: off (held polls wait for the next back-edge poll, as in T99z41). */
static THREAD_LOCAL int t_irqoff_pending;
static int irqoff_hold(void) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_IRQOFFPOLL") != NULL;
    static THREAD_LOCAL u64 since, last;   /* a stretch of held polls: its start, and the last one (a gap of 5 ms starts a new stretch) */
    extern int hle_in_irq(void);
    if (off || (g_int_enabled && !hle_in_irq())) { since = 0; t_irqoff_pending = 0; return 0; }
    t_irqoff_pending = 1;   /* T99z42 gc2pc_irqonpoll */
    const u64 now = rt_tb_real_now();
    if (!since || now - last > 5u * 40500u) { since = now; static int said; if (!said) { said = 1; fprintf(stderr, "[irq] T99z41: interrupt callbacks wait while interrupts are off or another callback runs, as on the console (GC2PC_NO_IRQOFFPOLL=1: off)\n"); } }
    last = now;
    return now - since < 20u * 40500u;
}
void rt_backedge_poll(Ctx* c) {   /* called every 16k loop iterations: what an interrupt would have done meanwhile */
    if (g_legacy_sched) return;
    static THREAD_LOCAL int busy; if (busy) return;   /* per host thread: a callback may switch tasks while polling */
    { void hle_vgpu_backedge(void); hle_vgpu_backedge(); }   /* T99z47 gc2pc_spingpu (hle/extra.c) */
    if (irqoff_hold()) return;   /* T99z41 gc2pc_irqoffpoll */
    busy = 1; hle_poll_events(c); hle_audio_pending(c); busy = 0;
    /* real hardware preempts a spinning thread when another one becomes ready: let it run */
    hle_preempt(c);
}
static void irqoff_flush(Ctx* c) {   /* T99z42 gc2pc_irqonpoll: interrupts just came back on; run a poll that was held meanwhile */
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_IRQONPOLL") != NULL;
    extern int hle_in_irq(void);
    if (!t_irqoff_pending || off || hle_in_irq()) return;
    rt_backedge_poll(c);   /* clears t_irqoff_pending once the poll really runs (not while another poll is running on this thread) */
}
HLE(PPCSync) {} HLE(DCStoreRangeNoSync) { gx_notify_flush(ARG(0), ARG(1)); rt_ld_flush(ARG(0), ARG(1)); } HLE(DCFlushRangeNoSync) { gx_notify_flush(ARG(0), ARG(1)); rt_ld_flush(ARG(0), ARG(1)); }
/* Not used for games converted since r43: recomp/gen.py keeps DCZeroRange as the game's own code (dcbz zeroes 32-byte lines,
 * exactly what the console does).  This host version stays for older conversions only. */
HLE(DCZeroRange) { gx_notify_flush(ARG(0), ARG(1)); }
HLE(DBInit) {}
void hle_arena_init(Ctx* c);
/* what the SDK OSInit leaves for the game: __OSArenaLo/Hi set.  Only the first call does anything, as in the SDK
 * (AreWeInitialized): Yu-Gi-Oh! The Falsebound Kingdom calls OSInit again from main after reserving 13 MB of the arena
 * for its movie and texture buffers; resetting the arena there put the game's heaps on top of those buffers, the movie
 * frames overwrote the camera objects and every viewport after the "Licensed by Nintendo" screen was 0 x 0 (black). */
/* The SDK's OSInit fills in the default (main) thread's stack bounds from the linker symbols: stackBase = _stack_addr,
 * stackEnd = _stack_end (the end of .bss in the CodeWarrior layout), with OS_THREAD_STACK_MAGIC at stackEnd.  Games
 * read them through OSGetCurrentThread: Metroid Prime paints its whole main stack with 0x7337d00d at boot, and with
 * zero bounds it painted .bss instead (its objects lost their vtables: rt_call 0x37d00d73). */
static void main_thread_stack(Ctx* c) {
    u32 base = g_stack_addr_init, end = g_stack_end_init;
    if (base > g_dol_bss_end && base - g_dol_bss_end <= 0x200000u) {
        if (!(end > g_dol_bss_end && end < base)) { ST32(0x80000800u + 0x304, base); ST32(0x80000800u + 0x308, (g_dol_bss_end + 7) & ~7u); return; }   /* no magic on memory that may not be stack */
    } else { base = (c->r[1] + 0xfffu) & ~0xfffu; end = base - 0x10000u; }
    ST32(0x80000800u + 0x304, base); ST32(0x80000800u + 0x308, end); ST32(end, 0xDEADBABEu);
}
void hle_dvdfs_vars(Ctx* c);
/* SDK hardware base pointers the replaced init routines would have set (gen.py g_hwbase_init: __piReg = 0xCC003000 ...).
 * Applied after the game cleared its .bss (OSInit runs after __init_data) and again at GXInit. */
void hle_hwbase_apply(void) {
    static int logged, off = -1; if (off < 0) off = getenv("GC2PC_NO_HWBASE") != NULL; if (off) return;   /* diagnostics: the old behaviour */
    for (int i = 0; g_hwbase_init[i]; i += 2) {
        u32 a = g_hwbase_init[i], v = g_hwbase_init[i + 1];
        if (a < 0x80000000u || a >= 0x81800000u) continue;
        if (LD32(a) == 0) ST32(a, v);
        if (!logged) fprintf(stderr, "[hw] SDK register pointer %08x = %08x\n", a, v);
    }
    logged = 1;
}
void hle_thread_boot(Ctx* c);
static int g_osinit_done;   /* T99z17: cleared by a program switch (hle_os_prog_reset) */
void gc2pc_launcher_osinit(void);   /* T99z58 runtime/launcher.cpp: the launcher's settings memory (SRAM); nothing for games */
HLE(OSInit) { if (g_osinit_done) return; g_osinit_done = 1; hle_thread_boot(c); main_thread_stack(c); hle_arena_init(c); hle_dvdfs_vars(c); hle_hwbase_apply(); gc2pc_launcher_osinit(); }
HLE(__OSCacheInit) {}
/* the audio DSP / ARAM are provided by the host (audio.c, dsp_mix.c): the SDK's boot handshake with the DSP is not needed */
HLE(__OSInitAudioSystem) {}
HLE(__OSStopAudioSystem) {}
HLE(__OSFPRInit) { for (int i = 0; i < 32; i++) { c->f[i] = 0; c->p1[i] = 0; } }
HLE(__OSPSInit) {}
HLE(DCFlushRange) { gx_notify_flush(ARG(0), ARG(1)); rt_ld_flush(ARG(0), ARG(1)); } HLE(DCInvalidateRange) { gx_notify_flush(ARG(0), ARG(1)); }
HLE(DCStoreRange) { gx_notify_flush(ARG(0), ARG(1)); rt_ld_flush(ARG(0), ARG(1)); } HLE(ICInvalidateRange) { rt_ld_flush(ARG(0), ARG(1)); }   /* T99n: rt.c loader trace */
HLE(OSFillFPUContext) {}
void rt_guest_backtrace(FILE* f, const Ctx* c, const char* indent);
HLE(PPCHalt) { fprintf(stderr, "PPCHalt (the game stopped itself, usually OSPanic); lr=%08x r3=%08x, call stack:\n", c->lr, c->r[3]); rt_guest_backtrace(stderr, c, "    "); fflush(stderr); exit(1); }

static u32 g_progressive = 0, g_sound = 1;
HLE(OSGetProgressiveMode) { RET(g_progressive); }
HLE(OSSetProgressiveMode) { g_progressive = ARG(0); }
HLE(OSGetSoundMode) { RET(g_sound); }
HLE(OSSetSoundMode) { g_sound = ARG(0); }

/* ------------------------------------------------------------ arena / heap */
/* The arena bounds live where the SDK keeps them: __OSArenaHi / __OSArenaLo in small data (r13-relative, located by
 * gen.py from OSGetArenaHi/Lo/OSSetArenaHi/Lo).  Host and translated code then always agree - some games inline or
 * run their own copies of these accessors.  Without the location, fall back to host-side variables. */
static u32 g_arena_lo, g_arena_hi;
u32 hle_arena_top(void);
static u32 arena_default_lo(void) { u32 v = (g_dol_bss_end + 31) & ~31u; return g_arena_lo_init > v ? g_arena_lo_init : v; }
static u32 arena_get(Ctx* c, int hi) {
    if (g_arena_sda_ok) {
        u32 a = c->r[13] + (u32)(hi ? g_arena_sda_hi : g_arena_sda_lo), v = LD32(a);
        if (!v || v == 0xffffffffu) { v = hi ? hle_arena_top() : arena_default_lo(); ST32(a, v); }   /* the SDK starts them at -1 until OSInit */
        return v;
    }
    if (hi) { if (!g_arena_hi) g_arena_hi = hle_arena_top(); return g_arena_hi; }
    if (!g_arena_lo) g_arena_lo = arena_default_lo();
    return g_arena_lo;
}
static void arena_set(Ctx* c, int hi, u32 v) {
    if (g_arena_sda_ok) ST32(c->r[13] + (u32)(hi ? g_arena_sda_hi : g_arena_sda_lo), v);
    else if (hi) g_arena_hi = v; else g_arena_lo = v;
}
void hle_arena_init(Ctx* c) {   /* what OSInit does: __OSArenaLo = __ArenaLo, __OSArenaHi = the boot arena top */
    if (g_arena_sda_ok) { ST32(c->r[13] + (u32)g_arena_sda_lo, arena_default_lo()); ST32(c->r[13] + (u32)g_arena_sda_hi, hle_arena_top()); }
    else { g_arena_lo = arena_default_lo(); g_arena_hi = hle_arena_top(); }
}
HLE(OSGetArenaLo) { RET(arena_get(c, 0)); }
HLE(OSGetArenaHi) { RET(arena_get(c, 1)); }
HLE(OSSetArenaLo) { arena_set(c, 0, ARG(0)); }
HLE(OSSetArenaHi) { arena_set(c, 1, ARG(0)); }

u32 g_ram_grow_hi;
typedef struct Blk { u32 addr, size; int used; struct Blk* next; } Blk;
typedef struct { int live; u32 lo, hi; Blk* blocks; } Heap;
static Heap g_heaps[16]; static int g_cur_heap = -1;
static u32 g_heap_gen;   /* bumped on every heap change (hle_block_end caches a lookup) */
static void curr_heap_store(Ctx* c, int h) { if (g_currheap_sda_ok) ST32(c->r[13] + (u32)g_currheap_sda, (u32)h); }
HLE(OSInitAlloc) {  /* u32 OSInitAlloc(void* arenaLo, void* arenaHi, int maxHeaps) */
    if (hle_trace_on()) { u32 t = c->r[13] - 0x7d68; fprintf(stderr, "OSInitAlloc lo=%08x hi=%08x n=%d r13=%08x table:", ARG(0), ARG(1), SARG(2), c->r[13]); for (int i = 0; i < 12; i++) fprintf(stderr, " %08x", LD32(t + 4 * i)); fprintf(stderr, "\n"); }
    memset(g_heaps, 0, sizeof g_heaps); g_cur_heap = -1; curr_heap_store(c, -1);
    /* like the SDK: the heap descriptor array sits at arenaLo, the returned (new) arenaLo is just past it */
    if (g_legacy_sched) RET((ARG(0) + 31) & ~31u); else RET((ARG(0) + 12 * (ARG(2) ? ARG(2) : 1) + 31) & ~31u);
}
HLE(OSCreateHeap) {
    u32 lo = (ARG(0) + 31) & ~31u, hi = ARG(1) & ~31u;
    if (hle_trace_on()) fprintf(stderr, "OSCreateHeap %08x-%08x\n", lo, hi);
    for (int i = 0; i < 16; i++) if (!g_heaps[i].live) {
        Blk* b = (Blk*)calloc(1, sizeof(Blk)); b->addr = lo; b->size = hi - lo;
        g_heaps[i] = (Heap){1, lo, hi, b}; g_heap_gen++; RET(i); return;
    }
    RET(-1);
}
/* T99z58 gc2pc_addtoheap: OSAddToHeap(heap, start, end) gives a heap one more free region.  It was translated guest code
 * working on the SDK's own heap table, which the host heaps above never read: the GameCube boot ROM's menu program
 * creates its heap above itself and adds the 10 MB below itself this way; that memory was lost and an allocation failed. */
HLE(OSAddToHeap) {
    const int h = SARG(0); const u32 lo = (ARG(1) + 31) & ~31u, hi = ARG(2) & ~31u;
    if (hle_trace_on()) fprintf(stderr, "OSAddToHeap h=%d %08x-%08x\n", h, lo, hi);
    if (h < 0 || h > 15 || !g_heaps[h].live || hi <= lo) return;
    Blk* b = (Blk*)calloc(1, sizeof(Blk)); b->addr = lo; b->size = hi - lo;
    b->next = g_heaps[h].blocks; g_heaps[h].blocks = b; g_heap_gen++;
}
HLE(OSDestroyHeap) {
    int h = SARG(0); if (h < 0 || h > 15 || !g_heaps[h].live) return;
    Blk* b = g_heaps[h].blocks; while (b) { Blk* n = b->next; free(b); b = n; } g_heaps[h].live = 0; g_heap_gen++;
}
/* The game's own code reads __OSCurrHeap directly: the OSAlloc() macro, and the C library's malloc, which builds a
 * default heap of its own whenever it reads -1 there.  So the host keeps that variable current.  (It stayed -1: the
 * library then made an empty heap out of the arena the game had already taken, malloc returned NULL, and Shadow the
 * Hedgehog, Rampage and other games called through a NULL object at boot.) */
HLE(OSSetCurrentHeap) { int old = g_cur_heap; g_cur_heap = SARG(0); curr_heap_store(c, g_cur_heap); RET(old); }
HLE(OSAllocFromHeap) {
    int h = SARG(0); u32 sz = (ARG(1) + 31) & ~31u; u32 hdr = g_legacy_sched ? 0 : 32; sz += hdr;   /* SDK cell header in front of each block */
    if (h < 0 || h > 15 || !g_heaps[h].live) h = g_cur_heap;   /* OSAlloc() reads the guest's __OSCurrHeap, which OSSetCurrentHeap (host) never wrote */
    if (hle_trace_on()) fprintf(stderr, "OSAllocFromHeap h=%d sz=%x\n", h, sz);
    if (h < 0 || h > 15 || !g_heaps[h].live) { RET(0); return; }
    for (Blk* b = g_heaps[h].blocks; b; b = b->next) if (!b->used && b->size >= sz) {
        if (b->size > sz) { Blk* n = (Blk*)calloc(1, sizeof(Blk)); n->addr = b->addr + sz; n->size = b->size - sz; n->next = b->next; b->next = n; b->size = sz; }
        b->used = 1; g_heap_gen++;
        if (hdr) { ST32(b->addr, 0); ST32(b->addr + 4, 0); ST32(b->addr + 8, sz); }   /* the SDK's cell header (prev, next, size): translated OSReferentSize & co. read it */
        if (heaptrace_on()) fprintf(stderr, "[heap] alloc h=%d %x -> %08x lr=%08x\n", h, sz, b->addr + hdr, c->lr);
        RET(b->addr + hdr); return;
    }
    /* gc2pc_heapgrow: a big request the 24 MB model cannot hold.  Spyro: Enter the Dragonfly allocates one 20.6 MB pool
     * after the framebuffers; with the arena as the apploader leaves it (FST at the top, __ArenaLo after the stacks) the
     * heap is ~50-70 KB too small for that, the pool came back NULL and the engine asserted in Texture::PreLoadTextures.
     * Guest RAM is a flat host buffer, so give the heap one extra block above the console's RAM instead of failing.
     * Only requests of 1 MB or more qualify.  GC2PC_NO_HEAPGROW=1 turns it off. */
    {
        static int off = -1; if (off < 0) off = getenv("GC2PC_NO_HEAPGROW") != NULL;
        static u32 grown; /* bytes handed out above the console's RAM (and above any REL area) so far */
        u32 base = (GUEST_RAM_BASE_END + 0xfffffu) & ~0xfffffu; if (base < 0x82000000u) base = 0x82000000u;
        /* T99z91 gc2pc_heapgrowcap (Beach Spikers, in a test whose disc folder lacked a directory the game opens: it hung at boot with
         * the whole of RAM cleared).  A request of about 4 GB (a size the game had worked out as negative) passed this test because base + grown + sz wrapped around 32 bits; the game then cleared
         * "its" 4 GB block and so all of memory.  On the console such a request fails (NULL).  Now the sum is taken in 64 bits and
         * the request must fit below 0x84000000.  GC2PC_NO_HEAPGROWCAP=1: as before. */
        static int nocap = -1; if (nocap < 0) nocap = getenv("GC2PC_NO_HEAPGROWCAP") != NULL;
        const int fits = nocap ? (base + grown + sz <= 0x84000000u) : (ARG(1) < 0x04000000u && (unsigned long long)base + grown + sz <= 0x84000000ull);
        if (!nocap && !off && ARG(1) >= 0x04000000u) { static unsigned nl; if (nl++ < 4) fprintf(stderr, "[heap] T99z91: a request of %u bytes (more than the console's memory) fails, as on the console (lr %08x)\n", ARG(1), c->lr); }
        if (!off && sz >= 0x100000u && fits) {
            Blk* last = g_heaps[h].blocks; while (last->next) last = last->next;
            Blk* n = (Blk*)calloc(1, sizeof(Blk)); n->addr = base + grown; n->size = sz; last->next = n; grown += sz; g_heap_gen++;
            g_ram_grow_hi = n->addr + n->size;
            fprintf(stderr, "[heap] grew heap %d by %u bytes at %08x for a request of %u bytes the arena could not hold (gc2pc_heapgrow)\n", h, sz, n->addr, ARG(1));
            n->used = 1;
            if (hdr) { ST32(n->addr, 0); ST32(n->addr + 4, 0); ST32(n->addr + 8, sz); }
            RET(n->addr + hdr); return;
        }
    }
    RET(0);
}
HLE(OSFreeToHeap) {
    if (heaptrace_on()) fprintf(stderr, "[heap] free h=%d %08x lr=%08x\n", SARG(0), ARG(1), c->lr);
    int h = SARG(0); u32 p = ARG(1); if (h < 0 || h > 15 || !g_heaps[h].live) h = g_cur_heap; if (h < 0 || h > 15) return;
    Blk* prev = NULL;
    if (!g_legacy_sched) p -= 32;
    for (Blk* b = g_heaps[h].blocks; b; prev = b, b = b->next) if (b->addr == p && b->used) {
        b->used = 0; g_heap_gen++;
        if (b->next && !b->next->used && b->addr + b->size == b->next->addr) { Blk* n = b->next; b->size += n->size; b->next = n->next; free(n); }
        if (prev && !prev->used && prev->addr + prev->size == b->addr) { prev->size += b->size; prev->next = b->next; free(b); }
        return;
    }
}

/* the SDK's heap checks walk __OSHeapArray, which the host heaps do not fill in: answer from the host heaps */
HLE(OSCheckHeap) {   /* long OSCheckHeap(OSHeapHandle) -> bytes free, -1 if the heap is bad */
    int h = SARG(0); if (h < 0 || h > 15 || !g_heaps[h].live) { RET((u32)-1); return; }
    /* as the SDK counts it: each free cell minus its header (Mario Party 4 allocates exactly what this reports) */
    u32 hdr = g_legacy_sched ? 0 : 32, f = 0; for (Blk* b = g_heaps[h].blocks; b; b = b->next) if (!b->used && b->size > hdr) f += b->size - hdr;
    RET(f);
}
HLE(OSReferentSize) {   /* u32 OSReferentSize(void* ptr): usable bytes of an allocated block */
    u32 p = ARG(0) - (g_legacy_sched ? 0 : 32);
    for (int i = 0; i < 16; i++) if (g_heaps[i].live) for (Blk* b = g_heaps[i].blocks; b; b = b->next)
        if (b->used && b->addr == p) { RET(b->size - (g_legacy_sched ? 0 : 32)); return; }
    RET(0);
}
HLE(OSDumpHeap) {}
/* T99j (diagnostics in the normal build): which heap block holds addr: 1 = an allocated block, 2 = a free one, 0 = no heap.
 * Walks the blocks (asked only when disc data lands, hle/vi_dvd_pad.c). */
int hle_heap_where(u32 addr, u32* lo, u32* hi) {
    for (int i = 0; i < 16; i++) if (g_heaps[i].live) for (Blk* b = g_heaps[i].blocks; b; b = b->next)
        if (b->size && addr >= b->addr && addr - b->addr < b->size) { *lo = b->addr; *hi = b->addr + b->size; return b->used ? 1 : 2; }
    return 0;
}
/* bytes from addr to the end of the heap block containing it (vertex array extents for GXSetArray, texture sizes)
 * T70: answered from a sorted index of the used blocks, rebuilt only after the heaps changed, and searched by halving.
 * It used to walk every block of every heap (a linked list) whenever the address differed from the last one asked or a
 * heap had changed since.  Games that allocate every frame and load many textures and arrays (Pokemon Colosseum in
 * battle, Naruto Clash of Ninja 2 in a match) spent 40-65% of the game thread in that walk. */
typedef struct { u32 lo, hi; } BlkSpan;
static BlkSpan* g_bspan; static u32 g_nbspan, g_cbspan, g_bspan_gen = ~0u;
static void bspan_rebuild(void) {
    g_nbspan = 0;
    for (int i = 0; i < 16; i++) if (g_heaps[i].live) for (Blk* b = g_heaps[i].blocks; b; b = b->next) if (b->used && b->size) {
        if (g_nbspan == g_cbspan) { u32 nc = g_cbspan ? g_cbspan * 2 : 1024; BlkSpan* p = (BlkSpan*)realloc(g_bspan, nc * sizeof *p); if (!p) return; g_bspan = p; g_cbspan = nc; }
        g_bspan[g_nbspan].lo = b->addr & 0x03ffffffu; g_bspan[g_nbspan].hi = (b->addr & 0x03ffffffu) + b->size; g_nbspan++;
    }
    /* each heap's list is in address order; heaps themselves may not be: one insertion sort pass over nearly sorted data */
    for (u32 i = 1; i < g_nbspan; i++) { BlkSpan t = g_bspan[i]; u32 j = i; while (j && g_bspan[j - 1].lo > t.lo) { g_bspan[j] = g_bspan[j - 1]; j--; } g_bspan[j] = t; }
    g_bspan_gen = g_heap_gen;
}
u32 hle_block_end(u32 addr) {
    addr &= 0x03ffffffu;
    if (g_bspan_gen != g_heap_gen) bspan_rebuild();
    /* the last block that starts at or below addr (blocks never overlap) */
    u32 lo = 0, hi = g_nbspan;
    while (lo < hi) { u32 m = (lo + hi) / 2; if (g_bspan[m].lo <= addr) lo = m + 1; else hi = m; }
    if (lo && addr < g_bspan[lo - 1].hi) return g_bspan[lo - 1].hi - addr;
    u32 r = 0x04000000u - addr; return r > 0x100000 ? 0x100000 : r;   /* static data: cap at 1 MB */
}

/* -------------------------------------------------------- module linking */
typedef struct { u32 id; u32 secaddr[24]; u32 secsize[24]; u32 prolog, epilog, unres; int nsec; } ModInfo;
/* gc2pc_reldata: Animal Crossing's graphics engine (emu64, the N64 display-list interpreter) converts the textures a
 * display list points at.  It keeps the address ranges of the code modules it loaded (emu64_texture_cache_data_entry_set(lo, hi),
 * called at module load) and treats textures inside them as static "data" textures (converted once into a large cache);
 * every other texture goes to a 1 KB scratch buffer that holds one texture, and when it does not fit the texture is
 * skipped.  The converter links a module at a build address above main RAM instead of where the game loaded its image,
 * so the game's range misses the module's data and every N64 texture in it (the "Press Start" text) was dropped.
 * After OSLink, register the module's initialised sections (not .bss) at their build address through the game's own
 * function, when the game has one with that name.  Games without such a function are untouched. */
typedef struct { u32 a; const char* n; } FNm;
#define g_fname_table PROGSW_TABLE(FNm, fname_table)
/* T99z58: the address of a function by its SDK name (0 = not found), for runtime/launcher.cpp */
u32 hle_func_named(const char* name) { for (u32 i = 0; i < g_fname_table_n; i++) if (g_fname_table[i].n && !strcmp(g_fname_table[i].n, name)) return g_fname_table[i].a; return 0; }
static void hle_module_ranges(Ctx* c, u32 id, int idx) {
    static u32 fn = 1; static u32 done[16]; static int ndone;
    if (fn == 1) { fn = 0; for (u32 i = 0; i < g_fname_table_n; i++) if (g_fname_table[i].n && !strcmp(g_fname_table[i].n, "emu64_texture_cache_data_entry_set")) { fn = g_fname_table[i].a; break; } }
    if (!fn || !rt_module_data_range || getenv("GC2PC_NO_RELDATA")) return;
    u32 lo, hi; if (idx >= 0 && rt_module_data_range_i ? !rt_module_data_range_i(idx, &lo, &hi) : !rt_module_data_range(id, &lo, &hi)) return;
    for (int i = 0; i < ndone; i++) if (done[i] == id) return;   /* a module that is linked again keeps its range */
    if (ndone < 16) done[ndone++] = id;
    if (!rt_is_func(fn)) return;
    { Ctx save = *c; c->r[3] = lo; c->r[4] = hi; rt_call(c, fn); u32 r1 = save.r[1]; *c = save; c->r[1] = r1; }
    fprintf(stderr, "[reldata] registered module %u data %08x-%08x with the game's texture cache (gc2pc_reldata)\n", id, lo, hi);
}
/* The loaded REL's header says which translated module it is: the id alone cannot (Mario Party 4's overlays all have id 1),
 * so the section sizes in the header are compared with each translated module that has the same id. */
static int find_module_index(u32 info, u32 id) {
    if (!rt_module_count || !rt_module_at) return -1;
    u32 n = LD32(info + 0x0c), tbl = LD32(info + 0x10);
    if (tbl < 0x10000u) tbl += info;   /* still an offset from the header */
    if (n == 0 || n > 24 || tbl < 0x80000000u || tbl + 8 * n > GUEST_RAM_END) return -1;
    int first = -1;
    for (int i = 0; i < rt_module_count(); i++) {
        const ModInfo* m = rt_module_at(i);
        if (m->id != id) continue;
        if (first < 0) first = i;
        int ok = 1;
        for (u32 s = 0; s < n && ok; s++) { u32 len = LD32(tbl + 8 * s + 4); if (len != (s < 24 ? m->secsize[s] : 0)) ok = 0; }
        for (u32 s = n; s < 24 && ok; s++) if (m->secsize[s]) ok = 0;
        if (ok) return i;
    }
    if (first >= 0) fprintf(stderr, "OSLink: no translated module with id %u matches the section sizes of the loaded REL; using the first one\n", id);
    return first;
}
/* T60: what the SDK's Link() also does to the module header, besides the entry points: the section table, name, import
 * and relocation offsets become addresses, the module joins the SDK's module list (__OSModuleList at 0x800030C8/CC), and
 * OSLinkFixed turns fixSize into the address up to which the module must stay in memory.  Games read these: Crash Nitro
 * Kart sets its arena start to fixSize after OSLinkFixed (left as the file's plain size, its heap landed at 0x003536c0 and
 * the first allocation failed).  The section addresses given are where the translated sections live (their build address).
 * GC2PC_OSLINK_NOHDR=1 turns this off. */
static void oslink_header(u32 info, const ModInfo* m, int fixed) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_OSLINK_NOHDR") != NULL;
    if (off || info < 0x80000000u || info + 0x4c > GUEST_RAM_END) return;
    u32 ver = LD32(info + 0x1c), n = LD32(info + 0x0c), tbl = LD32(info + 0x10);
    if (tbl && tbl < 0x80000000u) { tbl += info; ST32(info + 0x10, tbl); }
    { u32 nm = LD32(info + 0x14); if (nm && nm < 0x80000000u) ST32(info + 0x14, nm + info); }
    { u32 r = LD32(info + 0x24); if (r < 0x80000000u) ST32(info + 0x24, r + info); }
    u32 imp = LD32(info + 0x28), isz = LD32(info + 0x2c);
    if (imp < 0x80000000u) {
        imp += info; ST32(info + 0x28, imp);
        if (isz < 0x10000u && imp + isz <= GUEST_RAM_END)
            for (u32 k = 0; k + 8 <= isz; k += 8) { u32 o = LD32(imp + k + 4); if (o < 0x80000000u) ST32(imp + k + 4, o + info); }
    }
    if (tbl >= 0x80000000u && n && n <= 24 && tbl + 8 * n <= GUEST_RAM_END)
        for (u32 s = 0; s < n; s++) {
            u32 o = LD32(tbl + 8 * s), len = LD32(tbl + 8 * s + 4);
            if (m->secaddr[s] && len) ST32(tbl + 8 * s, m->secaddr[s] | (o & 1u));
        }
    if (fixed && ver >= 3) { u32 fs = LD32(info + 0x48); if (fs < 0x80000000u) ST32(info + 0x48, info + fs); }
    /* module list: append (unless it is already in it) */
    u32 head = LD32(0x800030C8), tail = LD32(0x800030CC), it = head; int in = 0;
    for (int k = 0; it && k < 256; k++, it = LD32(it + 4)) if (it == info) { in = 1; break; }
    if (!in) {
        ST32(info + 4, 0); ST32(info + 8, tail);
        if (tail >= 0x80000000u && tail < GUEST_RAM_END) ST32(tail + 4, info); else ST32(0x800030C8, info);
        ST32(0x800030CC, info);
    }
}
static void oslink(Ctx* c, int fixed) {   /* BOOL OSLink(OSModuleInfo* info, void* bss) */
    u32 info = ARG(0); u32 id = LD32(info);
    int idx = find_module_index(info, id);
    const ModInfo* m = idx >= 0 ? rt_module_at(idx) : rt_find_module(id);
    if (!m) { fprintf(stderr, "OSLink: unknown module id %u (module not in this build)\n", id); { extern int rt_save_rel(u32); static int off = -1; if (off < 0) off = getenv("GC2PC_NO_RELSAVE") != NULL; if (!off) rt_save_rel(info); } RET(0); return; }   /* T99q: saved for the next conversion */
    if (idx >= 0 && rt_reset_module_i) rt_reset_module_i(idx); else rt_reset_module(id);
    { static unsigned nl; if (nl++ < 32) fprintf(stderr, "[oslink] module id %u (header %08x: %08x %08x %08x, prolog field was %08x) -> prolog %08x lr=%08x\n", id, info, LD32(info), LD32(info + 0x0c), LD32(info + 0x10), LD32(info + 0x34), m->prolog, c->lr); }   /* T65: Wario World calls a prolog of 0x381ac3d6 after a module load: shows whether this ran and what the header held */
    ST32(info + 0x34, m->prolog); ST32(info + 0x38, m->epilog); ST32(info + 0x3c, m->unres);
    oslink_header(info, m, fixed);
    if (idx >= 0 && rt_module_data_range_i) hle_module_ranges(c, id + 0x1000u * (u32)(idx + 1), idx); else hle_module_ranges(c, id, -1);
    RET(1);
}
HLE(OSLink) { oslink(c, 0); }
HLE(OSLinkFixed) { oslink(c, 1); }   /* the module's code is already translated at its build address */
HLE(OSUnlink) {   /* T60: leaves the module list, as the SDK's does */
    u32 info = ARG(0);
    if (!getenv("GC2PC_OSLINK_NOHDR") && info >= 0x80000000u && info + 0x10 <= GUEST_RAM_END) {
        u32 head = LD32(0x800030C8), it = head; int in = 0;
        for (int k = 0; it && k < 256; k++, it = LD32(it + 4)) if (it == info) { in = 1; break; }
        if (in) {
            u32 nx = LD32(info + 4), pv = LD32(info + 8);
            if (nx) ST32(nx + 8, pv); else ST32(0x800030CC, pv);
            if (pv) ST32(pv + 4, nx); else ST32(0x800030C8, nx);
            ST32(info + 4, 0); ST32(info + 8, 0);
        }
    }
    RET(1);
}

/* ------------------------------------------------------- fonts (ROM font)
 * The SDK's font code (OSInitFont, OSLoadFont, OSGetFontTexture/Texel/Width) runs translated; it reads the Yay0
 * font from the boot ROM with __OSReadROM.  The real ROM is not available, so the ROM read hands out a stand-in ANSI
 * font generated from DejaVu Sans (tools/make_ipl_font.py, ipl_font_data.inc) at the ANSI font's ROM address
 * (0x1FCF00); the rest of the ROM reads as zeros.  Before, the font calls were stubbed to fail or return 0: games
 * drew zero-width letters and Naruto: Clash of Ninja 2 hung in a text loop that never advanced. */
#include "ipl_font_data.inc"
void hle_queue_callback(u32 fn, u32 a0, u32 a1);
HLE(OSGetFontEncode) { RET(0); }   /* OS_FONT_ENCODE_ANSI: the only font provided */
/* T99z77 gc2pc_fontwidth: the stand-in font's header width is now its cell width (24, was 12); code that sizes letters by
 * width / cell width drew them at half the width it measured (Zelda: Collector's Edition NES games: memory card messages narrow
 * and ending at the middle of the screen).  GC2PC_NO_FONTWIDTH=1: the font with width 12, as before. */
static void rom_read(u32 buf, s32 len, u32 off) {
    static int old = -1; if (old < 0) old = getenv("GC2PC_NO_FONTWIDTH") != NULL;
    const unsigned char* f = old ? g_ipl_font_ansi_w12 : g_ipl_font_ansi;
    const u32 n = old ? g_ipl_font_ansi_w12_size : g_ipl_font_ansi_size;
    for (s32 i = 0; i < len; i++) {
        u32 o = off + (u32)i - 0x1FCF00u;
        ST8(buf + (u32)i, o < n ? f[o] : 0);
    }
}
HLE(__OSReadROM) { rom_read(ARG(0), (s32)ARG(1), ARG(2)); RET(1); }
HLE(__OSReadROMAsync) { rom_read(ARG(0), (s32)ARG(1), ARG(2)); if (ARG(3)) hle_queue_callback(ARG(3), 0, 0); RET(1); }

/* T99z17 gc2pc_programs: what a console reset clears for the next program (OSInit runs again, heaps and arena from scratch) */
void hle_os_prog_reset(void) {
    g_osinit_done = 0; g_int_enabled = 1; g_arena_lo = g_arena_hi = 0;
    for (int i = 0; i < 16; i++) { Blk* b = g_heaps[i].blocks; while (b) { Blk* n = b->next; free(b); b = n; } }
    memset(g_heaps, 0, sizeof g_heaps); g_cur_heap = -1; g_heap_gen++; g_bspan_gen = ~0u;
}
