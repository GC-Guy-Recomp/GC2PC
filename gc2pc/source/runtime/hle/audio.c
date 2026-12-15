#include <time.h>
#include "progsw_rt.h"   /* T99z17: per-program tables and values through the current program */
/* Audio plumbing: AI DMA timing, ARAM + ARQ, DSP mailbox, and the sink that feeds the host audio device.
 * The game's MusyX engine is recompiled; this file replaces the hardware underneath it. */
#include "hle.h"
#include "audio_rs.h"   /* T93: band-limited 48 -> 32 kHz converter */

extern u8* g_aram;
int dsp_run_list(u32 cmd, s16* out_host);
int dsp_ax_run_list(u32 addr, u32 size, u32 crc, s16* out_host);
extern u32 g_dsp_voices_last; extern float g_dsp_peak; extern u32 g_dsp_last_dest;
static float g_push_peak; static u32 g_len_bad;

/* host sink (frontend). queued<0 => no device: the headless build uses a virtual real-time clock */
void platform_audio_push(const s16* lr, int frames);
int  platform_audio_queued(void);

#define ARAM_SIZE 0x01000000u
#define FRAME_BYTES 0x280

/* ---------------------------------------------------------------- ARAM / ARQ */
/* T99z91 gc2pc_aramvm (Call of Duty 2: its menus showed text on black, every picture missing).  A game can reach ARAM through
 * the CPU's MMU: it maps ARAM at a virtual address (Call of Duty 2: 0xF0000000 + the ARAM address), its loader writes pictures
 * there, and on the console the page-fault handler copies those pages out to ARAM; the game then DMA-s them from ARAM to main RAM
 * to draw them.  There is no MMU here: the loader's writes land in plain memory at that virtual address (see GUEST_MASK) and ARAM
 * never gets them, so every picture came back as zeros.  The first time a game DMA-s from ARAM pages that nothing ever wrote while
 * the MMU view of those pages holds data, ARAM becomes that view: the pages a DMA did write are copied into it, and from then on
 * ARAM and the 0xF0000000 range are the same memory.  GC2PC_NO_ARAMVM=1: off. */
