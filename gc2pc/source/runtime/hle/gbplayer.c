/* T99z69 gc2pc_gbplayer: a virtual Game Boy Player add-on.
 *
 * The Game Boy Player plugs into the GameCube's Hi-Speed Port.  To the GameCube it appears as expansion ARAM: software reaches
 * it with the ARAM DMA registers (0xCC005020..0xCC00502A) at addresses past the console's own 16 MB of ARAM, after setting the
 * expansion bits of the ARAM size register (0xCC005012), and the add-on raises the Hi-Speed Port interrupt (OS interrupt 26).
 * Each add-on register is a 32-byte block at its own expansion offset, with the value in the block's last bytes; bigger reads
 * fetch picture lines (offset 0) and sound (offset 0x800000).
 *
 * The register map and the meaning of each register were worked out from the Game Boy Player Start-Up Disc's own driver code
 * (no public documentation exists; see findings/Test_195_findings.md).  The Game Boy Advance itself is not part of this file.
 *
 * T99z72: the Game Boy inside is the cartridge the GameCube Menu put in the Player (GC2PC_GBA_CART = its folder in gc2pc\GBA,
 * GC2PC_GBA_BIOS = the player's own GBA BIOS file), converted ahead of time into gba.dll in that folder (see gba_api.h): its
 * picture, sound and battery save go through the add-on's streams.  No cartridge, or one not converted yet: the test picture.
 * GC2PC_NO_GBACONV=1: always the test picture and tone.
 *
 * GC2PC_NO_GBPLAYER=1: no add-on (expansion addresses behave as before: they wrap into the 16 MB of ARAM).
 * GC2PC_GBPTRACE=1: log every access. */
#include "hle.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GBP_BASE 0x01000000u   /* expansion ARAM starts after the console's 16 MB */

