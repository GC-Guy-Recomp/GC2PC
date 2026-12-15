/* Null GX backend: lets the recompiled game run without a renderer. Replaced by the Aurora backend in windowed builds. */
#include "hle.h"
HLE(GXAbortFrame) {}
HLE(GXAdjustForOverscan) {}
HLE(GXBegin) {}
HLE(GXBeginDisplayList) {}
HLE(GXCallDisplayList) {}
HLE(GXClearBoundingBox) {}
HLE(GXClearGPMetric) {}
HLE(GXClearMemMetric) {}
HLE(GXClearPixMetric) {}
HLE(GXClearVCacheMetric) {}
HLE(GXClearVtxDesc) {}
void hle_vi_frame_ready(void);
HLE(GXCopyDisp) { hle_vi_frame_ready(); }
HLE(GXCopyTex) {}
HLE(GXDrawCube) {}
void hle_gx_draw_done_reached(void); void hle_gx_token_reached(u32);
HLE(GXDrawDone) { hle_gx_draw_done_reached(); }
HLE(GXDrawSphere) {}
HLE(GXEndDisplayList) {}
HLE(GXGetCullMode) {}
HLE(GXGetFifoBase) {}
HLE(GXGetFifoSize) {}
HLE(GXGetGPStatus) {}
HLE(GXGetOverflowCount) {}
HLE(GXGetProjectionv) {}
HLE(GXGetScissor) {}
HLE(GXGetTexBufferSize) {}
HLE(GXGetTexObjData) {}
HLE(GXGetTexObjFmt) {}
HLE(GXGetTexObjHeight) {}
HLE(GXGetTexObjWidth) {}
HLE(GXGetViewportv) {}
HLE(GXGetYScaleFactor) {}
void hle_gx_init_fifo(u32 base, u32 size); u32 hle_gx_cpu_fifo(void);
HLE(GXInit) { hle_gx_init_fifo(ARG(0), ARG(1)); RET(hle_gx_cpu_fifo()); }
HLE(GXInitLightAttn) {}
HLE(GXInitLightColor) {}
HLE(GXInitLightDir) {}
HLE(GXInitLightDistAttn) {}
HLE(GXInitLightPos) {}
HLE(GXInitLightSpot) {}
HLE(GXInitTexObj) {}
HLE(GXInitTexObjCI) {}
HLE(GXInitTexObjData) {}
HLE(GXInitTexObjLOD) {}
HLE(GXInitTexPreLoadRegion) {}
HLE(GXInitTlutObj) {}
HLE(GXInvalidateTexAll) {}
void gc2pc_tex_invalidate(void) {}   /* the real one lives in gx/gx_wrap.cpp (texture cache); this build has no renderer */
HLE(GXInvalidateVtxCache) {}
HLE(GXLoadLightObjImm) {}
HLE(GXLoadNrmMtxImm) {}
HLE(GXLoadPosMtxImm) {}
HLE(GXLoadTexMtxImm) {}
HLE(GXLoadTexObj) {}
HLE(GXLoadTexObjPreLoaded) {}
HLE(GXLoadTlut) {}
HLE(GXSetTlutRegionCallback) { RET(0); }
HLE(GXPeekARGB) {}
HLE(GXPeekZ) { if (ARG(2)) ST32(ARG(2), 0x00ffffff); }   /* T94: moved here from extra.c */
HLE(GXSetPointSize) {} HLE(GXEnableTexOffsets) {} HLE(GXPokeAlphaRead) {}
HLE(GXPixModeSync) {}
HLE(GXPreLoadEntireTexture) {}
HLE(GXProject) {}
HLE(GXReadBoundingBox) { for (int i = 0; i < 4; i++) if (ARG(i)) ST16(ARG(i), i < 2 ? 1023 : 0); }   /* empty box */
HLE(GXReadDrawSync) {}
HLE(GXReadGP0Metric) {}
HLE(GXReadGP1Metric) {}
HLE(GXReadMemMetric) {}
HLE(GXReadPixMetric) {}
HLE(GXReadVCacheMetric) {}
HLE(GXReadXfRasMetric) {}
HLE(GXResetOverflowCount) {}
HLE(GXResetWriteGatherPipe) {}
HLE(GXSetAlphaCompare) {}
HLE(GXSetAlphaUpdate) {}
HLE(GXSetArray) {}
HLE(GXSetBlendMode) {}
HLE(GXSetChanAmbColor) {}
HLE(GXSetChanCtrl) {}
HLE(GXSetChanMatColor) {}
HLE(GXSetColorUpdate) {}
HLE(GXSetDstAlpha) {}
HLE(GXSetCopyClear) {}
HLE(GXSetCopyFilter) {}
HLE(GXSetCullMode) {}
HLE(GXSetCurrentMtx) {}
HLE(GXSetDispCopyDst) {}
HLE(GXSetDispCopyGamma) {}
HLE(GXSetDispCopySrc) {}
HLE(GXSetDispCopyYScale) {}
HLE(GXSetTexCoordBias) {} HLE(GXSetTexCoordCylWrap) {} HLE(GXSetFieldMode) {} HLE(GXSetDither) {} HLE(GXSetClipMode) {} HLE(GXSetCoPlanar) {}   /* T94 */
HLE(GXInitFogAdjTable) { for (int i = 0; i < 10; i++) ST16(ARG(0) + 2 * i, 0x100); }
HLE(GXSetFogRangeAdj) {}
HLE(GXSetDrawSync) { hle_gx_token_reached(ARG(0)); }
HLE(GXSetFog) {}
HLE(GXSetGPMetric) {}
HLE(GXSetIndTexCoordScale) {}
HLE(GXSetIndTexMtx) {}
HLE(GXSetIndTexOrder) {}
HLE(GXSetLineWidth) {}
HLE(GXSetNumChans) {}
HLE(GXSetNumIndStages) {}
HLE(GXSetNumTevStages) {}
HLE(GXSetNumTexGens) {}
HLE(GXSetPixelFmt) {}
HLE(GXSetProjection) {}
HLE(GXSetProjectionv) {}
HLE(GXSetScissor) {}
HLE(GXSetScissorBoxOffset) {}
HLE(GXSetTevAlphaIn) {}
HLE(GXSetTevAlphaOp) {}
HLE(GXSetTevColor) {}
HLE(GXSetTevColorIn) {}
HLE(GXSetTevColorOp) {}
HLE(GXSetTevColorS10) {}
HLE(GXSetTevDirect) {}
HLE(GXSetTevIndWarp) {}
HLE(GXSetTevKAlphaSel) {}
HLE(GXSetTevKColor) {}
HLE(GXSetTevKColorSel) {}
HLE(GXSetTevOp) {}
HLE(GXSetTevOrder) {}
HLE(GXSetTevSwapMode) {}
HLE(GXSetTevSwapModeTable) {}
HLE(GXSetTexCoordGen2) {}
HLE(GXSetTexCopyDst) {}
HLE(GXSetTexCopySrc) {}
HLE(GXSetVCacheMetric) {}
HLE(GXSetViewport) {}
HLE(GXSetViewportJitter) {}
HLE(GXSetVtxAttrFmt) {}
HLE(GXSetVtxAttrFmtv) {}
HLE(GXSetVtxDesc) {}
HLE(GXSetZCompLoc) {}
HLE(GXSetZMode) {}
HLE(GXSetZScaleOffset) {}
HLE(GXSetZTexture) {}
HLE(GXTexModeSync) {}
HLE(__GXSetIndirectMask) {}
HLE(__GXShutdown) {}