#define ARAMVM_BASE 0xF0000000u
static u8 g_aram_wr[ARAM_SIZE >> 12];   /* 4 KB pages a DMA has written into ARAM */
static int g_aramvm;
static int aramvm_on(void) { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_ARAMVM") == NULL; return on; }
void hle_aram_wrote(u32 a, u32 n) {
    if (g_aramvm || !n) return;
    for (u32 p = (a & (ARAM_SIZE - 1)) >> 12, e = (((a & (ARAM_SIZE - 1)) + n - 1) >> 12); p <= e && p < (ARAM_SIZE >> 12); p++) g_aram_wr[p] = 1;
}
void hle_aram_reading(u32 a, u32 n) {
    static int tried;
    if (g_aramvm || !n || !aramvm_on() || !g_aram || tried > 64) return;
    a &= ARAM_SIZE - 1; if (a + n > ARAM_SIZE) n = ARAM_SIZE - a;
    if (a < 0x4000u) return;   /* the OS's own corner of ARAM (and the locked-cache twin at 0xE0000000) */
    for (u32 p = a >> 12; p <= (a + n - 1) >> 12; p++) if (g_aram_wr[p]) return;
    for (u32 i = 0; i < n; i++) if (g_aram[a + i]) return;   /* ARAM holds something there after all */
    tried++;
    const u8* v = MP(ARAMVM_BASE + a); u32 i = 0; while (i < n && !v[i]) i++;
    if (i == n) return;   /* the MMU view is empty too: nothing to take */
    u8* vm = MP(ARAMVM_BASE); unsigned np = 0;
    for (u32 p = 0; p < (ARAM_SIZE >> 12); p++) if (g_aram_wr[p]) { memcpy(vm + (p << 12), g_aram + (p << 12), 4096); np++; }
    g_aram = vm; g_aramvm = 1;   /* the old buffer is kept: nothing frees it */
    fprintf(stderr, "[aram] T99z91 gc2pc_aramvm: the game reads ARAM %06x..%06x that no DMA wrote, and its MMU view at %08x holds data: ARAM is that view from now on (%u written pages moved)\n",
            a, a + n, ARAMVM_BASE + a, np);
}
void hle_queue_callback(u32 fn, u32 a0, u32 a1);
static u32 g_ar_top = 0x4000;
/* ARAM allocation is a stack, as in the SDK: ARAlloc pushes a block, ARFree pops the newest one and gives its space back.
 * ARFree used to do nothing, so a game that allocates and frees ARAM per screen or effect climbed past the end of the
 * 16 MB: its sound samples and cached textures went nowhere (a constant loud note in WarioWare / Godzilla menus,
 * Strikers' sound breaking and textures missing whenever it loaded graphics). */
#define AR_MAXBLK 1024
static u32 g_ar_blk[AR_MAXBLK]; static int g_ar_nblk;
/* T99j: the SDK's AIInit and ARInit set their own "initialised" word in the game's small data (__AI_init_flag, __AR_init_flag),
 * and AICheckInit / ARCheckInit just return it.  The host replaces AIInit and ARInit, so that word stayed 0; the host has its own
 * AICheckInit / ARCheckInit, but those two-instruction functions are not always recognised and then the game's own copy runs and
 * answers "not initialised".  FMOD 3 (SpongeBob SquarePants: The Movie, The Incredibles) checks AICheckInit() right after its
 * AIInit() call and gives up with FSOUND_ERR_INIT when it is 0 (FSOUND_Output_GC_Initialize 802cc750 / 80251600): FSOUND_Init
 * fails and the game plays no sound at all after its Bink movies.  The host AIInit / ARInit now also set that word, found in the
 * game's original code at their own address: the first load from r13 that the function also stores to (the "already
 * initialised?" test at the top and the "now initialised" store at the end).  GC2PC_NO_SDKINITFLAG=1: leave it at 0, as before. */
u32 rt_guest_addr_of(GuestFn f);
static void sdk_own_init_flag(Ctx* c, GuestFn self, const char* name) {
    static int off = -1; if (off < 0) { const char* e = getenv("GC2PC_NO_SDKINITFLAG"); off = e && *e == '1'; }
    if (off || !c || !c->r[13]) return;
    const u32 a = rt_guest_addr_of(self); if (!a) return;
    for (u32 i = 0; i < 16; i++) {
        const u32 w = LD32(a + 4 * i);
        if ((w >> 26) != 32 || ((w >> 16) & 31) != 13) continue;   /* lwz rD, d(r13) */
        const s16 d = (s16)(w & 0xffff);
        for (u32 j = i + 1; j < 160; j++) {
            const u32 x = LD32(a + 4 * j);
            if ((x >> 26) == 36 && ((x >> 16) & 31) == 13 && (s16)(x & 0xffff) == d) {   /* stw rS, d(r13): the same word */
                const u32 fa = c->r[13] + (u32)(s32)d;
                if (LD32(fa) == 0) { ST32(fa, 1); static unsigned nl; if (nl++ < 4) fprintf(stderr, "[audio] T99j: %s also sets the game's own init flag at %08x (its %sCheckInit reads it)\n", name, fa, name[1] == 'I' ? "AI" : "AR"); }
                return;
            }
        }
        return;   /* the first load from r13 is the test; it has no store: not the SDK's layout */
    }
}
/* T99m: the SDK's ARInit also fills the ARAM driver's own small-data words: __AR_StackPointer (0x4000), __AR_FreeBlocks and
 * __AR_BlockLength (its two arguments), and, through __ARChecksize (which probes the hardware), __AR_InternalSize and __AR_Size.  The
 * host ARInit set none of them, so a game whose ARGetSize / ARAlloc / ARClear are its own (unrecognised) copies read 0: Call of Duty:
 * Finest Hour sizes its ARAM block allocator from ARGetSize() (f_80192898 = "lwz r3, __AR_Size(r13)"), got 0 blocks, failed to
 * allocate the block map and then looped for ever in its free routine (f_80225cf8): "stopped responding after 0 frames".  The words
 * are found in the game's original ARInit at the host's address: a store to r13 of a register copied from r3 / r4 (the arguments) or
 * loaded with 0x4000; and in the function it calls last (__ARChecksize): "lis rX, 0x100" stored to r13 (the internal size) and the
 * register stored to 0x800000D0 (the OS's ARAM size) that is also stored to r13 (__AR_Size).  Only words still 0 are written.
 * GC2PC_NO_ARVARS=1: leave them at 0, as before. */
void hle_ARInit(Ctx* c);
static void sdk_ar_vars(Ctx* c, u32 a0, u32 a1) {
    static int off = -1; if (off < 0) { const char* e = getenv("GC2PC_NO_ARVARS"); off = e && *e == '1'; }
    if (off || !c || !c->r[13]) return;
    const u32 a = rt_guest_addr_of(hle_ARInit); if (!a) return;
    const u32 r13 = c->r[13];
    u8 src[32]; memset(src, 0, sizeof src);   /* 1 = copy of r3 (a0), 2 = copy of r4 (a1), 3 = loaded with 0x4000 */
    int called = 0, nset = 0, nchk = 0; u32 chk[8];
    for (u32 i = 0; i < 96; i++) {
        const u32 pc = a + 4 * i, w = LD32(pc), op = w >> 26;
        if (w == 0x4e800020u) break;   /* blr */
        if (op == 14) {   /* addi rD, rA, simm (li when rA = 0) */
            const u32 d = (w >> 21) & 31, ra = (w >> 16) & 31; const s16 im = (s16)(w & 0xffff);
            src[d] = (ra == 0 && im == 0x4000) ? 3 : (!called && im == 0 && (ra == 3 || ra == 4)) ? (u8)(ra - 2) : 0;
        } else if (op == 31 && ((w >> 1) & 0x3ff) == 444) {   /* or rA, rS, rB (mr when rS = rB) */
            const u32 rs = (w >> 21) & 31, ra = (w >> 16) & 31, rb = (w >> 11) & 31;
            src[ra] = (!called && rs == rb && (rs == 3 || rs == 4)) ? (u8)(rs - 2) : 0;
        } else if (op == 18 && (w & 1)) {   /* bl: the volatile registers are gone */
            s32 li = (s32)(w & 0x03fffffcu); if (li & 0x02000000) li -= 0x04000000;
            if (nchk < 8) chk[nchk++] = (w & 2) ? (u32)li : pc + (u32)li;
            called = 1; for (int r = 0; r <= 12; r++) src[r] = 0;
        } else if (op == 36 && ((w >> 16) & 31) == 13) {   /* stw rS, d(r13) */
            const u32 rs = (w >> 21) & 31, fa = r13 + (u32)(s32)(s16)(w & 0xffff);
            const u32 v = src[rs] == 1 ? a0 : src[rs] == 2 ? a1 : src[rs] == 3 ? 0x4000u : 0;
            if (src[rs] && fa >= 0x80000000u && fa < 0x81800000u && LD32(fa) == 0) { ST32(fa, v); nset++; }
        } else {   /* any other instruction that writes a register forgets what that register held */
            if ((op >= 7 && op <= 15) || (op >= 32 && op <= 35) || (op >= 40 && op <= 43) || op == 46) src[(w >> 21) & 31] = 0;
            else if ((op >= 20 && op <= 30) || op == 31) { src[(w >> 16) & 31] = 0; if (op == 31) src[(w >> 21) & 31] = 0; }
        }
    }
    u32 size_at = 0, int_at = 0;
    for (int f = 0; f < nchk && !size_at; f++) {   /* the functions ARInit calls, each up to its first blr: __ARChecksize has the sizes */
        if (chk[f] < 0x80000000u || chk[f] >= 0x81800000u) continue;
        u32 lis_r = 99, lis_i = 0, int_f = 0;
        for (u32 i = 0; i < 0x1400; i++) {
            const u32 pc = chk[f] + 4 * i, w = LD32(pc), op = w >> 26;
            if (w == 0x4e800020u) break;
            if (op == 15 && ((w >> 16) & 31) == 0 && (w & 0xffff) == 0x0100) { lis_r = (w >> 21) & 31; lis_i = i; continue; }   /* lis rX, 0x100 */
            if (op == 36 && ((w >> 16) & 31) == 13) {
                const u32 rs = (w >> 21) & 31, fa = r13 + (u32)(s32)(s16)(w & 0xffff);
                if (!int_f && rs == lis_r && i - lis_i <= 4) int_f = fa;
                if (i > 0) for (u32 k = 1; k <= 3 && k <= i; k++) {   /* stw rS, 0xd0(rB) just before: the OS's ARAM size */
                    const u32 p = LD32(pc - 4 * k);
                    if ((p >> 26) == 36 && ((p >> 21) & 31) == rs && (p & 0xffff) == 0x00d0 && ((p >> 16) & 31) != 13) { size_at = fa; break; }
                }
            }
            if (size_at) break;
        }
        if (size_at) int_at = int_f;   /* the internal size counts only in the function that has __AR_Size */
    }
    if (int_at && int_at >= 0x80000000u && int_at < 0x81800000u && LD32(int_at) == 0) { ST32(int_at, ARAM_SIZE); nset++; }
    if (size_at && size_at >= 0x80000000u && size_at < 0x81800000u && LD32(size_at) == 0) { ST32(size_at, ARAM_SIZE); nset++; }
    if (nset) { static unsigned nl; if (nl++ < 2) fprintf(stderr, "[audio] T99m: ARInit also fills %d of the ARAM driver's own words (size at %08x)\n", nset, size_at); }
}
HLE(ARInit) { const u32 a0 = ARG(0), a1 = ARG(1); if (!g_aram) g_aram = (u8*)calloc(1, ARAM_SIZE);
    ST16(0xcc00500au, (u16)(LD16(0xcc00500au) | 0x10u));   /* T99z69: the AR interrupt is enabled, as the SDK's ARInit leaves it (DSPCR ARINTMSK; hle/gbplayer.c needs it) */
    g_ar_top = 0x4000; g_ar_nblk = 0; sdk_own_init_flag(c, hle_ARInit, "ARInit"); sdk_ar_vars(c, a0, a1); RET(0x4000); }
HLE(ARCheckInit) { RET(1); }
HLE(ARGetBaseAddress) { RET(0x4000); }
HLE(ARGetSize) { RET(ARAM_SIZE); }
#define ARQ_CB_TOARAM g_arq_defer_cb
static u32 g_arq_p[16][2]; static int g_arq_pn = 0;
static void arq_flush(Ctx* c);
HLE(ARQInit) { if (!g_aram) g_aram = (u8*)calloc(1, ARAM_SIZE); }
/* T69: the chunk size the game sets is the one it reads back.  ARQSetChunkSize was an empty stub and ARQGetChunkSize always
 * said 4096: Pokemon XD sizes its music/cry stream ring as 8 chunks from it and puts the right channel half a ring further
 * on; with 4096 the right channel's half was never loaded, so no music stream ever started (only sound effects played)
 * and a battle waited for ever for the sent-out Pokemon's cry to end. */
static u32 g_arq_chunk = 4096;
HLE(ARQGetChunkSize) { RET(g_arq_chunk); }
HLE(ARQSetChunkSize) { u32 n = ARG(0); if (n & 31) n += 32 - (n & 31); g_arq_chunk = n; { static int k; if (k++ < 4) fprintf(stderr, "[aram] ARQSetChunkSize(%u) lr=%08x\n", ARG(0), c->lr); } }
HLE(ARAlloc) {
    u32 p = g_ar_top, n = (ARG(0) + 31) & ~31u;
    if (p + n > ARAM_SIZE) { static int w; if (w++ < 5) fprintf(stderr, "[aram] ARAlloc(%x): out of ARAM (top %x)\n", ARG(0), p); }
    g_ar_top += n; if (g_ar_nblk < AR_MAXBLK) g_ar_blk[g_ar_nblk++] = n;
    { static int tr = -1; if (tr < 0) tr = getenv("GC2PC_ARTRACE") != NULL; if (tr) fprintf(stderr, "[aram] alloc %x at %x (blocks %d)\n", n, p, g_ar_nblk); }
    RET(p);
}
HLE(ARFree) {   /* u32 ARFree(u32* length): the newest block goes; returns the new top */
    u32 n = g_ar_nblk > 0 ? g_ar_blk[--g_ar_nblk] : 0;
    if (g_ar_top - n >= 0x4000) g_ar_top -= n;
    if (ARG(0)) ST32(ARG(0), n);
    { static int tr = -1; if (tr < 0) tr = getenv("GC2PC_ARTRACE") != NULL; if (tr) fprintf(stderr, "[aram] free %x -> top %x\n", n, g_ar_top); }
    RET(g_ar_top);
}
/* ARQPostRequest(req, owner, type, priority, source, dest, length, callback): completes immediately */
u64 rt_tb_real_now(void);
void hle_queue_arq_callback(u32 fn, u32 a0, u32 a1); void hle_queue_arq_callback2(u32 fn, u32 a0, u32 a1, u32 len);
HLE(ARQPostRequest) {
    if (!g_aram) g_aram = (u8*)calloc(1, ARAM_SIZE);
    u32 req = ARG(0), type = ARG(2), src = ARG(4), dst = ARG(5), len = ARG(6), cb = ARG(7);
    { static int tr = -1, k; if (tr < 0) tr = getenv("GC2PC_ARTRACE") != NULL; if (tr && k++ < 2000) fprintf(stderr, "[aram] ARQ type %u src %08x dst %08x len %x cb %08x t=%.2f\n", type, src, dst, len, cb, (double)rt_tb_real_now() / 40500.0); }
    ST32(req + 4, ARG(1)); ST32(req + 8, type); ST32(req + 12, ARG(3)); ST32(req + 16, src); ST32(req + 20, dst); ST32(req + 24, len); ST32(req + 28, cb);
    if (type == 0) { if (dst < ARAM_SIZE) { u32 n = len; if (dst + n > ARAM_SIZE) n = ARAM_SIZE - dst; memcpy(g_aram + dst, MP(src), n); hle_aram_wrote(dst, n); } }
    else { if (src < ARAM_SIZE) { u32 n = len; if (src + n > ARAM_SIZE) n = ARAM_SIZE - src; hle_aram_reading(src, n); memcpy(MP(dst), g_aram + src, n); } }
    if (cb && cb == ARQ_CB_TOARAM) { if (g_arq_pn < 16) { g_arq_p[g_arq_pn][0] = cb; g_arq_p[g_arq_pn][1] = req; g_arq_pn++; } }   /* fired later, like the real interrupt */
    else if (cb && g_legacy_sched) hle_call_guest(c, cb, req, 0, 0, 0);   /* the TTYD port's scheduler never polls inside wait loops: complete now, as it always did */
    else if (cb) hle_queue_arq_callback2(cb, req, 0, len);   /* completion arrives like the ARAM interrupt: after the caller has finished posting */
}
static void arq_flush(Ctx* c) {
    while (g_arq_pn) { u32 cb = g_arq_p[0][0], rq = g_arq_p[0][1]; memmove(g_arq_p[0], g_arq_p[1], (size_t)(--g_arq_pn) * 8); hle_call_guest(c, cb, rq, 0, 0, 0); }
}

/* Busy-wait guard for aramMgr flag polls (see gen.py PRE_HOOKS): a flag that never arrives would spin forever on the cooperative scheduler.
 * After a long spin, dump the slot state to the log and release the wait. */
void ttyd_aram_spin(Ctx* c, u32 bit) {
    static u32 last, n; u32 slot = c->r[30];
    if (slot != last) { last = slot; n = 0; }
    if (++n != 300000u) return;
    u32 head = LD32(c->r[13] + 0xffffaef0u);
    fprintf(stderr, "[aram] STUCK waiting bit %x on slot %08x flags=%04x req=%08x pool=%08x count=%d list_head=%08x pend=%d\n",
            bit, slot, LD16(slot), LD32(slot + 4), LD32(head + 0x2c), (int)LD32(head + 0x30), LD32(head + 0x34), g_arq_pn);
    fprintf(stderr, "[aram]   slot words:"); for (int i = 0; i < 14; i++) fprintf(stderr, " %08x", LD32(slot + i * 4)); fprintf(stderr, "\n");
    u32 q = LD32(head + 0x34); int k = 0;
    while (q && k < 40) { fprintf(stderr, "[aram]   list[%d] %08x flags=%04x%s\n", k, q, LD16(q), q == slot ? " <== this" : ""); q = LD32(q + 0x34); k++; }
    fflush(stderr);
    ST16(slot, LD16(slot) | bit);
}
/* aramMgrToAram(src, len): post the transfer (aramMgrToAramAsync), then deliver its completion callback now that the slot is linked */
HLE(aramMgrToAram) {
    u32 a0 = ARG(0), a1 = ARG(1); Ctx save = *c;
    c->r[3] = a0; c->r[4] = a1; rt_call(c, 0x80152700u);
    u32 slot = c->r[3], r1 = save.r[1]; *c = save; c->r[1] = r1;
    arq_flush(c);
    c->r[3] = slot;   /* aramMgrToAramAsync returns the request slot; callers keep it to wait/read back later */
}

/* ------------------------------------------------------------------- DSP */
static u32 g_dsp_task, g_pending_init;
static u32 g_dsp_mail_size;
/* DSP mailbox.  Two kinds of DSP program are in use:
 *  - AX (most games): the host mixer (dsp_mix.c) runs its command lists; the AX library talks to it through
 *    DSPAddTask and 0xBABE-prefixed mails.
 *  - programs booted by the game's own copy of the DSP task code through the DSP ROM's mailbox handshake (JSystem /
 *    "Zelda" DAC microcode: Super Mario Sunshine, Luigi's Mansion, Mario Kart, Pikmin...).  Those mails go to the DSP
 *    high-level emulation in dsp_zelda.cpp (ported from Dolphin), which identifies the microcode by its hash and
 *    renders the audio it would produce into the game's output buffers.  An unknown microcode gets the boot handshake
 *    and every command acknowledged, so the game runs (silently). */
static int g_dsp_ax;          /* the AX path is in use */
static int g_dsp_booted;      /* the ROM path has been started (dsp_zelda.cpp) */
static u32 g_irq[32];         /* guest interrupt handlers (__OSSetInterruptHandler) */
void dsp_hle_boot(void); void dsp_hle_mail(u32 mail); int dsp_hle_has_mail(void); u32 dsp_hle_read_mail(void);
void dsp_hle_update(void); int dsp_hle_known(void); u32 dsp_hle_crc(void); void dsp_hle_push_mail(u32 mail, int irq);
u32 hle_int_get(void); void hle_int_set(u32 v);
/* The DSP interrupt (__OS_INTERRUPT_DSP_DSP, handler 7).  As on the console it is taken only while the game has interrupts
 * enabled, never inside itself: a request made while that is not possible waits for OSRestoreInterrupts /
 * OSEnableInterrupts or the next audio tick. */
static int g_dsp_irq_req, g_dsp_in_irq;
void dsp_hle_request_irq(void) { g_dsp_irq_req = 1; }
static void dsp_irq_deliver(Ctx* c) {
    if (!g_dsp_irq_req || g_dsp_in_irq || !g_irq[7] || !hle_int_get()) return;
    g_dsp_in_irq = 1;
    for (int n = 0; g_dsp_irq_req && n < 64; n++) {
        g_dsp_irq_req = 0; hle_int_set(0);
        hle_call_guest(c, g_irq[7], 7, LD32(0x800000D4u), 0, 0);
        hle_int_set(1);
    }
    g_dsp_in_irq = 0;
}
static void dsp_raise(Ctx* c) { dsp_hle_request_irq(); dsp_irq_deliver(c); }
HLE(__OSSetInterruptHandler) { u32 i = ARG(0) & 31, old = g_irq[i]; g_irq[i] = ARG(1); RET(old); }
HLE(__OSGetInterruptHandler) { RET(g_irq[ARG(0) & 31]); }
u32 hle_irq_handler(int n) { return g_irq[n & 31]; }   /* T99z69: hle/gbplayer.c */
int hle_pe_handlers_set(void) { return g_irq[19] != 0 || g_irq[18] != 0; }   /* the game's own GX library registered its PE interrupt handlers */
/* PE interrupts (__OS_INTERRUPT_PI_PE_TOKEN 18, __OS_INTERRUPT_PI_PE_FINISH 19) for games that run their own GX library:
 * see runtime/hw.c.  Delivered like the other device callbacks, at the next safe point. */
void hle_defer_irq(u32 fn, u32 irq, u32 ctx);   /* thread.c: delivered once a little (virtual) time has passed */
extern u32 g_gx_sync_cb; void hle_gx_token_reached(u32 token);   /* T96: hle/extra.c */
void hle_pe_interrupt(int finish, u32 token) {
    (void)token; u32 h = g_irq[finish ? 19 : 18];
    { static int t = -1; static unsigned n; if (t < 0) t = getenv("GC2PC_PETRACE") != 0; if (t && n++ < 60) fprintf(stderr, "[pe] %s token %04x handler %08x\n", finish ? "draw done" : "token", token, h); }
    if (h) hle_defer_irq(h, finish ? 19u : 18u, LD32(0x800000D4u));
    else if (!finish && g_gx_sync_cb) hle_gx_token_reached(token);   /* T96: the host GX library's token callback (runtime/hw.c pe_irq_on) */
}
int hle_host_sync_cb_set(void) { return g_gx_sync_cb != 0; }
/* CP interrupt (__OS_INTERRUPT_PI_CP 17): the CP breakpoint of a game that runs its own GX library, see runtime/hw.c */
void hle_cp_interrupt(void) {
    u32 h = g_irq[17];
    { static int t = -1; static unsigned n; if (t < 0) t = getenv("GC2PC_PETRACE") != 0; if (t && n++ < 60) fprintf(stderr, "[pe] CP breakpoint handler %08x\n", h); }
    if (h) hle_defer_irq(h, 17u, LD32(0x800000D4u));
}
/* DSPInit is not replaced: the game's own copy registers its DSP interrupt handler, which the Zelda/JAudio path needs */
HLE(DSPHalt) {} HLE(DSPReset) {} HLE(DSPGetDMAStatus) { RET(0); } HLE(DSPCheckMailToDSP) { RET(0); }
/* The microcode is identified like Dolphin does it, by a hash of the IRAM image the task uploads (DSPTask: iram_mmem_addr
 * +0x0c, iram_length +0x10); the AX path uses it to pick the PB layout and mixer-control meaning of that AX version. */
static u32 g_ax_crc;
static u32 iram_hash(u32 addr, u32 len) {
    u32 crc = 0; if (len > 0x10000) len = 0x10000;
    for (u32 i = 0; i < len; i++) { crc ^= LD8(addr + i); crc = (crc << 3) | (crc >> 29); }
    return crc;
}
HLE(DSPAddTask) {
    u32 t = ARG(0), crc = iram_hash(LD32(t + 0x0c), LD32(t + 0x10));
    if (crc != 0x65d6cc6fu) {   /* not the memory-card unlock program */
        g_dsp_ax = 1; g_dsp_task = t; g_pending_init = LD32(t + 0x28);
        if (crc != g_ax_crc) fprintf(stderr, "[dsp] AX microcode %08x (task %08x)\n", crc, t);
        g_ax_crc = crc;
    }
    RET(t);
}
/* T99z69 gc2pc_dspcancel: DSPCancelTask ends the task the way the console's DSP interrupt handler does: the task is marked
 * done (state 3) and its done callback (task +0x30) runs from the interrupt queue with the task as its argument.  AX's
 * AXQuit cancels its task and sleeps until that callback wakes it; the empty handler left the thread asleep for good
 * (SpongeBob: Lights, Camera, Pants! froze right after boot in __AXOutQuit).  GC2PC_NO_DSPCANCEL=1: nothing happens (old). */
HLE(DSPCancelTask) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_DSPCANCEL") != NULL;
    const u32 t = ARG(0);
    if (off || !t) return;
    const u32 done = LD32(t + 0x30);
    ST32(t + 0x00, 3u);   /* DSP_TASK_STATE_DONE */
    if (t == g_dsp_task) { g_dsp_task = 0; g_pending_init = 0; }   /* its resume callback is no longer called */
    { static unsigned n; if (n++ < 4) fprintf(stderr, "[dsp] T99z69: DSP task %08x cancelled: marked done, done callback %08x queued\n", t, done); }
    if (done) hle_queue_callback(done, t, 0);
}
HLE(DSPCheckMailFromDSP) {
    if (!g_dsp_ax && !g_dsp_booted) { g_dsp_booted = 1; dsp_hle_boot(); }   /* DSP ROM: ready for a microcode */
    RET(g_dsp_ax ? 0 : (dsp_hle_has_mail() ? 1 : 0));
}
HLE(DSPReadMailFromDSP) {
    if (g_dsp_ax) { RET(0); return; }
    RET(dsp_hle_read_mail());
    dsp_irq_deliver(c);
}
/* T99z74 gc2pc_menujingle (GameCube Menu only).  The boot ROM's sound driver (JAudio, "Jac/thread/DSPSync") times each of its
 * DSP frames with OSGetTick and, when one frame seems to take 1/1.1 of the pause before the block or longer, takes it as an
 * overloaded DSP and stops sounds (the opening jingle; boot ROM code: fdivs f1,f2,f1 / fcmpo f1,f0 / bge / li r3,0x7e / bl,
 * with f0 = 1.1 from the small-data area).  Here the DSP is rendered on the PC and is never overloaded: what that check
 * measures is when the menu's sound thread got to run (renderer hitches, blocks arriving together), so the jingle was cut
 * at random.  In launcher mode the check's 1.1 is set to 0 once the sound driver has started its DSP, so it never fires.
 * Found by its code, not by address; nothing is changed unless the code appears exactly once, the constant is 1.1 and no
 * other code reads it.  Games are not touched.  GC2PC_NO_MENUJINGLE=1: off. */
