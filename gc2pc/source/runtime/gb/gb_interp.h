/* gc2pc Game Boy / Game Boy Color: the convert-time interpreter (discovery and the rig's checker only) */
#pragma once
#include "gb.h"
#ifdef __cplusplus
extern "C" {
#endif
extern const u8 gb_op_cycles[256];
int gb_op_taken_extra(u8 op);
int gb_op_valid(u8 op);
int gb_step(Gb* g);          /* one instruction (no interrupt handling) */
int gb_interp_step(Gb* g);   /* events, interrupts, halts, then one instruction */
#ifdef __cplusplus
}
#endif
