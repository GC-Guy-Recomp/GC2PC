/* Emulates what IPL/apploader leave in low memory before the DOL starts. */
#include "rt.h"
#include "progsw_rt.h"   /* T99z17: per-program tables and values through the current program */
#include <stdlib.h>
const u8* dvdfs_fst(u32* size);
/* Top of the arena, as the apploader leaves it: everything below the FST copy at the top of RAM.  (It used to be a fixed
 * 0x81700000, which took 1 MB from every game: Mario Party 4 plans its heaps to the last byte and its sound heap failed.)
 * The 0x100 bytes just below the FST hold the host's GX FIFO objects (runtime/hle/extra.c). */
/* T60: the apploader reserves the size the disc header calls "FST max size" (boot.bin 0x42C) - on a multi-disc game that
 * is the largest table of the set, so the next disc's table fits in the same place after a disc change (Resident Evil 4:
 * disc 1 has 23452 bytes, disc 2 21983).  Single-disc games have max == size.  GC2PC_FST_NOMAX=1 uses the plain size. */
u32 g_fst_cap;
static u32 fst_room(u32 n) {
    extern u8 g_disc_header[0x440]; extern int g_have_disc_header;
    if (g_have_disc_header && !getenv("GC2PC_FST_NOMAX")) {
        u32 mx = ((u32)g_disc_header[0x42c] << 24) | (g_disc_header[0x42d] << 16) | (g_disc_header[0x42e] << 8) | g_disc_header[0x42f];
        if (mx > n && mx <= 0x200000u) n = mx;
    }
    return n;
}
u32 hle_arena_top(void) {
    { const char* e = getenv("GC2PC_ARENA_HI"); if (e) return (u32)strtoul(e, NULL, 0); }   /* diagnostics */
    u32 n = 0; const u8* fst = dvdfs_fst(&n);
    u32 at = (fst && n) ? ((0x81800000u - fst_room(n)) & ~31u) : 0x81800000u;
    return (at - 0x100u) & ~31u;
}
void hle_init_lowmem(Ctx* c) {
    (void)c;
    memcpy(MP(0x80000000), g_game_id, 6);
    ST32(0x80000020, 0x0D15EA5E); ST32(0x80000024, 1);
    ST32(0x80000028, 0x01800000); ST32(0x8000002C, 0x10000002);
    ST32(0x80000030, 0);          ST32(0x80000034, hle_arena_top());
    ST32(0x800000CC, 0);          ST32(0x800000D0, 0x01000000);
    ST32(0x800000F0, 0x01800000);
    ST32(0x800000F8, 162000000);  ST32(0x800000FC, 486000000);
    /* what the apploader leaves: the disc header at 0x80000000 and the FST copied to the top of RAM (0x80000038/3C) */
    extern u8 g_disc_header[0x440]; extern int g_have_disc_header;
    if (g_have_disc_header) { memcpy(MP(0x80000000), g_disc_header, 0x20); }
    u32 n = 0; const u8* fst = dvdfs_fst(&n);
    if (fst && n) {
        g_fst_cap = fst_room(n);
        u32 at = (0x81800000u - g_fst_cap) & ~31u;
        memcpy(MP(at), fst, n); ST32(0x80000038, at); ST32(0x8000003C, n);
    }
}