int hle_launcher_mode(void);
static void menu_jingle_check_off(Ctx* c) {
    static int done; if (done) return; done = 1;
    if (!hle_launcher_mode() || getenv("GC2PC_NO_MENUJINGLE")) return;
    const u32 lo = 0x81300000u, hi = 0x81700000u;   /* the boot ROM's program */
    u32 found = 0, at = 0, ld = 0;
    for (u32 a = lo + 64; a + 20 <= hi; a += 4) {
        if (LD32(a) != 0xec220824u || LD32(a + 4) != 0xfc010040u || LD32(a + 8) != 0x4080000cu) continue;   /* fdivs, fcmpo f1,f0, bge +12 */
        if ((LD32(a + 12) & 0xffff0000u) != 0x38600000u || (LD32(a + 16) >> 26) != 18) continue;                /* li r3,n ; bl */
        for (u32 b = a - 4; b >= a - 64; b -= 4) { const u32 w = LD32(b); if ((w & 0xffff0000u) == 0xc0020000u) { ld = w; break; } }   /* lfs f0,d(r2) */
        found++; at = a;
    }
    if (found != 1 || !ld) { fprintf(stderr, "[audio] T99z74: menu sound check not found (%u matches): left as it is\n", found); return; }
    const u32 k = c->r[2] + (u32)(s32)(s16)(ld & 0xffff);
    u32 uses = 0;
    for (u32 a = lo; a + 4 <= hi; a += 4) {
        const u32 w = LD32(a), op = w >> 26;
        if ((op == 48 || op == 49 || op == 50 || op == 51 || op == 32) && ((w >> 16) & 31) == 2 && (w & 0xffff) == (ld & 0xffff)) uses++;
    }
    if (LD32(k) != 0x3f8ccccdu || uses != 1) { fprintf(stderr, "[audio] T99z74: menu sound check at %08x: constant %08x read %u times: left as it is\n", at, LD32(k), uses); return; }
    ST32(k, 0);
    fprintf(stderr, "[audio] T99z74: the menu's DSP-load check (%08x) is off: the DSP here is never overloaded, and its timing only saw when the sound thread ran (opening jingle)\n", at);
}
static s16 g_out[320];
static s16 g_have_frame; 
HLE(DSPSendMailToDSP) {
    u32 mail = ARG(0);
    if ((mail & 0xffff0000u) == 0xbabe0000u) { g_dsp_ax = 1; g_dsp_mail_size = mail & 0xffff; return; }
    if (!g_dsp_ax) {   /* a game-booted microcode (see above) */
        if (!g_dsp_booted) { g_dsp_booted = 1; dsp_hle_boot(); }
        menu_jingle_check_off(c);   /* T99z74: launcher mode only */
        u32 before = dsp_hle_crc();
        dsp_hle_mail(mail);
        if (!dsp_hle_known()) {   /* unknown microcode: the boot handshake, then every command acknowledged */
            static int started; static unsigned n;
            if (!started || before != dsp_hle_crc()) { started = 1; dsp_hle_push_mail(0xDCD10000u, 1); }
            else { if (n++ < 4) fprintf(stderr, "[dsp] unknown microcode %08x: command %08x acknowledged (no audio)\n", dsp_hle_crc(), mail); dsp_hle_push_mail(0xF355FF00u, 1); }
        }
        dsp_irq_deliver(c);
        return;
    }
    /* the second mail is the command-list address: run the DSP program, then raise the "resume" interrupt */
    /* AX command list: Dolphin's AX HLE (dsp_ax.cpp); GC2PC_OLDMIX=1 selects the older mixer (dsp_mix.c) for comparison */
    static int oldmix = -1; if (oldmix < 0) oldmix = getenv("GC2PC_OLDMIX") != NULL;
    { extern unsigned long long gc2pc_now_ns(void); extern unsigned long long g_cs_dsp_ns; extern volatile int g_cs_where; const int w0 = g_cs_where; g_cs_where = 4; unsigned long long t0 = gc2pc_now_ns();   /* gc2pc_cpusplit */
    g_have_frame = oldmix ? dsp_run_list(mail, g_out) : dsp_ax_run_list(mail, g_dsp_mail_size, g_ax_crc, g_out);
      g_cs_dsp_ns += gc2pc_now_ns() - t0; g_cs_where = w0; }
    u32 res = g_dsp_task ? LD32(g_dsp_task + 0x2C) : 0;
    if (res) hle_call_guest(c, res, 0, 0, 0, 0);
}
/* callbacks that hardware would raise as interrupts, delivered when the game re-enables interrupts */
void hle_audio_pending(Ctx* c) {
    if (g_arq_pn) arq_flush(c);
    if (g_dsp_booted) { dsp_hle_update(); dsp_irq_deliver(c); }
    if (g_pending_init) { u32 f = g_pending_init; g_pending_init = 0; hle_call_guest(c, f, 0, 0, 0, 0); }
}

