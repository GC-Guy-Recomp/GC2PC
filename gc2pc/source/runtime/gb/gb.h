/* gc2pc Game Boy / Game Boy Color core (T99z85 gc2pc_gbc): the hardware model shared by the convert-time discovery interpreter
 * and the translated (recompiled) game code: the SM83 CPU's state, memory map and cartridge chips (MBC1/2/3/5, MBC3 clock),
 * I/O, picture (DMG and CGB, CGB's DMG compatibility palettes), timers, OAM DMA / CGB HDMA, interrupts, sound.  In a Game Boy
 * Player these games run on the Game Boy Advance's second CPU, started by the Game Boy Color BIOS (the player's own file); the
 * Player shows the 160 x 144 picture in the middle of its 240 x 160 screen.  The game's code is never interpreted at play time:
 * tools/gb translates it to C at convert time. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;

enum { GB_W = 160, GB_H = 144, GB_LINE_DOTS = 456, GB_FRAME_DOTS = 70224, GB_CLOCK = 4194304 };
enum { MBC_NONE, MBC_1, MBC_2, MBC_3, MBC_5, MBC_7 };   /* T99z88 gc2pc_gbmbc7: MBC7 (tilt sensor + 93LC56 EEPROM) */
enum { IRQ_VBLANK = 1, IRQ_STAT = 2, IRQ_TIMER = 4, IRQ_SERIAL = 8, IRQ_JOYPAD = 16 };
enum { FL_Z = 0x80, FL_N = 0x40, FL_H = 0x20, FL_C = 0x10 };

typedef struct GbSquare { int on, pos, vol, env_up, env_per, env_t, len, len_en, freq, duty, dac;
                          s32 t; int sw_per, sw_t, sw_shift, sw_neg, sw_on, shadow; } GbSquare;
typedef struct GbApu {
    s64 t, next_sample; int seq; int on;
    GbSquare sq[2];
    struct { int on, dac, len, len_en, freq, pos, vol; s32 t; } wv;
    struct { int on, dac, vol, env_up, env_per, env_t, len, len_en, narrow; u32 lfsr; s32 t, per; } nz;
    s16 out[8192 * 2]; int out_n;
} GbApu;

typedef struct Gb {
    /* --- CPU (SM83) --- */
    u8 a, f, b, c, d, e, h, l;
    u16 sp, pc;
    int ime, ei_delay;          /* EI takes effect after the next instruction */
    int halted, stopped, halt_bug;
    s64 cycles;                 /* base clock dots (4.194304 MHz); an M-cycle is 4 dots, 2 in double speed */
    int dspeed;                 /* CGB double speed */
    int brk;                    /* set by a write that may change what code runs next (MBC bank, KEY1): the translated block returns */
    /* --- memory --- */
    u8* rom; u32 rom_size; u32 rom_banks;
    u8 boot[0x900]; u32 boot_size; int boot_on;   /* the BIOS: 256 bytes (Game Boy) or 2304 (Game Boy Color, 0x100-0x1FF = cartridge) */
    u8 vram[2][0x2000]; int vbank;
    u8 wram[8][0x1000]; int wbank;
    u8 oam[0xa0];
    u8 hram[0x80];
    u8 io[0x80];
    u8 cram[0x20000]; u32 cram_size; int cram_dirty;   /* cartridge RAM (battery) */
    int mbc, has_battery, has_rtc, has_rumble;
    u32 rom_bank; u32 ram_bank; int ram_on, mbc1_mode;
    u8 rtc[5], rtc_latched[5]; int rtc_latch_prev; s64 rtc_last_dot; u32 rtc_sub;   /* MBC3 clock: s m h dl dh */
    /* T99z88 gc2pc_gbmbc7: the MBC7 (Kirby Tilt 'n' Tumble, Command Master): a second RAM enable, the two-axis tilt sensor
     * (latched x / y; tilt_x / tilt_y = what the sensor feels now, 0x81d0 = level) and the 93LC56 EEPROM (128 16-bit words,
     * kept in cram[0..255] as little-endian words, the battery save) driven bit by bit through A080 */
    struct { int ram_on2, latch_ok; u16 ax, ay, tilt_x, tilt_y;
             u8 pins, dout; int wen, state, bits; u32 sr; u8 addr; u16 out; } m7;
    int cgb;                    /* Game Boy Color hardware (the Player is one) */
    int compat;                 /* a Game Boy game on Game Boy Color hardware (the BIOS chose DMG compatibility, KEY0) */
    u32 ram_gen[0x2000 / 64 + 1];   /* write generations per 64-byte page of C000-DFFF, + 1 for HRAM (translated RAM code checks them) */
    s64 serial_done;                /* a serial transfer (no partner: 0xFF comes in) finishes then; 0 = none */
    /* --- I/O state --- */
    u8 ie, if_;
    u8 keys;                    /* pressed (1 = down): bit0 A, 1 B, 2 Select, 3 Start, 4 Right, 5 Left, 6 Up, 7 Down */
    u16 div;                    /* the system counter (DIV = its top byte), in CPU clocks */
    s64 timer_last;             /* dots the timer was brought up to */
    int tima_reload;            /* a TIMA overflow waits one M-cycle */
    s64 line_start; int ly, mode; int stat_line;  /* PPU */
    int win_line;               /* the window's own line counter */
    int lcd_on_frame;           /* the first frame after the LCD is turned on is not shown */
    int hdma_active, hdma_len; u16 hdma_src, hdma_dst;
    u8 bgpal[64], objpal[64];   /* CGB palette memory (15-bit little endian colours) */
    /* --- picture --- */
    u16 frame[GB_W * GB_H];     /* finished lines, 15-bit (bit0-4 red, 5-9 green, 10-14 blue) */
    u64 frames;
    /* --- sound --- */
    GbApu apu;
    /* --- host hooks --- */
    void (*on_frame)(struct Gb*);
    void* user;
    int no_render;
} Gb;

