/* gc2pc Game Boy Advance core (T99z72 gc2pc_gba): the hardware model shared by the convert-time discovery interpreter and the
 * translated (recompiled) game code.  ARM7TDMI state, memory map, I/O, picture (PPU), timers, DMA, interrupts, saves.
 * The game's code itself is never interpreted at play time: tools/gba translates it to C at convert time. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;

enum { GBA_W = 240, GBA_H = 160, GBA_LINES = 228, GBA_LINE_CYCLES = 1232, GBA_HDRAW_CYCLES = 1006, GBA_CLOCK = 16777216 };
enum { M_USR = 0x10, M_FIQ = 0x11, M_IRQ = 0x12, M_SVC = 0x13, M_ABT = 0x17, M_UND = 0x1B, M_SYS = 0x1F };
enum { SAVE_NONE, SAVE_SRAM, SAVE_FLASH64, SAVE_FLASH128, SAVE_EEPROM };

typedef struct GbaTimer { u16 reload, ctrl; u32 counter; s64 last; s64 overflow_at; } GbaTimer;
typedef struct GbaDma { u32 src, dst, count; int active; } GbaDma;

/* sound: the four Game Boy channels and the two FIFO channels, mixed to 32768 Hz stereo (gba_apu.c) */
typedef struct GbaSquare { int on, pos, vol, env_up, env_per, env_t, len, len_en, freq, duty; s32 t;
                           int sw_per, sw_t, sw_shift, sw_neg, sw_on, shadow; } GbaSquare;
typedef struct GbaApu {
    s64 t, next_sample, next_seq; int seq;
    GbaSquare sq[2];
    struct { int on, len, len_en, freq, pos; s32 t; u8 ram[2][16]; } wv;
    struct { int on, vol, env_up, env_per, env_t, len, len_en, narrow; u32 lfsr; s32 t, per; } nz;
    s16 out[8192 * 2]; int out_n;   /* stereo pairs not yet taken (wraps when nobody takes them) */
} GbaApu;

typedef struct Gba {
    /* --- CPU --- */
    u32 r[16];                 /* r[15] = the next instruction's address at block boundaries */
    u32 fn, fz, fc, fv;        /* flags N Z C V (0/1) */
    u32 cpsr_rest;             /* CPSR without NZCV: I, F, T, mode */
    u32 spsr;
    u32 bank_sp[6], bank_lr[6], bank_spsr[6];   /* usr/sys, fiq, irq, svc, abt, und */
    u32 bank_fiq[5], bank_usr[5];               /* r8-r12 */
    s64 cycles;                /* CPU cycles so far */
    s64 next_event;            /* scheduler: earliest cycle something must happen */
    int halted, stopped;
    u32 bios_latch;            /* what reading the BIOS from outside it returns */
    int in_bios;               /* the CPU runs BIOS code */
    /* --- memory --- */
    u8 bios[0x4000];
    u8 ewram[0x40000];
    u8 iwram[0x8000];
    u8 io[0x400];
    u8 pal[0x400];
    u8 vram[0x18000];
    u8 oam[0x400];
    u8* rom; u32 rom_size;
    u8 save[0x20000]; int save_type; u32 save_size; int save_dirty;
    /* T99z85 gc2pc_gbartc: the cartridge's real-time clock (Seiko S-3511, on the GPIO pins at 0x080000C4) */
    int rtc_on; u16 gpio_pins, gpio_dir, gpio_rw; int rtc_step, rtc_bits_read, rtc_bytes_left, rtc_active; u8 rtc_bits, rtc_cmd, rtc_ctl, rtc_time[7];
    int flash_state, flash_bank, flash_id_mode; u8 flash_cmd;   /* flash command state machine */
    u32 eeprom_bits; int eeprom_addr_bits; u64 eeprom_shift; int eeprom_count, eeprom_mode; u32 eeprom_addr; u64 eeprom_read;
    int fetch_rom_n, fetch_rom_s;   /* ROM wait cycles (WAITCNT) */
    int prefetch;
    int no_render;   /* discovery: the picture is not needed */
    u8 fcost[16][2];   /* instruction fetch cost per region (a >> 24) and Thumb; refreshed on WAITCNT writes */
    u32 iwram_gen[0x8000 / 256];    /* write generation per 256-byte page (translated RAM code checks it) */
    u32 ewram_gen[0x40000 / 256];
    /* --- I/O state --- */
    u16 ie, if_, ime;
    u16 keys;                       /* KEYINPUT (1 = released) */
    GbaTimer tm[4];
    GbaDma dma[4];
    int vcount; s64 line_start; int hblank;
    s32 bgx[2], bgy[2];             /* affine BG2/BG3 internal reference points */
    /* --- picture --- */
    u16 frame[GBA_W * GBA_H];       /* finished lines, 15-bit BGR (GBA order: bit0-4 red) */
    int frame_done;                 /* a frame was finished (VBlank reached) */
    u64 frames;
    /* --- sound (FIFOs; the mixer is gba_apu.c) --- */
    s8 fifo[2][32]; int fifo_r[2], fifo_w[2], fifo_n[2]; s8 fifo_cur[2];
    s64 ev_time;                    /* the cycle a timer overflow happened at (events run a little after it) */
    GbaApu apu;
    /* --- host hooks --- */
    void (*on_line)(struct Gba*, int line);   /* a line of picture is done */
    void* user;
    /* the translated code's dispatcher (NULL in the interpreter) */
    void* xlat;
    u32 xb;                         /* T99z101: the address the running RAM block started at (its code is position-independent) */
} Gba;