/* -------------------------------------------------------------------- AI */

/* ---------------------------------------------------------------- disc audio streaming (DTK)
 * Music and voices in some games (Crash Bandicoot: The Wrath of Cortex's /sfx/MUSIC/*.adp) are not mixed by the game at
 * all: it tells the drive to stream an ADPCM file (DVDPrepareStreamAsync) and the audio interface plays it alongside
 * the DSP output (AISetStreamPlayState).  Decoded here (the drive's 4-bit ADPCM, 32-byte blocks of 28 stereo samples
 * at 48 kHz) and mixed into the 32 kHz output.  The drive repeats the file until told to stop at its end. */
int dvdfs_read_abs(void* dst, u32 len, u32 off);
static u32 g_st_start, g_st_len, g_st_pos, g_st_stop_at_end, g_st_valid;
static int g_st_play, g_st_vol_l = 255, g_st_vol_r = 255, g_st_rate48 = 1;
static s32 g_st_h[4];
static s16 g_st_buf[28 * 2]; static int g_st_have, g_st_idx;
static double g_st_frac;
static s16 adp_sample(s32 bits, s32 q, s32* h1, s32* h2) {
    s32 hist = 0;
    switch (q >> 4) { case 1: hist = *h1 * 0x3c; break; case 2: hist = *h1 * 0x73 - *h2 * 0x34; break; case 3: hist = *h1 * 0x62 - *h2 * 0x37; break; default: break; }
    hist = (hist + 0x20) >> 6; if (hist > 0x1fffff) hist = 0x1fffff; if (hist < -0x200000) hist = -0x200000;
    s32 cur = ((((s16)(bits << 12)) >> (q & 0xf)) << 6) + hist;
    *h2 = *h1; *h1 = cur; cur >>= 6; if (cur > 0x7fff) cur = 0x7fff; if (cur < -0x8000) cur = -0x8000;
    return (s16)cur;
}
static int st_next_block(void) {   /* decode the next 32-byte block; 0 = the stream is over */
    if (!g_st_valid || !g_st_len) return 0;
    if (g_st_pos + 32 > g_st_len) { if (g_st_stop_at_end) { g_st_valid = 0; return 0; }   /* the drive stops; the AI play state is the game's (see st_mix) */ g_st_pos = 0; memset(g_st_h, 0, sizeof g_st_h); }
    static u8 cache[0x10000]; static u32 c_off = 0xffffffffu, c_len = 0;   /* read ahead 64 KB (opening the file per block is slow) */
    u32 at = g_st_start + g_st_pos;
    if (c_off == 0xffffffffu || at < c_off || at + 32 > c_off + c_len) {
        u32 n = g_st_len - g_st_pos; if (n > sizeof cache) n = sizeof cache;
        if (dvdfs_read_abs(cache, n, at) < 32) { g_st_valid = 0; c_off = 0xffffffffu; return 0; }
        c_off = at; c_len = n;
    }
    const u8* b = cache + (at - c_off);
    g_st_pos += 32;
    for (int i = 0; i < 28; i++) { g_st_buf[2 * i] = adp_sample(b[4 + i] & 15, b[0], &g_st_h[0], &g_st_h[1]); g_st_buf[2 * i + 1] = adp_sample(b[4 + i] >> 4, b[1], &g_st_h[2], &g_st_h[3]); }
    g_st_have = 28; g_st_idx = 0; return 1;
}
static void ais_tick(void);
/* T93: a 48 kHz stream (the usual setting; the console plays it at 48 kHz) has to be brought down to the 32 kHz output.  It was
 * done by taking the nearest stream sample, 1.5 stream samples per output sample, with no filter: everything between 16 and
 * 24 kHz folded back into the audible range (a harsh hiss on cymbals and voices) and the uneven sample holding added jitter
 * noise to the whole signal.  Now the stream goes through audio_rs.h's low-pass converter first.  GC2PC_OLD_STREAM48=1 restores
 * the old behaviour. */
