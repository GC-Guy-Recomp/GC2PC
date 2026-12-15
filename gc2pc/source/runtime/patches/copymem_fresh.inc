/* T99z5 gc2pc_copymemfresh (inserted into lib/gx/texture.cpp before gc2pc_copymem; CMakeLists "T99z5").
 *
 * T99z4's composition took every copy whose address lay inside the read texture's memory, however old.  The renderer keeps a copy
 * until something replaces it at the same address, and copies without a marker in RAM (half-size copies, tiny ones) are never
 * dropped, so after a scene change the memory was reused but the old copies were still "there".  Super Mario Sunshine's screen copy
 * (320x224 RGB565, read by FLUDD's water, the heat haze and the sea) moves when a stage loads: the old copy then lay inside the new
 * one's memory, and its size and scale were taken as the composition's (the oldest part came first), so the current copy was left
 * out as "another resolution" and the effect showed an old frozen picture or nothing.  Its 256x256 shadow capture went the same way.
 * Now:
 *  - a copy other than the one at the texture's start counts only if it was made in this frame or the two before it (a game that
 *    composes a texture from several copies, Madagascar's depth of field, makes them every frame);
 *  - when the newest part is the copy at the start and it covers the whole read, that copy is what the memory holds: no composition;
 *  - the composition's size and scale come from the newest part.
 * GC2PC_NO_COPYMEMFRESH=1: as T99z4. */
namespace {
u32 s_gc2pcCmMark[3] = {0, 0, 0}; /* newest copy serial at the start of this frame, the frame before, the one before that */
uint64_t s_gc2pcCmMarkFrame = ~0ull;
} // namespace
bool gc2pc_cm_fresh_off() noexcept {
  static int gc2pcOff = -1;
  if (gc2pcOff < 0) {
    gc2pcOff = std::getenv("GC2PC_NO_COPYMEMFRESH") != nullptr ? 1 : 0;
  }
  return gc2pcOff != 0;
}
bool gc2pc_cm_recent(u32 serial) noexcept {
  if (gc2pc_cm_fresh_off()) {
    return true;
  }
  if (s_gc2pcCmMarkFrame != s_frameCount) {
    u32 newest = 0;
    for (const auto& [gc2pcP, gc2pcR] : g_gxState.copyTextures) {
      newest = std::max(newest, gc2pcR.gc2pcSerial);
    }
    if (s_gc2pcCmMarkFrame == ~0ull) {
      s_gc2pcCmMark[0] = s_gc2pcCmMark[1] = s_gc2pcCmMark[2] = 0; /* the first look: everything counts as new */
    } else {
      s_gc2pcCmMark[2] = s_gc2pcCmMark[1];
      s_gc2pcCmMark[1] = s_gc2pcCmMark[0];
      s_gc2pcCmMark[0] = newest;
    }
    s_gc2pcCmMarkFrame = s_frameCount;
  }
  return serial > s_gc2pcCmMark[2];
}
