/* SDK functions needed by games beyond TTYD (first: Mario Superstar Baseball). */
#include "hle.h"
void hle_OSYieldThread(Ctx* c);
void hle_queue_callback(u32 fn, u32 a0, u32 a1);
void hle_queue_dvd_done(u32 fn, u32 result, u32 block); int hle_dvd_pending(u32 block);
u64 rt_tb_real_now(void);
void hle_queue_card_callback(u32 fn, u32 chan, u32 result);


/* ------------------------------------------------ semaphores / messages / sleep (cooperative threads) */
void hle_wait_on(Ctx* c, u32 key);
void hle_starve_check(Ctx* c);
static void wait_turn(Ctx* c) { hle_OSYieldThread(c); }
#define WAIT_ON(key) hle_wait_on(c, (key))
/* Wake threads sleeping on a guest OSThreadQueue: the game's own (translated) copies of OSReceiveMessage, OSWaitSemaphore,
 * OSWaitCond, OSLockMutex sleep there and must see signals that go through these host versions. */
void hle_OSWakeupThread(Ctx* c);
static void wake_q(Ctx* c, u32 q) { u32 r3 = c->r[3]; c->r[3] = q; hle_OSWakeupThread(c); c->r[3] = r3; }
HLE(OSInitSemaphore) { ST32(ARG(0), ARG(1)); ST32(ARG(0) + 4, 0); ST32(ARG(0) + 8, 0); }
HLE(OSWaitSemaphore) {
    u32 s = ARG(0); int spins = 0;
    while ((s32)LD32(s) <= 0) { WAIT_ON(s + 4); (void)spins; }
    s32 v = (s32)LD32(s); ST32(s, (u32)(v - 1)); RET(v);
}
HLE(OSTryWaitSemaphore) { u32 s = ARG(0); s32 v = (s32)LD32(s); if (v > 0) ST32(s, (u32)(v - 1)); RET(v); }
HLE(OSSignalSemaphore) { u32 s = ARG(0); s32 v = (s32)LD32(s); ST32(s, (u32)(v + 1)); wake_q(c, s + 4); RET(v); }
HLE(OSGetSemaphoreCount) { RET(LD32(ARG(0))); }
/* OSMessageQueue: queueSend(8) queueReceive(8) msgArray@0x10 msgCount@0x14 firstIndex@0x18 usedCount@0x1C */
extern volatile long g_heartbeat;
static int msgq_trace(u32 q) {   /* GC2PC_MSGQ=<queue address>[,<queue address>...] */
    static u32 t[8]; static int n = -1;
    if (n < 0) { n = 0; const char* e = getenv("GC2PC_MSGQ"); while (e && *e && n < 8) { t[n++] = (u32)strtoul(e, (char**)&e, 16); if (*e == ',') e++; else break; } }
    for (int i = 0; i < n; i++) if (t[i] == q) return 1;
    return 0;
}   /* diagnostics: GC2PC_MSGQ=<queue address> */
HLE(OSInitMessageQueue) { if (msgq_trace(ARG(0))) fprintf(stderr, "[msgq] init %08x n=%u lr=%08x\n", ARG(0), ARG(2), c->lr); u32 q = ARG(0); memset(MP(q), 0, 0x10); ST32(q + 0x10, ARG(1)); ST32(q + 0x14, ARG(2)); ST32(q + 0x18, 0); ST32(q + 0x1c, 0); }
/* Queues an interrupt callback posts to (the retrace callback's frame message): a thread waiting there is at its
 * once-a-frame wait, where the console's main thread usually sleeps (see hle_starve_check in thread.c). */
int hle_in_irq(void);
static u32 g_irq_q[8]; static unsigned g_irq_qn;
static void note_irq_queue(u32 q) { if (!hle_in_irq()) return; for (unsigned i = 0; i < 8; i++) if (g_irq_q[i] == q) return; g_irq_q[g_irq_qn++ & 7] = q; }
static int is_irq_queue(u32 q) { for (unsigned i = 0; i < 8; i++) if (g_irq_q[i] == q) return 1; return 0; }
HLE(OSSendMessage) {
    u32 q = ARG(0), msg = ARG(1), fl = ARG(2); Ctx save = *c; int spins = 0;
    note_irq_queue(q);
    if (msgq_trace(q)) fprintf(stderr, "[msgq] send %08x msg %08x flags %u used %u/%u lr=%08x frame %ld\n", q, msg, fl, LD32(q + 0x1c), LD32(q + 0x14), c->lr, (long)g_heartbeat);
    while (LD32(q + 0x1c) >= LD32(q + 0x14)) { if (!(fl & 1)) { RET(0); return; } WAIT_ON(q); (void)spins; }
    u32 n = LD32(q + 0x14), i = (LD32(q + 0x18) + LD32(q + 0x1c)) % (n ? n : 1);
    ST32(LD32(q + 0x10) + i * 4, msg); ST32(q + 0x1c, LD32(q + 0x1c) + 1); (void)save; wake_q(c, q + 8); RET(1);
}
HLE(OSJamMessage) {
    u32 q = ARG(0), msg = ARG(1), fl = ARG(2); int spins = 0;
    while (LD32(q + 0x1c) >= LD32(q + 0x14)) { if (!(fl & 1)) { RET(0); return; } WAIT_ON(q); (void)spins; }
    u32 n = LD32(q + 0x14), f = (LD32(q + 0x18) + n - 1) % (n ? n : 1);
    ST32(LD32(q + 0x10) + f * 4, msg); ST32(q + 0x18, f); ST32(q + 0x1c, LD32(q + 0x1c) + 1); wake_q(c, q + 8); RET(1);
}
HLE(OSReceiveMessage) {
    u32 q = ARG(0), out = ARG(1), fl = ARG(2); int spins = 0;
    if ((fl & 1) && is_irq_queue(q)) hle_starve_check(c);   /* the per-frame wait for an interrupt's message */
    if (msgq_trace(q)) { static unsigned n; if (fl || LD32(q + 0x1c) || n++ < 40) fprintf(stderr, "[msgq] recv %08x flags %u used %u lr=%08x caller %08x/%08x frame %ld\n", q, fl, LD32(q + 0x1c), c->lr, LD32(c->r[1] + 0xc), LD32(c->r[1] + 0x1c), (long)g_heartbeat); }
    while (LD32(q + 0x1c) == 0) { if (!(fl & 1)) { RET(0); return; } WAIT_ON(q + 8); (void)spins; if (msgq_trace(q)) fprintf(stderr, "[msgq] woke on %08x used %u frame %ld\n", q, LD32(q + 0x1c), (long)g_heartbeat); }
    u32 n = LD32(q + 0x14), f = LD32(q + 0x18);
    if (msgq_trace(q)) fprintf(stderr, "[msgq] got %08x msg %08x frame %ld\n", q, LD32(LD32(q + 0x10) + f * 4), (long)g_heartbeat);
    if (out) ST32(out, LD32(LD32(q + 0x10) + f * 4));
    ST32(q + 0x18, (f + 1) % (n ? n : 1)); ST32(q + 0x1c, LD32(q + 0x1c) - 1); wake_q(c, q); RET(1);
}
int hle_thread_terminated(u32 g);
HLE(OSIsThreadTerminated) { RET(hle_thread_terminated(ARG(0)) ? 1u : 0u); }
HLE(OSInitMutex) { memset(MP(ARG(0)), 0, 0x18); }
/* Mutexes keep the SDK's OSMutex fields (queue +0, owner thread +8, count +0xc), because the game's own copies of
 * OSWaitCond and friends (often not identified, so translated) read them: with a mutex that never recorded its owner,
 * a translated OSWaitCond skipped its sleep and Super Mario Sunshine's memory-card thread spun forever. */