static AudRs g_rs_st;
static int st_old48(void) { static int o = -1; if (o < 0) o = getenv("GC2PC_OLD_STREAM48") != NULL; return o; }
static int st_fetch(s16* l, s16* r) {   /* the next stream sample pair (counts it for the AI sample counter); 0 = the stream is over */
    if (g_st_idx >= g_st_have && !st_next_block()) return 0;
    *l = g_st_buf[2 * g_st_idx]; *r = g_st_buf[2 * g_st_idx + 1]; g_st_idx++; ais_tick(); return 1;
}
/* mix the stream into fr frames of 32 kHz output (L,R) */
static void st_mix(s16* out, int fr) {
    if (!g_st_play) return;
    const double step = g_st_rate48 ? 1.5 : 1.0;   /* stream samples per output sample */
    /* The audio interface keeps streaming (silence) and counting samples after the drive has stopped: games find the
     * end of a song through the sample-count trigger and only then queue the next part.  The count used to stop with
     * the data, so Super Monkey Ball's intro ended and its loop never started (r51). */
    if (!g_st_valid) { for (int i = 0; i < fr; i++) { g_st_frac += step; while (g_st_frac >= 1.0) { g_st_frac -= 1.0; ais_tick(); } } return; }
    if (g_st_rate48 && !st_old48()) {
        for (int i = 0; i < fr; i++) {
            s16 o[2]; int got = 0;
            while (!got) { s16 sl, sr; if (!st_fetch(&sl, &sr)) return; got = rs_push(&g_rs_st, sl, sr, 1.5, o); }
            s32 l = out[2 * i] + o[0] * g_st_vol_l / 255, r = out[2 * i + 1] + o[1] * g_st_vol_r / 255;
            out[2 * i] = (s16)(l > 32767 ? 32767 : l < -32768 ? -32768 : l); out[2 * i + 1] = (s16)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
        }
        return;
    }
    for (int i = 0; i < fr; i++) {
        if (g_st_idx >= g_st_have && !st_next_block()) return;
        s32 l = out[2 * i] + g_st_buf[2 * g_st_idx] * g_st_vol_l / 255, r = out[2 * i + 1] + g_st_buf[2 * g_st_idx + 1] * g_st_vol_r / 255;
        out[2 * i] = (s16)(l > 32767 ? 32767 : l < -32768 ? -32768 : l); out[2 * i + 1] = (s16)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
        g_st_frac += step; while (g_st_frac >= 1.0) { g_st_frac -= 1.0; g_st_idx++; ais_tick(); if (g_st_idx >= g_st_have && !st_next_block()) return; }
    }
}
static void st_prepare(u32 start, u32 len) {
    g_st_start = start; g_st_len = len & ~31u; g_st_pos = 0; g_st_valid = 1; g_st_stop_at_end = 0; g_st_have = g_st_idx = 0; g_st_frac = 0; memset(g_st_h, 0, sizeof g_st_h); rs_reset(&g_rs_st);
    if (hle_trace_on()) fprintf(stderr, "[audio] disc stream %08x + %x\n", start, len);
}
/* T99z58 gc2pc_streamdone: a stream request's command block reads "done" (DVD_STATE_END) at once, as the drive reports it.  The
 * PAL boot ROM 1.0 stops the stream before it boots a disc and waits for its block: it read busy forever ("Reading disc...").
 * GC2PC_NO_STREAMDONE=1: the block is left as it was. */
static void st_block_done(u32 b) { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_STREAMDONE") != NULL;
    if (!off && b >= 0x80000000u && b < 0x81800000u - 0x30u) { ST32(b + 0x0c, 0); ST32(b + 0x20, 0); } }
HLE(DVDPrepareStreamAsync) {   /* DVDFileInfo*, length (0 = to the end), offset, cb */
    u32 fi = ARG(0), flen = LD32(fi + 0x34), off = ARG(2), len = ARG(1) ? ARG(1) : (flen > off ? flen - off : 0);
    st_prepare(LD32(fi + 0x30) + off, len);
    if (ARG(3)) hle_queue_callback(ARG(3), 0, fi); RET(1);
}
HLE(DVDPrepareStreamAbsAsync) { st_prepare(ARG(2), ARG(1)); if (ARG(3)) hle_queue_callback(ARG(3), 0, ARG(0)); RET(1); }   /* block, length, offset, cb */
HLE(DVDCancelStreamAsync) { g_st_valid = 0; st_block_done(ARG(0)); if (ARG(1)) hle_queue_callback(ARG(1), 0, ARG(0)); RET(1); }
HLE(DVDCancelStream) { g_st_valid = 0; RET(0); }
HLE(DVDStopStreamAtEndAsync) { g_st_stop_at_end = 1; st_block_done(ARG(0)); if (ARG(1)) hle_queue_callback(ARG(1), 0, ARG(0)); RET(1); }
/* The drive reports stream addresses in 4-byte units (its audio status command returns the byte offset >> 2; the
 * length is in bytes).  Reported in bytes, Super Monkey Ball's stream callback saw the song four times further along
 * than it was and restarted it after a quarter of its length: the "very short music loop" (r51). */