/* bridge hooks for the null-GX headless build */
void gx_notify_flush(u32 addr, u32 len) { (void)addr; (void)len; }
int hle_fifo_ram_active(void); void hle_fifo_ram_write(int width, uint64_t v);
void gx_wgpipe_write(int width, uint64_t v) { if (hle_fifo_ram_active()) hle_fifo_ram_write(width, v); }   /* the CPU FIFO in memory (extra.c) */
void gx_end_pending(void) {}

HLE(VIConfigure) {}
HLE(VIConfigurePan) {}
/* THP movies: the host decoder lives in the renderer build (runtime/gx/gx_wrap.cpp); the headless test build has none */
HLE(THPInit) { RET(1); }
HLE(THPVideoDecode) { static unsigned n; if (n++ < 6) { const u8* p = (const u8*)gptr(ARG(0)); fprintf(stderr, "[thp] decode file %08x: %02x%02x%02x%02x %02x%02x%02x%02x lr=%08x\n", ARG(0), p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], c->lr); } RET(0); }
HLE(THPAudioDecode) { RET(0); }
HLE(memcpy) { u32 d = ARG(0), s = ARG(1), n = ARG(2); if (n && n < 0x02000000u && d != s) memmove(MP(d), MP(s), n); RET(d); }
HLE(memmove) { u32 d = ARG(0), s = ARG(1), n = ARG(2); if (n && n < 0x02000000u && d != s) memmove(MP(d), MP(s), n); RET(d); }
void gx_bp_raw(u32 v) { (void)v; }   /* raw BP writes: no GPU model in the null GX build */

void gx_play_fifo(u32 addr, u32 n) { (void)addr; (void)n; }
void rt_hook_mtxpersp(Ctx* c) { (void)c; }   /* T64c: the widescreen camera hook (runtime/gx/gx_wrap.cpp) has nothing to do without a renderer */
void gx_trace_note(const char* text) { (void)text; }
int gx_dl_record_pos(u32* list, u32* pos) { (void)list; (void)pos; return 0; }   /* T99j (runtime/gx/gx_wrap.cpp) */
void gx_dl_flush_pad(void) {}   /* T65c: FIFO notes in F12 traces (runtime/gx/gx_wrap.cpp) */
int gx_jr_set(int on) { (void)on; return 0; }   /* T66 FIFO pass journal: nothing to defer without a renderer */
void gx_sync_drain(void) {}   /* T99z92 gc2pc_syncdrain: nothing to catch up without a renderer */
int gx_wg_dest(void) { return 0; }   /* T99p (runtime/hw.c): raw writes go to the FIFO */
int gx_jr_play(unsigned lo, unsigned n) { (void)lo; (void)n; return 0; }
int gx_jr_play_all(void) { return 0; }
int gx_jr_drop(unsigned lo, unsigned n) { (void)lo; (void)n; return 0; }
int gx_jr_play_old(unsigned now, unsigned age) { (void)now; (void)age; return 0; }
int gx_jr_pending(void) { return 0; }