static u32 cur_thread(void) { u32 t = LD32(0x800000E4u); return t ? t : 0x80000800u; }
static int mtx_trace(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_MTXTRACE") != NULL; return t; }
HLE(OSLockMutex) {
    u32 m = ARG(0), me = cur_thread(); int spins = 0;
    if (LD32(m + 8) == me) { ST32(m + 12, LD32(m + 12) + 1); return; }
    if (mtx_trace()) fprintf(stderr, "[mtx] lock %08x by %08x owner %08x lr=%08x\n", m, me, LD32(m + 8), c->lr);
    while (LD32(m + 8) != 0 && LD32(m + 8) != me) { WAIT_ON(m); if (++spins > 200000) break; }   /* another thread owns it */
    ST32(m + 8, me); ST32(m + 12, 1);
}
HLE(OSUnlockMutex) {
    u32 m = ARG(0), me = cur_thread();
    if (LD32(m + 8) == me && (s32)LD32(m + 12) > 1) { ST32(m + 12, LD32(m + 12) - 1); return; }
    ST32(m + 8, 0); ST32(m + 12, 0); wake_q(c, m);
}
HLE(OSTryLockMutex) {
    u32 m = ARG(0), me = cur_thread(), o = LD32(m + 8);
    if (o == 0) { ST32(m + 8, me); ST32(m + 12, 1); RET(1); return; }
    if (o == me) { ST32(m + 12, LD32(m + 12) + 1); RET(1); return; }
    RET(0);
}
HLE(OSInitCond) { ST32(ARG(0), 0); ST32(ARG(0) + 4, 0); }
HLE(OSWaitCond) {   /* OSWaitCond(cond, mutex): release the mutex completely, sleep until signalled, take it back */
    u32 cnd = ARG(0), m = ARG(1), me = cur_thread(); u32 cnt = 1;
    if (mtx_trace()) fprintf(stderr, "[mtx] wait cond %08x mutex %08x by %08x owner %08x lr=%08x\n", cnd, m, me, m ? LD32(m + 8) : 0, c->lr);
    if (m && LD32(m + 8) == me) { cnt = LD32(m + 12); ST32(m + 8, 0); ST32(m + 12, 0); wake_q(c, m); }
    WAIT_ON(cnd);   /* a condition wait has no condition to re-check here: a wake counts as real */
    if (m) { int spins = 0; while (LD32(m + 8) != 0 && LD32(m + 8) != me) { WAIT_ON(m); if (++spins > 200000) break; } ST32(m + 8, me); ST32(m + 12, cnt ? cnt : 1); }
}
HLE(OSSignalCond) { wake_q(c, ARG(0)); }
HLE(OSJoinThread) {   /* BOOL OSJoinThread(OSThread*, void** val): wait for the thread to finish, then hand over its exit value */
    u32 t = ARG(0), out = ARG(1); int spins = 0;
    while (!hle_thread_terminated(t)) { if (spins++ > 100000) break; hle_OSYieldThread(c); }
    if (out && t >= 0x80003000u && t < GUEST_RAM_END - 0x300u) ST32(out, LD32(t + 0x2d8));
    RET(1);
}
HLE(OSDetachThread) {}
HLE(OSIsThreadTerminatedEx) { RET(0); }
HLE(PPCMfhid2) { RET(0); } HLE(PPCMthid2) {}
HLE(OSGetPhysicalMemSize) { RET(0x01800000); } HLE(OSGetConsoleSimulatedMemSize) { RET(0x01800000); }

/* ---------------------------------------------------------------- locked cache (0xE0000000 scratchpad) */
static void lc_copy(u32 dst, u32 src, u32 n) { memmove(MP(dst), MP(src), n); }
HLE(LCEnable) {} HLE(LCDisable) {}
HLE(LCLoadBlocks) { u32 n = ARG(2) & 0x7f; if (!n) n = 128; lc_copy(ARG(0), ARG(1), n * 32); }
HLE(LCStoreBlocks) { u32 n = ARG(2) & 0x7f; if (!n) n = 128; lc_copy(ARG(0), ARG(1), n * 32); }
HLE(LCLoadData) { u32 n = (ARG(2) + 31) & ~31u; lc_copy(ARG(0), ARG(1), n); RET((n + 4095) / 4096); }
HLE(LCStoreData) { u32 n = (ARG(2) + 31) & ~31u; lc_copy(ARG(0), ARG(1), n); RET((n + 4095) / 4096); }
HLE(LCQueueWait) {} HLE(LCQueueLength) { RET(0); } HLE(LCFlushQueue) {}

/* ---------------------------------------------------------------- DVD (async = synchronous + callback) */
void hle_DVDReadPrio(Ctx* c);
static int dvd_trace(void);
int g_dvd_latedata = 1;   /* T90: on by default again; the data now lands when the drive finishes (thread.c land_due_reads), not when the callback is delivered.  T76: 1 = an asynchronous read's data arrives with its completion (T74), 0 = at the call (default), -1 = switched off for the run */
int hle_dvd_data_toggle(void) {   /* F5 */
    if (g_dvd_latedata < 0) return -1;
    g_dvd_latedata = !g_dvd_latedata; return g_dvd_latedata;
}
HLE(DVDReadAsyncPrio) {   /* fi, buf, len, off, cb, prio */
    u32 fi = ARG(0), cb = ARG(4);
    { extern void hle_dvd_note_pos(u32 disc_off); hle_dvd_note_pos(LD32(fi + 0x30) + ARG(3)); }   /* T88: where on the disc (drive model, thread.c) */
    if (dvd_trace()) fprintf(stderr, "DVDReadAsyncPrio(fi=%08x buf=%08x len=%x off=%x cb=%08x) lr=%08x t=%.1f\n", fi, ARG(1), ARG(2), ARG(3), cb, c->lr, (double)rt_tb_real_now() / 40500.0);
    { extern void rt_guest_backtrace(FILE*, const Ctx*, const char*); static int bt = -1; static unsigned k; static unsigned nth = 40; if (bt < 0) { const char* e = getenv("GC2PC_DVDBT"); bt = e != NULL; if (e && atoi(e) > 1) nth = (unsigned)atoi(e); }   /* diagnostics: guest backtrace of every Nth async read */
      if (bt && (k++ % nth) == 0) rt_guest_backtrace(stderr, c, "dvdread"); }
    /* T99m (log only): a read into memory the host heap counts as free, or one running past its heap block, prints the game's call
     * stack (twice for free memory, 3 times for overruns), so the next log names the code that chose that buffer (Burnout 2 streams track data over an allocated
     * object, then calls through it).  GC2PC_NO_DVDLANDBT=1: off. */
    { extern void rt_guest_backtrace(FILE*, const Ctx*, const char*); extern int hle_heap_where(u32, u32*, u32*);
      static int off = -1; static unsigned nf, np; if (off < 0) off = getenv("GC2PC_NO_DVDLANDBT") != NULL;
      if (!off && (nf < 2 || np < 3) && ARG(2)) { const u32 a = 0x80000000u | (ARG(1) & 0x01ffffffu); u32 lo, hi; const int w = hle_heap_where(a, &lo, &hi);
        if ((w == 2 && nf++ < 2) || (w == 1 && a + ARG(2) > hi && np++ < 3)) { fprintf(stderr, "[dvd] T99m: read of %x bytes into %08x (%s heap block %08x-%08x) asked by:\n", ARG(2), a, w == 2 ? "FREE" : "past its", lo, hi); rt_guest_backtrace(stderr, c, "    "); } } }
    /* T74: the data arrives with the completion (thread.c hle_queue_dvd_read).  T76: that is now the F5 key's option, not the
     * default: after T74 Spyro, Tak and Rampage ran worse than before (Spyro stopped before its title screen, Tak's movie
     * decoder stopped presenting frames, Rampage's boot dropped frames) and the games T74 was written for (Burnout 2, the
     * Bink players) have not been tested with it.  F5 switches it while a game runs (log: "[ttyd] DVD read data ...");
     * GC2PC_DVD_LATEDATA=1 starts with it on, GC2PC_DVD_EARLYDATA=1 keeps it off. */
    { extern int g_dvd_latedata; static int init;
      if (!init) { init = 1; if (getenv("GC2PC_DVD_LATEDATA") != NULL) g_dvd_latedata = 1; if (getenv("GC2PC_DVD_EARLYDATA") != NULL) g_dvd_latedata = -1; }
      extern int dvdfs_entry_at(u32 off); extern int dvdfs_readable(int e); extern int hle_queue_dvd_read(u32 fn, u32 result, u32 block, int e, u32 buf, u32 len, u32 off);
      if (g_dvd_latedata > 0) {
          u32 buf = ARG(1), len = ARG(2), off = ARG(3); int e = dvdfs_entry_at(LD32(fi + 0x30));
          if (e >= 0 && dvdfs_readable(e)) {
              if (dvd_trace()) fprintf(stderr, "DVDReadPrio(e=%d start=%x len=%x off=%x) at completion\n", e, LD32(fi + 0x30), len, off);
              ST32(fi + 0x0c, 1); ST32(fi + 0x20, len);   /* command block: BUSY until the completion, transferredSize */
              if (hle_queue_dvd_read(cb, len, fi, e, buf, len, off)) { RET(1); return; }
          }
      } }
    extern int g_dvd_async_call;
    Ctx s = *c; g_dvd_async_call = 1; hle_DVDReadPrio(c); g_dvd_async_call = 0; s32 n = (s32)c->r[3]; *c = s;
    ST32(fi + 0x0c, 1); ST32(fi + 0x20, n < 0 ? 0 : (u32)n);   /* command block: BUSY until the next event poll, transferredSize */
    hle_queue_dvd_done(cb, (u32)n, fi);
    RET(n >= 0);
}
HLE(DVDReadAsync) { c->r[8] = 2; hle_DVDReadAsyncPrio(c); }
HLE(DVDRead) { c->r[7] = 2; hle_DVDReadPrio(c); }
int dvdfs_count(void);
HLE(DVDFastOpen) {   /* entrynum, fi */
    int e = SARG(0); u32 fi = ARG(1);
    int dvdfs_is_file(int); u32 dvdfs_start(int);
    if (!dvdfs_is_file(e)) { RET(0); return; }
    ST32(fi + 0x30, dvdfs_start(e)); ST32(fi + 0x34, dvdfs_length(e)); ST32(fi + 0x38, 0); ST32(fi + 0x08, 0); RET(1);
}
/* absolute disc reads (streaming players, THP, BS2-style loaders): DVDCommandBlock* block, void* addr, s32 len, s32 offset, cb[, prio] */
int dvdfs_read_abs(void* dst, u32 len, u32 off);
extern u8 g_disc_header[0x440];
static void abs_read(Ctx* c, u32 cb) {
    u32 blk = ARG(0), dst = ARG(1), len = ARG(2), off = ARG(3);
    int n = dvdfs_read_abs(MP(dst), len, off);
    { extern void hle_dvd_note_pos(u32 disc_off); hle_dvd_note_pos(off); }   /* T88 */
    ST32(blk + 0x0c, 1); ST32(blk + 0x10, off); ST32(blk + 0x14, len); ST32(blk + 0x18, dst); ST32(blk + 0x20, n < 0 ? 0 : (u32)n);
    hle_queue_dvd_done(cb, (u32)n, blk);
    RET(1);
}
HLE(DVDReadAbsAsyncPrio) { abs_read(c, ARG(4)); }
/* seeks only position the drive head: nothing to do on a host, complete at once (fi/block, offset, cb, prio) */
HLE(DVDSeekAsyncPrio) { u32 b = ARG(0), cb = ARG(2); ST32(b + 0x0c, 0); ST32(b + 0x20, 0); if (cb) hle_queue_callback(cb, 0, b); RET(1); }
HLE(DVDSeekAbsAsyncPrio) { hle_DVDSeekAsyncPrio(c); }
HLE(DVDSeekPrio) { ST32(ARG(0) + 0x0c, 0); RET(0); }
HLE(DVDSeekAsync) { c->r[6] = 2; hle_DVDSeekAsyncPrio(c); }
HLE(DVDSeek) { RET(0); }
int hle_dvd_empty(void);   /* T99z58 gc2pc_emptydrive (vi_dvd_pad.c): no disc in the drive */
int hle_launcher_mode(void);
   /* T99z58 runtime/launcher.cpp: start the game whose disc is in the drive */
static u32 g_nodisk_block;   /* the last request that was told "no disc" (DVD_STATE_NO_DISK) */
static void empty_fail(Ctx* c, u32 cb) { ST32(ARG(0) + 0x0c, 4); g_nodisk_block = ARG(0); if (cb) hle_queue_callback(cb, (u32)-1, ARG(0)); RET(1); }
/* a disc went into the empty drive (launcher): like the drive does after the lid closes, the request that was told "no disc"
 * now reads "cover closed" (DVD_STATE_COVER_CLOSED), so a menu that waits on it resets the drive and reads the new disc */
/* T99z63 gc2pc_coverclose (launcher only).  Once a disc is loaded the menu waits for the lid with the SDK's
 * DVDLowWaitCoverClose(callback): it keeps the callback, sets "waiting for the lid", and enables the drive's cover interrupt.
 * When the lid closes the drive interrupt calls it, and the menu forgets the old disc and reads the new one.  gc2pc has no
 * drive interrupt, so a second disc never reached the menu: it kept the first disc's name and banner, and Game Play then
 * started the new game without its Press START screen.  The function is found by its code (it stores the callback and the
 * flag next to the small data, then writes 2 to the cover register cc006004), and when a disc goes in while the flag is set,
 * the callback runs with the cover-interrupt cause (4), as the SDK's interrupt handler does.  GC2PC_NO_DISCSWAP=1: off. */
static u32 g_cvr_cb_at, g_cvr_flag_at; static int g_cvr_found = -1;
static void cvr_find(void) {
    if (g_cvr_found >= 0) return;
    g_cvr_found = 0;
    for (u32 a = 0x81300000u + 40u; a < 0x81500000u; a += 4) {
        if (LD32(a) != 0x90040004u || LD32(a + 4) != 0x4e800020u) continue;   /* stw r0,4(r4); blr */
        int lis = 0, addi = 0; u32 cb = 0, flag = 0, last_li1 = 0;
        for (u32 k = a - 40; k < a; k += 4) {
            const u32 w = LD32(k), op = w >> 26, rs = (w >> 21) & 31, ra = (w >> 16) & 31; const s32 d = (s16)(w & 0xffff);
            if (w == 0x3c60cc00u) lis = 1;
            else if (w == 0x38836000u) addi = 1;
            else if (w == 0x38000001u) last_li1 = k;
            else if (op == 36 && ra == 13 && rs == 3 && !cb) cb = (u32)d;
            else if (op == 36 && ra == 13 && rs == 0 && last_li1 && !flag) flag = (u32)d;
        }
        if (!lis || !addi || !cb || !flag) continue;
        u32 r13 = 0;
        for (u32 q = 0x81300000u; q < 0x81300400u && !r13; q += 4) { const u32 w = LD32(q), w2 = LD32(q + 4);
            if ((w >> 26) == 15 && ((w >> 21) & 31) == 13 && ((w >> 16) & 31) == 0) r13 = ((w & 0xffffu) << 16) + ((w2 >> 26) == 24 ? (w2 & 0xffffu) : (u32)(s32)(s16)(w2 & 0xffffu)); }
        if (!r13) return;
        g_cvr_cb_at = r13 + cb; g_cvr_flag_at = r13 + flag; g_cvr_found = 1;
        fprintf(stderr, "[dvd] T99z63: the menu's wait for the drive lid (DVDLowWaitCoverClose at %08x): callback at %08x\n", a - 40, g_cvr_cb_at);
        return;
    }
    fprintf(stderr, "[dvd] T99z63: the menu's wait for the drive lid was not found\n");
}
void hle_dvd_disc_inserted(void) {
    if (g_nodisk_block && LD32(g_nodisk_block + 0x0c) == 4) ST32(g_nodisk_block + 0x0c, 3);
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_DISCSWAP") != NULL;
    if (off || !hle_launcher_mode()) return;
    cvr_find(); if (g_cvr_found != 1) return;
    const u32 cb = LD32(g_cvr_cb_at);
    if (!LD32(g_cvr_flag_at) || cb < 0x80000000u || cb >= 0x81800000u) return;
    ST32(g_cvr_flag_at, 0); ST32(g_cvr_cb_at, 0);
    hle_queue_callback(cb, 4u, 0);   /* DVD_INTTYPE_CVR */
    fprintf(stderr, "[dvd] T99z63: the lid closed on the new disc: the menu's lid callback %08x runs\n", cb);
}
/* T99z58 gc2pc_bsloader (launcher only).  The boot ROM loads a disc as soon as it is in: it reads the disc's loader (the
 * "apploader", header at disc offset 0x2440, code at 0x2460) to 0x81200000, calls its entry for three functions (init, main,
 * close), lets main() copy the game into memory, then reads the disc's banner (opening.bnr) for the Game Play face.  When Game
 * Play is chosen it calls close() and jumps to the address it returns.  The disc's loader belongs to the game, and the game is
 * already converted: here gc2pc answers the two loader reads with a loader of its own (host functions at 0x81200000..): main()
 * has nothing to copy, and close() starts the converted game (launcher.cpp).  The rest of the boot ROM's disc handling (the
 * drive reset, the disc ID, the region check, the banner) runs as on a GameCube.  GC2PC_NO_BSLOADER=1: the reads say "no disc". */
void rt_hostcode_set(u32 addr, GuestFn f);
void gc2pc_launcher_boot(void);
#define BSL_AT 0x81200000u
static int g_bsl_seen;
int hle_bsloader_seen(void) { return g_bsl_seen; }   /* the boot ROM read a disc's loader since the last insert (launcher.cpp) */
static int g_bsl_ever;
int hle_bsloader_ever(void) { return g_bsl_ever; }   /* T99z63: ... at least once in this run (this boot ROM loads discs through gc2pc's loader) */
void hle_bsloader_reset(void) { g_bsl_seen = 0; }
static void bsl_entry(Ctx* c) { ST32(c->r[3], BSL_AT + 4u); ST32(c->r[4], BSL_AT + 8u); ST32(c->r[5], BSL_AT + 12u); }
static void bsl_init(Ctx* c) { (void)c; }
/* main(): the game is not copied (it is converted).  Like a disc's loader it leaves the disc's boot information (bi2.bin) in
 * memory and its address at 0x800000f4, where the boot ROM checks the disc's region.  The converted game runs on any PC, so
 * the region is set to the one the boot ROM accepts here (the host's video is NTSC: USA, 1) - a disc of any region plays. */
int hle_launcher_bi2(u8* out); int hle_launcher_bios_tv(void); u32 hle_func_named(const char* name);
static void bsl_main(Ctx* c) {
    const u32 at = BSL_AT + 0x1000u; u8* p = MP(at); memset(p, 0, 0x2000);
    hle_launcher_bi2(p);
    /* the boot ROM accepts USA (1) on NTSC/MPAL video, Europe (2) on PAL video.  It asks VIGetTvFormat: gc2pc's (NTSC) where the
     * converter recognised it, else the boot ROM's own (its region's video: PAL 1.0) */
    const int tv = hle_func_named("VIGetTvFormat") ? 0 : hle_launcher_bios_tv();
    p[0x18] = 0; p[0x19] = 0; p[0x1a] = 0; p[0x1b] = tv == 1 ? 2 : 1;
    ST32(0x800000f4u, at);
    c->r[3] = 0; }
static void bsl_close(Ctx* c) {
    fprintf(stderr, "[dvd] T99z58: the boot ROM starts the disc (its loader's close): starting the converted game\n");
    gc2pc_launcher_boot(); c->r[3] = BSL_AT + 16u; }
static void bsl_after(Ctx* c) { (void)c; fprintf(stderr, "[dvd] T99z58: no converted game to start for this disc\n"); }
static void bsl_answer(Ctx* c, u32 cb, const u8* bytes, u32 n) {
    const u32 blk = ARG(0), dst = ARG(1), len = ARG(2), off = ARG(3);
    memset(MP(dst), 0, len); if (bytes) memcpy(MP(dst), bytes, n < len ? n : len);
    ST32(blk + 0x0c, 1); ST32(blk + 0x10, off); ST32(blk + 0x14, len); ST32(blk + 0x18, dst); ST32(blk + 0x20, len);
    hle_queue_dvd_done(cb, len, blk);
    RET(1);
}
HLE(DVDReadAbsAsyncForBS) {   /* block, dst, len, disc offset, cb */
    if (hle_dvd_empty()) { empty_fail(c, ARG(4)); return; }
    if (hle_launcher_mode()) {
        static int off = -1; if (off < 0) off = getenv("GC2PC_NO_BSLOADER") != NULL;
        if (off) { empty_fail(c, ARG(4)); return; }
        const u32 at = ARG(3);
        if (at == 0x2440u) {   /* the loader's header: date, entry, size, trailer size */
            g_bsl_seen = 1; g_bsl_ever = 1;
            { static unsigned nr; if (nr++ < 20) fprintf(stderr, "[dvd] T99z63: the boot ROM reads the inserted disc's loader (%u)\n", nr); }
            static int set; if (!set) { set = 1;
                rt_hostcode_set(BSL_AT, bsl_entry); rt_hostcode_set(BSL_AT + 4u, bsl_init); rt_hostcode_set(BSL_AT + 8u, bsl_main);
                rt_hostcode_set(BSL_AT + 12u, bsl_close); rt_hostcode_set(BSL_AT + 16u, bsl_after);
                fprintf(stderr, "[dvd] T99z58: the boot ROM loads the disc: gc2pc's own disc loader answers (GC2PC_NO_BSLOADER=1: off)\n"); }
            u8 h[0x20]; memset(h, 0, sizeof h); memcpy(h, "gc2pc loader", 12);
            h[0x10] = BSL_AT >> 24; h[0x11] = (BSL_AT >> 16) & 0xff; h[0x12] = (BSL_AT >> 8) & 0xff; h[0x13] = BSL_AT & 0xff;
            h[0x17] = 0x20;
            bsl_answer(c, ARG(4), h, sizeof h); return;
        }
        if (at == 0x2460u) { bsl_answer(c, ARG(4), NULL, 0); return; }   /* the loader's code: host functions instead */
    }
    abs_read(c, ARG(4)); }
HLE(DVDReadDiskID) {   /* DVDCommandBlock* block, DVDDiskID* id, cb */
    if (hle_dvd_empty()) { empty_fail(c, ARG(2)); return; }
    memcpy(MP(ARG(1)), g_disc_header, 0x20); ST32(ARG(0) + 0x0c, 0);
    if (ARG(2)) hle_queue_callback(ARG(2), 0x20, ARG(0));
    RET(1);
}
/* DVDChangeDisk(Async)(block, DVDDiskID* id[, cb]): the disc the game asks for goes in at once (see dvdfs_switch_disc) */
int dvdfs_switch_disc(int n);
HLE(DVDChangeDiskAsync) {
    int ok = dvdfs_switch_disc(LD8(ARG(1) + 6));
    ST32(ARG(0) + 0x0c, 0);
    if (ARG(2)) hle_queue_callback(ARG(2), ok ? 0 : (u32)-1, ARG(0));
    RET(1);
}
HLE(DVDChangeDisk) { int ok = dvdfs_switch_disc(LD8(ARG(1) + 6)); ST32(ARG(0) + 0x0c, 0); RET(ok ? 0 : (u32)-1); }
/* T99z41 gc2pc_discpush (Tiger Woods PGA Tour 2005 froze at "insert disc 2").  Where the game's own DVDChangeDiskAsync runs
 * (its signature is not known), it puts the request (command 3, the wanted disk ID at +0x24, the callback at +0x28) on the
 * SDK's drive queue, which nothing serves here: the callback never came and the game waited for it forever.  This host call
 * runs in front of the queue's push (recomp/gen.py): a disc-change request is done at once, as the host DVDChangeDiskAsync
 * above does, and is not queued.  Any other request is queued as before.  GC2PC_NO_DISCPUSH=1: off. */
int rt_hook_dvdpush(Ctx* c) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_DISCPUSH") != NULL;
    const u32 blk = c->r[4];
    if (off || (blk >> 25) != (0x80000000u >> 25) || LD32(blk + 0x08) != 3) return 0;
    const u32 id = LD32(blk + 0x24), cb = LD32(blk + 0x28);
    const int want = ((id >> 25) == (0x80000000u >> 25)) ? LD8(id + 6) : -1;
    const int ok = want >= 0 && dvdfs_switch_disc(want);
    fprintf(stderr, "[dvd] T99z41: the game asked for disc %d through its own disc-change code: %s (GC2PC_NO_DISCPUSH=1: off)\n", want + 1, ok ? "changed at once" : "not possible");
    ST32(blk + 0x0c, 0);
    if (cb) hle_queue_callback(cb, ok ? 0 : (u32)-1, blk);
    c->r[3] = 1;
    return 1;
}
/* T60: as the SDK: an empty game name matches any, the maker must be present and equal, disc number and version are
 * compared unless either is 0xff.  (It was a plain 6-byte compare: the disc number was never looked at, so Resident Evil 4
 * could not tell disc 1 from disc 2.)  GC2PC_DISKID_OLD=1 restores the old compare. */
HLE(DVDCompareDiskID) {
    const u8* a = MP(ARG(0)); const u8* b = MP(ARG(1));
    static int old = -1; if (old < 0) old = getenv("GC2PC_DISKID_OLD") != NULL;
    if (old) { RET(memcmp(a, b, 6) == 0); return; }
    if (a[0] && b[0] && memcmp(a, b, 4)) { RET(0); return; }
    if (!a[4] || !b[4] || memcmp(a + 4, b + 4, 2)) { RET(0); return; }
    if (a[6] != 0xff && b[6] != 0xff && a[6] != b[6]) { RET(0); return; }
    if (a[7] != 0xff && b[7] != 0xff && a[7] != b[7]) { RET(0); return; }
    RET(1);
}
HLE(DVDSetAutoInvalidation) { RET(1); }
HLE(DVDReset) {}
void hle_spin_poll(Ctx* c);
HLE(DVDGetCommandBlockStatus) { hle_spin_poll(c); RET(hle_dvd_pending(ARG(0)) ? 1 : 0); }   /* gc2pc_spinpoll */   /* BUSY while an async transfer has not completed (see hle_queue_dvd_done) */
HLE(DVDGetFileInfoStatus) { RET(hle_dvd_pending(ARG(0)) ? 1 : 0); }
HLE(DVDCheckDisk) { RET(hle_dvd_empty() ? 0 : 1); }
static int dvd_trace(void) { static int t = -1; if (t < 0) t = hle_trace_on() != NULL; return t; }
void hle_dvd_cancel(Ctx* c, u32 block);
HLE(DVDCancel) { hle_dvd_cancel(c, ARG(0)); if (dvd_trace()) fprintf(stderr, "DVDCancel(%08x) pending=%d lr=%08x\n", ARG(0), hle_dvd_pending(ARG(0)), c->lr); RET(0); }
HLE(DVDCancelAsync) { hle_dvd_cancel(c, ARG(0)); if (dvd_trace()) fprintf(stderr, "DVDCancelAsync(%08x) pending=%d lr=%08x\n", ARG(0), hle_dvd_pending(ARG(0)), c->lr); if (ARG(1)) hle_queue_callback(ARG(1), 0, ARG(0)); RET(1); }
/* DVDGetStreamErrorStatusAsync: audio.c (the stream player knows whether the drive is streaming) */
HLE(DVDDumpWaitingQueue) {}
HLE(DVDResume) {} HLE(DVDPause) {}

/* ---------------------------------------------------------------- CARD: synchronous variants */
void hle_CARDMountAsync(Ctx*); void hle_CARDCreateAsync(Ctx*); void hle_CARDReadAsync(Ctx*); void hle_CARDWriteAsync(Ctx*);
void hle_CARDSetStatusAsync(Ctx*); void hle_CARDFastDeleteAsync(Ctx*); void hle_CARDDelete(Ctx*); void hle_CARDCheckAsync(Ctx*);
void hle_card_flush(void); void hle_card_sync_wait(Ctx* c);
/* synchronous card calls: finished when they return; the other threads run meanwhile (the card is slow on the console) */
#define CARD_SYNC_DONE do { u32 r3_ = c->r[3]; hle_card_flush(); c->r[3] = r3_; } while (0)
void hle_card_mount_wait(Ctx* c);
HLE(CARDMount) { c->r[6] = 0; hle_CARDMountAsync(c); { u32 r3_ = c->r[3]; hle_card_mount_wait(c); c->r[3] = r3_; } CARD_SYNC_DONE; }   /* blocks for a mount's time, as on the console */
HLE(CARDCheck) { CARD_SYNC_DONE; RET(0); }
HLE(CARDCheckEx) { if (ARG(1)) ST32(ARG(1), 0); RET(0); }
HLE(CARDCreate) { c->r[7] = 0; hle_CARDCreateAsync(c); CARD_SYNC_DONE; }
HLE(CARDRead) { c->r[7] = 0; hle_CARDReadAsync(c); CARD_SYNC_DONE; }
HLE(CARDWrite) { c->r[7] = 0; hle_CARDWriteAsync(c); CARD_SYNC_DONE; }   /* synchronous: the data is written before it returns */
HLE(CARDSetStatus) { c->r[6] = 0; hle_CARDSetStatusAsync(c); CARD_SYNC_DONE; }
HLE(CARDDeleteAsync) { u32 cb = ARG(2), ch = ARG(0) == 1 ? 1 : 0; hle_CARDDelete(c); if (cb) hle_queue_card_callback(cb, ch, c->r[3]); }
HLE(CARDFastDelete) { c->r[5] = 0; hle_CARDFastDeleteAsync(c); CARD_SYNC_DONE; }
HLE(CARDFormat) { RET(0); }
HLE(CARDGetXferredBytes) { RET(0); }
void hle_card_set_diskid(u32 chan, u32 id);
HLE(__CARDSetDiskID) { hle_card_set_diskid(0, ARG(0)); hle_card_set_diskid(1, ARG(0)); }   /* T99z58: the game a card request is about (card.c, launcher card screen) */