/* The drive's audio status 0: 1 while it is streaming, 0 once the stream has stopped.  It always answered 0, and
 * Super Monkey Ball, which asks every second, took the song for finished and restarted it (r51). */
HLE(DVDGetStreamErrorStatusAsync) { if (ARG(1)) hle_queue_callback(ARG(1), (g_st_valid && g_st_play) ? 1u : 0u, ARG(0)); RET(1); }
HLE(DVDGetStreamStartAddrAsync) { if (ARG(1)) hle_queue_callback(ARG(1), g_st_valid ? g_st_start >> 2 : 0, ARG(0)); RET(1); }
HLE(DVDGetStreamLengthAsync) { if (ARG(1)) hle_queue_callback(ARG(1), g_st_valid ? g_st_len : 0, ARG(0)); RET(1); }
HLE(DVDGetStreamPlayAddrAsync) { if (ARG(1)) hle_queue_callback(ARG(1), g_st_valid ? (g_st_start + g_st_pos) >> 2 : 0, ARG(0)); RET(1); }
static int st_tr(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_STTRACE") != NULL; return t; }
HLE(AISetStreamPlayState) { if (ARG(0) && !g_st_play) rs_reset(&g_rs_st); g_st_play = ARG(0) != 0; if (st_tr()) fprintf(stderr, "[stream] AISetStreamPlayState(%u) lr=%08x valid=%u\n", ARG(0), c->lr, g_st_valid); }
HLE(AIGetStreamPlayState) { RET((u32)g_st_play); }
HLE(AISetStreamVolLeft) { g_st_vol_l = (int)(ARG(0) & 0xff); { static unsigned n; if (st_tr() && n++ < 40) fprintf(stderr, "[stream] vol L %u lr=%08x\n", ARG(0), c->lr); } } HLE(AISetStreamVolRight) { g_st_vol_r = (int)(ARG(0) & 0xff); }
HLE(AIGetStreamVolLeft) { RET((u32)g_st_vol_l); } HLE(AIGetStreamVolRight) { RET((u32)g_st_vol_r); }
HLE(AISetStreamSampleRate) { g_st_rate48 = ARG(0) != 0; }   /* AI_SAMPLERATE_48KHZ = 1 */
HLE(AIGetStreamSampleRate) { RET((u32)g_st_rate48); }
/* T77: the DSP / AI-DMA sample rate (AI_SAMPLERATE_32KHZ = 0, AI_SAMPLERATE_48KHZ = 1).  The stubs ignored the game's choice, so
 * a game that runs its mixer at 48 kHz (Dave Mirra Freestyle BMX 2: AISetDSPSampleRate(1) at start-up) had its music played
 * 1.5 times too slow through the 32 kHz output, and its movie player, which refuses a 48 kHz movie unless the rate reads 48 kHz,
 * closed every intro movie at once.  The output is always 32 kHz: DMA blocks of a 48 kHz game are resampled in hle_audio_poll. */
static int g_dsp_rate48;
HLE(AISetDSPSampleRate) { g_dsp_rate48 = ARG(0) != 0; static int said; if (!said++ || (said < 4 && g_dsp_rate48)) fprintf(stderr, "[audio] T77: DSP sample rate set to %s (lr=%08x)\n", g_dsp_rate48 ? "48 kHz" : "32 kHz", c->lr); }
HLE(AIGetDSPSampleRate) { RET((u32)g_dsp_rate48); }
/* resample fr stereo frames from 48 kHz to 32 kHz (linear, the position carries over between blocks); returns the new frame count */
static int rs48to32_old(s16* b, int fr) {
    static double pos; static s16 tmp[2 * 2048]; int n = 0; double p = pos;
    if (fr <= 0 || fr > 2048) return fr;
    while (p < fr && n < 2048) {
        int i0 = (int)p, i1 = i0 + 1 < fr ? i0 + 1 : i0; double f = p - i0;
        for (int ch = 0; ch < 2; ch++) tmp[2 * n + ch] = (s16)((1.0 - f) * b[2 * i0 + ch] + f * b[2 * i1 + ch]);
        n++; p += 1.5;
    }
    pos = p - fr; if (pos < 0) pos = 0;
    memcpy(b, tmp, (size_t)n * 4);
    return n;
}
/* T93: the same band-limited converter for the DMA blocks of a game that mixes at 48 kHz (was linear interpolation: no low-pass,
 * so 16-24 kHz folded into the audible range, and the linear interpolation also dulled the highs below 16 kHz).
 * GC2PC_OLD_RESAMPLE=1 restores the old behaviour. */
static AudRs g_rs_dma;
static int rs48to32(s16* b, int fr) {
    static int old = -1; static s16 tmp[2 * 2048];
    if (old < 0) { old = getenv("GC2PC_OLD_RESAMPLE") != NULL; rs_reset(&g_rs_dma); }
    if (old) return rs48to32_old(b, fr);
    if (fr <= 0 || fr > 2048) return fr;
    int n = 0;
    for (int i = 0; i < fr; i++) n += rs_push(&g_rs_dma, b[2 * i], b[2 * i + 1], 1.5, tmp + 2 * n);
    memcpy(b, tmp, (size_t)n * 4);
    return n;
}
/* The AI's stream sample counter: it counts the stream samples played; reaching the trigger raises the AIS interrupt
 * (the game's stream callback).  Games use it to find the end of a song or to fade it.  It used to be a constant. */
static u32 g_ais_count, g_ais_trigger, g_ais_cb;
static void ais_tick(void) {
    g_ais_count++;
    if (g_ais_cb && g_ais_trigger && g_ais_count == g_ais_trigger) hle_queue_callback(g_ais_cb, g_ais_count, 0);
}
HLE(AIGetStreamSampleCount) { RET(g_ais_count); }
HLE(AIResetStreamSampleCount) { g_ais_count = 0; }
HLE(AISetStreamTrigger) { g_ais_trigger = ARG(0); }
HLE(AIGetStreamTrigger) { RET(g_ais_trigger); }
HLE(AIRegisterStreamCallback) { u32 o = g_ais_cb; g_ais_cb = ARG(0); RET(o); }
static u32 g_ai_cb, g_dma_addr, g_dma_len, g_ai_run;
/* the buffer the game set with AIInitDMA (physical address, length): movie players (THPPlayer) mix their sound into the
 * buffer being played and look it up here.  A fixed 0x01000000 made them write audio over game memory at 0x81000000
 * (WarioWare / Godzilla / Strikers: a constant loud note after the intro movie, Strikers' textures broken). */
HLE(AIInit) { sdk_own_init_flag(c, hle_AIInit, "AIInit"); } HLE(AIGetDMALength) { RET(g_dma_len ? g_dma_len : 0x280); } HLE(AIGetDMAStartAddr) { RET(g_dma_addr); } 
HLE(AIRegisterDMACallback) { u32 o = g_ai_cb; g_ai_cb = ARG(0); RET(o); if (hle_trace_on()) fprintf(stderr, "[audio] AIRegisterDMACallback(%08x) old %08x lr=%08x\n", g_ai_cb, o, c->lr); }
HLE(AIInitDMA) { g_dma_addr = ARG(0) & 0x03ffffffu; g_dma_len = ARG(1);
    /* T81: the DSP's DMA registers hold what the SDK's AIInitDMA writes there, so the game's own (translated) accessors answer
     * correctly when they were not recognised: AIGetDMAStartAddr reads 0xCC005030/32, AIGetDMALength 0xCC005036 (in 32-byte
     * blocks).  Paper Mario TTYD checks AIGetDMALength() <= 0x280 in its sound set-up and stops for good otherwise. */
    ST16(0xcc005030u, (u16)((LD16(0xcc005030u) & ~0x03ffu) | ((ARG(0) >> 16) & 0x03ffu)));
    ST16(0xcc005032u, (u16)((LD16(0xcc005032u) & ~0xffe0u) | (ARG(0) & 0xffe0u)));
    ST16(0xcc005036u, (u16)((LD16(0xcc005036u) & 0x8000u) | ((ARG(1) >> 5) & 0x7fffu)));
    static int n; if (n++ < 6) fprintf(stderr, "[audio] AIInitDMA addr=%08x len=%x (last DSP dest=%08x)\n", ARG(0), ARG(1), g_dsp_last_dest); }
/* T99z89 gc2pc_aidmaflag (Zelda Collector's Edition: stuttering sound in Ocarina of Time and Majora's Mask).  AIStartDMA sets, and
 * AIStopDMA clears, the "DMA running" bit 15 of the AI DMA length register (0xCC00 5036), which the SDK's AIGetDMAEnableFlag reads.
 * Only g_ai_run was set here, so a game that reads the flag itself (it is not recognised by name in every game) always saw the DMA
 * stopped.  The N64 emulator then treated every sound buffer it made as the first: it started playing it at once over the buffer
 * still playing (6,870 AIStartDMA calls in a minute of the rig) instead of queueing it, so pieces were skipped and others played
 * twice.  GC2PC_NO_AIDMAFLAG=1: the bit is left alone as before. */
static int aidmaflag_on(void) { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_AIDMAFLAG") == NULL; return on; }
HLE(AIStartDMA) { g_ai_run = 1; if (aidmaflag_on()) ST16(0xcc005036u, (u16)(LD16(0xcc005036u) | 0x8000u)); if (hle_trace_on()) fprintf(stderr, "[audio] AIStartDMA cb=%08x\n", g_ai_cb); }
HLE(AIStopDMA) { g_ai_run = 0; if (aidmaflag_on()) ST16(0xcc005036u, (u16)(LD16(0xcc005036u) & 0x7fffu)); if (hle_trace_on()) fprintf(stderr, "[audio] AIStopDMA\n"); }

/* Virtual device clock (used when no host device reports its queue): frames produced vs elapsed time */
u64 rt_host_us(void);   /* runtime/rt.c */
unsigned hle_vi_retrace_count(void);   /* vi_dvd_pad.c: T99z9 glitch notes */
static u64 g_v_start, g_v_frames;
static int queued_frames(void) {
    int q = platform_audio_queued();
    if (q >= 0) return q;
    /* host time: the guest time base follows the game's own pace (a slow renderer stretched it, and the sound and the
     * streaming that the sound callback drives nearly stopped: Yu-Gi-Oh's loading with no audio device) */
    u64 now = rt_host_us();
    if (!g_v_start) g_v_start = now;
    u64 el = (now - g_v_start) * 32ull / 1000ull;   /* us -> frames @32k */
    return g_v_frames > el ? (int)(g_v_frames - el) : 0;
}
static THREAD_LOCAL int g_in_poll;   /* per host thread (a callback may switch threads or tasks) */
static u32 g_ticks; static u64 g_log_t;
/* T99z41 gc2pc_axgap: how many audio frames the game has mixed (0 while its audio DMA is not running); hle/thread.c */
unsigned hle_audio_frames_mixed(void) { return (g_ai_run && g_ai_cb) ? g_ticks + 1u : 0u; }
void hle_audio_poll(Ctx* c) {
    if (g_dsp_booted && !g_in_poll) { dsp_hle_update(); dsp_irq_deliver(c); }
    { static int dbg = -1; static unsigned np, nskip; static u64 last; if (dbg < 0) dbg = getenv("GC2PC_AUDIODBG") != NULL;
      if (dbg) { np++; if (!g_ai_run || !g_ai_cb || g_in_poll) nskip++; u64 t = ((u64)rt_mftb_hi() << 32) | rt_mftb_lo(); if (t - last > 40500000ull * 2) { last = t; fprintf(stderr, "[audiodbg] polls %u skipped %u (run %u cb %08x inpoll %d) ticks %u queued %d\n", np, nskip, g_ai_run, g_ai_cb, g_in_poll, g_ticks, queued_frames()); } } }
    if (!g_ai_run || !g_ai_cb || g_in_poll) return;
    { static int dbg = -1; static unsigned polls, dry; if (dbg < 0) dbg = getenv("GC2PC_AUDIODBG") != NULL;   /* underruns: output empty at a poll */
      if (dbg) { polls++; if (queued_frames() == 0 && g_ticks > 100) dry++; if (!(polls % 2000)) fprintf(stderr, "[audiodbg] %u polls, output ran dry at %u of them\n", polls, dry); } }
    g_in_poll = 1;
    /* T99z9 gc2pc_audioglitch: always-on notes for short audio glitches (NFL Blitz 2003: very brief, quiet breaks in menus and
     * loading screens that the summary lines did not show).  Three causes are told apart, each with the retrace count so the
     * moment can be matched to the picture: the speakers ran dry (nothing queued at a poll after sound had started), a block
     * the game had already handed over was played again (the game's mixer missed its turn), and samples at full scale in the
     * game's own mix (clipping).  First 20 of each, then a count every 2,000 blocks.  GC2PC_NO_AUDIOGLITCH=1: off. */
    static int ag = -1; if (ag < 0) ag = getenv("GC2PC_NO_AUDIOGLITCH") == NULL;
    static unsigned ag_dry, ag_rep, ag_clipblk; static u64 ag_lasthash; static u64 ag_lastpoll;
    if (ag && g_ticks > 200) {
        const u64 nowu = rt_host_us();
        if (queued_frames() == 0 && ag_dry++ < 20) fprintf(stderr, "[audio] T99z9: the speakers ran dry at retrace %u (%.0f ms since the last audio poll): a short break in the sound\n", hle_vi_retrace_count(), ag_lastpoll ? (double)(nowu - ag_lastpoll) / 1000.0 : 0.0);
        ag_lastpoll = nowu;
    }
    /* T99z66 gc2pc_aigap: the game sees its clock move between two audio blocks.  On the console the AI interrupt comes
     * every 17.5 ms (JAudio) or 5 ms (AX); here several blocks can be handed over within microseconds of the game's clock,
     * one even from a poll inside the game's sound thread while it was still working through the block before.  The
     * GameCube menu's sound driver times its 7 frames per block with OSGetTick and, when the gap before a block's first
     * frame is not 1.1 times the others, takes the CPU for overloaded and stops every sound: the opening jingle was cut
     * off whenever two blocks came together (always the case after a start-up hitch).  Now a block waits until the game's
     * clock has moved on 1/16 of a block since the last one (1.1 ms).  T99z67: only for long blocks (over 10 ms: JAudio's
     * 17.5 ms, the drivers that time their DSP frames), and never while less than a quarter block is waiting at the speakers.
     * AX games hand over 5 ms blocks and need 3-4 a frame; games that poll only a few times a frame could not get them with
     * the gap (Tony Hawk's Pro Skater 3, NFL Blitz 2003: the music stuttered and the game slowed): they get their blocks as
     * before T99z66 again.  GC2PC_NO_AIGAP=1: blocks as fast as the output wants them.
     * T99z73 gc2pc_aigapdsp: the opening jingle of the GameCube menu was still cut at start-up (the tester's PC: a 743 ms hitch
     * there).  The driver measures the gap from its last DSP frame of one block to the first of the next, not from one
     * hand-over to the next: blocks handed over 1.1 ms apart were still worked through back to back when the game's sound
     * thread ran later, and the quarter-block floor gave them out together whenever the speakers were low (always right
     * after start-up).  For a game whose DSP program is rendered here (the JAudio "Zelda" family: the menu, Sunshine,
     * Pikmin, Luigi's Mansion, Wind Waker...), a long block is now handed over only once the DSP has rendered the last
     * one's frames (80 samples each: 7 for a 17.5 ms block) and has then been idle for 1/16 block of the game's clock.
     * When those frames were not all rendered within 2 s of the game's clock (a game that stopped its sound; a renderer
     * hitch is shorter), the block is handed over anyway, as the console's interrupt would come.  No floor on this path: after a hitch the speakers can run dry for a moment instead.  AX games (5 ms
     * blocks) and every other case are exactly as in T99z67.  GC2PC_NO_AIGAPDSP=1: as T99z67.
     * T99z74: only in the GameCube Menu (launcher mode); games are exactly as in T99z67 again, so their sound pacing is
     * what the tester last tested.  The menu's own overload check is also turned off (gc2pc_menujingle, below DSPSendMailToDSP). */
    static int aigap = -1; if (aigap < 0) aigap = getenv("GC2PC_NO_AIGAP") == NULL;
    static int aigapdsp = -1; if (aigapdsp < 0) aigapdsp = getenv("GC2PC_NO_AIGAPDSP") == NULL;
    static u64 aigap_last; static int aigap_any;
    static unsigned dspgap_seen, dspgap_at_handover; static u64 dspgap_render_t; static unsigned dspgap_waits; static int dspgap_logged;
    int maxn = 12; static int selftest = -1;
    if (selftest < 0) selftest = getenv("TTYD_AUDIO_SELFTEST") != NULL;
    if (selftest) { maxn = 3000; }
    for (int n = 0; n < maxn && (selftest || queued_frames() < 2560); n++) {
        /* the buffer the hardware just finished playing goes to the host device */
        /* any DMA length: MusyX/AX games use 0x280 bytes (5 ms), JAudio ones 0x8c0 (17.5 ms) */
        static s16 buf[2 * 2048];
        u64 aigap_now = 0;
        if (aigap && !selftest) {
            const u32 rate = g_dsp_rate48 ? 48000u : 32000u, frames = g_dma_len / 4;
            if (frames * 100u > rate && aigapdsp && g_dsp_booted && dsp_hle_known() && hle_launcher_mode()) {   /* T99z73/T99z74: the DSP's own frames decide (menu only) */
                extern unsigned g_zelda_frames;
                const u64 blk = (u64)frames * 40500000ull / rate;
                const unsigned rendered = *(volatile unsigned*)&g_zelda_frames;
                aigap_now = ((u64)rt_mftb_hi() << 32) | rt_mftb_lo();
                if (rendered != dspgap_seen) { dspgap_seen = rendered; dspgap_render_t = aigap_now; }   /* still rendering: from now */
                const unsigned done = rendered - dspgap_at_handover, need = frames / 80u ? frames / 80u : 1u;   /* the DSP's frames are 80 samples */
                const u64 idle = aigap_now - dspgap_render_t;
                if (aigap_any && (done < need ? aigap_now - aigap_last < 81000000ull : idle < blk / 16)) { dspgap_waits++; break; }
                if (!dspgap_logged && dspgap_waits) { dspgap_logged = 1; fprintf(stderr, "[audio] T99z73: audio blocks wait until the DSP has finished the last one (the game times its DSP frames)\n"); }
                dspgap_at_handover = rendered;
            } else if (frames * 100u > rate && queued_frames() >= (int)(frames / 4)) {   /* T99z67: a block over 10 ms, and the speakers are not about to run dry */
                const u64 blk = (u64)frames * 40500000ull / rate;
                aigap_now = ((u64)rt_mftb_hi() << 32) | rt_mftb_lo();
                if (aigap_any && aigap_now - aigap_last < blk / 16) break;
            }
        }
        int fr = (int)(g_dma_len / 4); if (fr <= 0 || fr > 2048) { fr = 160; memset(buf, 0, sizeof buf); g_len_bad++; }
        /* the AI DMA buffer holds right, left pairs (as the DSP and the games' own mixers write it) */
        else for (int i = 0; i < fr; i++) { buf[2 * i] = (s16)LD16(g_dma_addr + (u32)i * 4 + 2); buf[2 * i + 1] = (s16)LD16(g_dma_addr + (u32)i * 4); }
        if (ag && g_ticks > 200 && fr > 0 && fr <= 2048) {
            u64 h = 1469598103934665603ull; int clip = 0;
            for (int i = 0; i < 2 * fr; i++) { h ^= (u16)buf[i]; h *= 1099511628211ull; if (buf[i] >= 32767 || buf[i] <= -32768) clip++; }
            int silent = 1; for (int i = 0; i < 2 * fr && silent; i++) if (buf[i] > 64 || buf[i] < -64) silent = 0;
            /* T99z35 gc2pc_dcrepeat: a block holding one constant value (Pokemon XD's quiet output sits at about -1850, its reverb
             * returning a steady offset) is silence too: it was counted as "the same block played twice" - 600 at each
             * menu change - though nothing audible repeats.  GC2PC_NO_DCREPEAT=1: counted as before. */
            { static int dcoff = -1; if (dcoff < 0) dcoff = getenv("GC2PC_NO_DCREPEAT") != NULL;
              if (!silent && !dcoff) { int flat = 1; for (int i = 2; i < 2 * fr && flat; i++) if (buf[i] != buf[i & 1]) flat = 0; if (flat) silent = 1; } }
            if (!silent && h == ag_lasthash && ag_rep++ < 20) fprintf(stderr, "[audio] T99z9: the same sound block was played twice at retrace %u (the game's mixer did not fill the next one in time)\n", hle_vi_retrace_count());
            /* T99z14 gc2pc_mixstall (Mario Golf: the music stops for good when gameplay starts; the same block repeats from then on):
             * when the game's mix has not changed for about 2 seconds of sound, where every guest thread is, once per run */
            { static unsigned run_; extern void hle_dump_guest_threads(FILE*);
              if (!silent && h == ag_lasthash) { if (++run_ == 400) { fprintf(stderr, "[audio] T99z14: the game's mix has not changed for about 2 s (retrace %u): where every thread is\n", hle_vi_retrace_count()); hle_dump_guest_threads(stderr); } }
              else if (run_ < 400) run_ = 0; }
            if (clip && ag_clipblk++ < 20) fprintf(stderr, "[audio] T99z9: %d samples at full scale in the game's own mix at retrace %u (clipping, as the console would also clip)\n", clip, hle_vi_retrace_count());
            ag_lasthash = h;
            if (!(g_ticks % 2000)) fprintf(stderr, "[audio] T99z9: so far: ran dry %u times, a block played twice %u times, blocks with clipping %u\n", ag_dry, ag_rep, ag_clipblk);
        }
        if (g_dsp_rate48) fr = rs48to32(buf, fr);
        for (int i = 0; i < 2 * fr; i++) { float a = fabsf((float)buf[i]) / 32768.f; if (a > g_push_peak) g_push_peak = a; }
        st_mix(buf, fr);
        { static FILE* wf; static int w = -1; if (w < 0) { const char* e = getenv("GC2PC_WAVDUMP"); w = e != NULL; if (e) wf = fopen(e, "wb"); }   /* diagnostics: raw s16 stereo 32 kHz of everything sent to the speakers */
          if (wf) fwrite(buf, 4, (size_t)fr, wf); }
        platform_audio_push(buf, fr); g_v_frames += (u64)fr;
        if (aigap_now) { aigap_last = aigap_now; aigap_any = 1; }
        hle_call_guest(c, g_ai_cb, 0, 0, 0, 0);       /* AI DMA-complete interrupt -> MusyX */
        /* On the console the DSP runs alongside: between two AI interrupts (17.5 ms for JAudio's 0x8c0-byte blocks) it
         * renders the frames the callback just asked for, and its "done" interrupt lets the game prepare the next
         * block.  Several blocks are pushed per poll here, so without letting the DSP work between them the game found
         * the DSP still busy at its next callback, skipped a block, and the same buffer played again and again (Animal
         * Crossing's buzzing, then full-scale noise once its mixer state had drifted). */
        if (g_dsp_booted) { dsp_hle_update(); dsp_irq_deliver(c); }
        g_ticks++;
        { static int t = -1; if (t < 0) t = getenv("GC2PC_AITRACE") != NULL; extern unsigned g_zelda_frames, g_zelda_voices, g_zelda_peak, g_zelda_vol; static unsigned lastz, lastv;
          if (t && g_ticks < 3000) { fprintf(stderr, "[ai] tick %u dma %08x len %x dspframes +%u voices +%u dsppeak %u vol %x first %d,%d\n", g_ticks, g_dma_addr, g_dma_len, g_zelda_frames - lastz, g_zelda_voices - lastv, g_zelda_peak, g_zelda_vol, buf[0], buf[1]); lastz = g_zelda_frames; lastv = g_zelda_voices; g_zelda_peak = 0; } }
        if (!(g_ticks % 400) && hle_trace_on()) fprintf(stderr, "[audio] ticks=%u voices=%u peak=%.3f pushed_peak=%.3f len_mismatch=%u queued=%d\n", g_ticks, g_dsp_voices_last, g_dsp_peak, g_push_peak, g_len_bad, queued_frames()), g_push_peak = 0;
        /* Stop once ~40 ms (and at least two blocks) are queued.  r43 stopped after one block so the game's sound thread
         * ran between "interrupts", but with 5 ms AX blocks one block is less than the gap between polls: the speakers
         * ran dry between polls and many games stuttered or "flapped" (Crash, Sonic Heroes, Simpsons, Burnout).  In
         * steady state each poll only tops up what was played since the last one, so the game still gets its turn
         * between blocks; the DSP update above keeps each block's rendering in order. */
        if (!selftest) { static int one = -1; if (one < 0) one = getenv("GC2PC_AUDIO_ONEBLOCK") != NULL;   /* diagnostics: the r43 policy */
            int blk = (int)(g_dma_len / 4), want = 1280; if (want < 2 * blk) want = 2 * blk; if (one) want = blk;
            if (queued_frames() >= want) break; }
    }
    g_in_poll = 0;
}
unsigned hle_audio_ticks(void) { return g_ticks; }

/* T99z17 gc2pc_programs: interrupt handlers, audio callbacks, DSP task and ARAM allocations of the old program are dropped */
void hle_audio_prog_reset(void) {
    memset(g_irq, 0, sizeof g_irq); g_ais_cb = 0; g_ai_cb = 0; g_dma_addr = 0; g_dma_len = 0; g_ai_run = 0; if (aidmaflag_on()) ST16(0xcc005036u, (u16)(LD16(0xcc005036u) & 0x7fffu));   /* T99z89 */
    g_dsp_task = 0; g_pending_init = 0; g_dsp_ax = 0; g_dsp_irq_req = 0; g_dsp_in_irq = 0; g_dsp_booted = 0; g_ax_crc = 0;   /* the DSP comes out of reset into its ROM again */
    g_ar_top = 0x4000; g_ar_nblk = 0; g_arq_pn = 0; g_st_play = 0;
}
