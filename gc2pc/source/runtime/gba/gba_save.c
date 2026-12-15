/* gc2pc GBA core: cartridge saves (T99z72): battery SRAM, Flash 64/128 KB, EEPROM 512 B / 8 KB.  The type comes from the
 * library string the game's save code carries in the ROM (SRAM_V, FLASH_V, FLASH512_V, FLASH1M_V, EEPROM_V). */
#include "gba.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int has(const Gba* c, const char* s) {
    const size_t n = strlen(s);
    for (u32 i = 0; i + n <= c->rom_size; i += 4) if (c->rom[i] == (u8)s[0] && !memcmp(c->rom + i, s, n)) return 1;
    return 0;
}
void gba_save_detect(Gba* c) {
    c->save_type = SAVE_NONE; c->save_size = 0;
    if (!c->rom) return;
    if (has(c, "EEPROM_V")) { c->save_type = SAVE_EEPROM; c->save_size = 0x2000; }
    else if (has(c, "FLASH1M_V")) { c->save_type = SAVE_FLASH128; c->save_size = 0x20000; }
    else if (has(c, "FLASH512_V") || has(c, "FLASH_V")) { c->save_type = SAVE_FLASH64; c->save_size = 0x10000; }
    else if (has(c, "SRAM_V") || has(c, "SRAM_F_V")) { c->save_type = SAVE_SRAM; c->save_size = 0x8000; }
    memset(c->save, 0xff, sizeof c->save);
    /* T99z85 gc2pc_gbartc: the clock is there when the game carries Seiko's RTC library (SIIRTC_V: Pokemon Ruby / Sapphire /
     * Emerald, ...).  Without it these games say "the internal battery has run dry".  GC2PC_NO_GBARTC=1: no clock. */
    c->rtc_on = getenv("GC2PC_NO_GBARTC") == NULL && has(c, "SIIRTC_V");
    c->gpio_pins = c->gpio_dir = c->gpio_rw = 0; c->rtc_step = c->rtc_bits_read = c->rtc_bytes_left = c->rtc_active = 0;
    c->rtc_bits = c->rtc_cmd = 0; c->rtc_ctl = 0x40;   /* 24-hour mode */
}

/* ---------------------------------------------------------------- T99z85 gc2pc_gbartc: the cartridge clock
 * GPIO 0x080000C4 = the pins (0 SCK, 1 SIO, 2 CS), C6 = their direction (1 = the GBA drives it), C8 = 1: the registers can be
 * read (else those addresses read as ROM).  The game sends a command byte (low 4 bits 0110, then the register, then read/write)
 * and reads or writes the register's bytes, each bit on a rising SCK while CS is high.  Registers: 0 reset, 2 date and time
 * (7 BCD bytes), 4 control (1 byte: 0x40 = 24-hour), 6 time (3 bytes).  The time is the PC's clock. */