/* ---------------------------------------------------------------- AI / ARQ / DSP / PAD / SI */
HLE(AIGetDMABytesLeft) { RET(0); }
/* AIGetDSPSampleRate / AISetDSPSampleRate: audio.c (T77: the game's rate is kept) */
/* AIRegisterStreamCallback / AIResetStreamSampleCount / AISetStreamTrigger: audio.c (the disc stream's sample counter) */
HLE(AICheckInit) { RET(1); }
HLE(ARQFlushQueue) {} HLE(ARQRemoveOwnerRequest) { RET(0); } HLE(ARQRemoveRequest) {}   /* ARQSetChunkSize: audio.c (T69) */
HLE(__ARChecksize) {} HLE(ARReset) {}   /* ARFree: audio.c */
HLE(DSPAssertInt) {}   /* DSPCheckMailFromDSP / DSPReadMailFromDSP / DSPCancelTask (T99z69): audio.c */
HLE(PADRecalibrate) { RET(1); } HLE(PADSetSpec) {} HLE(PADSetAnalogMode) {} HLE(PADSetSamplingRate) {}
HLE(SISetSamplingRate) {}

/* ---------------------------------------------------------------- GX bits not covered by the TTYD bridge */
void hle_GXSetVtxDesc(Ctx* c);
HLE(GXSetVtxDescv) {   /* list of {GXAttr attr; GXAttrType type;} terminated by GX_VA_NULL (0xff) */
    u32 p = ARG(0); Ctx s = *c;
    for (int i = 0; i < 32; i++, p += 8) { u32 a = LD32(p); if (a == 0xff) break; c->r[3] = a; c->r[4] = LD32(p + 4); hle_GXSetVtxDesc(c); }
    *c = s;
}
void hle_frec_sync(void);   /* below (T65c) */
void gx_dl_flush_pad(void); int gx_dl_record_pos(u32* list, u32* pos);   /* T99j: runtime/gx/gx_wrap.cpp */
static void vg_flush_pad(void); int hle_vgpu(void);
HLE(GXFlush) { hle_frec_sync(); gx_dl_flush_pad(); if (hle_vgpu()) vg_flush_pad(); }   /* T99p: the write pointer goes on to a 32-byte boundary */
static u32 g_gx_thread = 0x80000800;   /* main thread (GXInit caller) */
void hle_OSGetCurrentThread(Ctx* c);
HLE(GXGetCurrentGXThread) { RET(g_gx_thread); }
HLE(GXSetCurrentGXThread) { u32 o = g_gx_thread; Ctx s = *c; hle_OSGetCurrentThread(c); g_gx_thread = c->r[3]; *c = s; { static int tr = -1; if (tr < 0) tr = getenv("GC2PC_GXTHREAD") != NULL; if (tr) fprintf(stderr, "[gxthread] %08x -> %08x lr=%08x\n", o, g_gx_thread, c->lr); } RET(o); }
HLE(GXGetLineWidth) { if (ARG(0)) ST8(ARG(0), 6); if (ARG(1)) ST32(ARG(1), 0); }
HLE(GXGetPointSize) { if (ARG(0)) ST8(ARG(0), 6); if (ARG(1)) ST32(ARG(1), 0); }
HLE(GXReadGPMetric) { if (ARG(0)) ST32(ARG(0), 0); if (ARG(1)) ST32(ARG(1), 0); }
__attribute__((weak)) HLE(GXSetTexCoordScaleManually) {}   /* T94: GXSetTexCoordBias / GXSetTexCoordCylWrap are in gx/gx_wrap_gen.inc (headless: hle/gx_null.c) */
HLE(GXDrawSphere1) {} HLE(GXDrawCylinder) {} HLE(GXDrawTorus) {}
/* T94: GXSetPointSize / GXEnableTexOffsets are real wrappers now (gx/gx_wrap_gen.inc; headless: hle/gx_null.c) */
HLE(GXSetMisc) {}
/* GPU completion callbacks.  On the console they run from the PE token / finish interrupts once the GPU reaches the
 * token or the draw-done; here the GPU work is already submitted, so they run at the next event poll.  Games use them as
 * a GPU watchdog (Pokemon XD resets the GPU forever when its token callback never runs) or to pace frames. */
u32 g_gx_done_cb = 0, g_gx_sync_cb = 0;
/* T99p (virtual GPU, defined below) */
int hle_vgpu(void); void hle_vgpu_written(u32 n); void hle_vgpu_event(int kind, u32 tok); void hle_vgpu_sync_wait(void); void hle_vgpu_flush(void);
void hle_fifo_adopt_pi(void);   /* gc2pc_pififo */
static void vg_bp_set(u32 addr, int on); static void vg_get_ptrs(u32* r, u32* w); static void vg_flush_pad(void); static void vg_update(void); static void vg_anchor(void);
/* gc2pc_ddfifo: the draw-done token of a double-buffered FIFO game sits at the end of the buffer it is about to hand to the
 * GPU with GXSetGPFifo, and reaches the GPU only then; the host queues the callback at GXSetDrawDone, so a game that sets
 * its "waiting" flag after a retrace wait (Digimon Rumble Arena 2, on a video-mode change) saw it delivered too early and
 * waited forever.  GXSetGPFifo therefore delivers it once more when a draw-done was issued since the last one. */
static int g_dd_pending;
void hle_gx_draw_done_reached(void) { g_dd_pending = 1; if (g_gx_done_cb) hle_queue_callback(g_gx_done_cb, 0, 0); }
extern volatile unsigned g_rawwrites;
extern int g_queue_tok, g_queue_bpfirst;   /* hle/thread.c (T99d) */
/* T99h: a token set with the host GXSetDrawSync while a GPU breakpoint (with a callback) is armed waits until the breakpoint moves, as a
 * token the game writes into the FIFO itself already does (T63, runtime/hw.c).  On the console the GPU stops at the breakpoint, so a token
 * written after it is not reached until the game moves or turns the breakpoint off.  SSX 3 throttles its frames this way: at each frame end
 * it sets token 0xfe00 and, if no breakpoint is armed, arms one right after it; its token callback (801cb8ec) marks the frame done and its
 * post-retrace callback retires it (frames-in-flight r13-0x504c minus one) and moves the breakpoint to the next frame's end.  The host gave
 * the next frame's token at once: two tokens reached the callback before one retrace, the second found the same slot, and one frame was
 * never retired.  The count stayed at 1 for good; the next time the game waited for an empty queue (between its boot videos, f_8022c21c)
 * it waited forever or until its videos ended (frozen picture, "Not Responding").  Held tokens are given at the next GXEnableBreakPt /
 * GXDisableBreakPt, or after 250 ms.  GC2PC_NO_HOSTTOKHOLD=1 = old. */
static u32 g_htok[16]; static int g_htok_n; static u64 g_htok_t0;
static int g_bp_on; static u32 g_gx_bp_cb;   /* defined below (tentative definitions) */
void hle_queue_callback(u32 fn, u32 a0, u32 a1);
static void hle_host_tokens_release(void) {
    const int n = g_htok_n; g_htok_n = 0;
    /* queued as tokens the GPU reached before the breakpoint moved: they stay in front of the callback of the new breakpoint (T99d) */
    for (int i = 0; i < n; i++) if (g_gx_sync_cb) hle_queue_callback(g_gx_sync_cb, g_htok[i] & 0xffff, 0);
}
int hle_host_token_hold(u32 token) {   /* gx/gx_wrap.cpp HLE(GXSetDrawSync): 1 = held */
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_HOSTTOKHOLD") != NULL;
    if (off || !g_bp_on || !g_gx_bp_cb || g_htok_n >= 16 || hle_vgpu()) return 0;   /* T99p: the model holds it */
    if (!g_htok_n) g_htok_t0 = rt_tb_real_now();
    g_htok[g_htok_n++] = token;
    { static int said; if (!said++) fprintf(stderr, "[pe] T99h: a token set while a GPU breakpoint is armed waits until the breakpoint moves (as on the console)\n"); }
    return 1;
}
void hle_host_tokens_poll(void) {   /* runtime/hw.c hw_pe_flush: the 250 ms fallback */
    if (g_htok_n && rt_tb_real_now() - g_htok_t0 >= 10125000u) {
        static int said; if (!said++) fprintf(stderr, "[pe] T99h: tokens held behind a GPU breakpoint given after 250 ms\n");
        hle_host_tokens_release();
    }
}
void hle_gx_token_reached(u32 token) { { static int dl=-1; if(dl<0) dl=getenv("GC2PC_DDLOG")!=NULL; if(dl) fprintf(stderr,"[dd] token %04x raw=%u cb=%08x\n", token&0xffff, g_rawwrites, g_gx_sync_cb); } if (g_gx_sync_cb) { g_queue_tok = 1; hle_queue_callback(g_gx_sync_cb, token & 0xffff, 0); g_queue_tok = 0; } }
extern volatile int g_gx_frame_open; extern volatile unsigned g_rawwrites, g_rawwrites_at_dd, g_dd_calls;
int g_host_drawdone;   /* T62: the host GX library handles draw-done / draw-sync (see runtime/hw.c pe_irq_on) */
HLE(GXSetDrawDone) { g_host_drawdone = 1; { static int dl=-1; if(dl<0) dl=getenv("GC2PC_DDLOG")!=NULL; if(dl) fprintf(stderr,"[dd] GXSetDrawDone raw=%u lr=%08x\n", g_rawwrites, c->lr); } g_gx_frame_open = 0; g_rawwrites_at_dd = g_rawwrites; g_dd_calls++; if (hle_vgpu()) { hle_vgpu_written(4); hle_vgpu_event(1 /* VG_DD_HOST */, 0); hle_vgpu_flush(); } else hle_gx_draw_done_reached(); } HLE(GXWaitDrawDone) { hle_vgpu_sync_wait(); }
HLE(GXSetDrawDoneCallback) { g_host_drawdone = 1; u32 old = g_gx_done_cb; g_gx_done_cb = ARG(0); RET(old); }
HLE(GXSetDrawSyncCallback) { g_host_drawdone = 1; u32 old = g_gx_sync_cb; g_gx_sync_cb = ARG(0); RET(old); }
/* GPU breakpoints: a game arms one at the end of what it has written and waits for the "GPU reached it" interrupt to
 * pace itself one frame ahead of the GPU (Tiger Woods PGA Tour 2005 spins on a flag its callback clears).  The host
 * renderer has consumed everything already, so the breakpoint is reached as soon as it is set. */
static u32 g_gx_bp_cb;
HLE(GXSetBreakPtCallback) { hle_fifo_adopt_pi(); u32 old = g_gx_bp_cb; g_gx_bp_cb = ARG(0); RET(old); }
HLE(GXSetFieldMask) {}   /* T94: GXSetFieldMode / GXSetDither / GXSetClipMode / GXSetCoPlanar are in gx/gx_wrap_gen.inc (headless: hle/gx_null.c) */
extern void gc2pc_tex_invalidate(void);
HLE(GXInvalidateTexRegion) { gc2pc_tex_invalidate(); }   /* the GPU's texture cache is emptied: textures bound since are read from RAM again (gx_wrap.cpp) */
void hle_gp_run_to(u32 addr, int disable);   /* below: the GPU runs the FIFO up to a breakpoint */
void gx_trace_note(const char* text);   /* gx/gx_wrap.cpp: a line in the F12 trace (T65c) */
static u32 g_cpu_fifo, g_gp_fifo;   /* (defined below) */
/* T99z5: the last FIFO hand-over calls, for the stall report (Pokemon XD stops entering gameplay with its main thread waiting for a
 * layer's "done" flag, which only its breakpoint callback sets; which hand-over lost its callback is not in the log). */
typedef struct { const char* what; u32 a, b, cpu, gp, lr, gen; long frame; int model, armed; } FifoEv;
#define FIFO_EV_N 24
static FifoEv g_fev[FIFO_EV_N]; static unsigned g_fev_n;
int hle_vgpu(void);
static u32 g_bp_gen;
static void fifo_ev(const char* what, u32 a, u32 b, u32 lr) {
    FifoEv* e = &g_fev[g_fev_n++ % FIFO_EV_N];
    e->what = what; e->a = a; e->b = b; e->cpu = g_cpu_fifo; e->gp = g_gp_fifo; e->lr = lr; e->gen = g_bp_gen; e->frame = (long)g_heartbeat; e->model = hle_vgpu(); e->armed = g_bp_on;
}
void hle_bpcb_note(u32 fn, u32 gen, int dropped) { fifo_ev(dropped ? "bp callback dropped (moved)" : "bp callback run", fn, gen, 0); }   /* hle/thread.c */
static void fifo_note(const char* what, u32 a, u32 b, u32 lr) { char t[160]; snprintf(t, sizeof t, "%s %08x %08x cpu=%08x gp=%08x lr=%08x", what, a, b, g_cpu_fifo, g_gp_fifo, lr); gx_trace_note(t); fifo_ev(what, a, b, lr); }
static void bp_gen_bump(void);
HLE(GXDisableBreakPt) { hle_frec_sync(); fifo_note("GXDisableBreakPt", 0, 0, c->lr); hle_gp_run_to(0, 1); bp_gen_bump(); if (hle_vgpu()) vg_bp_set(0, 0); }
void hle_GXEnableBreakPt(Ctx* c);
HLE(GXEnableBreakPt2) { hle_GXEnableBreakPt(c); }   /* T60: a second copy in some SDK builds (Mario Golf); see funcdb.py */
/* T99b: every GXEnableBreakPt / GXDisableBreakPt starts a new breakpoint generation.  The callback queued for a breakpoint runs only if
 * that breakpoint is still the one set when the callback is delivered: a game that moves its breakpoint on before the GPU gets there
 * (NBA Street V3: its token callback for the pixel-statistics part moves the breakpoint to the frame's end) never gets the callback
 * for the old one on the console.  It used to get one for every breakpoint ever set, ran the next (still empty) slot of its frame
 * ring with it and never sent itself the "frame done" message (hang on its first frames).  GC2PC_NO_BPGEN=1 = old. */
static u32 g_bp_gen = 1;
u32 hle_bp_gen(void) { return g_bp_gen; }
static void bp_gen_bump(void) { g_bp_gen++; if (!g_bp_gen) g_bp_gen = 1; }
extern u32 g_queue_bpgen;   /* hle/thread.c */
HLE(GXEnableBreakPt) { hle_fifo_adopt_pi(); hle_frec_sync(); fifo_note("GXEnableBreakPt", ARG(0), 0, c->lr); { static int dl=-1; if(dl<0) dl=getenv("GC2PC_DDLOG")!=NULL; if(dl) fprintf(stderr,"[dd] GXEnableBreakPt(%08x) cb=%08x lr=%08x\n", ARG(0), g_gx_bp_cb, c->lr); } hle_gp_run_to(ARG(0), 0);
    static int genoff = -1; if (genoff < 0) genoff = getenv("GC2PC_NO_BPGEN") != NULL;
    bp_gen_bump();
    if (hle_vgpu()) { vg_bp_set(ARG(0), 1); return; }   /* T99p: the callback runs when the GPU gets there */
    if (g_gx_bp_cb) { g_queue_bpgen = genoff ? 0 : g_bp_gen; g_queue_bpfirst = 1; hle_queue_callback(g_gx_bp_cb, 0, 0); g_queue_bpfirst = 0; g_queue_bpgen = 0; } }
HLE(GXGetFifoCount) { RET(0); } HLE(GXGetFifoWrap) { RET(0); }
static void vg_sync_obj(void);
HLE(GXSaveCPUFifo) { hle_frec_sync(); vg_sync_obj(); } HLE(GXSaveGPFifo) { hle_frec_sync(); vg_sync_obj(); }
/* GX FIFO objects and FIFO registers, as an always-drained GPU leaves them: commands go straight to the renderer, so every
 * FIFO is empty (read pointer == write pointer, distance 0) and the GPU is idle.  Engines that manage the FIFO themselves
 * (e.g. Pokemon XD) read these through GXSaveCPUFifo / the PI and CP registers and wait for room. */
u32 hle_arena_top(void);
/* T99z19 gc2pc_lowfifo (Tiger Woods PGA Tour 2005: crash returning to the menu).  The host's own FIFO object lived in the 0x100 bytes
 * between the arena and the FST copy.  Tiger's allocator keeps its free-range list in a 16 KB block at the very top of the arena; when
 * the list outgrew the block at the menu return, the game's own insert (memmove, f_80180c94 from free() f_80172aec) shifted entries
 * over 817fd000: the FIFO object read base 11111111 and the game crashed at 0x11111111.  On the console that space is not used by
 * the OS, so a game's overrun there only touches the FST copy.  The object now sits in exception-vector space no game uses
 * (0x80002e00; 0x80002f00 holds rt.c's empty region), so such an overrun hits nothing the host needs.  GC2PC_NO_LOWFIFO=1: as before. */
