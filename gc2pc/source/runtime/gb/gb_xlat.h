/* gc2pc Game Boy / Game Boy Color: the translated code's view (T99z85).  Generated blocks (tools/gb/gbrecomp.py) include this. */
#pragma once
#include "gb.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef void (*GbBlockFn)(Gb*);
typedef struct GbBlock { u32 key; GbBlockFn fn; } GbBlock;   /* key = code bank << 16 | address (bank ffff = BIOS) */
typedef struct GbRamBlock { u16 addr; u16 len; GbBlockFn fn; const u8* code; const u8* mask; } GbRamBlock;   /* mask 255: an instruction byte (must match); 0: an operand (read when it runs) */

/* the converted game (generated) */
extern const GbBlock gb_blocks[];
extern const int gb_block_count;
extern const GbRamBlock gb_ram_blocks[];
extern const int gb_ram_block_count;

void gb_xlat_init(void);
GbBlockFn gb_xlat_lookup(Gb* g);   /* the block for g->pc in the code that is mapped now; NULL = none */
/* runs until cycle `until`; 0, or -1 when the game reached code that was not converted (gb_xlat_missing says where) */
int gb_xlat_run(Gb* g, s64 until);
u32 gb_xlat_missing(void);         /* bank << 16 | address */
int gb_xlat_learn(Gb* g, char* out, int cap);   /* T99z101: lines for learned.txt (0 = nothing) */
#ifdef __cplusplus
}
#endif