/* ---------------------------------------------------------------- flags and CPSR */
static inline u32 gba_cpsr(const Gba* c) { return (c->fn << 31) | (c->fz << 30) | (c->fc << 29) | (c->fv << 28) | c->cpsr_rest; }
static inline int gba_thumb(const Gba* c) { return (c->cpsr_rest >> 5) & 1; }
static inline int gba_mode_index(u32 mode) {
    switch (mode & 0x1f) { case M_FIQ: return 1; case M_IRQ: return 2; case M_SVC: return 3; case M_ABT: return 4; case M_UND: return 5; default: return 0; }
}
void gba_set_cpsr(Gba* c, u32 v);              /* switches register banks when the mode changes */
static inline void gba_set_nz(Gba* c, u32 v) { c->fn = v >> 31; c->fz = v == 0; }
static inline u32 gba_spsr(Gba* c) { return gba_mode_index(c->cpsr_rest) ? c->spsr : gba_cpsr(c); }
static inline void gba_set_spsr(Gba* c, u32 v) { if (gba_mode_index(c->cpsr_rest)) c->spsr = v; }

/* condition codes */
static inline int gba_cond(const Gba* c, u32 cc) {
    switch (cc) {
    case 0: return c->fz;              case 1: return !c->fz;
    case 2: return c->fc;              case 3: return !c->fc;
    case 4: return c->fn;              case 5: return !c->fn;
    case 6: return c->fv;              case 7: return !c->fv;
    case 8: return c->fc && !c->fz;    case 9: return !c->fc || c->fz;
    case 10: return c->fn == c->fv;    case 11: return c->fn != c->fv;
    case 12: return !c->fz && c->fn == c->fv; case 13: return c->fz || c->fn != c->fv;
    default: return 1;
    }
}

/* arithmetic with flags */
static inline u32 gba_add_f(Gba* c, u32 a, u32 b, u32 cin) {
    const u64 r = (u64)a + b + cin; const u32 r32 = (u32)r;
    c->fn = r32 >> 31; c->fz = r32 == 0; c->fc = (u32)(r >> 32); c->fv = ((~(a ^ b) & (a ^ r32)) >> 31) & 1;
    return r32;
}
static inline u32 gba_sub_f(Gba* c, u32 a, u32 b, u32 cin /* 1 = no borrow */) {
    const u64 r = (u64)a + (u32)~b + cin; const u32 r32 = (u32)r;
    c->fn = r32 >> 31; c->fz = r32 == 0; c->fc = (u32)(r >> 32); c->fv = (((a ^ b) & (a ^ r32)) >> 31) & 1;
    return r32;
}
/* shifts by an immediate (ARM barrel shifter: amount 0 has special meanings for LSR/ASR/ROR) */
static inline u32 gba_shift_imm(Gba* c, u32 v, int type, int amt, u32* carry) {
    switch (type) {
    case 0: if (amt == 0) { *carry = c->fc; return v; } *carry = (v >> (32 - amt)) & 1; return v << amt;
    case 1: if (amt == 0) { *carry = v >> 31; return 0; } *carry = (v >> (amt - 1)) & 1; return v >> amt;
    case 2: if (amt == 0) { *carry = v >> 31; return (u32)((s32)v >> 31); } *carry = (v >> (amt - 1)) & 1; return (u32)((s32)v >> amt);
    default: if (amt == 0) { *carry = v & 1; return (c->fc << 31) | (v >> 1); }   /* RRX */
             *carry = (v >> (amt - 1)) & 1; return (v >> amt) | (v << (32 - amt));
    }
}
/* shifts by a register amount (bottom byte; 0 = no change, carry unchanged) */
static inline u32 gba_shift_reg(Gba* c, u32 v, int type, u32 amt, u32* carry) {
    amt &= 0xff;
    if (amt == 0) { *carry = c->fc; return v; }
    switch (type) {
    case 0: if (amt < 32) { *carry = (v >> (32 - amt)) & 1; return v << amt; } *carry = amt == 32 ? (v & 1) : 0; return 0;
    case 1: if (amt < 32) { *carry = (v >> (amt - 1)) & 1; return v >> amt; } *carry = amt == 32 ? (v >> 31) : 0; return 0;
    case 2: if (amt < 32) { *carry = (v >> (amt - 1)) & 1; return (u32)((s32)v >> amt); } *carry = v >> 31; return (u32)((s32)v >> 31);
    default: { const u32 a = amt & 31; if (a == 0) { *carry = v >> 31; return v; } *carry = (v >> (a - 1)) & 1; return (v >> a) | (v << (32 - a)); }
    }
}
static inline u32 gba_ror(u32 v, int a) { a &= 31; return a ? (v >> a) | (v << (32 - a)) : v; }