static u32 fake_fifo_addr(void) { static int off = -1; if (off < 0) { off = getenv("GC2PC_NO_LOWFIFO") != NULL; if (!off) fprintf(stderr, "[gpu] T99z19: the host's own GX FIFO object is at 80002e00 (unused exception-vector space), not above the arena\n"); } return off ? hle_arena_top() : 0x80002e00u; }
#define FAKE_CPU_FIFO fake_fifo_addr()   /* T99z19: was 0x100 bytes reserved just above the arena (hle_arena_top) */
static u32 g_cpu_fifo, g_gp_fifo;
static void fifo_def(void) { if (!g_cpu_fifo) g_cpu_fifo = FAKE_CPU_FIFO; if (!g_gp_fifo) g_gp_fifo = FAKE_CPU_FIFO; }
static void hw16(u32 off, u32 v) { u8* p = HWREG(off); p[0] = (u8)(v >> 8); p[1] = (u8)v; }
static void hw32(u32 off, u32 v) { u8* p = HWREG(off); p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v; }
static void fifo_init(u32 f, u32 base, u32 size) {
    ST32(f, base); ST32(f + 4, base + size - 4); ST32(f + 8, size); ST32(f + 0xc, size > 0x4000 ? size - 0x4000 : size);
    ST32(f + 0x10, (size >> 1) & ~31u); ST32(f + 0x14, base); ST32(f + 0x18, base); ST32(f + 0x1c, 0);
}
static void fifo_regs(void) {
    fifo_def();
    u32 b = LD32(g_cpu_fifo) & 0x03ffffffu, t = LD32(g_cpu_fifo + 4) & 0x03ffffffu, w = LD32(g_cpu_fifo + 0x18) & 0x03ffffffu;
    hw32(0x300c, b); hw32(0x3010, t); hw32(0x3014, w);                      /* PI: CPU FIFO base / end / write pointer */
    u32 gb = LD32(g_gp_fifo) & 0x03ffffffu, gt = LD32(g_gp_fifo + 4) & 0x03ffffffu, gw = LD32(g_gp_fifo + 0x18) & 0x03ffffffu;
    u32 hi = LD32(g_gp_fifo + 0xc), lo = LD32(g_gp_fifo + 0x10);
    u32 v[8] = {gb, gt, hi, lo, 0, gw, gw, 0};                             /* CP: base, end, hi/lo watermark, distance, write, read, bp */
    for (int i = 0; i < 8; i++) { hw16(0x20 + 4 * i, v[i] & 0xffff); hw16(0x22 + 4 * i, v[i] >> 16); }
    hw16(0x0000, 0x000c);                                                  /* CP status: GP read idle + command idle */
}
void hle_hwbase_apply(void);
void hle_gx_init_fifo(u32 base, u32 size) { hle_hwbase_apply(); fifo_init(FAKE_CPU_FIFO, base, size); g_cpu_fifo = g_gp_fifo = FAKE_CPU_FIFO; fifo_regs(); vg_update(); if (hle_vgpu()) vg_anchor(); }   /* T99p: GXInit sets up the FIFO */
u32 hle_gx_cpu_fifo(void) { fifo_def(); return g_cpu_fifo; }
/* gc2pc_pififo: a game whose own GXInit / GXSetCPUFifo run translated (Camelot's Mario Golf / Mario Power Tennis: "GX used before a
 * recognised GXInit") sets up its FIFO by writing the PI FIFO registers itself (0xCC00300C base, 0xCC003010 end), while the FIFO object
 * the host's GXGetCPUFifo hands out stayed empty.  Its own GXGetFifoPtrs then read a write pointer of 0 from that object, every frame's
 * breakpoint was "GXEnableBreakPt(0)", the GPU model (T99p) was never in use for it and its draw-done interrupts were held behind the
 * breakpoint until it moved (T63): its draw-done count fell behind its queue of finished frames, a retrace sometimes showed nothing,
 * the queue grew by one each time and the game stopped with "DEMOInit2.c: queue overflow" (or showed frames late).  The host FIFO
 * object now takes the FIFO the game set in the registers, so pointers, draw-dones and breakpoints follow the GPU model as for every
 * other game.  GC2PC_NO_PIFIFO=1 = old. */
static void fifo_ram_update(void);
void hle_fifo_adopt_pi(void) {
    static int done; if (done) return;
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_PIFIFO") != NULL; if (off) { done = 1; return; }
    fifo_def();
    if (g_cpu_fifo != FAKE_CPU_FIFO || g_gp_fifo != FAKE_CPU_FIFO || LD32(FAKE_CPU_FIFO) || LD32(FAKE_CPU_FIFO + 4) || LD32(FAKE_CPU_FIFO + 8)) { done = 1; return; }   /* the host's GXInit / GXInitFifoBase set it up */
    const u32 b = LD32(0xcc00300cu) & 0x03ffffe0u, t = LD32(0xcc003010u) & 0x03ffffe0u;
    if (!b || t <= b || t - b < 0x1000u || t >= 0x01800000u) return;   /* not set (yet): try again later */
    done = 1;
    const u32 size = t - b + 32u;   /* the end register holds the last 32-byte block */
    fprintf(stderr, "[gpu] gc2pc_pififo: the game set up its own FIFO %08x-%08x through the PI registers: the host FIFO object follows it\n", 0x80000000u | b, 0x80000000u | (b + size));
    fifo_init(FAKE_CPU_FIFO, 0x80000000u | b, size); g_cpu_fifo = g_gp_fifo = FAKE_CPU_FIFO; fifo_regs(); fifo_ram_update(); if (hle_vgpu()) vg_anchor();
}
static void fifo_ram_update(void);
HLE(GXInitFifoBase) { hle_frec_sync(); fifo_def(); fifo_init(ARG(0), ARG(1), ARG(2)); if (ARG(0) == g_cpu_fifo || ARG(0) == g_gp_fifo) { fifo_regs(); fifo_ram_update(); } }
/* Commands a game writes into memory itself and hands to the GPU by pointing the GP FIFO at them (Pokemon XD builds
 * its display copy this way: f_802ae160 writes the copy registers into a 0x60-byte buffer with ordinary stores, then
 * GXInitFifoPtrs(fifo, start, end) + GXEnableBreakPt + GXSetGPFifo make the GPU run it).  Everything a game sends
 * through the write-gather pipe already went to the renderer when it was written, so only ranges outside every buffer
 * that has been a CPU FIFO are played (those are the ones the CPU filled with plain stores).  The FIFO object itself
 * is still left drained, as before.  GC2PC_NO_GPFIFO_PLAY=1 turns this off; GC2PC_FIFOTRACE=1 logs it. */