static u8 bcd(int v) { return (u8)(((v / 10) % 10) << 4 | (v % 10)); }
static void rtc_clock(Gba* c) {
    const time_t t = time(NULL); struct tm m;
#ifdef _WIN32
    localtime_s(&m, &t);
#else
    localtime_r(&t, &m);
#endif
    c->rtc_time[0] = bcd(m.tm_year % 100); c->rtc_time[1] = bcd(m.tm_mon + 1); c->rtc_time[2] = bcd(m.tm_mday); c->rtc_time[3] = bcd(m.tm_wday);
    c->rtc_time[4] = (c->rtc_ctl & 0x40) ? bcd(m.tm_hour) : (u8)(bcd(m.tm_hour % 12) | (m.tm_hour >= 12 ? 0x80 : 0));
    c->rtc_time[5] = bcd(m.tm_min); c->rtc_time[6] = bcd(m.tm_sec);
}
static const int k_rtc_bytes[8] = {0, 0, 7, 0, 1, 0, 3, 0};
static void rtc_byte(Gba* c) {   /* a whole byte from the game */
    c->rtc_bytes_left--;
    if (!c->rtc_active) {
        c->rtc_cmd = c->rtc_bits;
        if ((c->rtc_cmd & 0x0f) == 0x06) {
            const int reg = (c->rtc_cmd >> 4) & 7;
            c->rtc_active = 1; c->rtc_bytes_left = k_rtc_bytes[reg];
            if (reg == 0) c->rtc_ctl = 0;                       /* reset */
            else if (reg == 2 || reg == 6) rtc_clock(c);
        } else c->rtc_bytes_left = 0;
    } else if (((c->rtc_cmd >> 4) & 7) == 4) c->rtc_ctl = c->rtc_bits;   /* control written (time writes are ignored: the PC's clock) */
    c->rtc_bits = 0; c->rtc_bits_read = 0;
    if (c->rtc_bytes_left <= 0) { c->rtc_active = 0; c->rtc_cmd = 0; }
}
static int rtc_out_bit(Gba* c) {
    const int reg = (c->rtc_cmd >> 4) & 7; u8 b = 0;
    if (reg == 4) b = c->rtc_ctl;
    else if (reg == 2) b = c->rtc_time[7 - c->rtc_bytes_left];
    else if (reg == 6) b = c->rtc_time[4 + 3 - c->rtc_bytes_left];
    return (b >> c->rtc_bits_read) & 1;
}
static void rtc_pins(Gba* c) {
    const u16 p = c->gpio_pins;
    if (c->rtc_step == 0) { if ((p & 5) == 1) c->rtc_step = 1; return; }                    /* SCK high, CS low */
    if (c->rtc_step == 1) { if ((p & 5) == 5) c->rtc_step = 2; else if ((p & 5) != 1) c->rtc_step = 0; return; }   /* CS rises */
    if (!(p & 1)) {   /* SCK low: the game's bit is on SIO */
        c->rtc_bits = (u8)((c->rtc_bits & ~(1u << c->rtc_bits_read)) | (((p >> 1) & 1u) << c->rtc_bits_read));
    } else if (p & 4) {   /* SCK rises with CS high: the bit is taken (or ours is put out) */
        if (!(c->rtc_cmd & 0x80)) { if (++c->rtc_bits_read == 8) rtc_byte(c); }
        else {
            if (c->gpio_rw & 1) c->gpio_pins = (u16)((c->gpio_pins & c->gpio_dir) | ((5u | (u32)rtc_out_bit(c) << 1) & ~(u32)c->gpio_dir & 0xfu));   /* our bit on SIO */
            if (++c->rtc_bits_read == 8) { c->rtc_bits_read = 0; if (--c->rtc_bytes_left <= 0) { c->rtc_step = 0; c->rtc_cmd = 0; c->rtc_active = 0; } }
        }
    } else { c->rtc_bits_read = 0; c->rtc_bytes_left = 0; c->rtc_cmd = 0; c->rtc_active = 0; c->rtc_step = 0; }   /* CS low */
}
int gba_gpio_read(Gba* c, u32 a, u32* v) {
    if (!c->rtc_on || !(c->gpio_rw & 1)) return 0;
    switch (a & 0x1fffffe) {
    case 0xc4: *v = c->gpio_pins & 0xf; return 1;
    case 0xc6: *v = c->gpio_dir & 0xf; return 1;
    case 0xc8: *v = c->gpio_rw & 1; return 1;
    default: return 0;
    }
}
void gba_gpio_write(Gba* c, u32 a, u32 v) {
    if (!c->rtc_on) return;
    switch (a & 0x1fffffe) {
    case 0xc4: c->gpio_pins = (u16)((c->gpio_pins & ~c->gpio_dir) | (v & c->gpio_dir & 0xf)); rtc_pins(c); break;
    case 0xc6: c->gpio_dir = (u16)(v & 0xf); break;
    case 0xc8: c->gpio_rw = (u16)(v & 1); break;
    default: break;
    }
}

