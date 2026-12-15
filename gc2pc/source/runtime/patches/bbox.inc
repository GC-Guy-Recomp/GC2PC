// gc2pc: the GX bounding box (GXClearBoundingBox / GXReadBoundingBox).
// On the console the pixel engine records the min/max screen coordinates of everything drawn after a clear.  Here the
// box is computed from each draw's vertices, transformed exactly as GX does it (position matrix -> projection ->
// viewport) and clipped to the scissor rectangle.  Paper Mario TTYD sizes its offscreen copies from this box (NPCs,
// shadows, paper-mode effects).  Coordinates are EFB pixels (the game's 640-wide logical frame), inclusive.
static bool sBBoxArmed = false;
static int sBBox[4] = {1023, 1023, 0, 0};   // left, top, right, bottom (the hardware's "empty" values after a clear)

static inline u32 bb_rd16(const uint8_t* p, bool le) noexcept { return le ? (p[0] | (p[1] << 8)) : ((p[0] << 8) | p[1]); }
static inline u32 bb_rd32(const uint8_t* p, bool le) noexcept {
  return le ? (p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<u32>(p[3]) << 24))
            : ((static_cast<u32>(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3]);
}
static float bb_comp(const uint8_t* p, GXCompType t, u8 frac, bool le) noexcept {
  const float s = 1.0f / static_cast<float>(1u << (frac & 31));
  switch (t) {
  case GX_U8: return static_cast<float>(p[0]) * s;
  case GX_S8: return static_cast<float>(static_cast<s8>(p[0])) * s;
  case GX_U16: return static_cast<float>(bb_rd16(p, le)) * s;
  case GX_S16: return static_cast<float>(static_cast<s16>(bb_rd16(p, le))) * s;
  case GX_F32: { u32 b = bb_rd32(p, le); float f; memcpy(&f, &b, 4); return f; }
  default: return 0.0f;
  }
}
static void bb_extend_all() noexcept {   // a vertex behind the eye: be conservative and take the whole scissor box
  const auto& sc = g_gxState.logicalScissor;
  sBBox[0] = std::min(sBBox[0], static_cast<int>(sc.x));
  sBBox[1] = std::min(sBBox[1], static_cast<int>(sc.y));
  sBBox[2] = std::max(sBBox[2], static_cast<int>(sc.x + sc.width - 1));
  sBBox[3] = std::max(sBBox[3], static_cast<int>(sc.y + sc.height - 1));
}
static void ttyd_bbox_draw(const uint8_t* d, u32 count, u32 vtxSize) noexcept {
  if (!sBBoxArmed || count == 0 || vtxSize == 0) return;
  const auto& vf = g_gxState.vtxFmts[g_gxState.lastVtxFmt];
  int pnOff = -1; u32 posOff = 0, off = 0; GXAttrType posType = GX_NONE;
  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {
    const auto& af = vf.attrs[i];
    const GXAttrType at = g_gxState.vtxDesc[i];
    if (i == GX_VA_PNMTXIDX && at == GX_DIRECT) pnOff = static_cast<int>(off);
    if (i == GX_VA_POS) { posOff = off; posType = at; }
    switch (at) {
    case GX_DIRECT: off += comp_type_size(static_cast<GXAttr>(i), af.type) * comp_cnt_count(static_cast<GXAttr>(i), af.cnt); break;
    case GX_INDEX8: off += (i == GX_VA_NRM && af.cnt == GX_NRM_NBT3) ? 3 : 1; break;
    case GX_INDEX16: off += (i == GX_VA_NRM && af.cnt == GX_NRM_NBT3) ? 6 : 2; break;
    default: break;
    }
  }
  if (posType == GX_NONE) return;
  const auto& pf = vf.attrs[GX_VA_POS];
  const int ncomp = pf.cnt == GX_POS_XYZ ? 3 : 2;
  const u32 csz = comp_type_size(GX_VA_POS, pf.type);
  const auto& arr = g_gxState.arrays[GX_VA_POS];
  const auto& vp = g_gxState.logicalViewport;
  const auto& P = g_gxState.proj;
  for (u32 v = 0; v < count; ++v) {
    const uint8_t* base = d + static_cast<size_t>(v) * vtxSize;
    const uint8_t* pp; bool le = false;
    if (posType == GX_DIRECT) {
      pp = base + posOff;
    } else {
      const u32 idx = posType == GX_INDEX8 ? base[posOff] : bb_rd16(base + posOff, false);
      if (!arr.data || (posType == GX_INDEX8 ? idx == 0xff : idx == 0xffff)) continue;
      const u32 at = idx * arr.stride;
      if (arr.size && at + csz * ncomp > arr.size) continue;
      pp = static_cast<const uint8_t*>(arr.data) + at; le = arr.le;
    }
    const float x = bb_comp(pp, pf.type, pf.frac, le), y = bb_comp(pp + csz, pf.type, pf.frac, le);
    const float z = ncomp == 3 ? bb_comp(pp + 2 * csz, pf.type, pf.frac, le) : 0.0f;
    u32 mi = pnOff >= 0 ? base[pnOff] / 3 : g_gxState.currentPnMtx;
    if (mi >= g_gxState.pnMtx.size()) mi = 0;
    const auto& M = g_gxState.pnMtx[mi].pos;
    const float ex = M.m0[0] * x + M.m0[1] * y + M.m0[2] * z + M.m0[3];
    const float ey = M.m1[0] * x + M.m1[1] * y + M.m1[2] * z + M.m1[3];
    const float ez = M.m2[0] * x + M.m2[1] * y + M.m2[2] * z + M.m2[3];
    const float cx = P.m0[0] * ex + P.m0[1] * ey + P.m0[2] * ez + P.m0[3];
    const float cy = P.m1[0] * ex + P.m1[1] * ey + P.m1[2] * ez + P.m1[3];
    const float cw = P.m3[0] * ex + P.m3[1] * ey + P.m3[2] * ez + P.m3[3];
    if (!(cw > 1e-6f)) { bb_extend_all(); continue; }
    const float sx = vp.left + (cx / cw * 0.5f + 0.5f) * vp.width;
    const float sy = vp.top + (0.5f - cy / cw * 0.5f) * vp.height;
    const int ix = static_cast<int>(std::floor(sx + 1e-3f)), iy = static_cast<int>(std::floor(sy + 1e-3f));   // a vertex exactly on a pixel edge belongs to that pixel
    sBBox[0] = std::min(sBBox[0], ix); sBBox[1] = std::min(sBBox[1], iy);
    sBBox[2] = std::max(sBBox[2], ix); sBBox[3] = std::max(sBBox[3], iy);
  }
}
} // namespace aurora::gx::fifo
extern "C" void gc2pc_bbox_clear(void) {
  using namespace aurora::gx::fifo;
  sBBoxArmed = true; sBBox[0] = 1023; sBBox[1] = 1023; sBBox[2] = 0; sBBox[3] = 0;
}
// call after the FIFO has been drained (every draw issued so far has been processed)
extern "C" void gc2pc_bbox_read(unsigned short out[4]) {
  using namespace aurora::gx::fifo;
  const auto& sc = aurora::gx::g_gxState.logicalScissor;
  int l = sBBox[0], t = sBBox[1], r = sBBox[2], b = sBBox[3];
  if (r >= l && b >= t) {   // something was drawn: clip to the scissor box like the pixel engine (only drawn pixels count)
    l = std::max(l, static_cast<int>(sc.x)); t = std::max(t, static_cast<int>(sc.y));
    r = std::min(r, static_cast<int>(sc.x + sc.width - 1)); b = std::min(b, static_cast<int>(sc.y + sc.height - 1));
    if (r < l || b < t) { l = 1023; t = 1023; r = 0; b = 0; }
  }
  out[0] = static_cast<unsigned short>(std::clamp(l, 0, 1023)); out[1] = static_cast<unsigned short>(std::clamp(t, 0, 1023));
  out[2] = static_cast<unsigned short>(std::clamp(r, 0, 1023)); out[3] = static_cast<unsigned short>(std::clamp(b, 0, 1023));
  sBBoxArmed = false;   // games clear, draw, read; stop transforming vertices until the next clear (keeps the cost per use)
}
namespace aurora::gx::fifo {
