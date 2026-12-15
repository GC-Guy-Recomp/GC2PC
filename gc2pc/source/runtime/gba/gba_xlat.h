/* gc2pc GBA: the translated code's view (T99z72).  Generated blocks (tools/gba/gbarecomp.py) include this. */
#pragma once
#include "gba.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef void (*GbaBlockFn)(Gba*);
typedef struct GbaBlock { u32 key; GbaBlockFn fn; } GbaBlock;   /* key = address | 1 for Thumb */
typedef struct GbaRamBlock { u32 addr; int thumb; int len; GbaBlockFn fn; const u8* code; } GbaRamBlock;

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
#ifdef __cplusplus
}
#endif
