/* gc2pc GBA: the translated code's view (T99z72).  Generated blocks (tools/gba/gbarecomp.py) include this. */
#pragma once
#include "gba.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef void (*GbaBlockFn)(Gba*);
typedef struct GbaBlock { u32 key; GbaBlockFn fn; } GbaBlock;   /* key = address | 1 for Thumb */
/* code that runs from RAM: its bytes (translated at addr).  T99z101: the function is position-independent: it runs wherever RAM
 * holds those bytes (c->xb = where it starts now); align4: it reads the PC word-aligned (Thumb), so it needs the same place in
 * a word as addr. */
typedef struct GbaRamBlock { u32 addr; int thumb; int len; GbaBlockFn fn; const u8* code; int align4; } GbaRamBlock;

/* the converted game (generated) */
extern const GbaBlock gba_blocks[];
extern const int gba_block_count;
extern const GbaRamBlock gba_ram_blocks[];
extern const int gba_ram_block_count;

void gba_xlat_init(void);
GbaBlockFn gba_xlat_lookup(Gba* c, u32 pc, int thumb);   /* NULL: no translated code for it */
/* runs until cycle `until`, or until a frame is finished when stop_at_frame; returns 0, or -1 when the game reached code that
 * was not converted (gba_xlat_missing() says where) */
int gba_xlat_run(Gba* c, s64 until, int stop_at_frame);
u32 gba_xlat_missing(int* thumb);
/* T99z101: what the game reached that was not converted, as lines for learned.txt (the next conversion adds it); 0 = nothing */
int gba_xlat_learn(Gba* c, char* out, int cap);
#ifdef __cplusplus
}
#endif