/* ---------------------------------------------------------------- flags */
static inline int gb_zf(const Gb* g) { return (g->f >> 7) & 1; }
static inline int gb_cf(const Gb* g) { return (g->f >> 4) & 1; }
static inline u16 gb_bc(const Gb* g) { return (u16)(g->b << 8 | g->c); }
static inline u16 gb_de(const Gb* g) { return (u16)(g->d << 8 | g->e); }
static inline u16 gb_hl(const Gb* g) { return (u16)(g->h << 8 | g->l); }
static inline void gb_set_bc(Gb* g, u16 v) { g->b = (u8)(v >> 8); g->c = (u8)v; }
static inline void gb_set_de(Gb* g, u16 v) { g->d = (u8)(v >> 8); g->e = (u8)v; }
static inline void gb_set_hl(Gb* g, u16 v) { g->h = (u8)(v >> 8); g->l = (u8)v; }
static inline u16 gb_af(const Gb* g) { return (u16)(g->a << 8 | (g->f & 0xf0)); }
static inline void gb_set_af(Gb* g, u16 v) { g->a = (u8)(v >> 8); g->f = (u8)(v & 0xf0); }

/* ALU (shared by the interpreter and the translated code) */
static inline void gb_add8(Gb* g, u8 v, int carry) {
    const int cin = carry ? gb_cf(g) : 0; const int r = g->a + v + cin;
    g->f = (u8)(((r & 0xff) == 0 ? FL_Z : 0) | (((g->a & 15) + (v & 15) + cin) > 15 ? FL_H : 0) | (r > 255 ? FL_C : 0));
    g->a = (u8)r;
}
static inline u8 gb_sub8f(Gb* g, u8 v, int carry) {   /* returns A - v (- carry), sets flags; the caller stores it (not for CP) */
    const int cin = carry ? gb_cf(g) : 0; const int r = g->a - v - cin;
    g->f = (u8)(((r & 0xff) == 0 ? FL_Z : 0) | FL_N | (((g->a & 15) - (v & 15) - cin) < 0 ? FL_H : 0) | (r < 0 ? FL_C : 0));
    return (u8)r;
}
static inline void gb_and8(Gb* g, u8 v) { g->a &= v; g->f = (u8)((g->a ? 0 : FL_Z) | FL_H); }
static inline void gb_xor8(Gb* g, u8 v) { g->a ^= v; g->f = (u8)(g->a ? 0 : FL_Z); }
static inline void gb_or8(Gb* g, u8 v) { g->a |= v; g->f = (u8)(g->a ? 0 : FL_Z); }
static inline u8 gb_inc8(Gb* g, u8 v) { const u8 r = (u8)(v + 1); g->f = (u8)((g->f & FL_C) | (r ? 0 : FL_Z) | ((v & 15) == 15 ? FL_H : 0)); return r; }
static inline u8 gb_dec8(Gb* g, u8 v) { const u8 r = (u8)(v - 1); g->f = (u8)((g->f & FL_C) | (r ? 0 : FL_Z) | FL_N | ((v & 15) == 0 ? FL_H : 0)); return r; }
static inline void gb_addhl(Gb* g, u16 v) {
    const u32 hl = gb_hl(g), r = hl + v;
    g->f = (u8)((g->f & FL_Z) | (((hl & 0xfff) + (v & 0xfff)) > 0xfff ? FL_H : 0) | (r > 0xffff ? FL_C : 0));
    gb_set_hl(g, (u16)r);
}
static inline u16 gb_addsp(Gb* g, s8 d) {   /* SP + e (ADD SP,e and LD HL,SP+e): flags from the low byte */
    const u16 sp = g->sp; const u16 r = (u16)(sp + d);
    g->f = (u8)((((sp & 15) + ((u8)d & 15)) > 15 ? FL_H : 0) | (((sp & 0xff) + (u8)d) > 0xff ? FL_C : 0));
    return r;
}
static inline void gb_daa(Gb* g) {
    int a = g->a; const int n = g->f & FL_N, hf = g->f & FL_H; int cf = g->f & FL_C;
    if (!n) { if (cf || a > 0x99) { a += 0x60; cf = FL_C; } if (hf || (a & 15) > 9) a += 6; }
    else { if (cf) a -= 0x60; if (hf) a -= 6; }
    g->a = (u8)a; g->f = (u8)((g->a ? 0 : FL_Z) | n | cf);
}
/* CB-prefixed rotates/shifts: op 0 RLC 1 RRC 2 RL 3 RR 4 SLA 5 SRA 6 SWAP 7 SRL */
static inline u8 gb_cb_shift(Gb* g, int op, u8 v) {
    int c = 0; u8 r;
    switch (op) {
    case 0: c = v >> 7; r = (u8)(v << 1 | c); break;
    case 1: c = v & 1; r = (u8)(v >> 1 | c << 7); break;
    case 2: c = v >> 7; r = (u8)(v << 1 | gb_cf(g)); break;
    case 3: c = v & 1; r = (u8)(v >> 1 | gb_cf(g) << 7); break;
    case 4: c = v >> 7; r = (u8)(v << 1); break;
    case 5: c = v & 1; r = (u8)((v >> 1) | (v & 0x80)); break;
    case 6: r = (u8)(v << 4 | v >> 4); break;
    default: c = v & 1; r = (u8)(v >> 1); break;
    }
    g->f = (u8)((r ? 0 : FL_Z) | (c ? FL_C : 0));
    return r;
}
static inline void gb_bit(Gb* g, int b, u8 v) { g->f = (u8)((g->f & FL_C) | FL_H | ((v >> b) & 1 ? 0 : FL_Z)); }