/* ---------------------------------------------------------------- memory (gba_mem.c) */
u32 gba_read8(Gba* c, u32 a);
u32 gba_read16(Gba* c, u32 a);          /* aligned value (no rotation) */
u32 gba_read32(Gba* c, u32 a);          /* aligned value (no rotation) */
void gba_write8(Gba* c, u32 a, u32 v);
void gba_write16(Gba* c, u32 a, u32 v);
void gba_write32(Gba* c, u32 a, u32 v);
/* the CPU's view: LDR of a misaligned address rotates, LDRH rotates, LDRSH of an odd address loads a signed byte */
static inline u32 gba_ldr(Gba* c, u32 a) { return gba_ror(gba_read32(c, a & ~3u), (a & 3) * 8); }
static inline u32 gba_ldrh(Gba* c, u32 a) { return gba_ror(gba_read16(c, a & ~1u), (a & 1) * 8); }
static inline u32 gba_ldrsh(Gba* c, u32 a) { return (a & 1) ? (u32)(s32)(s8)gba_read8(c, a) : (u32)(s32)(s16)gba_read16(c, a); }
static inline u32 gba_ldrsb(Gba* c, u32 a) { return (u32)(s32)(s8)gba_read8(c, a); }
u32 gba_code16(Gba* c, u32 a);           /* instruction fetch (for the interpreter / content checks) */
u32 gba_code32(Gba* c, u32 a);

/* ---------------------------------------------------------------- system (gba_io.c) */
int gba_init(Gba* c, const u8* bios, const u8* rom, u32 rom_size);   /* 0 = ok */
void gba_reset(Gba* c, int skip_bios);
void gba_events(Gba* c);                 /* run what is due at c->cycles: lines, timers, DMA */
int gba_irq_pending(Gba* c);             /* an enabled interrupt is waiting and the CPU takes it */
void gba_take_irq(Gba* c);               /* enter the IRQ exception (r[15] = the next instruction) */
void gba_swi(Gba* c, u32 next_pc);       /* enter the SWI exception */
void gba_undef(Gba* c, u32 next_pc);
void gba_halt(Gba* c);                   /* HALTCNT */
void gba_skip_halt(Gba* c);              /* a halted CPU waits for the next event */
u32 gba_io_read16(Gba* c, u32 a);
void gba_io_write16(Gba* c, u32 a, u32 v);
void gba_io_write8(Gba* c, u32 a, u32 v);
void gba_dma_check(Gba* c, int timing);  /* 1 = VBlank, 2 = HBlank */
void gba_fifo_timer(Gba* c, int timer);
void gba_set_keys(Gba* c, u32 pressed);  /* GBA key bits, 1 = pressed (A 1, B 2, Select 4, Start 8, R 16, L 32, U 64, D 128, R 256, L 512) */

/* picture (gba_ppu.c) */
void gba_ppu_line(Gba* c, int line);
/* saves (gba_save.c) */
void gba_save_detect(Gba* c);
u32 gba_save_read8(Gba* c, u32 a);
void gba_save_write8(Gba* c, u32 a, u32 v);
int gba_gpio_read(Gba* c, u32 a, u32* v);    /* T99z85: 1 = the address is a readable GPIO register (*v its value) */
void gba_gpio_write(Gba* c, u32 a, u32 v);
u32 gba_eeprom_read(Gba* c);
void gba_eeprom_write(Gba* c, u32 bit);
/* sound (gba_apu.c) */
void gba_apu_init(Gba* c);
void gba_apu_write(Gba* c, u32 a, u32 v);   /* a sound register changed (16-bit) */
void gba_apu_run(Gba* c);                    /* bring sound up to c->cycles */
void gba_apu_run_to(Gba* c, s64 t);
u32 gba_apu_read(Gba* c, u32 a);             /* SOUNDCNT_X status, wave RAM */
int gba_apu_take(Gba* c, s16* out, int max); /* stereo samples (pairs) made so far, 32768 Hz */

/* cycle costs */
static inline void gba_tick(Gba* c, int n) { c->cycles += n; }

/* ---------------------------------------------------------------- the CPU's mode changes */
void gba_ldm_user(Gba* c, int reg, u32 v);   /* LDM with ^: write a user-mode register */
u32 gba_stm_user(Gba* c, int reg);           /* STM with ^: read a user-mode register */
int gba_block_transfer(Gba* c, u32 i, u32 pc);   /* LDM/STM (gba_cpu.c); 1 = r15 loaded */
void gba_msr(Gba* c, u32 i, u32 v);
void gba_update_fc(Gba* c);
static inline int gba_fetch_cost(Gba* c, u32 a, int thumb) { return (a >> 24) < 16 ? c->fcost[a >> 24][thumb & 1] : 1; }

#ifdef __cplusplus
}
#endif