u32 gba_save_read8(Gba* c, u32 a) {
    switch (c->save_type) {
    case SAVE_SRAM: return c->save[a & 0x7fff];
    case SAVE_FLASH64: case SAVE_FLASH128:
        if (c->flash_id_mode && (a & 0xffff) < 2) {   /* chip ID: SST 39VF512 (64 KB), Macronix MX29L010 (128 KB) */
            if (c->save_type == SAVE_FLASH128) return (a & 1) ? 0x09 : 0xc2;
            return (a & 1) ? 0xd4 : 0xbf;
        }
        return c->save[(c->flash_bank * 0x10000 + (a & 0xffff)) % c->save_size];
    default: return 0xff;
    }
}
void gba_save_write8(Gba* c, u32 a, u32 v) {
    v &= 0xff;
    if (c->save_type == SAVE_SRAM) { c->save[a & 0x7fff] = (u8)v; c->save_dirty = 1; return; }
    if (c->save_type != SAVE_FLASH64 && c->save_type != SAVE_FLASH128) return;
    const u32 o = a & 0xffff;
    switch (c->flash_state) {
    case 0: if (o == 0x5555 && v == 0xaa) c->flash_state = 1; return;
    case 1: c->flash_state = (o == 0x2aaa && v == 0x55) ? 2 : 0; return;
    case 2:
        c->flash_state = 0;
        if (c->flash_cmd == 0x80 && v == 0x30) {   /* sector erase: 4 KB at the written address */
            memset(c->save + ((c->flash_bank * 0x10000 + (o & 0xf000)) % c->save_size), 0xff, 0x1000); c->save_dirty = 1; c->flash_cmd = 0; return; }
        if (o != 0x5555) return;
        switch (v) {
        case 0x90: c->flash_id_mode = 1; return;
        case 0xf0: c->flash_id_mode = 0; return;
        case 0x80: c->flash_cmd = 0x80; return;
        case 0x10: if (c->flash_cmd == 0x80) { memset(c->save, 0xff, c->save_size); c->save_dirty = 1; } c->flash_cmd = 0; return;
        case 0xa0: c->flash_state = 3; return;                 /* the next write is one byte */
        case 0xb0: if (c->save_type == SAVE_FLASH128) c->flash_state = 4; return;   /* bank */
        default: return;
        }
    case 3: c->save[(c->flash_bank * 0x10000 + o) % c->save_size] = (u8)v; c->save_dirty = 1; c->flash_state = 0; return;
    case 4: if (o == 0) c->flash_bank = v & 1; c->flash_state = 0; return;
    }
}

/* EEPROM: a serial chip read and written one bit per halfword by DMA 3 */
void gba_eeprom_write(Gba* c, u32 bit) {
    if (!c->eeprom_addr_bits) {   /* 6 or 14 address bits: from the length of the first request */
        const u32 n = c->dma[3].count;
        c->eeprom_addr_bits = (n == 9 || n == 73) ? 6 : 14;
        if (c->eeprom_addr_bits == 6) c->save_size = 0x200;
    }
    const int A = c->eeprom_addr_bits;
    if (c->eeprom_mode == 2) c->eeprom_mode = 0;   /* a new request while a read was ready */
    c->eeprom_shift = (c->eeprom_shift << 1) | (bit & 1); c->eeprom_count++;
    if (c->eeprom_count == 2) c->eeprom_mode = c->eeprom_shift == 3 ? 1 : c->eeprom_shift == 2 ? 3 : 0;
    if (c->eeprom_mode == 1 && c->eeprom_count == 2 + A + 1) {   /* read request: 11, address, 0 */
        const u32 addr = (u32)(c->eeprom_shift >> 1) & ((1u << A) - 1);
        u64 d = 0; for (int k = 0; k < 8; k++) d = (d << 8) | c->save[(addr * 8 + k) % 0x2000];
        c->eeprom_read = d; c->eeprom_bits = 0; c->eeprom_mode = 2; c->eeprom_count = 0; c->eeprom_shift = 0;
    } else if (c->eeprom_mode == 3 && c->eeprom_count == 2 + A) {
        c->eeprom_addr = (u32)c->eeprom_shift & ((1u << A) - 1);
    } else if (c->eeprom_mode == 3 && c->eeprom_count == 2 + A + 64) {
        const u64 d = c->eeprom_shift;   /* the last 64 bits */
        for (int k = 0; k < 8; k++) c->save[(c->eeprom_addr * 8 + k) % 0x2000] = (u8)(d >> (56 - 8 * k));
        c->save_dirty = 1;
    } else if (c->eeprom_mode == 3 && c->eeprom_count == 2 + A + 65) {
        c->eeprom_mode = 0; c->eeprom_count = 0; c->eeprom_shift = 0;
    } else if (c->eeprom_mode == 0 && c->eeprom_count >= 2) { c->eeprom_count = 0; c->eeprom_shift = 0; }
}
u32 gba_eeprom_read(Gba* c) {
    if (c->eeprom_mode != 2) return 1;   /* ready */
    const u32 k = c->eeprom_bits++;
    if (k < 4) return 0;
    const u32 bit = (u32)(c->eeprom_read >> (63 - (k - 4))) & 1;
    if (k == 67) c->eeprom_mode = 0;
    return bit;
}