void gx_play_fifo(u32 addr, u32 n);   /* gx/gx_wrap.cpp: run guest command bytes through the renderer */
static struct { u32 fifo, rd, wr; } g_fifo_pend[16];
static struct { u32 lo, hi; } g_cpu_bufs[32]; static int g_ncpu_bufs;
static int fifo_trace(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_FIFOTRACE") != NULL; return t; }
static void cpu_buf_note(u32 f) {
    if (!f) return;
    u32 lo = LD32(f) & 0x3fffffffu, hi = lo + LD32(f + 8);
    for (int i = 0; i < g_ncpu_bufs; i++) if (g_cpu_bufs[i].lo == lo && g_cpu_bufs[i].hi == hi) return;
    if (g_ncpu_bufs < 32) { g_cpu_bufs[g_ncpu_bufs].lo = lo; g_cpu_bufs[g_ncpu_bufs].hi = hi; g_ncpu_bufs++; }
    if (fifo_trace()) fprintf(stderr, "[fifo] CPU FIFO %08x: buffer %08x-%08x\n", f, lo, hi);
}
static int in_cpu_buf(u32 a) { a &= 0x3fffffffu; for (int i = 0; i < g_ncpu_bufs; i++) if (a >= g_cpu_bufs[i].lo && a < g_cpu_bufs[i].hi) return 1; return 0; }
/* The CPU FIFO in memory (r51).  Commands normally go straight to the renderer as the game writes them (linked
 * FIFO: the GPU reads what the CPU writes, in the same order).  A game that records into FIFOs the GPU is not reading
 * and hands them over later - Pokemon XD records each render pass into its own FIFO (eleven of them), then points the
 * GP FIFO at the passes in its own order behind a breakpoint - got its passes drawn in recording order, and with the
 * FIFOs' write pointers never moving it could not even find their ends: every scene after the Nintendo logo was
 * black.  So while the CPU FIFO is not the buffer the GP FIFO reads (the game has set a GP FIFO of its own), the
 * write-gather pipe writes into the CPU FIFO's memory at its write pointer, as the console's does, and the bytes
 * reach the renderer when the GP FIFO is pointed at them (GXSetGPFifo after GXInitFifoPtrs, below).
 * Experimental, off by default: GC2PC_FIFO_RAM=1 turns it on (XD still draws black with it). */
static int g_gp_explicit, g_fifo_ram, g_bp_on; static u32 g_gp_rd;   /* the GPU's read pointer while a breakpoint is set */
static int g_gp_ranged; static u32 g_gp_rlo, g_gp_rhi;   /* T99z3: the GP FIFO was set to a range the game gave it (GXInitFifoPtrs with rd != wr), see vg_update */
static u32 g_hand_objs[16]; static int g_nhand_objs;   /* T99z7: GP FIFO objects the game has handed a recorded range with (gc2pc_vghandobj, see vg_update) */
static struct { u32 lo, hi; } g_ram_bufs[32]; static int g_nram_bufs;
static int in_ram_buf(u32 a) { a &= 0x3fffffffu; for (int i = 0; i < g_nram_bufs; i++) if (a >= g_ram_bufs[i].lo && a < g_ram_bufs[i].hi) return 1; return 0; }
/* T66: FIFO pass journal (replaces T65c's byte recording, which broke Pokemon XD).  Pokemon XD draws each part of its
 * picture (background, models, menus, text...) into its own CPU FIFO - eleven of them - while the GPU reads another, and
 * then hands the parts to the GPU in its own order (a GP FIFO set to each part's range behind a breakpoint, 802af8c0).
 * Everything used to go to the renderer the moment it was written, so the parts were drawn in the order they were
 * written, and the write pointers never moved, so the game handed over empty ranges: its main menu was drawn first and then
 * covered by the background drawn after it.
 * While the CPU FIFO is one the GPU is not reading, the GX calls and raw writes are written down by gx_wrap.cpp (see "FIFO
 * pass journal" there), each at the FIFO's write pointer, which moves as on the console (4 bytes per call, the real size
 * for raw writes: never more than the console needs).  They are carried out when the game gives that range to the GPU
 * (GXInitFifoPtrs + GXSetGPFifo, or a breakpoint moving through it).  A game that just swaps two FIFOs (GXSetGPFifo on the
 * one it wrote, no GXInitFifoPtrs) gets what was written there carried out then; a display copy made with the GX call
 * while recording first carries out everything written so far (the old order); and anything never handed over is carried
 * out 3 retraces later, so nothing that used to show is lost.  GC2PC_NO_FIFOREC=1 turns this off. */
int gx_jr_drop(u32 lo, u32 n); int gx_jr_set(int on); int gx_jr_play(u32 lo, u32 n); int gx_jr_play_all(void); int gx_jr_play_old(unsigned now, unsigned age); int gx_jr_pending(void);
static int g_frec_on, g_frec_pause, g_frec_ever; static u32 g_frec_obj;
/* T68: the FIFO objects the game has made the CPU FIFO / the GP FIFO.  A recorded-into CPU FIFO that was never the GP FIFO keeps
 * its read pointer as the game sets it (see GXInitFifoPtrs). */
static u32 g_cpu_objs[32], g_gp_objs[8]; static int g_ncpu_objs, g_ngp_objs;
static int obj_in(const u32* v, int n, u32 f) { for (int i = 0; i < n; i++) if (v[i] == f) return 1; return 0; }
extern unsigned hle_vi_retrace_count(void);
static int frec_enabled(void) { static int e = -1; if (e < 0) e = getenv("GC2PC_NO_FIFOREC") == NULL; return e; }
static int frec_trace(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_FIFOTRACE") != NULL || getenv("GC2PC_FRECLOG") != NULL; return t; }
static void frec_commit(void) { if (g_frec_on) { g_frec_on = 0; gx_jr_set(0); } }
static void frec_start(void) {
    if (g_frec_on || g_frec_pause || !g_cpu_fifo) return;
    { const u32 f = g_cpu_fifo, base = LD32(f), top = LD32(f + 4) + 4, w = LD32(f + 0x18);   /* no usable buffer: sent straight on */
      if (top <= base || top - base < 0x100 || w < base || w >= top || (base & 0x3fffffffu) >= 0x03000000u) return; }
    if (gx_jr_set(1)) { g_frec_on = 1; g_frec_ever = 1; g_frec_obj = g_cpu_fifo; }
}
static u32 vg_addr(u32 p); extern u32 g_vw_pub(void);
u32 hle_frec_advance(u32 n) {   /* gx_wrap.cpp: the FIFO position of the next journal entry; the write pointer moves on */
    if (hle_vgpu() && g_frec_obj == g_cpu_fifo) { const u32 at = vg_addr(g_vw_pub()); hle_vgpu_written(n); return at & 0x3fffffffu; }   /* T99p: one count for all */
    const u32 f = g_frec_obj, base = LD32(f), top = LD32(f + 4) + 4;
    u32 w = LD32(f + 0x18); if (w < base || w >= top) w = base;
    const u32 at = w;
    w += n; if (w >= top) w = base + (w - top);
    ST32(f + 0x18, w); ST32(f + 0x1c, LD32(f + 0x1c) + n);
    if (f == g_cpu_fifo) hw32(0x3014, w & 0x03ffffffu);
    return at & 0x3fffffffu;
}
void hle_frec_sync(void) {}   /* (T65c needed it; the write pointer is always current now) */
static int in_ram_buf(u32 a);
static void play_fifo(u32 a, u32 n) {
    int k = frec_enabled() ? gx_jr_play(a, n) : 0;
    if (k) { if (frec_trace()) fprintf(stderr, "[fifo] %d recorded calls/writes in %08x-%08x carried out\n", k, a, a + n); return; }
    if (frec_enabled() && in_ram_buf(a)) return;   /* a FIFO the journal covers: nothing was written there */
    gx_play_fifo(a, n);
}
void hle_frec_barrier(int before) {   /* gx_wrap.cpp HLE(GXCopyDisp): the copy comes after what was recorded before it */
    if (before) { if (!g_frec_on) return; frec_commit(); g_frec_pause = 1; gx_jr_play_all(); }
    else if (g_frec_pause) { g_frec_pause = 0; fifo_ram_update(); }
}
void hle_frec_retrace(void) {   /* vi_dvd_pad.c: what was never handed to the GPU is carried out after 3 retraces */
    if (!gx_jr_pending()) return;
    int k = gx_jr_play_old(hle_vi_retrace_count(), 3);
    if (k) { static unsigned nl; if (nl++ < 8) fprintf(stderr, "[fifo] %d call(s) recorded into a FIFO were never handed to the GPU: carried out late\n", k); }
}
static void fifo_ram_update(void) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_FIFO_RAM") == NULL;   /* experimental (r51): off unless GC2PC_FIFO_RAM=1 */
    fifo_def();
    u32 cb = LD32(g_cpu_fifo) & 0x3fffffffu, cs = LD32(g_cpu_fifo + 8), gb = LD32(g_gp_fifo) & 0x3fffffffu, gs = LD32(g_gp_fifo + 8);
    int linked = (g_cpu_fifo == g_gp_fifo || (cb >= gb && cb < gb + gs)) && !g_bp_on;   /* a breakpoint holds the GPU back: what is written past it waits */
    int was = g_fifo_ram;
    g_fifo_ram = !off && g_gp_explicit && g_cpu_fifo != FAKE_CPU_FIFO && cs >= 0x100 && cb >= 0x00000000u && !linked;
    {   /* T65c: the same situation, recorded through the renderer (FIFO pass recording, below) */
        /* T67: also the FIFO the GPU reads, while a breakpoint holds the GPU back.  Pokemon XD points its GP FIFO at the buffer
         * of the layer it just handed over (with a breakpoint at the end of that part); writing that layer again for the next
         * frame was taken for "the GPU reads what the CPU writes", went straight to the renderer in the middle of the frame and
         * left the layer's write pointer where it was, so the game saw no new commands in that layer and left it out of the
         * next frame: the menus, logos and models of every other frame were missing (the flashing). */
        const int same = g_cpu_fifo == g_gp_fifo || (cb >= gb && cb < gb + gs);
        const int rec = off && frec_enabled() && g_gp_explicit && g_cpu_fifo != FAKE_CPU_FIFO && cs >= 0x100 && (!same || g_bp_on);
        if (g_frec_on && (!rec || g_frec_obj != g_cpu_fifo)) frec_commit();
        if (!rec && same && frec_enabled() && gx_jr_pending()) gx_jr_play(cb, cs);   /* the GPU now runs straight through it */
        if (rec && !g_frec_on) frec_start();
        if (rec) { int seen = 0; for (int i = 0; i < g_nram_bufs; i++) if (g_ram_bufs[i].lo == cb) seen = 1;
            if (!seen && g_nram_bufs < 32) { g_ram_bufs[g_nram_bufs].lo = cb; g_ram_bufs[g_nram_bufs].hi = cb + cs; g_nram_bufs++; } }
    }
    if (g_fifo_ram) {
        int seen = 0; for (int i = 0; i < g_nram_bufs; i++) if (g_ram_bufs[i].lo == cb) seen = 1;
        if (!seen && g_nram_bufs < 32) { g_ram_bufs[g_nram_bufs].lo = cb; g_ram_bufs[g_nram_bufs].hi = cb + cs; g_nram_bufs++; }
    }
    if (fifo_trace() && was != g_fifo_ram) fprintf(stderr, "[fifo] CPU FIFO %08x %s (GP FIFO %08x)\n", g_cpu_fifo, g_fifo_ram ? "records into memory" : "goes straight to the renderer", g_gp_fifo);
    vg_update();   /* T99p */
}
int hle_fifo_ram_active(void) { return g_fifo_ram; }
unsigned hle_cpu_fifo_obj(void) { return g_cpu_fifo; }
void hle_fifo_ram_write(int width, u64 v) {
    u32 f = g_cpu_fifo, w = LD32(f + 0x18), base = LD32(f), top = LD32(f + 4);
    for (int i = width - 1; i >= 0; i--) { ST8(w, (u32)(v >> (8 * i)) & 0xffu); w++; if (w >= top + 4) w = base; }   /* top: the last word */
    ST32(f + 0x18, w); ST32(f + 0x1c, LD32(f + 0x1c) + (u32)width); hw32(0x3014, w & 0x03ffffffu);
}
/* GXEnableBreakPt(addr): the GPU, stopped at the last breakpoint (or where the GP FIFO was set), runs on to addr;
 * GXDisableBreakPt: it runs on to whatever has been written.  The commands in between are in the GP FIFO's memory
 * when the CPU FIFO recorded into it (hle_fifo_ram_write). */
int hle_bp_armed(void) { return g_bp_on; }   /* T86: gx_wrap.cpp GXGetGPStatus */
/* T99: a game that hands its frame to the GPU part by part with breakpoints and no breakpoint callback of its own (Call of Duty 2:
 * Big Red One; Spider-Man 2 uses the same engine).  After each part it writes a sync token itself and notes where the part ends
 * (GXGetFifoPtrs); at the end of the frame it sets the breakpoint at the end of the first part, and its token callback (the host
 * GXSetDrawSyncCallback, 80236c44) moves the breakpoint to the end of the next part; the last part's callback sets the flag its
 * frame wait (f_8023b830) looks for.  On the console a token behind the breakpoint is reached only when the breakpoint moves past
 * it.  Here every token counted the moment the CPU wrote it, while the game was still filling in that part's table entry (the
 * token is written before the entry), and before the end of the frame cleared the flag: the callbacks ran early, the flag was
 * cleared after them, and every frame wait ran into the game's half-second timeout ("*** FIFO Timeout ***", then a GX reset with
 * VIConfigure, then the next timeout: 2 fps from the intro movie on).  The CPU FIFO's write pointer never moved either, so every
 * part "ended" at the same address and the breakpoint could not tell them apart.
 * Now, for such a game (no breakpoint callback, the host token callback set, the CPU and GP FIFO the runtime's own linked one), the
 * write pointer GXGetFifoPtrs reports moves with what the game writes through the write-gather pipe, and a token written behind
 * the armed breakpoint waits until the breakpoint moves past it (hw.c pe_event / hw_pe_release), as on the console.
 * GC2PC_NO_BPTOKEN=1 = old. */
extern u32 g_wg_bytes, g_wg_tok_at;   /* runtime/hw.c */
int hle_host_sync_cb_set(void);       /* hle/audio.c */
static int bptok_mode(void) {
    static int on = -1; if (on < 0) on = getenv("GC2PC_NO_BPTOKEN") == NULL;
    if (!on || g_gx_bp_cb || g_frec_on || !hle_host_sync_cb_set() || hle_vgpu()) return 0;   /* T99p: the model covers it */
    fifo_def(); return g_cpu_fifo == FAKE_CPU_FIFO && g_gp_fifo == FAKE_CPU_FIFO;
}
int hle_bp_tokmode(void) { return bptok_mode(); }   /* gx_wrap.cpp GXReadDrawSync */
static u32 vfifo_pos(u32 bytes) {   /* the FIFO address 'bytes' into the write-gather stream */
    const u32 f = g_cpu_fifo, base = LD32(f), top = LD32(f + 4) + 4;
    if (top <= base) return LD32(f + 0x18);
    return base + bytes % (top - base);
}
/* T99d: a virtual GPU position for a game that writes its own FIFO data and tokens while the host renderer takes the commands at once
 * (bptok_mode).  Positions are byte counts of the write-gather stream (runtime/hw.c g_wg_bytes); the FIFO address of a byte count is
 * vfifo_pos (it wraps around the game's FIFO buffer, as on the console).  The GPU is as fast as possible: it has done everything
 * written, except that it stops at an armed breakpoint, which on the console it meets at the first place the read pointer reaches the
 * breakpoint address (32-byte units) going forward from where the GPU is.  A token is reached once the GPU is past its last byte.
 * T99b turned a breakpoint address back into a byte count by looking it up among the write pointers GXGetFifoPtrs had handed out; Call
 * of Duty 2: Big Red One also sets breakpoints at addresses from its command table of the frame before last (a different lap of the
 * ring), which were never found: every token after them was held until the 250 ms fallback (2-4 fps, FIFO-timeout resets every
 * second).  On the console such a breakpoint lies ahead of the GPU somewhere in the ring and the GPU runs on to it. */
static u32 g_bpv_stop, g_bpv_armed, g_gpu_at;   /* the byte count the GPU stops at; whether it applies; where the GPU was when last asked */
static u32 vfifo_size(void) { const u32 f = g_cpu_fifo, base = LD32(f), top = LD32(f + 4) + 4; return top > base ? top - base : 0; }
static u32 gpu_now(void) {   /* the byte count the GPU has got to */
    u32 g = g_wg_bytes;
    if (g_bpv_armed && (int32_t)(g - g_bpv_stop) > 0) g = g_bpv_stop;
    if ((int32_t)(g - g_gpu_at) > 0) g_gpu_at = g;
    return g_gpu_at;
}
static int bpv_set(u32 addr) {   /* a breakpoint at a FIFO address: 0 = not in the FIFO (the GPU then runs freely) */
    const u32 f = g_cpu_fifo, base = LD32(f) & 0x3fffffffu, size = vfifo_size(), a = addr & 0x3fffffffu;
    const u32 g = gpu_now();
    if (!size || a < base || a >= base + size) { g_bpv_armed = 0; return 0; }
    const u32 o = (a - base) & ~31u, gb = g & ~31u, go = gb % size;
    g_bpv_stop = gb + (o >= go ? o - go : o + size - go); g_bpv_armed = 1;
    return 1;
}
void hw_pe_release_bytes(u32 upto);   /* runtime/hw.c */
int hle_bp_holding(u32* pos) {   /* runtime/hw.c: hold a draw-done / token written behind an armed breakpoint */
    if (!g_bp_on) return 0;
    if (g_gx_bp_cb) { fifo_def(); *pos = LD32(g_cpu_fifo + 0x18); return 1; }
    if (!bptok_mode()) return 0;
    { static unsigned nl; if (nl++ == 0) fprintf(stderr, "[pe] T99: the game moves the GPU breakpoint from its token callback: a token written behind the breakpoint waits until the breakpoint moves past it\n"); }
    { const u32 end = g_wg_tok_at + 5u;   /* T99d: reached unless it lies past where the GPU stops */
      if (!g_bpv_armed || (int32_t)(end - g_bpv_stop) <= 0) return 0;
      *pos = end; return 2; }   /* 2: the position is a write-gather byte count (released by hw_pe_release_bytes) */
}
void hw_pe_release(u32 from, u32 to, u32 base, u32 top, int all);
void hle_gp_run_to(u32 addr, int disable) {
    fifo_def();
    const int vg = hle_vgpu();   /* T99p: tokens and draw-dones are the model's (vg_bp_set) */
    if (!vg) hle_host_tokens_release();   /* T99h: the breakpoint moves or goes: held tokens are reached */
    u32 f = g_gp_fifo, base = LD32(f), top = LD32(f + 4) + 4, end = disable ? LD32(g_cpu_fifo + 0x18) : addr;
    int inside = end && (end & 0x3fffffffu) >= (base & 0x3fffffffu) && (end & 0x3fffffffu) <= (top & 0x3fffffffu);   /* a breakpoint in this FIFO */
    /* T63: draw-dones / tokens the GPU now gets past (all of them when the positions say nothing: no read position, a
     * breakpoint outside this FIFO, or one at the same place) */
    { u32 vb;   /* T99b: a game whose held tokens carry byte counts (hle_bp_holding returns 2) */
      /* T99d: the GPU runs on to the new breakpoint (bpv_set); the tokens it gets past are given */
      (void)vb; if (vg) {} else if (bptok_mode() && !g_gx_bp_cb) { if (!disable && bpv_set(end)) hw_pe_release_bytes(g_bpv_stop + 1u); else { (void)gpu_now(); g_bpv_armed = 0; hw_pe_release(0, 0, 0, 0, 1); } }
      else hw_pe_release(g_gp_rd, end, base, top, disable || !g_gp_rd || !inside || (end & 0x3fffffffu) == (g_gp_rd & 0x3fffffffu)); }
    static int r51 = -1; if (r51 < 0) r51 = getenv("GC2PC_FIFO_RAM") != NULL;
    /* T91: a breakpoint moving through a FIFO the T66 journal recorded lets the GPU run the commands up to it, as on the console.
     * Only r51's experiment did this, so a game that writes one FIFO the GPU reads behind a breakpoint and moves the breakpoint
     * along (Call of Duty 2: Big Red One: GXEnableBreakPt from its token handler f_80236c44) had every part after the first held
     * until the 3-retrace fallback: its sync tokens never reached the GPU, each wait for them ran into the game's half-second
     * timeout (2 fps).  The run starts at the GPU's read position (the FIFO's read pointer the first time).  GC2PC_NO_BPPLAY=1 = old. */
    static int bpplay = -1; if (bpplay < 0) bpplay = getenv("GC2PC_NO_BPPLAY") == NULL;
    int mine = inside && in_ram_buf(base) && (r51 || (bpplay && frec_enabled()));   /* the CPU has been recording into the GP FIFO's buffer */
    u32 rd0 = g_gp_rd;
    if (!rd0 && bpplay && mine) { const u32 r = LD32(f + 0x14); if ((r & 0x3fffffffu) >= (base & 0x3fffffffu) && (r & 0x3fffffffu) < (top & 0x3fffffffu)) rd0 = r; }
    if (mine && rd0 && (rd0 & 0x3fffffffu) != (end & 0x3fffffffu)) {
        u32 rd = rd0;
        { static unsigned nl; if (!r51 && nl++ == 0) fprintf(stderr, "[fifo] T91: the GPU runs the recorded commands up to each breakpoint the game sets (%08x-%08x)\n", rd, end); }
        if (fifo_trace()) fprintf(stderr, "[fifo] GPU runs %08x-%08x (%s)\n", rd, end, disable ? "breakpoint off" : "to the breakpoint");
        if (end > rd) play_fifo(rd, end - rd);
        else { play_fifo(rd, top - rd); play_fifo(base, end - base); }   /* wrapped */
    }
    if (inside) g_gp_rd = end;
    g_bp_on = !disable;
    fifo_ram_update();
}
HLE(GXInitFifoPtrs) {
    hle_frec_sync();
    u32 f = ARG(0), rd = ARG(1), wr = ARG(2); fifo_note("GXInitFifoPtrs", rd, wr, c->lr);
    int k, freek = -1; for (k = 0; k < 16 && g_fifo_pend[k].fifo != f; k++) if (freek < 0 && !g_fifo_pend[k].fifo) freek = k;
    if (k == 16) k = freek;
    if (k >= 0) { if (rd != wr) { g_fifo_pend[k].fifo = f; g_fifo_pend[k].rd = rd; g_fifo_pend[k].wr = wr; } else g_fifo_pend[k].fifo = 0; }
    /* T68: a FIFO the game records into and hands out in parts (Pokemon XD's layers) keeps the read pointer the game gives it,
     * and GXGetFifoPtrs returns it.  XD moves a layer's write pointer back with "GXGetFifoPtrs(f, &rd, &wr);
     * GXInitFifoPtrs(f, rd, earlier)" (802afe58) to throw away what it recorded but will not show - a 512x512 offscreen pass
     * with a clearing copy, in battles.  The read pointer used to come back equal to the write pointer, the thrown-away
     * calls stayed in the journal and were carried out 3 retraces later, in the middle of another frame: their clear blacked
     * out the left 512 pixels of the battle scene.  Calls between the new and the old write pointer are now dropped, as on
     * the console. */
    if (g_frec_ever && obj_in(g_cpu_objs, g_ncpu_objs, f) && !obj_in(g_gp_objs, g_ngp_objs, f)) {
        const u32 base = LD32(f), top = LD32(f + 4) + 4, ord = LD32(f + 0x14), ow = LD32(f + 0x18);
        if (top > base && rd == ord && wr >= base && wr < top && ow >= base && ow < top && ord >= base && ord < top) {
            const u32 size = top - base, a = (ow + size - ord) % size, b = (wr + size - ord) % size;
            if (b < a) {
                const u32 n = a - b, first = n < top - wr ? n : top - wr;
                int k = gx_jr_drop(wr, first) + (first < n ? gx_jr_drop(base, n - first) : 0);
                if (k && frec_trace()) fprintf(stderr, "[fifo] FIFO %08x: write pointer moved back %08x -> %08x, %d recorded calls/writes dropped\n", f, ow, wr, k);
            }
        }
        ST32(f + 0x14, rd); ST32(f + 0x18, wr); ST32(f + 0x1c, 0); fifo_regs();
        if (hle_vgpu() && f == g_cpu_fifo) vg_anchor();
        return;
    }
    ST32(f + 0x14, wr); ST32(f + 0x18, wr); ST32(f + 0x1c, 0); fifo_regs();   /* (fifo, rd, wr): drained */
    if (hle_vgpu() && f == g_cpu_fifo) vg_anchor();   /* T99p */
}
HLE(GXInitFifoLimits) { ST32(ARG(0) + 0xc, ARG(1)); ST32(ARG(0) + 0x10, ARG(2)); }
HLE(GXSetCPUFifo) { if (hle_vgpu()) vg_sync_obj();   /* T99p: the FIFO being left keeps its pointers */
    fifo_note("GXSetCPUFifo", ARG(0), ARG(0) ? LD32(ARG(0)) : 0, c->lr); static int cfl = -1; static unsigned cfn; if (cfl < 0) cfl = getenv("GC2PC_CPUFIFOLOG") != NULL; if (cfl && cfn++ < 200000) fprintf(stderr, "[fifo] GXSetCPUFifo(%08x) base %08x wr %08x raw=%u lr=%08x\n", ARG(0), ARG(0) ? LD32(ARG(0)) : 0, ARG(0) ? LD32(ARG(0) + 0x18) : 0, g_rawwrites, c->lr); if (ARG(0)) { const int vchg = hle_vgpu() && ARG(0) != g_cpu_fifo; g_cpu_fifo = ARG(0); if (vchg) vg_anchor(); cpu_buf_note(ARG(0)); if (!obj_in(g_cpu_objs, g_ncpu_objs, ARG(0)) && g_ncpu_objs < 32) g_cpu_objs[g_ncpu_objs++] = ARG(0); } fifo_regs(); fifo_ram_update(); }
HLE(GXSetGPFifo) {
    hle_frec_sync(); if (hle_vgpu()) vg_sync_obj();   /* T99p */
    u32 f = ARG(0); fifo_note("GXSetGPFifo", f, f ? LD32(f) : 0, c->lr);
    if (f) { g_gp_fifo = f; g_gp_explicit = 1; g_gp_rd = LD32(f + 0x14); if (!obj_in(g_gp_objs, g_ngp_objs, f) && g_ngp_objs < 8) g_gp_objs[g_ngp_objs++] = f;
             g_gp_ranged = 0; g_gp_rlo = g_gp_rhi = 0;
             for (int k = 0; k < 16; k++) if (g_fifo_pend[k].fifo == f) { g_gp_ranged = 1; g_gp_rlo = g_fifo_pend[k].rd; g_gp_rhi = g_fifo_pend[k].wr; }   /* T99z3 (vg_update) */
             if (g_gp_ranged && !obj_in(g_hand_objs, g_nhand_objs, f) && g_nhand_objs < 16) g_hand_objs[g_nhand_objs++] = f; }   /* T99z7 gc2pc_vghandobj */
    if (f && g_dd_pending && g_gx_done_cb) hle_queue_callback(g_gx_done_cb, 0, 0);   /* gc2pc_ddfifo */
    { static int dl=-1; if(dl<0) dl=getenv("GC2PC_DDLOG")!=NULL; if(dl) fprintf(stderr,"[dd] GXSetGPFifo(%08x) pending=%d raw=%u lr=%08x\n", f, g_dd_pending, g_rawwrites, c->lr); }
    g_dd_pending = 0;
    fifo_regs(); fifo_ram_update();
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_GPFIFO_PLAY") != NULL;
    int pend = 0;
    for (int k = 0; f && k < 16; k++) if (g_fifo_pend[k].fifo == f) pend = 1;
    /* T65c: a FIFO the CPU recorded into, given to the GPU as it is (two FIFOs swapped each frame): what was recorded there */
    if (f && !pend && !off && frec_enabled() && gx_jr_pending()) gx_jr_play(LD32(f), LD32(f + 8));
    for (int k = 0; f && k < 16; k++) {
        if (g_fifo_pend[k].fifo != f) continue;
        u32 rd = g_fifo_pend[k].rd, wr = g_fifo_pend[k].wr; g_fifo_pend[k].fifo = 0;
        if (off || (in_cpu_buf(rd) && !in_ram_buf(rd)) || f == g_cpu_fifo) {
            if (fifo_trace()) fprintf(stderr, "[fifo] GP FIFO %08x %08x-%08x: inside a CPU FIFO buffer (already sent) - not replayed\n", f, rd, wr);
            break;
        }
        u32 base = LD32(f), top = base + LD32(f + 8);
        static unsigned nlog; if (nlog < 6 || fifo_trace()) { nlog++; fprintf(stderr, "[fifo] GP FIFO %08x runs %08x-%08x: commands the CPU wrote to memory, sent to the renderer (lr=%08x)\n", f, rd, wr, c->lr); }
        if (wr > rd) play_fifo(rd, wr - rd);
        else if (rd >= base && rd < top && wr >= base) { play_fifo(rd, top - rd); play_fifo(base, wr - base); }   /* wrapped */
        break;
    }
}
/* gc2pc_fifosync: the FIFO object's pointers (and the PI / CP pointer registers) were brought up to date only when the model ran, so a
 * game that reads them itself after writing through the write-gather pipe (Mario Golf's own GXGetFifoPtrs, right after GXGetCPUFifo)
 * could get a write pointer from before its last commands: its frame breakpoint then sat in front of that frame's draw-done and the
 * frame was never counted (the game stopped with two frames waiting).  On the console these pointers are always current: asking for
 * the FIFO object now brings them up to date.  GC2PC_NO_FIFOSYNC=1 = old. */
static void fifo_sync_now(void) { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_FIFOSYNC") != NULL; if (!off && hle_vgpu()) vg_sync_obj(); }
HLE(GXGetCPUFifo) { hle_fifo_adopt_pi(); fifo_def(); fifo_sync_now(); RET(g_cpu_fifo); }
HLE(GXGetGPFifo) { fifo_def(); fifo_sync_now(); RET(g_gp_fifo); }
HLE(GXGetFifoPtrs) { hle_frec_sync(); fifo_note("GXGetFifoPtrs", ARG(0), LD32(ARG(0) + 0x18), c->lr); u32 w = LD32(ARG(0) + 0x18), r = LD32(ARG(0) + 0x14);
    /* T99 / T99d: the write pointer moves with what the game wrote through the write-gather pipe, and the read pointer with the virtual
     * GPU.  The game flushes the pipe before it asks (GXFlush pads to 32 bytes), so the write position is rounded up to 32 bytes. */
    if (hle_vgpu() && (ARG(0) == g_cpu_fifo || ARG(0) == g_gp_fifo)) vg_get_ptrs(&r, &w);   /* T99p */
    else if (ARG(0) == FAKE_CPU_FIFO && bptok_mode() && vfifo_size()) { g_wg_bytes = (g_wg_bytes + 31u) & ~31u; w = vfifo_pos(g_wg_bytes); r = vfifo_pos(gpu_now()); }
    { u32 dl, pos; if ((ARG(0) != g_gp_fifo || g_gp_fifo == g_cpu_fifo) && gx_dl_record_pos(&dl, &pos)) { r = dl; w = dl + pos; } }   /* T99j: while a display list is recorded, the CPU FIFO is the list (a distinct GP FIFO is not) */
    if (ARG(1)) ST32(ARG(1), r); if (ARG(2)) ST32(ARG(2), w); }   /* (fifo, &rd, &wr) */

/* ---------------------------------------------------------------- T99p: the GPU's place in the FIFO (virtual GPU)
 * On the console the CPU writes commands into a ring buffer in memory (the FIFO) and the GPU reads them behind it, at its own speed.
 * Everything a game sees of the GPU comes from that: the write and read pointers (GXGetFifoPtrs), the sync token register
 * (GXReadDrawSync), the draw-done and token interrupts, and the breakpoint interrupt (the GPU stops when its read pointer reaches the
 * breakpoint address, GXEnableBreakPt).  The host renderer takes every command the moment it is written, so before this the runtime
 * answered all of these as "the GPU is already done", and each game whose frame pacing depends on them got its own correction
 * (T63, T96, T97, T99, T99b, T99d, T99h: tokens held behind breakpoints, write pointers moved for one kind of game, fallbacks after
 * 250 ms...).  This replaces those with one model used by every game whose CPU FIFO is the buffer the GPU reads (the usual set-up):
 *  - every byte the game puts into the FIFO moves the write pointer: raw write-gather writes as they are, a host GX call as 4 bytes
 *    (the size the T66 journal already used), GXFlush pads to 32 bytes as on the console; the pointer wraps inside the FIFO buffer;
 *  - the GPU follows the write pointer, but stops at an armed breakpoint (first place its read pointer reaches the breakpoint's
 *    32-byte block), and draws at most one frame per video field: after it has done a display copy (GXCopyDisp, or a raw copy to the
 *    XFB) it does not do another display copy until the next retrace.  (T99p also held the next frame's drawing until the retrace;
 *    T99r removed that: a game that waits for the GPU and then for the retrace, Need for Speed Hot Pursuit 2, which also paces
 *    itself with breakpoints, then missed every second retrace, and Call of Duty: Finest Hour froze with or without it.)  The console's GPU needs most of a field to draw a frame;
 *    the host renderer needs none, so a game that runs ahead (a ring of frames handed over behind breakpoints) saw two or three frames
 *    "finished" in one field and its own bookkeeping, built for one, fell out of step;
 *  - tokens, draw-dones and the breakpoint interrupt happen when the GPU gets to them, in FIFO order.  A synchronous GXDrawDone still
 *    waits for nothing (the GPU catches up at once), and a game that keeps reading the token register lets the GPU catch up as time
 *    would on the console.
 * Rendering itself is unchanged (commands still reach the renderer when written, or through the T66 journal).  A breakpoint the GPU
 * cannot reach within 500 ms although the game has stopped writing is taken as reached (logged).  Games whose CPU FIFO is not the
 * buffer the GPU reads (Pokemon XD's layers) keep the old handling.  GC2PC_NO_VGPU=1: as before. */
static int vg_on(void) { static int t = -1; if (t < 0) { t = getenv("GC2PC_NO_VGPU") == NULL; if (t) fprintf(stderr, "[gpu] T99p: the GPU's place in the FIFO is modelled (tokens, draw-done and breakpoints happen when it gets there; one frame per field)\n"); } return t; }
static int g_vg_act;                      /* the model is in use (CPU FIFO = the buffer the GPU reads) */
static u32 g_vw, g_vr;                    /* bytes written into the FIFO / read by the GPU (wrapping counts) */
static u32 g_va_tot, g_va_addr;           /* the count g_va_tot is at FIFO address g_va_addr (set when the FIFO is set up) */
static int g_vbp_on, g_vbp_ok, g_vbp_fired; static u32 g_vbp_pos, g_vbp_addr; static u64 g_vbp_t0;
static int g_vcopied;                     /* a display copy was done since the last retrace */
static int g_vmark;                       /* the last frame event written was a display copy: mark the next draw */
static u16 g_vtok, g_vtok_prev; static unsigned g_vread_spin, g_vptr_spin;
enum { VG_TOK_HOST, VG_DD_HOST, VG_PE_TOK, VG_PE_FIN, VG_COPY, VG_DRAW };
#define VG_N 2048
static struct { u32 pos; u8 kind; u32 tok; } g_vq[VG_N]; static int g_vq_h, g_vq_n;
static int vg_trace(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_VGPULOG") != NULL; return t; }
static int vg_buf(u32* base, u32* size) {
    fifo_def(); const u32 f = g_cpu_fifo, b = LD32(f), t = LD32(f + 4) + 4;
    if (t <= b || t - b < 0x100) return 0;
    *base = b; *size = t - b; return 1;
}
static u32 vg_addr(u32 p) {   /* the FIFO address of byte count p */
    u32 base, size; if (!vg_buf(&base, &size)) return LD32(g_cpu_fifo + 0x18);
    u32 a0 = g_va_addr - base; if (a0 >= size) a0 = 0;
    return base + (u32)(((u64)a0 + (u32)(p - g_va_tot)) % size);
}
static void vg_sync_obj(void) {   /* the FIFO objects and registers show the pointers */
    if (!g_vg_act) return;
    const u32 w = vg_addr(g_vw), r = vg_addr(g_vr);
    ST32(g_cpu_fifo + 0x18, w); ST32(g_cpu_fifo + 0x1c, (u32)(g_vw - g_vr));
    if (g_gp_fifo != g_cpu_fifo) ST32(g_gp_fifo + 0x18, w);
    ST32(g_gp_fifo + 0x14, r); ST32(g_cpu_fifo + 0x14, r);
    hw32(0x3014, w & 0x03ffffffu);
    hw16(0x34, (w & 0x03ffffffu) & 0xffff); hw16(0x36, (w & 0x03ffffffu) >> 16);   /* CP write pointer */
    hw16(0x38, (r & 0x03ffffffu) & 0xffff); hw16(0x3a, (r & 0x03ffffffu) >> 16);   /* CP read pointer */
}
extern u32 g_queue_bpgen; extern int g_queue_bpfirst;
void hw_pe_give_now(int finish, u32 token);   /* runtime/hw.c */
void gx_sync_drain(void);   /* T99z92 gc2pc_syncdrain (gx/gx_wrap.cpp) */
static void vg_deliver(int kind, u32 tok) {
    if (kind != VG_COPY && kind != VG_DRAW) gx_sync_drain();   /* T99z92 gc2pc_syncdrain: a token, draw-done or PE finish */
    switch (kind) {
    case VG_TOK_HOST: g_vtok_prev = g_vtok; g_vtok = (u16)tok; hle_gx_token_reached(tok & 0xffffu); break;
    case VG_DD_HOST: hle_gx_draw_done_reached(); break;
    case VG_PE_TOK: g_vtok_prev = g_vtok; g_vtok = (u16)tok; hw_pe_give_now(0, tok); break;
    case VG_PE_FIN: hw_pe_give_now(1, 0); break;
    case VG_COPY: g_vcopied = 1; break;
    default: break;
    }
    if (vg_trace()) fprintf(stderr, "[gpu] reached %s %05x at %u\n", kind == VG_TOK_HOST || kind == VG_PE_TOK ? "token" : kind == VG_COPY ? "display copy" : kind == VG_DRAW ? "draw" : "draw-done", tok, g_vr);
}
static void vg_fire_bp(void) {
    static int genoff = -1; if (genoff < 0) genoff = getenv("GC2PC_NO_BPGEN") != NULL;
    gx_sync_drain();   /* T99z92 gc2pc_syncdrain */
    g_vbp_fired = 1;
    if (vg_trace()) fprintf(stderr, "[gpu] reached the breakpoint %08x at %u\n", g_vbp_addr, g_vbp_pos);
    if (g_gx_bp_cb) { g_queue_bpgen = genoff ? 0 : g_bp_gen; g_queue_bpfirst = 1; hle_queue_callback(g_gx_bp_cb, 0, 0); g_queue_bpfirst = 0; g_queue_bpgen = 0; }
}
/* T99z6 gc2pc_vglag: the console's GPU needs time to draw what the CPU has just written; the modelled one needed none, so a token the
 * CPU wrote was reached (and its interrupt callback queued) before the CPU's next instructions ran.  Call of Duty 2: Big Red One ends each
 * frame with a token whose callback (8023b108) sets its "frame done" flag; the frame end that follows (8023bbd4) clears that flag and
 * then the game waits for it (8023b830).  At 30 fps its retrace hook (8023b098) lets the GPU run free (GXEnableBreakPt(0)) while the next
 * frame is still being written, so the modelled GPU reached that frame's last token at once, the flag was set before the frame end
 * cleared it, every wait ran into the game's half-second FIFO timeout and its GPU reset (8023b6ec): the boot logo and movies at 2-7 fps.
 * Now a step the CPU's own writes or FIFO calls cause (vg_run mode 0) reaches only what was written at least 2 ms earlier, or everything
 * once the CPU has stopped writing for 2 ms; a synchronous wait (mode 1), a spin on the GPU status / token / FIFO pointers, an idle CPU
 * and the retrace (mode 2) catch up with everything, as before.  GC2PC_NO_VGLAG=1: no lag (T99p..T99z5). */
static int vg_lag_on(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_VGLAG") == NULL; return t; }
#define VG_LAG_TICKS 81000u                 /* 2 ms of the 40.5 MHz timebase */
#define VG_CK_N 64
static struct { u32 pos; u64 t; } g_vck[VG_CK_N]; static int g_vck_h, g_vck_n; static u64 g_vlast_t, g_vrel_t;
/* the GPU is also busy for a while after a breakpoint lets it go on: it then starts drawing what it had been held from (Call of Duty 2
 * writes its whole frame, waits for the retrace, its retrace hook frees the GPU, and only then runs the frame end that clears the flag) */
/* T99z48 gc2pc_cheapclock (Crash Bandicoot: The Wrath of Cortex in its levels at 30 fps, dropping to 15: the game thread spent
 * about 40% of its time reading the clock).  Every word the game wrote to the GPU's FIFO read the wall clock twice for the T99z6 lag
 * (when it was written, and how far the GPU may draw), and Crash writes its vertices one word at a time: millions of clock readings
 * a second.  The lag only needs the time to a fraction of its 2 ms, so on the write path the clock is read again only after the
 * processor's own cycle counter (one instruction) shows that some microseconds went by.  GC2PC_NO_CHEAPCLOCK=1: read every time. */
#if defined(_M_X64) || defined(__x86_64__)
#ifdef _MSC_VER
#include <intrin.h>
#else
#include <x86intrin.h>
#endif
#define VG_HAVE_TSC 1
#endif
static u64 vg_now(void) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_CHEAPCLOCK") != NULL;
#ifdef VG_HAVE_TSC
    static u64 tsc0, t0;
    if (!off) {
        const u64 tsc = __rdtsc();
        if (t0 && tsc - tsc0 < 40000u) return t0;   /* 40,000 cycles: 8-20 us on any x86-64 (a backwards step reads again) */
        tsc0 = tsc; t0 = rt_tb_real_now(); return t0;
    }
#endif
    (void)off; return rt_tb_real_now();
}
static void vg_lag_release(void) { if (vg_lag_on()) g_vrel_t = vg_now(); }
static void vg_lag_note(void) {             /* hle_vgpu_written: g_vw bytes were written by now */
    if (!vg_lag_on()) return;
    const u64 now = vg_now(); g_vlast_t = now;   /* T99z48 */
    if (g_vck_n) { const int l = (g_vck_h + g_vck_n - 1) % VG_CK_N; if (now - g_vck[l].t < 10125u) { g_vck[l].pos = g_vw; return; } }   /* within 0.25 ms: extend the last mark */
    if (g_vck_n == VG_CK_N) { g_vck_h = (g_vck_h + 1) % VG_CK_N; g_vck_n--; }
    const int i = (g_vck_h + g_vck_n) % VG_CK_N; g_vck[i].pos = g_vw; g_vck[i].t = now; g_vck_n++;
}
static int vg_lag_limit(u32* lim) {         /* 1: the GPU may not go past *lim yet */
    if (!vg_lag_on()) return 0;
    const u64 now = vg_now();   /* T99z48 */
    if (g_vrel_t && now - g_vrel_t < VG_LAG_TICKS) { *lim = g_vr; return 1; }   /* just let go: nothing drawn yet */
    if (!g_vck_n) return 0;
    if (now - g_vlast_t >= VG_LAG_TICKS) { g_vck_n = 0; return 0; }   /* the CPU has stopped writing: everything is reachable */
    int have = 0; u32 p = 0;
    while (g_vck_n && now - g_vck[g_vck_h].t >= VG_LAG_TICKS) { p = g_vck[g_vck_h].pos; have = 1; g_vck_h = (g_vck_h + 1) % VG_CK_N; g_vck_n--; }
    static u32 s_ok; if (have) s_ok = p;
    if (!have && (int32_t)(s_ok - g_vr) < 0) s_ok = g_vr;
    *lim = (int32_t)(s_ok - g_vr) > 0 ? s_ok : g_vr; return 1;
}
static void vg_lag_reset(void) { g_vck_n = 0; }
static void vg_run(int force) {   /* the GPU goes as far as it can; force 1: a synchronous wait (the field limit does not apply); 2: catch up (no lag) */
    if (!g_vg_act) { g_vr = g_vw; return; }
    u32 lim = 0; const int lagged = force == 0 && vg_lag_limit(&lim);
    if (force == 2) force = 0;
    for (;;) {
        u32 stop = g_vw;
        if (lagged && (int32_t)(lim - stop) < 0) stop = lim;   /* T99z6: not drawn yet */
        if (g_vbp_on && g_vbp_ok && (int32_t)(g_vbp_pos - stop) < 0) stop = g_vbp_pos;
        if (g_vq_n) {
            const u32 p = g_vq[g_vq_h].pos; const int k = g_vq[g_vq_h].kind; const u32 t = g_vq[g_vq_h].tok;
            if ((int32_t)(p - stop) <= 0) {
                if (k == VG_COPY && g_vcopied && !force) {   /* T99r: only a second display copy waits (see the section comment) */ if ((int32_t)(p - g_vr) > 0) g_vr = p - (k == VG_COPY ? 4 : 0); break; }
                if ((int32_t)(p - g_vr) > 0) g_vr = p;
                g_vq_h = (g_vq_h + 1) % VG_N; g_vq_n--;
                vg_deliver(k, t);
                continue;
            }
        }
        if ((int32_t)(stop - g_vr) > 0) g_vr = stop;
        break;
    }
    if (g_vbp_on && g_vbp_ok && !g_vbp_fired && g_vr == g_vbp_pos) vg_fire_bp();
}
static void vg_push(int kind, u32 tok) {
    if (g_vq_n >= VG_N) { vg_deliver(g_vq[g_vq_h].kind, g_vq[g_vq_h].tok); g_vq_h = (g_vq_h + 1) % VG_N; g_vq_n--; }   /* full: the oldest is reached */
    const int i = (g_vq_h + g_vq_n) % VG_N; g_vq[i].pos = g_vw; g_vq[i].kind = (u8)kind; g_vq[i].tok = tok; g_vq_n++;
}
static void vg_catch_up(void) {   /* the GPU finishes everything (the FIFO is set up again, or the model stops being used) */
    const int was = g_vbp_on; g_vbp_on = 0;
    while (g_vq_n) { const int k = g_vq[g_vq_h].kind; const u32 t = g_vq[g_vq_h].tok; g_vq_h = (g_vq_h + 1) % VG_N; g_vq_n--; vg_deliver(k, t); }
    g_vr = g_vw; g_vbp_on = was;
}
static int g_vbp_behind;
static void vg_bp_place(void) {   /* where in the byte count the GPU meets the armed breakpoint */
    u32 base, size; g_vbp_ok = 0; g_vbp_behind = 0;
    if (!vg_buf(&base, &size)) return;
    const u32 a = g_vbp_addr & 0x3fffffffu, b = base & 0x3fffffffu;
    if (a < b || a >= b + size) return;   /* not in the FIFO: the GPU never meets it */
    const u32 offb = (a - b) & ~31u, offr = vg_addr(g_vr) - base, rb = offr & ~31u;
    const u32 d = (offb + size - rb) % size;
    u32 pos = g_vr - (offr - rb) + d;
    if ((int32_t)(pos - g_vr) < 0) pos = g_vr;   /* in the 32-byte block the GPU is reading: met now */
    if (d > size / 2) {   /* behind the GPU (by less than half the FIFO): on the console the GPU is still drawing what came before and
                           * meets it soon after; the host's GPU is already past it, so it is met now and does not hold the GPU */
        static unsigned nl; if (vg_trace() && nl++ < 20) fprintf(stderr, "[gpu] breakpoint %08x is %u bytes behind the GPU: met now\n", g_vbp_addr, size - d);
        g_vbp_behind = 1; return;
    }
    g_vbp_pos = pos; g_vbp_ok = 1; g_vbp_t0 = rt_tb_real_now();
}
static void vg_anchor(void) {   /* the CPU FIFO was set up: the count goes on from its write pointer */
    vg_catch_up(); vg_lag_reset(); g_va_tot = g_vw; g_va_addr = LD32(g_cpu_fifo + 0x18);
    if (g_vbp_on) vg_bp_place();
    vg_run(0); vg_sync_obj();
}
static void vg_update(void) {   /* fifo_ram_update: is the model in use (CPU FIFO = the buffer the GPU reads)? */
    if (!vg_on()) return;
    fifo_def();
    u32 base, size; const int buf = vg_buf(&base, &size);
    const u32 cb = LD32(g_cpu_fifo) & 0x3fffffffu, gb = LD32(g_gp_fifo) & 0x3fffffffu, gs = LD32(g_gp_fifo + 8);
    int act = buf && (g_cpu_fifo == g_gp_fifo || (cb >= gb && cb < gb + gs));
    /* T99z3: a GP FIFO object of the game's own that it pointed at a range of the CPU FIFO's buffer before handing it over
     * (GXInitFifoPtrs(obj, start, end); GXEnableBreakPt(end); GXSetGPFifo(obj)) is not a FIFO the GPU follows behind the CPU: the
     * game hands the GPU a part it recorded earlier, while the CPU goes on writing elsewhere in the buffer.  Pokemon XD records each
     * layer of its picture into a FIFO of its own and hands the layers over this way, one per breakpoint callback, with the GP FIFO
     * object's base and size set to the layer's whole buffer.  Whenever the layer being handed over was also the one being recorded,
     * the model took over and placed the breakpoint relative to the CPU's write position: a range more than half a buffer behind it
     * counted as "ahead", the GPU waited for writes that never came, the breakpoint callback never ran, the layer's done flag stayed
     * clear and the game waited for it forever (hang entering gameplay at frame 3,361; 5,941 frames before T99p).  Such a GP FIFO
     * now keeps the old handling, as it did before T99p.  GC2PC_NO_VGRANGE=1 = T99p..T99z2. */
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_VGRANGE") != NULL;
      if (act && !off && g_cpu_fifo != g_gp_fifo && g_gp_ranged) {
          act = 0; static unsigned nl; if (nl++ < 3) fprintf(stderr, "[gpu] T99z3: GP FIFO %08x was given the range %08x-%08x of CPU FIFO %08x's buffer: the game hands over a part it recorded, not a FIFO the GPU follows: not modelled\n", g_gp_fifo, g_gp_rlo, g_gp_rhi, g_cpu_fifo);
      } }
    /* T99z7 gc2pc_vghandobj (Pokemon XD stops as a battle loads, frame ~4,351; battles worked before T99p).  T99z3 only saw a hand-over
     * at the moment the game gave its GP FIFO object a range.  XD uses the same two ping-pong GP objects (804e6c68 / 804e6ce8) between
     * hand-overs too, while its master FIFO (817ea5a0) is the CPU FIFO and shares their buffer: each frame the model took that for "the
     * GPU follows the CPU", switched itself on (1,932 times in one run) and wrote its own read/write positions into objects whose
     * pointers XD manages itself.  A layer FIFO came out with its read pointer 0x41 bytes past its write pointer (rd 80ed5bea, wr
     * 80ed5ba9), which XD's own count reads as a wrapped, almost full FIFO (0x13fbf bytes over its 0x12c00 high mark), so its main
     * thread waited for a "done" that never comes (f_802aad5c).  A GP FIFO object the game has once handed a recorded range with is a
     * hand-over object from then on: when it is not also the CPU FIFO object, the old handling is kept, as before T99p.  Games that
     * use one linked FIFO object (CPU FIFO == GP FIFO) are not affected.  GC2PC_NO_VGHANDOBJ=1 = T99z3..T99z7 before this. */
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_VGHANDOBJ") != NULL;
      if (act && !off && g_cpu_fifo != g_gp_fifo && obj_in(g_hand_objs, g_nhand_objs, g_gp_fifo)) {
          act = 0; static unsigned nl; if (nl++ < 3) fprintf(stderr, "[gpu] T99z7: GP FIFO %08x was used to hand over recorded ranges before: kept on the old handling while CPU FIFO %08x is a different object\n", g_gp_fifo, g_cpu_fifo);
      } }
    if (act && !g_vg_act) { g_vg_act = 1; vg_anchor(); static unsigned nl; if (nl++ < 3) fprintf(stderr, "[gpu] T99p: CPU FIFO %08x is the buffer the GPU reads (%08x, %u bytes): modelled\n", g_cpu_fifo, base, size); }
    else if (!act && g_vg_act) { vg_catch_up(); g_vg_act = 0; static unsigned nl; if (nl++ < 3) { fprintf(stderr, "[gpu] T99p: CPU FIFO %08x is not the buffer the GPU reads (GP FIFO %08x): old handling\n", g_cpu_fifo, g_gp_fifo);
          /* T99y (Tiger Woods: the host's own FIFO object above the arena changed just before a crash at 0x11111111): what it holds now */
          if (g_cpu_fifo == g_gp_fifo) fprintf(stderr, "[gpu] T99y: FIFO object %08x now holds base %08x top %08x size %08x hi %08x lo %08x rd %08x wr %08x (the host's own object: %s)\n", g_cpu_fifo, LD32(g_cpu_fifo), LD32(g_cpu_fifo + 4), LD32(g_cpu_fifo + 8), LD32(g_cpu_fifo + 0xc), LD32(g_cpu_fifo + 0x10), LD32(g_cpu_fifo + 0x14), LD32(g_cpu_fifo + 0x18), g_cpu_fifo == FAKE_CPU_FIFO ? "yes" : "no");
          /* T99z14 gc2pc_fifowatch (Tiger Woods 2005: the host's own FIFO object above the arena was filled with 11111111 just before the
           * crash at 0x11111111 on the way back to the menu): when the host's object no longer holds a plausible FIFO, the next run
           * records which game code writes there (gc2pc_watch.txt, as after a crash) */
          { extern void rt_watch_note(u32 a, u32 n); const u32 fb = LD32(g_cpu_fifo), fs = LD32(g_cpu_fifo + 8);
            if (g_cpu_fifo == FAKE_CPU_FIFO && (fb < 0x80000000u || fb >= 0x81800000u || fs < 0x100u || fs > 0x01800000u)) {
                static int once; if (!once++) { fprintf(stderr, "[gpu] T99z14: the host's own FIFO object at %08x was overwritten by the game: the next run records what writes there\n", g_cpu_fifo); rt_watch_note(g_cpu_fifo, 32); } } } } }
}
int hle_vgpu(void) { return vg_on() && g_vg_act; }
/* T99x: the CPU can never be a whole FIFO ahead of the GPU.  On the console a full FIFO makes the CPU wait (the high-watermark
 * interrupt suspends the writing thread) until the GPU has read on; interrupts, the breakpoint callback among them, still run.  Here
 * the writer never waits, so a game that writes a lot while the GPU is held at a breakpoint (SpongeBob SquarePants: The Movie loads
 * its menu, ~300 KB of commands into a 128 KB FIFO) lapped the modelled GPU; breakpoint addresses (the ends of its frames) were then
 * placed a lap too early, the GPU passed frames without their display copies and tokens, and its frame ring (RenderWare's breakpoint
 * ring: frame N waits until the frame before is shown) waited forever (hang at frame 3; Incredibles / Jimmy Neutron use the same
 * ring).  Now when the write count gets within 32 bytes of a whole FIFO ahead, the GPU is moved on to keep it one FIFO behind,
 * delivering what it passes in order (a breakpoint it passes counts as met), as if the CPU had waited for it.  GC2PC_NO_VGLAP=1 = off. */
static int vg_lap_on(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_VGLAP") == NULL; return t; }
static void vg_force_to(u32 target) {   /* the GPU goes on to the byte count 'target' whatever holds it */
    while (g_vq_n && (int32_t)(g_vq[g_vq_h].pos - target) <= 0) {
        const int k = g_vq[g_vq_h].kind; const u32 t = g_vq[g_vq_h].tok, p = g_vq[g_vq_h].pos;
        if (g_vbp_on && g_vbp_ok && !g_vbp_fired && (int32_t)(g_vbp_pos - p) <= 0) { g_vr = g_vbp_pos; vg_fire_bp(); }
        if ((int32_t)(p - g_vr) > 0) g_vr = p;
        g_vq_h = (g_vq_h + 1) % VG_N; g_vq_n--; vg_deliver(k, t);
    }
    if (g_vbp_on && g_vbp_ok && !g_vbp_fired && (int32_t)(g_vbp_pos - target) <= 0) { g_vr = g_vbp_pos; vg_fire_bp(); }
    if ((int32_t)(target - g_vr) > 0) g_vr = target;
    if (g_vbp_on && g_vbp_ok && (int32_t)(g_vbp_pos - g_vr) < 0) g_vbp_ok = 0;   /* passed: it no longer holds the GPU */
}
/* T99z89 gc2pc_vgbatch (Crash Bandicoot: The Wrath of Cortex in its levels at 20-30 fps: its game thread spent about a third of its
 * time here and in the write path, because it writes every vertex to the GPU one word at a time).  The modelled GPU only needs to be
 * moved on now and then: its events wait 2 ms behind the CPU anyway (T99z6).  After a full update, further words only add to the byte
 * count until 512 bytes or about 10 microseconds (40,000 processor cycles) have gone by; then the next word does the full update.
 * Reading the GPU's pointers, waits and retraces still update it at once.  GC2PC_NO_VGBATCH=1: every word does the full update. */
static int vg_batch(void) {
#ifdef VG_HAVE_TSC
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_VGBATCH") != NULL;
    static u64 last_t; static u32 last_w;
    if (off) return 0;
    const u64 t = __rdtsc();
    if (g_vw - last_w < 512u && t - last_t < 40000u) return 1;
    last_t = t; last_w = g_vw;
#endif
    return 0;
}
void hle_vgpu_written(u32 n) {   /* runtime/hw.c, gx/gx_wrap.cpp: bytes put into the FIFO */
    g_vw += n;
    if (!g_vg_act) { g_vr = g_vw; return; }
    if (vg_batch()) { if (!g_vq_n && !g_vbp_on) g_vr = g_vw; return; }   /* T99z89 */
    vg_lag_note();   /* T99z6 */
    if (!g_vq_n && !g_vbp_on) { g_vr = g_vw; return; }
    vg_run(0);
    u32 base, size;
    if (vg_lap_on() && (u32)(g_vw - g_vr) + 32u > (vg_buf(&base, &size) ? size : 0xffffffffu)) {
        static unsigned nl; if (nl++ < 3) fprintf(stderr, "[gpu] T99x: the game wrote a whole FIFO (%u bytes) ahead of the GPU: the GPU is moved on, as the console's CPU would wait for it\n", size);
        vg_force_to(g_vw - (size - 32u));
    }
}
void hle_vgpu_draw(void) { if (g_vg_act && g_vmark) { g_vmark = 0; vg_push(VG_DRAW, 0); } }   /* a draw command is about to be written */
void hle_vgpu_event(int kind, u32 tok) {   /* a token / draw-done / display copy was written (after its bytes) */
    if (!g_vg_act) return;
    if (kind == VG_COPY) g_vmark = 1;
    vg_push(kind, tok); vg_run(0);
}
void hle_vgpu_retrace(void) {   /* vi_dvd_pad.c vi_count: a new field */
    if (!g_vg_act) return;
    g_vcopied = 0; g_vread_spin = 0; g_vptr_spin = 0;
    vg_run(2);   /* T99z6: a field later, what was written has been drawn */
    if (g_vbp_on && g_vbp_ok && !g_vbp_fired && g_vr == g_vw && rt_tb_real_now() - g_vbp_t0 >= 20250000u) {   /* 500 ms, nothing more written */
        static unsigned nl; if (nl++ < 3) fprintf(stderr, "[gpu] T99p: breakpoint %08x not reached after 500 ms with nothing more written: taken as reached\n", g_vbp_addr);
        g_vr = g_vbp_pos; vg_fire_bp();
    }
    vg_sync_obj();
}
int hle_vgpu_token(u16* t, u16* prev) { if (!g_vg_act) return 0; *t = g_vtok; *prev = g_vtok_prev; return 1; }
void hle_vgpu_read_spin(void) {   /* GXReadDrawSync: a game that keeps reading lets the GPU go on, as time passes on the console */
    if (!g_vg_act) return;
    if (++g_vread_spin >= 64) { g_vread_spin = 0; vg_run(1); }
}
void hle_vgpu_sync_wait(void) { if (g_vg_act) { vg_run(1); vg_sync_obj(); } }   /* GXDrawDone: the GPU finishes (the breakpoint still holds it) */
void hle_vgpu_idle(void) { if (g_vg_act && vg_lag_on()) { vg_run(2); vg_sync_obj(); } }
/* T99z47 gc2pc_spingpu (Tiger Woods 2005: menus and rounds at 30 fps or less, its main thread 70-93% inside f_8017e4ec).  TW's
 * frame end spins on a byte in memory (802bd2a7) that its GPU breakpoint callback (f_8017e164) clears, with no SDK call in the loop.
 * The modelled GPU only moved on at the CPU's FIFO writes and SDK calls (with the T99z6 2 ms lag) or at the next retrace, so the
 * breakpoint was met one field late and every frame took two.  A loop back-edge that finds nothing written to the FIFO since the
 * last back-edge is a CPU that waits: the GPU catches up (no lag), as for a spin on the GPU status (T99z6).  A loop that is still
 * writing keeps the lag.  GC2PC_NO_SPINGPU=1: as before. */
void hle_vgpu_backedge(void) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_SPINGPU") != NULL;
    static u32 last_w; static unsigned nl;
    if (off || !g_vg_act) return;
    if (g_vw == last_w && g_vr != g_vw) { if (nl++ < 1) fprintf(stderr, "[gpu] T99z47: a loop waits with nothing new written: the GPU catches up\n"); vg_run(2); vg_sync_obj(); }
    last_w = g_vw;
}
void hle_vgpu_status_spin(void) { static unsigned n; if (g_vg_act && vg_lag_on() && ++n >= 64) { n = 0; vg_run(2); vg_sync_obj(); } }   /* T99z6: GXGetGPStatus polled in a loop (Call of Duty 2's 8023b830): the GPU goes on, as time passes */   /* T99z6: thread.c block_current: every thread waits, the GPU draws what was written */

u32 g_vw_pub(void) { return g_vw; }
/* T99x: a breakpoint outside the FIFO the model follows.  Pokemon XD records each layer into its own FIFO and hands it to the GPU with
 * "GXEnableBreakPt(end of the layer); GXSetGPFifo(layer)" while the CPU and GP FIFO are still its main FIFO, which the model follows.
 * The model could not place the breakpoint, so it never met it: the breakpoint callback (802afd1c: GP FIFO back to the main one, frame
 * hook) never ran and the game waited for its frame forever (hang at frame 1; 5,941 frames before T99p).  Before T99p such a callback
 * was queued at once; that is what happens again for a breakpoint the model cannot place.  GC2PC_NO_OUTBP=1 = T99p..T99w. */
static int vg_outbp_on(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_OUTBP") == NULL; return t; }
static void vg_bp_set(u32 addr, int on) {   /* GXEnableBreakPt / GXDisableBreakPt */
    if (g_vbp_on && g_vbp_ok && g_vg_act && (int32_t)(g_vbp_pos - g_vw) < 0) vg_lag_release();   /* T99z6: the old breakpoint held the GPU short of what was written */
    g_vbp_on = on; g_vbp_fired = 0; g_vbp_addr = addr;
    if (on) vg_bp_place();
    if (on && g_vbp_behind) vg_fire_bp();
    else if (on && !g_vbp_ok && vg_outbp_on()) {   /* T99x: not in the FIFO the model follows: met at once, as before T99p */
        static unsigned nl; if (nl++ < 3) fprintf(stderr, "[gpu] T99x: breakpoint %08x is outside the modelled FIFO (the game hands the GPU another FIFO): its callback runs now, as before T99p\n", addr);
        vg_fire_bp();
    }
    vg_run(0); vg_sync_obj();
}
static void vg_get_ptrs(u32* r, u32* w) { vg_run(++g_vptr_spin >= 64 ? (g_vptr_spin = 0, 2) : 0); vg_sync_obj();   /* T99z6: a game polling the pointers lets the GPU catch up */ *r = vg_addr(g_vr); *w = vg_addr(g_vw); }
static void vg_flush_pad(void) {
    u32 base, size; if (!vg_buf(&base, &size)) return;
    const u32 pad = (32u - ((vg_addr(g_vw) - base) & 31u)) & 31u;
    if (pad) hle_vgpu_written(pad);
    vg_sync_obj();
}
/* T99x: GXSetDrawSync and GXSetDrawDone end with GXFlush in the SDK, so the FIFO write pointer a game reads right after one is the
 * 32-byte boundary past the token.  The model left it 4 bytes past the token.  SSX 3 sets its frame breakpoint at that write pointer
 * just after its frame token (0xFE00) and moves the breakpoint on only from the token callback: the GPU met the breakpoint at the
 * start of the token's 32-byte block, so before the token, and both waited for each other (hang at frame 781; its 10-field fallback
 * only every so often).  GC2PC_NO_SYNCPAD=1 = as T99p..T99w. */
void hle_vgpu_flush(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_SYNCPAD") == NULL; if (t && g_vg_act) vg_flush_pad(); }
int hle_vgpu_bp_reached(void) { return g_vg_act && g_vbp_on && g_vbp_fired; }   /* gx_wrap.cpp GXGetGPStatus */
/* T99z3: what the modelled GPU is doing, printed with the stall report (thread.c hle_dump_timers, after 3 s without a frame).  SpongeBob
 * SquarePants: The Movie stops before gameplay with its main thread waiting for room in its frame ring (RenderWare-style: the ring moves
 * on when a frame's breakpoint / token is reached), while its movie streams; the logs did not show whether the model holds the GPU at a
 * breakpoint, at a second display copy in one field, or not at all. */
void hle_vgpu_dump(void) {
    fifo_def();
    fprintf(stderr, "[stall]   T99z3 gpu model: %s (on %d), CPU FIFO %08x GP FIFO %08x%s, written %u read %u (%u bytes behind; write %08x read %08x), queued events %d, display copy this field %d\n",
            g_vg_act ? "in use" : "not in use", vg_on(), g_cpu_fifo, g_gp_fifo, g_gp_ranged ? " (a handed-over range)" : "", g_vw, g_vr, (u32)(g_vw - g_vr),
            g_vg_act ? vg_addr(g_vw) : 0, g_vg_act ? vg_addr(g_vr) : 0, g_vq_n, g_vcopied);
    fprintf(stderr, "[stall]   T99z3 breakpoint: model %s addr %08x at %u (placed %d, met %d, behind %d) | old handling: armed %d, read %08x | callback %08x, generation %u, last token %04x\n",
            g_vbp_on ? "armed" : "off", g_vbp_addr, g_vbp_pos, g_vbp_ok, g_vbp_fired, g_vbp_behind, g_bp_on, g_gp_rd, g_gx_bp_cb, g_bp_gen, g_vtok);
    for (int i = 0; i < g_vq_n && i < 4; i++) { const int k = (g_vq_h + i) % VG_N;
        static const char* nm[] = {"host token", "host draw-done", "token", "draw-done", "display copy", "draw"};
        fprintf(stderr, "[stall]   T99z3   queued %s %05x at %u (%d bytes ahead of the GPU)\n", g_vq[k].kind < 6 ? nm[g_vq[k].kind] : "?", g_vq[k].tok, g_vq[k].pos, (int)(g_vq[k].pos - g_vr)); }
    /* T99z5: the FIFO objects involved and the last hand-over calls */
    { u32 objs[4] = {g_cpu_fifo, g_gp_fifo, 0, 0}; int no = 2;
      for (unsigned i = 0; i < FIFO_EV_N && i < g_fev_n && no < 4; i++) { const FifoEv* e = &g_fev[(g_fev_n - 1 - i) % FIFO_EV_N];
          if (e->what && !strcmp(e->what, "GXInitFifoPtrs")) { u32 f = 0; for (int k = 0; k < no; k++) if (objs[k] == e->a) f = 1; if (!f) objs[no++] = e->a; } }
      for (int k = 0; k < no; k++) { const u32 f = objs[k]; if (!f || (f & 0x03ffffffu) + 0x80u > 0x01800000u) continue;
          fprintf(stderr, "[stall]   T99z5 FIFO object %08x%s: base %08x end %08x size %08x hi %08x lo %08x rd %08x wr %08x count %08x | +0x4c %08x\n", f,
                  k == 0 ? " (CPU)" : k == 1 ? " (GP)" : "", LD32(f), LD32(f + 4), LD32(f + 8), LD32(f + 0xc), LD32(f + 0x10), LD32(f + 0x14), LD32(f + 0x18), LD32(f + 0x1c), LD32(f + 0x4c)); } }
    { const unsigned n = g_fev_n < FIFO_EV_N ? g_fev_n : FIFO_EV_N;
      for (unsigned i = 0; i < n; i++) { const FifoEv* e = &g_fev[(g_fev_n - n + i) % FIFO_EV_N];
          fprintf(stderr, "[stall]   T99z5 fifo call (frame %ld): %s %08x %08x  cpu %08x gp %08x  model %d armed %d gen %u lr %08x\n", e->frame, e->what ? e->what : "?", e->a, e->b, e->cpu, e->gp, e->model, e->armed, e->gen, e->lr); } }
}

/* ---------------------------------------------------------------- needed by Mario Strikers and other 2004-SDK games */
HLE(AIReset) {}
extern u8* g_aram; void hle_aram_wrote(u32 a, u32 n); void hle_aram_reading(u32 a, u32 n);
#define ARAM_SZ 0x01000000u
static u32 g_ar_dma_cb;   /* ARRegisterDMACallback: raised when an ARStartDMA transfer completes (the ARAM interrupt) */
HLE(ARRegisterDMACallback) { u32 o = g_ar_dma_cb; g_ar_dma_cb = ARG(0); RET(o); }
HLE(ARStartDMA) {   /* type (0 = main RAM -> ARAM, 1 = ARAM -> main RAM), mainmem, aram, length: completes at once */
    if (!g_aram) g_aram = (u8*)calloc(1, ARAM_SZ);
    u32 t = ARG(0), mm = ARG(1), ar = ARG(2), n = ARG(3);
    { static int tr = -1, k; if (tr < 0) tr = getenv("GC2PC_ARTRACE") != NULL; if (tr && k++ < 2000) fprintf(stderr, "[aram] ARStartDMA type %u mm %08x ar %08x len %x lr %08x\n", t, mm, ar, n, c->lr); }
    if (ar < ARAM_SZ) {
        if (ar + n > ARAM_SZ) n = ARAM_SZ - ar;
        if (t == 0) { memcpy(g_aram + ar, MP(mm), n); hle_aram_wrote(ar, n); } else { hle_aram_reading(ar, n); memcpy(MP(mm), g_aram + ar, n); }   /* T99z91 gc2pc_aramvm (hle/audio.c) */
    }
    if (g_ar_dma_cb) hle_queue_callback(g_ar_dma_cb, 0, 0);   /* delivered from the event poll, like the interrupt */
}
HLE(ARGetDMAStatus) { RET(0); } HLE(ARQReset) {} HLE(__ARClearInterrupt) {} HLE(__ARGetInterruptStatus) { RET(0); }
/* T99z42 gc2pc_diskidkeep (Tiger Woods PGA Tour 2005: OSPanic dvd.c:2868 "You can't specify NULL to company name" when it asked
 * for disc 2).  The game copies the disk ID at 0x80000000 and passes the copy to DVDChangeDiskAsync, which checks the maker code
 * (bytes 4-5).  In that run those bytes were 0 by then: something had written over the ID.  On the console only the disc driver
 * writes there, so the ID of the disc in the drive is put back whenever the game code or maker code there is not the disc's
 * (the disc number and version are the drive's too).  GC2PC_NO_DISKIDKEEP=1: off. */
extern u8 g_disc_header[0x440]; extern int g_have_disc_header;
HLE(DVDGetCurrentDiskID) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_DISKIDKEEP") != NULL;
    if (!off && g_have_disc_header && memcmp(MP(0x80000000), g_disc_header, 6) != 0) {
        static int said; if (said++ < 4) { const u8* m = MP(0x80000000); fprintf(stderr, "[dvd] T99z42: the disk ID at 0x80000000 was overwritten (%02x %02x %02x %02x %02x %02x, lr %08x); the disc's own put back (GC2PC_NO_DISKIDKEEP=1: off)\n", m[0], m[1], m[2], m[3], m[4], m[5], c->lr); }
        memcpy(MP(0x80000000), g_disc_header, 0x20);
    }
    RET(0x80000000);
}
/* Floating-point registers live in the host Ctx and are never switched lazily, so saving / loading an "FPU context" has
 * nothing to do.  Translated, they wrote through the current-FPU-context pointer at 0x800000D8 (0 here: nothing ever
 * set it), i.e. over low memory 0x80000090-0x80000188 - Melee's db_ClearFPUExceptions erased the bus clock at
 * 0x800000F8, every OSSecondsToTicks became 0 and the main loop waited forever for a pad read. */
HLE(OSSaveFPUContext) {} HLE(__OSSaveFPUContext) {} HLE(OSLoadFPUContext) {} HLE(__OSLoadFPUContext) {}   /* OSFillFPUContext: os.c */
HLE(OSClearContext) {} HLE(OSClearStack) {} HLE(OSSetCurrentContext) {}   /* OSSaveContext / OSLoadContext: thread.c (game fibers) */
HLE(OSGetLanguage) { RET(0); } HLE(OSGetEuRgb60Mode) { RET(0); } HLE(OSSetEuRgb60Mode) {}
void hle_PADClamp(Ctx* c);
void platform_pad_clamp_circle(u8 st[48]);   /* T99z10 gc2pc_padcircle (platform layer) */
HLE(PADClampCircle) { u8 b[48]; memcpy(b, MP(ARG(0)), 48); platform_pad_clamp_circle(b); memcpy(MP(ARG(0)), b, 48); }
/* PADSetSamplingCallback: the SDK calls it each time SI samples the controllers (once per video field by default);
 * games such as Super Mario Strikers call PADRead from inside it.  vi_dvd_pad.c fires it every retrace. */
u32 g_pad_sampling_cb = 0;
HLE(PADSetSamplingCallback) { u32 old = g_pad_sampling_cb; g_pad_sampling_cb = ARG(0); RET(old); }
/* THP movies: THPInit / THPVideoDecode / THPAudioDecode are host functions in runtime/gx/gx_wrap.cpp (Aurora's decoder). */
/* texture / light object fields (layout written by the GX bridge's GXInitTexObj: see runtime/gx/gx_wrap.cpp) */
/* GXTexObj setters in the SDK's own layout (see gx_wrap.cpp): mode0 wrapS 0-1 wrapT 2-3 mag 4 min 5-7 aniso 19-20; tlutName +0x18 */
static const u8 kFiltHW[6] = {0x00, 0x04, 0x01, 0x05, 0x02, 0x06};
HLE(GXInitTexObjFilter) { u32 o = ARG(0), m0 = LD32(o); m0 = (m0 & ~(0xfu << 4)) | ((ARG(2) == 1 ? 1u : 0u) << 4) | ((u32)kFiltHW[ARG(1) <= 5 ? ARG(1) : 0] << 5); ST32(o, m0); }
HLE(GXInitTexObjMaxAniso) { u32 o = ARG(0); ST32(o, (LD32(o) & ~(3u << 19)) | ((ARG(1) & 3) << 19)); }
HLE(GXInitTexObjTlut) { ST32(ARG(0) + 0x18, ARG(1)); }
HLE(GXInitTexObjWrapMode) { u32 o = ARG(0); ST32(o, (LD32(o) & ~0xfu) | (ARG(1) & 3) | ((ARG(2) & 3) << 2)); }
/* light objects in the SDK's layout (reserved[3], color 0x0c, a0-a2 0x10, k0-k2 0x1c, pos 0x28, dir 0x34; see gx_wrap.cpp) */
HLE(GXInitLightAttnA) { u32 o = ARG(0); for (int i = 0; i < 3; i++) stf32(o + 0x10 + 4 * i, (float)FARG(i)); }
HLE(GXInitLightAttnK) { u32 o = ARG(0); for (int i = 0; i < 3; i++) stf32(o + 0x1c + 4 * i, (float)FARG(i)); }
HLE(GXInitSpecularDir) {   /* SDK: half-angle direction, light "at infinity" */
    u32 o = ARG(0); float nx = (float)FARG(0), ny = (float)FARG(1), nz = (float)FARG(2);
    float vx = -nx, vy = -ny, vz = -nz + 1.0f, m = sqrtf(vx * vx + vy * vy + vz * vz); m = m > 0 ? 1.0f / m : 0;
    stf32(o + 0x28, -nx * 1048576.0f); stf32(o + 0x2c, -ny * 1048576.0f); stf32(o + 0x30, -nz * 1048576.0f);
    stf32(o + 0x34, vx * m); stf32(o + 0x38, vy * m); stf32(o + 0x3c, vz * m);
}
HLE(GXInitSpecularDirHA) { u32 o = ARG(0); stf32(o + 0x28, -(float)FARG(0) * 1048576.0f); stf32(o + 0x2c, -(float)FARG(1) * 1048576.0f); stf32(o + 0x30, -(float)FARG(2) * 1048576.0f); stf32(o + 0x34, (float)FARG(3)); stf32(o + 0x38, (float)FARG(4)); stf32(o + 0x3c, (float)FARG(5)); }
/* T94: GXInitFogAdjTable / GXSetFogRangeAdj are in gx/gx_wrap_gen.inc (headless: hle/gx_null.c) */
HLE(GXPokeARGB) {} HLE(GXPokeBlendMode) {} HLE(GXPokeColorUpdate) {} HLE(GXPokeAlphaUpdate) {} HLE(GXPokeZMode) {} HLE(GXPokeDither) {} HLE(GXPokeAlphaMode) {} HLE(GXPokeDstAlpha) {} HLE(GXPokeZ) {}
/* T94: GXPeekZ / GXPeekARGB / GXPokeAlphaRead: gx/gx_wrap.cpp and gx_wrap_gen.inc (headless: hle/gx_null.c) */

/* ---------------------------------------------------------------- VM library (ARAM-backed virtual memory, e.g. Mario Strikers)
 * The real one pages 0x7E000000+ in and out of ARAM through the MMU.  Our guest address space already has room for the
 * whole virtual range (see GUEST_MASK in rt.h), so it is plain memory: allocations always succeed, nothing is swapped. */
HLE(VMInit) { RET(1); }
HLE(VMAlloc) { u32 va = ARG(0), sz = ARG(1); if (((va ^ 0x7e000000u) & 0xfe000000u) == 0 && sz) memset(MP(va), 0, sz < 0x02000000u ? sz : 0x02000000u); RET(1); }
HLE(VMFree) { RET(1); } HLE(VMFreeAll) {} HLE(VMSetLogStatsCallback) {} HLE(VMStoreAllPages) {} HLE(VMInvalidateAllPages) {}
HLE(VMGetARAMSize) { RET(0x01000000); } HLE(VMGetARAMBase) { RET(0); }
HLE(VMBASEInit) { RET(1); } HLE(VMIsPageValid) { RET(1); }
/* T99z46 gc2pc_flatvm: see recomp/gen.py.  The physical page of a VM address is the address's own page of plain memory. */
static int flatvm_on(void) { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_FLATVM") == NULL; return on; }
int rt_hook_vmphys(Ctx* c) {
    if (!flatvm_on() || ((c->r[3] ^ 0x7e000000u) & 0xfe000000u)) return 0;
    { static unsigned n; if (n++ < 1) fprintf(stderr, "[vm] T99z46: the VM range is plain memory here: a VM page's physical address is its own (%08x)\n", c->r[3]); }
    c->r[3] &= ~0xfffu; return 1;
}
int rt_hook_vmdirty(Ctx* c) { if (!flatvm_on()) return 0; c->r[3] = 0; return 1; }   /* VMBASEIsPageDirty: never (the plain memory is the only copy) */
int rt_hook_vmlock(Ctx* c) { return flatvm_on() && c->r[3] >= 0x8000u; }   /* VMBASESetPageLocked(page, on): not a swap page (24 MB of RAM is 0x1800 pages) */

/* ---------------------------------------------------------------- SI driver (serial interface: controller ports)
 * Some games' pad libraries are not recognised and run as the game's own code; they then drive the SI hardware.  These
 * host versions answer like a connected standard controller (and report empty ports as "no response"), so the game's
 * own PADInit / PADRead work.  Input comes from the same place as the host PADRead (platform_pad_read). */
#define SI_GC_CONTROLLER 0x09000000u
#define SI_ERROR_NO_RESPONSE 0x08u
static int si_connected(int chan) { if (chan == 0) return 1; u8 b[12]; platform_pad_read(chan, b); return b[10] == 0; }
HLE(SIGetTypeAsync) {   /* u32 SIGetTypeAsync(s32 chan, SITypeAndStatusCallback cb) */
    int ch = SARG(0) & 3; u32 type = si_connected(ch) ? SI_GC_CONTROLLER : SI_ERROR_NO_RESPONSE;
    if (ARG(1)) hle_queue_callback(ARG(1), (u32)ch, type);
    RET(type);
}
HLE(SIGetStatus) { RET(si_connected(SARG(0) & 3) ? 0 : SI_ERROR_NO_RESPONSE); }
HLE(SIIsChanBusy) { RET(0); }
HLE(SIBusy) { RET(0); }
HLE(SITransfer) {   /* BOOL SITransfer(s32 chan, void* out, u32 outBytes, void* in, u32 inBytes, SICallback cb, OSTime delay) */
    int ch = SARG(0) & 3; u32 out = ARG(1), in = ARG(3), inBytes = ARG(4), cb = ARG(5);
    u8 cmd = out ? LD8(out) : 0;
    if (in && inBytes) memset(MP(in), 0, inBytes);
    if (!si_connected(ch)) { if (cb) hle_queue_callback(cb, (u32)ch, SI_ERROR_NO_RESPONSE); RET(1); return; }
    if (cmd == 0x00 || cmd == 0xff) {   /* reset / type: 3 bytes */
        if (in && inBytes >= 3) { ST8(in, 0x09); ST8(in + 1, 0x00); ST8(in + 2, 0x00); }
    } else if (cmd == 0x41 || cmd == 0x42 || cmd == 0x43) {   /* origin / recalibrate: 10 bytes, sticks centred */
        static const u8 org[10] = {0x00, 0x80, 0x80, 0x80, 0x80, 0x80, 0x1f, 0x1f, 0x00, 0x00};
        if (in) memcpy(MP(in), org, inBytes < 10 ? inBytes : 10);
    }
    if (cb) hle_queue_callback(cb, (u32)ch, 0);
    RET(1);
}
/* BOOL SIGetResponse(s32 chan, void* data): the 8-byte polled status in the controller's own format (analog mode 3):
 * buttons (with the origin bit), stick X/Y, C-stick X/Y, analog L/R; sticks are offset by 0x80 */
HLE(SIGetResponse) {
    int ch = SARG(0) & 3; u8 b[12]; platform_pad_read(ch, b);
    if (b[10] != 0) { RET(0); return; }
    u32 d = ARG(1);
    ST8(d + 0, b[0] & 0x1f); ST8(d + 1, (u8)(b[1] | 0x80)); ST8(d + 2, (u8)(b[2] + 0x80)); ST8(d + 3, (u8)(b[3] + 0x80));
    ST8(d + 4, (u8)(b[4] + 0x80)); ST8(d + 5, (u8)(b[5] + 0x80)); ST8(d + 6, b[6]); ST8(d + 7, b[7]);
    RET(1);
}
HLE(SIGetResponseRaw) { c->r[4] = 0; RET(1); }
HLE(SIEnablePolling) {} HLE(SIDisablePolling) {} HLE(SISetCommand) {} HLE(SITransferCommands) {} HLE(SIRefreshSamplingRate) {}
HLE(SISetXY) {} HLE(SIInit) {} HLE(SIEnablePollingInterrupt) { RET(0); }

/* T99z11 gc2pc_sramsync: __OSSyncSram answers "the SRAM write-back has finished".  On the console the EXI write callback sets the
 * flag it reads; the runtime has no SRAM behind EXI, so the flag never came true and every reboot path that waits for it -
 * OSResetSystem and the SDK's program launch (__OSCallResetFunctions loops until it is TRUE) - waited for ever.  The Legend of
 * Zelda: Collector's Edition froze in that loop as soon as a game was picked (right after reading the .tgc header).  There is
 * nothing to write back here, so the answer is always "done".  GC2PC_NO_SRAMSYNC=1: "not done" (the old outcome). */
HLE(__OSSyncSram) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_SRAMSYNC") != NULL;
    static int said; if (!said++) fprintf(stderr, "[os] T99z11: __OSSyncSram: no SRAM write is pending here, answered %s (lr=%08x)\n", off ? "not done (GC2PC_NO_SRAMSYNC)" : "done", c->lr);
    RET(off ? 0u : 1u);
}

/* T99z17 gc2pc_programs: GPU, ARAM-DMA and pad callbacks of the old program are dropped */
void hle_extra_prog_reset(void) { g_gx_done_cb = 0; g_gx_sync_cb = 0; g_gx_bp_cb = 0; g_ar_dma_cb = 0; g_pad_sampling_cb = 0; }
