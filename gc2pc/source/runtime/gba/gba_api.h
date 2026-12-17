/* gc2pc GBA (T99z72): the interface of a converted Game Boy Advance game.  Each converted game is a library (gba.dll) holding
 * its translated code and the hardware model; the Game Boy Player program loads it and drives it through these calls.
 * Nothing here interprets game code: a game that reaches code the conversion did not find stops (gc2pc_gba_run returns -1). */
#ifndef GC2PC_GBA_API_H
#define GC2PC_GBA_API_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#if defined(_WIN32)
#  ifdef GC2PC_GBA_BUILD
#    define GC2PC_GBA_EXPORT __declspec(dllexport)
#  else
#    define GC2PC_GBA_EXPORT __declspec(dllimport)
#  endif
#else
#  define GC2PC_GBA_EXPORT __attribute__((visibility("default")))
#endif
#define GC2PC_GBA_API_VERSION 1

/* key bits, as the Game Boy Advance numbers them (1 = pressed here) */
enum { GC2PC_GBA_A = 1, GC2PC_GBA_B = 2, GC2PC_GBA_SELECT = 4, GC2PC_GBA_START = 8, GC2PC_GBA_RIGHT = 16, GC2PC_GBA_LEFT = 32,
       GC2PC_GBA_UP = 64, GC2PC_GBA_DOWN = 128, GC2PC_GBA_R = 256, GC2PC_GBA_L = 512 };

typedef struct Gc2pcGba Gc2pcGba;
GC2PC_GBA_EXPORT int gc2pc_gba_version(void);
GC2PC_GBA_EXPORT const char* gc2pc_gba_title(void);   /* the game's name from its header (for logs) */
/* bios: the player's own 16 KB GBA BIOS file.  rom: the cartridge image the game was converted from (checked).  save: the
 * battery save (may be NULL).  Returns NULL when the BIOS or ROM is not the one this library needs (see gc2pc_gba_error). */
GC2PC_GBA_EXPORT Gc2pcGba* gc2pc_gba_open(const uint8_t* bios, uint32_t bios_n, const uint8_t* rom, uint32_t rom_n,
                                          const uint8_t* save, uint32_t save_n);
GC2PC_GBA_EXPORT const char* gc2pc_gba_error(void);
GC2PC_GBA_EXPORT void gc2pc_gba_keys(Gc2pcGba* g, uint32_t pressed);
/* run the game for this many of its clock cycles (16.78 MHz); 0, or -1 once it reached code that was not converted */
GC2PC_GBA_EXPORT int gc2pc_gba_run(Gc2pcGba* g, int32_t cycles);
/* the last finished picture: 240 x 160, 15-bit colour (bits 0-4 red, 5-9 green, 10-14 blue); *frames counts finished ones */
GC2PC_GBA_EXPORT const uint16_t* gc2pc_gba_picture(Gc2pcGba* g, uint32_t* frames);
/* sound made so far: stereo pairs (left, right) at 32768 Hz; returns how many pairs were copied */
GC2PC_GBA_EXPORT int gc2pc_gba_sound(Gc2pcGba* g, int16_t* out, int max_pairs);
/* the battery save: its bytes and size; *changed = written since the last call */
GC2PC_GBA_EXPORT const uint8_t* gc2pc_gba_save(Gc2pcGba* g, uint32_t* size, int* changed);
GC2PC_GBA_EXPORT void gc2pc_gba_close(Gc2pcGba* g);
/* T99z101 (optional: older libraries do not have it): after gc2pc_gba_run returned -1, what the game reached that was not
 * converted, as text lines for learned.txt in the cartridge's folder (the next conversion adds that code); returns the length */
GC2PC_GBA_EXPORT int gc2pc_gba_learn(Gc2pcGba* g, char* out, int cap);

#ifdef __cplusplus
}
#endif
#endif
