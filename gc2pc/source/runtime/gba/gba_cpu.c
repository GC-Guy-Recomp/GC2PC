/* gc2pc GBA core: CPU helpers shared by the translated code and the convert-time interpreter (T99z72): block transfers
 * (LDM/STM) and MSR. */
#include "gba.h"

int gba_block_transfer(Gba* c, u32 i, u32 pc) {   /* LDM/STM; returns 1 when r15 was loaded */
    const int pre = (i >> 24) & 1, up = (i >> 23) & 1, psr = (i >> 22) & 1, wb = (i >> 21) & 1, load = (i >> 20) & 1;
    const int rn = (i >> 16) & 15;
    u32 list = i & 0xffff;
    const u32 base = c->r[rn];
    int n = 0; for (int k = 0; k < 16; k++) n += (list >> k) & 1;
    u32 start, nbase;
    if (list == 0) { n = 16; list = 0x8000; /* empty list: r15 only, base moves by 0x40 */ }
    const u32 span = (u32)(n == 16 && (i & 0xffff) == 0 ? 0x40 : n * 4);
    if (up) { start = pre ? base + 4 : base; nbase = base + span; }
    else { start = pre ? base - span : base - span + 4; nbase = base - span; }
    const int user = psr && !(load && (list & 0x8000));   /* ^ without r15 loaded: the user registers */
    u32 a = start; int first = 1, branched = 0;
    if (load) {
        c->cycles += 1;
        if (wb) c->r[rn] = nbase;
        for (int k = 0; k < 16; k++) {
            if (!((list >> k) & 1)) continue;
            const u32 v = gba_read32(c, a); a += 4;
            if (k == 15) {
                if (psr) gba_set_cpsr(c, c->spsr);
                c->r[15] = v & (gba_thumb(c) ? ~1u : ~3u); branched = 1;
            } else if (user) gba_ldm_user(c, k, v);
            else c->r[k] = v;
        }
    } else {
        for (int k = 0; k < 16; k++) {
            if (!((list >> k) & 1)) continue;
            u32 v = k == 15 ? pc + 12 : user ? gba_stm_user(c, k) : c->r[k];
            if (k == rn && !first && wb) v = nbase;   /* base not first in the list: the new base is stored */
            gba_write32(c, a, v); a += 4; first = 0;
        }
        if (wb) c->r[rn] = nbase;
    }
    return branched;
}

void gba_msr(Gba* c, u32 i, u32 v) {
    const int spsr = (i >> 22) & 1;
    u32 mask = 0;
    if (i & (1 << 19)) mask |= 0xff000000; if (i & (1 << 16)) mask |= 0xff;
    if (!spsr) {
        if ((c->cpsr_rest & 0x1f) == M_USR) mask &= 0xff000000;   /* user mode can only set the flags */
        gba_set_cpsr(c, (gba_cpsr(c) & ~mask) | (v & mask));
    } else if (gba_mode_index(c->cpsr_rest)) c->spsr = (c->spsr & ~mask) | (v & mask);
}
