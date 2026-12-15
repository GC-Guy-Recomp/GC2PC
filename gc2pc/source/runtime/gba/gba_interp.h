/* gc2pc GBA: convert-time interpreter and its discovery trace (T99z72).  Not part of a converted game's play-time code. */
#pragma once
#include "gba.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct GbaTrace GbaTrace;
extern GbaTrace* g_trace;
void gba_trace_exec(GbaTrace* t, Gba* c, u32 pc, int thumb);
void gba_trace_jump(GbaTrace* t, Gba* c, u32 to, int thumb);
void gba_interp_run(Gba* c, s64 until, int stop_at_frame);
void gba_interp_step(Gba* c);
#ifdef __cplusplus
}
#endif