/* ---------------------------------------------------------------- memory (gb_mem.c) */
u8 gb_read(Gb* g, u16 a);
void gb_write(Gb* g, u16 a, u8 v);
static inline u16 gb_read16(Gb* g, u16 a) { return (u16)(gb_read(g, a) | gb_read(g, (u16)(a + 1)) << 8); }
u8 gb_code(Gb* g, u16 a);                 /* what an instruction fetch at a reads (no side effects) */
u32 gb_code_bank(Gb* g, u16 a);           /* which code the CPU runs at a: 0xFFFF = BIOS, the ROM bank, 0x10000+ RAM */

/* ---------------------------------------------------------------- system (gb_io.c) */
int gb_mbc7_on(void);
int gb_init(Gb* g, const u8* boot, u32 boot_size, const u8* rom, u32 rom_size);   /* 0 = ok; -2 = a cartridge chip not modelled (T99z88) */
void gb_events(Gb* g);                    /* bring the PPU, timer, serial up to g->cycles */
u8 gb_io_read(Gb* g, u8 r);
void gb_io_write(Gb* g, u8 r, u8 v);
int gb_irq(Gb* g);                        /* take a pending interrupt if IME allows (pushes PC, jumps); returns 1 when taken */
void gb_halt(Gb* g, u16 next_pc);
void gb_halt_skip_to(Gb* g, s64 until);   /* T99z89 */         /* HALT */
void gb_stop(Gb* g);                      /* STOP (CGB speed switch) */
void gb_halt_skip(Gb* g);                 /* a halted CPU waits until an interrupt is pending */
void gb_set_keys(Gb* g, u32 gba_keys);    /* the Game Boy Advance key bits (A 1, B 2, Select 4, Start 8, R 16, L 32, U 64, D 128) */
static inline void gb_tick(Gb* g, int mcycles) { g->cycles += g->dspeed ? 2 * mcycles : 4 * mcycles; }
/* picture (gb_ppu.c) */
void gb_ppu_line(Gb* g, int line);
/* sound (gb_apu.c) */
void gb_apu_init(Gb* g);
void gb_apu_write(Gb* g, u8 r, u8 v);
u8 gb_apu_read(Gb* g, u8 r);
void gb_apu_run(Gb* g);
int gb_apu_take(Gb* g, s16* out, int max);
void gb_apu_div_tick(Gb* g);              /* the frame sequencer step (DIV bit 4, bit 5 in double speed, falling edge) */
/* saves (gb_mem.c) */
void gb_rtc_advance(Gb* g);

#ifdef __cplusplus
}
#endif