int hle_gbp_on(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_GBPLAYER") == NULL; return t; }
static int gbp_trace(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_GBPTRACE") != NULL; return t; }

u32 rt_mftb_hi(void); u32 rt_mftb_lo(void);

u32 hle_irq_handler(int n);                          /* audio.c: the game's handler for OS interrupt n */
void hle_defer_irq(u32 fn, u32 irq, u32 ctx);        /* thread.c */
static u64 gbp_now(void) { return ((u64)rt_mftb_hi() << 32) | rt_mftb_lo(); }   /* guest timebase, 40.5 MHz */
#define TB_US 40.5
#define EV_PICTURE 0x0100u   /* 4 picture lines ready (driver callback 5) */
#define EV_SOUND   0x0400u   /* a sound block ready (driver callback 4; with 0x0100 also set it reads synchronously) */

static struct {
    u8  hs;        /* last handshake byte written to offset 0 */
    u8  r4, r5;    /* 8-bit registers at +0x400000 / +0x500000 */
    u32 r9;        /* 32-bit register at +0x900000 */
    u16 rc, rd;    /* 16-bit registers at +0xC00000 (event acknowledge) / +0xD00000 (event mask / status) */
    u16 events;    /* pending event bits, read through +0xD00000 (cleared by that read) */
    unsigned nlog;
    int running;   /* the Game Boy is out of reset and the picture/sound streams run */
    u64 next_pic, next_snd, raised;   /* raised: when the pending events' interrupt was last queued */
    unsigned strip, frame, snd_n;   /* next 4-line strip (0..39), frames sent, sound blocks sent */
    unsigned snd_due, pic_due;      /* sound blocks / picture strips due but not read yet */
    int held;                       /* the disc holds the add-on's interrupt (D write with 0x8000) until it releases it (D = 0) */
    int dma_done;                   /* a picture/sound transfer finished: its ARAM DMA interrupt is owed */
    u32 tone;                       /* test tone phase */
} g_gbp;
static unsigned g_dbg_poll, g_dbg_raise, g_dbg_dread, g_dbg_skip_irq, g_dbg_skip_held;   /* counters (unused in normal builds) */

/* T99z72: the converted Game Boy Advance game (gbalib.c) */
void gbalib_start(void);
void gbalib_stop(void);
int gbalib_strip(unsigned y0, unsigned short out[960]);
int gbalib_sound(unsigned keys, unsigned long long now_us, unsigned lv[8][2]);

/* Control register 4 (written by the disc, read back by it before it changes bits): 0x10 = Game Boy held in reset,
 * 0x04 = enable, 0x08 = streams on (the driver sets it when it enters its running mode). */
/* T99z85 gc2pc_gbpakmenu: the Player's own menu (Z) > Change Game Pak stops the Game Boy (the Player then asks for the new
 * cartridge).  A Game Boy that stops after it has run for more than 3 seconds is taken as that: the GameCube Menu opens on its
 * Game Boy list (platform_aurora.cpp), where choosing a game starts the Player again with it.  GC2PC_NO_GBPAKMENU=1: off. */
static u64 g_gbp_run_since; static int g_gbp_pak_change;
int hle_gbp_change_pak(void) { const int v = g_gbp_pak_change; g_gbp_pak_change = 0; return v; }
static void gbp_ctl(void) {
    const int run = (g_gbp.r4 & 0x10u) == 0 && (g_gbp.r4 & 0x08u) != 0;
    if (!run && g_gbp.running && g_gbp_run_since && gbp_now() - g_gbp_run_since > (u64)(TB_US * 3000000.0) && getenv("GC2PC_NO_GBPAKMENU") == NULL && getenv("GC2PC_GBA_CART")) {
        g_gbp_pak_change = 1; fprintf(stderr, "[gbp] T99z85: the Game Boy was stopped after it ran (Change Game Pak): to the GameCube Menu's Game Boy list\n"); }
    if (run && !g_gbp.running) g_gbp_run_since = gbp_now();
    if (run && !g_gbp.running) { g_gbp.running = 1; g_gbp.strip = 0; g_gbp.next_pic = g_gbp.next_snd = gbp_now(); g_gbp.pic_due = g_gbp.snd_due = 0;
        fprintf(stderr, "[gbp] T99z69: Game Boy started (control %02x): picture and sound streams on\n", g_gbp.r4); gbalib_start(); }
    else if (!run && g_gbp.running) { g_gbp.running = 0; fprintf(stderr, "[gbp] T99z69: Game Boy stopped (control %02x)\n", g_gbp.r4); gbalib_stop(); }
}
/* Events and the interrupt.  The disc's interrupt handler first writes D = 0x8000 (hold: no new interrupt), reads the events,
 * writes them back (acknowledge), runs the stream callbacks, and writes D = 0 (release) at the end -- or, when a callback
 * started a picture/sound transfer, the ARAM DMA interrupt handler writes D = 0 once the transfer is done.  Each event moves
 * one 4-line strip or one sound block, so the streams need ~4400 interrupts a second: more than the host's event polls
 * offer.  So at each poll the add-on runs its interrupts back to back, as the hardware would have over that time: the
 * add-on interrupt, then the ARAM DMA interrupt of the transfer it started, until no strip or block is due or the disc
 * keeps the interrupt held. */
void hle_gbp_dma_done(void) { g_gbp.dma_done = 1; }
static void gbp_update(void) {
    if (g_gbp.pic_due) g_gbp.events |= EV_PICTURE;
    if (g_gbp.snd_due) g_gbp.events |= EV_SOUND;
}
/* Called at each scheduler event poll: raises the stream events that are due. */
/* T99z100 gc2pc_gbpswitch (GC2PC_NO_GBPSWITCH=1: off): "it boots, says the Game Boy Player is not attached, then crashes"
 * (OSPanic TGbpSystem.cpp:575 Exit by DVD_FATAL_ERROR, a second after the Game Boy started).  Since T99z91 the scheduler also
 * polls events when a thread blocks and another one takes over (gc2pc_switchpoll); the Player's stream interrupts then ran
 * inside a thread's switch, in the middle of the disc's own driver work, and the disc took the add-on as gone and stopped it.
 * The streams now run only from the other polls (as before T99z91); the switch-time poll still delivers everything else. */
int g_gbp_switchpoll;
void hle_gbp_poll(Ctx* c) {
    if (!g_gbp.running) return;
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_GBPSWITCH") != NULL; if (g_gbp_switchpoll && !off) return; }
    const u64 now = gbp_now();
    /* sound: 4096 blocks a second (each = 8 periods of the Game Boy's 32768 Hz sound output per channel) */
    const u64 pic = (u64)(TB_US * 1000000.0 / 59.7275 / 40.0), snd = (u64)(TB_US * 1000000.0 / 4096.0);
    if (now > g_gbp.next_pic + 40 * pic) g_gbp.next_pic = now - 40 * pic;   /* far behind (a pause): drop the backlog */
    while (now >= g_gbp.next_pic) { g_gbp.next_pic += pic; if (g_gbp.pic_due < 40u) g_gbp.pic_due++; }
    if (now > g_gbp.next_snd + 128 * snd) g_gbp.next_snd = now - 128 * snd;   /* far behind (a pause): drop the backlog */
    while (now >= g_gbp.next_snd) { g_gbp.next_snd += snd; if (g_gbp.snd_due < 128u) g_gbp.snd_due++; }
    gbp_update();
    static int busy; if (busy) return;   /* not again from inside the disc's handlers */
    { extern int hle_in_irq(void);   /* not inside another interrupt handler (the game's alarms are run at this same point) */
      if (hle_in_irq()) { g_dbg_skip_irq++; return; } }
    if (g_gbp.held) g_dbg_skip_held++;
    busy = 1;
    const u32 h26 = hle_irq_handler(26), h6 = hle_irq_handler(6);   /* __OS_INTERRUPT_PI_HSP, __OS_INTERRUPT_DSP_ARAM */
    for (int k = 0; k < 256 && h26 && g_gbp.events && !g_gbp.held; k++) {
        g_dbg_raise++;
        g_gbp.dma_done = 0;
        hle_call_guest(c, h26, 26u, LD32(0x800000D4u), 0, 0);
        if (g_gbp.dma_done && h6) { g_gbp.dma_done = 0; hle_call_guest(c, h6, 6u, LD32(0x800000D4u), 0, 0); }
        gbp_update();
    }
    if (g_gbp.held && g_gbp.dma_done && h6) { g_gbp.dma_done = 0; hle_call_guest(c, h6, 6u, LD32(0x800000D4u), 0, 0); }   /* a transfer started elsewhere */
    busy = 0;
}
/* A test picture until the Game Boy itself exists: colour bars with a bar that moves one line per frame.
 * Each pixel is sent as two 16-bit words with one byte in each (the disc puts them back together; 15-bit RGB). */
static u16 gbp_test_pixel(unsigned x, unsigned y) {
    static const u16 bars[8] = { 0x7fff, 0x7fe0, 0x03ff, 0x03e0, 0x7c1f, 0x7c00, 0x001f, 0x0000 };
    if (y == (g_gbp.frame % 160u)) return 0x7fff;
    return bars[(x * 8u) / 240u];
}

/* Sound.  The Game Boy Advance makes sound as a pulse-width signal (one pulse per sample, 32768 samples a second at its usual
 * 9-bit setting, wider pulse = higher level) on its two speaker pins; the add-on samples each pin once per Game Boy clock
 * (16.78 MHz: 512 bits per pulse period) and sends the bits, and the disc filters them back into sound (its decoder takes
 * 64 bytes per output sample: 8192 bytes -> 128 samples).  A 4096-byte block is 1024 words with one byte in the low byte of
 * each: even words = left pin, odd words = right pin; bytes in time order, the earliest bit in bit 7.  So a block holds 512
 * bytes per pin = 8 pulse periods, and 4096 blocks make a second.  gbp_sample() gives a level 0..512 (256 = silence). */
static unsigned gbp_sample(int ch) {   /* test tone until the Game Boy exists: 440 Hz, quiet, left only */
    static const signed char sine[32] = { 0, 12, 24, 35, 45, 53, 59, 62, 64, 62, 59, 53, 45, 35, 24, 12,
                                          0,-12,-24,-35,-45,-53,-59,-62,-64,-62,-59,-53,-45,-35,-24,-12 };
    if (ch) return 256u;
    g_gbp.tone += (u32)(440.0 * 4294967296.0 / 32768.0);
    return (unsigned)(256 + 2 * sine[g_gbp.tone >> 27]);
}
static void gbp_sound_block(u32 mm, u32 n) {
    u8 pin[2][512];
    unsigned lv[8][2]; const int gb = gbalib_sound(g_gbp.rc & 0x3ffu, (unsigned long long)((double)gbp_now() / TB_US), lv);   /* T99z72: the converted game's sound */
    for (int p = 0; p < 8; p++) for (int ch = 0; ch < 2; ch++) {
        const unsigned w = gb ? lv[p][ch] : gbp_sample(ch);   /* the pulse is high for the first w of the period's 512 bits */
        for (int b = 0; b < 64; b++) { const int hi = (int)w - b * 8;
            pin[ch][p * 64 + b] = hi >= 8 ? 0xffu : hi <= 0 ? 0x00u : (u8)(0xffu << (8 - hi)); }
    }
    for (u32 i = 0; i < n / 4u; i++) ST32(0x80000000u | (mm + i * 4u), i < 1024u ? pin[i & 1u][(i >> 1) & 511u] : 0u);
}

static void gbp_log(const char* what, u32 off, u32 n, const u8* blk) {
    if (!gbp_trace() && g_gbp.nlog >= 40) return;
    g_gbp.nlog++;
    fprintf(stderr, "[gbp] T99z69: %s +%06x len %x", what, off, n);
    if (blk) fprintf(stderr, " | %02x %02x %02x %02x", blk[28], blk[29], blk[30], blk[31]);
    fputc('\n', stderr);
}

/* A DMA between main RAM (mm) and the add-on (off = expansion offset).  Returns 1 when the add-on took it. */
int hle_gbp_dma(u32 off, u32 mm, u32 n, int toMain) {
    if (!hle_gbp_on()) return 0;
    u8 blk[32]; const u32 reg = off & 0x00f00000u;
    if (!toMain) {   /* a write: the register value is in the last bytes of the (first) 32-byte block */
        for (u32 i = 0; i < 32; i++) blk[i] = LD8(0x80000000u | (mm + i));
        gbp_log("write", off, n, blk);
        switch (reg) {
        case 0x000000: g_gbp.hs = blk[31]; break;
        case 0x400000: g_gbp.r4 = blk[31]; gbp_ctl(); break;
        case 0x500000: g_gbp.r5 = blk[31]; break;
        case 0x900000: g_gbp.r9 = ((u32)blk[28] << 24) | ((u32)blk[29] << 16) | ((u32)blk[30] << 8) | blk[31]; break;
        case 0xc00000: g_gbp.rc = (u16)((blk[30] << 8) | blk[31]); break;
        case 0xd00000: g_gbp.rd = (u16)((blk[30] << 8) | blk[31]);
            if (g_gbp.rd & 0x8000u) g_gbp.held = 1;                                 /* hold (the handler took the interrupt) */
            else if (g_gbp.rd & 0x0fffu) g_gbp.events &= (u16)~g_gbp.rd;           /* acknowledge these events */
            else g_gbp.held = 0;                                                    /* release */
            break;
        default: break;
        }
        return 1;
    }
    if (reg == 0x100000 && n >= 3840) {   /* the next 4 picture lines */
        const unsigned y0 = g_gbp.strip * 4u;
        unsigned short gbl[960]; const int gb = gbalib_strip(y0, gbl);   /* T99z72: the converted game's picture */
        for (unsigned i = 0; i < 960; i++) { const u16 px = gb ? gbl[i] : gbp_test_pixel(i % 240u, y0 + i / 240u);
            ST16(0x80000000u | (mm + i * 4u), (px >> 8) | ((i == 0 && y0 == 0) ? 0x80u : 0)); ST16(0x80000000u | (mm + i * 4u + 2u), px & 0xffu); }
        /* bit 0x80 of the first word (the unused top bit of a 15-bit colour) marks the first strip of a frame */
        if (++g_gbp.strip >= 40) { g_gbp.strip = 0; g_gbp.frame++; }
        if (g_gbp.pic_due) g_gbp.pic_due--;
        { static unsigned np; if (gbp_trace() && np++ < 200) fprintf(stderr, "[gbp] T99z69: picture lines %u-%u\n", y0, y0 + 3); }
        return 1;
    }
    if (reg == 0x800000 && n >= 32) {     /* a sound block */
        gbp_sound_block(mm, n);
        g_gbp.snd_n++;
        if (g_gbp.snd_due) g_gbp.snd_due--;
        { static unsigned ns; if (gbp_trace() && ns++ < 100) fprintf(stderr, "[gbp] T99z69: sound block %x bytes (%u due)\n", n, g_gbp.snd_due); }
        return 1;
    }
    memset(blk, 0, sizeof blk);
    switch (reg) {
    case 0x000000: if (n == 32) memset(blk, (u8)~g_gbp.hs, 32); break;   /* handshake: the add-on answers with the inverse */
    case 0x400000: blk[31] = g_gbp.r4; break;
    case 0x500000: blk[31] = g_gbp.r5; break;
    /* reads of the wider registers put one byte in every other position: 0x19, 0x1b, 0x1d, 0x1f (writes use 0x1c-0x1f) */
    case 0x900000: blk[25] = (u8)(g_gbp.r9 >> 24); blk[27] = (u8)(g_gbp.r9 >> 16); blk[29] = (u8)(g_gbp.r9 >> 8); blk[31] = (u8)g_gbp.r9; break;
    case 0xd00000: g_dbg_dread++; blk[29] = (u8)(g_gbp.events >> 8); blk[31] = (u8)g_gbp.events; break;
    default: break;
    }
    for (u32 i = 0; i < n; i++) ST8(0x80000000u | (mm + i), i < 32 ? blk[i] : 0);
    gbp_log("read ", off, n, blk);
    return 1;
}
