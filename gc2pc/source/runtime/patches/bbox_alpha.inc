// gc2pc: alpha-aware GX bounding box (extends runtime/patches/bbox.inc).
// The pixel engine only counts pixels that are actually written.  A fragment the alpha test rejects never reaches it,
// so a cut-out sprite (a quad whose texture is mostly transparent: paper characters, foliage, particles) only
// contributes its visible part.  Taking the whole quad made the box far too big.  Paper Mario TTYD sizes its NPC
// captures from this box and then scales the capture back to the character's size, so a too-big box came out as tiny
// characters.  Here every triangle of a draw made while the box is armed, with an alpha test that depends on
// texture alpha, is rasterised on the CPU (logical EFB pixels, nearest texel) and only passing pixels extend the box.
// Anything this does not model (lines/points, a vertex behind the eye, EFB-copy or unknown textures, texgen other
// than a plain texcoord matrix) falls back to the vertex box.
} // namespace aurora::gx::fifo
#include "../gfx/texture_convert.hpp"
#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <vector>
namespace aurora::gx::fifo {
namespace {
struct BBAlphaTex { u64 hash = 0; u32 w = 0, h = 0; std::vector<u8> a; };
std::unordered_map<u64, BBAlphaTex> sBBAlphaCache;

u64 bba_hash(const u8* p, size_t n) noexcept {   // sparse: every 8th word (cheap enough to run per draw)
  u64 h = 1469598103934665603ull ^ n;
  for (size_t i = 0; i + 4 <= n; i += 32) { u32 w; memcpy(&w, p + i, 4); h = (h ^ w) * 1099511628211ull; }
  return h;
}

// alpha plane of the texture bound to `map`, or nullptr when it cannot be decoded here
const BBAlphaTex* bba_texture(u32 map) noexcept {
  if (map >= g_gxState.loadedTextures.size()) return nullptr;
  const GXTexObj_& obj = g_gxState.loadedTextures[map];
  if (obj.data == nullptr || g_gxState.copyTextures.contains(obj.data)) return nullptr;
  const u32 w = obj.width(), h = obj.height(), fmt = obj.format();
  if (w == 0 || h == 0 || w > 1024 || h > 1024 || gfx::is_pc_texture_format(fmt)) return nullptr;
  const u32 size = GXGetTexBufferSize(static_cast<u16>(w), static_cast<u16>(h), fmt, GX_FALSE, 0);
  const bool pal = fmt == GX_TF_C4 || fmt == GX_TF_C8 || fmt == GX_TF_C14X2;
  const GXTlutObj_* tl = nullptr;
  if (pal) {
    if (obj.tlut >= g_gxState.loadedTluts.size()) return nullptr;
    tl = &g_gxState.loadedTluts[obj.tlut];
    if (tl->data == nullptr || tl->numEntries == 0) return nullptr;
  }
  const u8* src = static_cast<const u8*>(obj.data);
  u64 hv = bba_hash(src, size);
  if (tl) hv ^= bba_hash(static_cast<const u8*>(tl->data), static_cast<size_t>(tl->numEntries) * 2) * 31;
  const u64 key = reinterpret_cast<uintptr_t>(obj.data) ^ (static_cast<u64>(fmt) << 56) ^ (static_cast<u64>(w) << 40) ^
                  (static_cast<u64>(h) << 28);
  auto& e = sBBAlphaCache[key];
  if (e.hash == hv && e.w == w && !e.a.empty()) return &e;
  if (sBBAlphaCache.size() > 4096) { sBBAlphaCache.clear(); return bba_texture(map); }
  gfx::ConvertedTexture ct = pal ? gfx::convert_texture_palette(fmt, w, h, 1, ArrayRef<uint8_t>(src, size), tl->format, tl->numEntries,
                                                                 ArrayRef<uint8_t>(static_cast<const u8*>(tl->data), static_cast<size_t>(tl->numEntries) * 2))
                                 : gfx::convert_texture(fmt, w, h, 1, ArrayRef<uint8_t>(src, size));
  if (ct.format != wgpu::TextureFormat::RGBA8Unorm || ct.data.size() < static_cast<size_t>(w) * h * 4) {
    e = {}; return nullptr;   // formats uploaded as-is (no alpha anyway, or not decodable here)
  }
  e.hash = hv; e.w = w; e.h = h; e.a.resize(static_cast<size_t>(w) * h);
  const u8* px = ct.data.data();
  for (size_t i = 0; i < e.a.size(); ++i) e.a[i] = px[i * 4 + 3];
  return &e;
}

bool bba_cmp(GXCompare c, u32 a, u32 ref) noexcept {
  switch (c) {
  case GX_NEVER: return false;
  case GX_LESS: return a < ref;
  case GX_EQUAL: return a == ref;
  case GX_LEQUAL: return a <= ref;
  case GX_GREATER: return a > ref;
  case GX_NEQUAL: return a != ref;
  case GX_GEQUAL: return a >= ref;
  default: return true;
  }
}
bool bba_pass(u32 a) noexcept {
  const auto& ac = g_gxState.alphaCompare;
  const bool p0 = bba_cmp(ac.comp0, a, ac.ref0 & 0xff), p1 = bba_cmp(ac.comp1, a, ac.ref1 & 0xff);
  switch (ac.op) {
  case GX_AOP_AND: return p0 && p1;
  case GX_AOP_OR: return p0 || p1;
  case GX_AOP_XOR: return p0 != p1;
  case GX_AOP_XNOR: return p0 == p1;
  default: return true;
  }
}
int bba_wrap(int v, int n, GXTexWrapMode m) noexcept {
  if (m == GX_CLAMP) return std::clamp(v, 0, n - 1);
  if (m == GX_MIRROR) { const int p = ((v % (2 * n)) + 2 * n) % (2 * n); return p < n ? p : 2 * n - 1 - p; }
  return ((v % n) + n) % n;
}
struct BBV { float x, y, s, t; };
} // namespace

// true: the draw was fully handled (the vertex box must not be added); false: caller falls back to ttyd_bbox_draw
static bool gc2pc_bbox_alpha(const uint8_t* d, u32 count, u32 vtxSize, GXPrimitive prim) noexcept { /* gc2pc_bboxalpha */
  if (!sBBoxArmed || count < 3 || vtxSize == 0) return false;
  if (prim != GX_QUADS && prim != GX_TRIANGLES && prim != GX_TRIANGLESTRIP && prim != GX_TRIANGLEFAN) return false;
  if (!g_gxState.alphaCompare || g_gxState.numTevStages == 0) return false;
  // the texture whose alpha decides the test: the first stage that reads texture alpha
  int stage = -1;
  for (u32 s = 0; s < g_gxState.numTevStages && s < g_gxState.tevStages.size(); ++s) {
    const auto& ap = g_gxState.tevStages[s].alphaPass;
    if (ap.a == GX_CA_TEXA || ap.b == GX_CA_TEXA || ap.c == GX_CA_TEXA || ap.d == GX_CA_TEXA) { stage = static_cast<int>(s); break; }
  }
  if (stage < 0) return false;
  const auto& ts = g_gxState.tevStages[stage];
  if (ts.texMapId >= GX_MAX_TEXMAP || ts.texCoordId >= GX_MAX_TEXCOORD) return false;
  const auto& tcg = g_gxState.tcgs[ts.texCoordId];
  if ((tcg.type != GX_TG_MTX2x4 && tcg.type != GX_TG_MTX3x4) || tcg.src < GX_TG_TEX0 || tcg.src > GX_TG_TEX7) return false;
  const BBAlphaTex* tex = bba_texture(ts.texMapId);
  if (tex == nullptr) return false;
  const GXTexObj_& obj = g_gxState.loadedTextures[ts.texMapId];
  const int texAttr = GX_VA_TEX0 + (tcg.src - GX_TG_TEX0);

  // vertex layout
  const auto& vf = g_gxState.vtxFmts[g_gxState.lastVtxFmt];
  int pnOff = -1; u32 posOff = 0, tOff = 0, off = 0; GXAttrType posType = GX_NONE, tType = GX_NONE;
  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {
    const auto& af = vf.attrs[i];
    const GXAttrType at = g_gxState.vtxDesc[i];
    if (i == GX_VA_PNMTXIDX && at == GX_DIRECT) pnOff = static_cast<int>(off);
    if (i == GX_VA_POS) { posOff = off; posType = at; }
    if (i == texAttr) { tOff = off; tType = at; }
    switch (at) {
    case GX_DIRECT: off += comp_type_size(static_cast<GXAttr>(i), af.type) * comp_cnt_count(static_cast<GXAttr>(i), af.cnt); break;
    case GX_INDEX8: off += (i == GX_VA_NRM && af.cnt == GX_NRM_NBT3) ? 3 : 1; break;
    case GX_INDEX16: off += (i == GX_VA_NRM && af.cnt == GX_NRM_NBT3) ? 6 : 2; break;
    default: break;
    }
  }
  if (posType == GX_NONE || tType == GX_NONE) return false;
  const auto& pf = vf.attrs[GX_VA_POS];
  const auto& tf = vf.attrs[texAttr];
  const int ncomp = pf.cnt == GX_POS_XYZ ? 3 : 2, tcomp = tf.cnt == GX_TEX_ST ? 2 : 1;
  const u32 csz = comp_type_size(GX_VA_POS, pf.type), tsz = comp_type_size(static_cast<GXAttr>(texAttr), tf.type);
  const auto& parr = g_gxState.arrays[GX_VA_POS];
  const auto& tarr = g_gxState.arrays[texAttr];
  const auto& vp = g_gxState.logicalViewport;
  const auto& P = g_gxState.proj;
  const Mat3x4<float>* TM = nullptr;
  if (tcg.mtx != GX_IDENTITY) {
    const u32 ti = (static_cast<u32>(tcg.mtx) - GX_TEXMTX0) / 3;
    if (ti >= g_gxState.texMtxs.size()) return false;
    TM = &g_gxState.texMtxs[ti];
  }
  auto fetch = [&](const uint8_t* base, u32 o, GXAttrType ty, const auto& arr, u32 esz, int n, const uint8_t*& pp, bool& le) -> bool {
    le = false;
    if (ty == GX_DIRECT) { pp = base + o; return true; }
    const u32 idx = ty == GX_INDEX8 ? base[o] : bb_rd16(base + o, false);
    if (!arr.data || (ty == GX_INDEX8 ? idx == 0xff : idx == 0xffff)) return false;
    const u32 at = idx * arr.stride;
    if (arr.size && at + esz * n > arr.size) return false;
    pp = static_cast<const uint8_t*>(arr.data) + at; le = arr.le;
    return true;
  };
  std::vector<BBV> vs(count);
  for (u32 v = 0; v < count; ++v) {
    const uint8_t* base = d + static_cast<size_t>(v) * vtxSize;
    const uint8_t* pp; bool le;
    if (!fetch(base, posOff, posType, parr, csz, ncomp, pp, le)) return false;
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
    if (!(cw > 1e-6f)) return false;
    const uint8_t* tp; bool tle;
    if (!fetch(base, tOff, tType, tarr, tsz, tcomp, tp, tle)) return false;
    float s = bb_comp(tp, tf.type, tf.frac, tle), t = tcomp == 2 ? bb_comp(tp + tsz, tf.type, tf.frac, tle) : 0.0f;
    if (TM) {
      const float ns = TM->m0[0] * s + TM->m0[1] * t + TM->m0[3], nt = TM->m1[0] * s + TM->m1[1] * t + TM->m1[3];
      float q = 1.0f;
      if (tcg.type == GX_TG_MTX3x4) { q = TM->m2[0] * s + TM->m2[1] * t + TM->m2[3]; if (std::fabs(q) < 1e-6f) q = 1.0f; }
      s = ns / q; t = nt / q;
    }
    vs[v] = {vp.left + (cx / cw * 0.5f + 0.5f) * vp.width, vp.top + (0.5f - cy / cw * 0.5f) * vp.height,
             s * static_cast<float>(tex->w), t * static_cast<float>(tex->h)};
  }
  const auto& sc = g_gxState.logicalScissor;
  const int scl = sc.x, sct = sc.y, scr = sc.x + sc.width - 1, scb = sc.y + sc.height - 1;
  const GXTexWrapMode ws = obj.wrap_s(), wt = obj.wrap_t();
  long budget = 4l << 20;   // pixels per draw; a runaway draw falls back to its vertex box
  auto tri = [&](const BBV& a, const BBV& b, const BBV& c) -> bool {
    const float area = (b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y);
    if (std::fabs(area) < 1e-6f) return true;   // degenerate: draws nothing
    int x0 = static_cast<int>(std::floor(std::min(std::min(a.x, b.x), c.x))), x1 = static_cast<int>(std::ceil(std::max(std::max(a.x, b.x), c.x)));
    int y0 = static_cast<int>(std::floor(std::min(std::min(a.y, b.y), c.y))), y1 = static_cast<int>(std::ceil(std::max(std::max(a.y, b.y), c.y)));
    x0 = std::max(x0, scl); y0 = std::max(y0, sct); x1 = std::min(x1, scr); y1 = std::min(y1, scb);
    if (x0 > x1 || y0 > y1) return true;
    // already inside the box: nothing this triangle draws can grow it
    if (x0 >= sBBox[0] && x1 <= sBBox[2] && y0 >= sBBox[1] && y1 <= sBBox[3]) return true;
    budget -= static_cast<long>(x1 - x0 + 1) * (y1 - y0 + 1);
    if (budget < 0) return false;
    const float inv = 1.0f / area;
    for (int py = y0; py <= y1; ++py) {
      const float fy = py + 0.5f;
      for (int px = x0; px <= x1; ++px) {
        if (px >= sBBox[0] && px <= sBBox[2] && py >= sBBox[1] && py <= sBBox[3]) { px = sBBox[2]; continue; }
        const float fx = px + 0.5f;
        const float w0 = ((b.x - fx) * (c.y - fy) - (c.x - fx) * (b.y - fy)) * inv;
        const float w1 = ((c.x - fx) * (a.y - fy) - (a.x - fx) * (c.y - fy)) * inv;
        const float w2 = 1.0f - w0 - w1;
        if (w0 < -1e-4f || w1 < -1e-4f || w2 < -1e-4f) continue;
        const float u = w0 * a.s + w1 * b.s + w2 * c.s, v = w0 * a.t + w1 * b.t + w2 * c.t;
        const int tx = bba_wrap(static_cast<int>(std::floor(u)), static_cast<int>(tex->w), ws);
        const int ty = bba_wrap(static_cast<int>(std::floor(v)), static_cast<int>(tex->h), wt);
        if (!bba_pass(tex->a[static_cast<size_t>(ty) * tex->w + tx])) continue;
        sBBox[0] = std::min(sBBox[0], px); sBBox[1] = std::min(sBBox[1], py);
        sBBox[2] = std::max(sBBox[2], px); sBBox[3] = std::max(sBBox[3], py);
      }
    }
    return true;
  };
  const int saved[4] = {sBBox[0], sBBox[1], sBBox[2], sBBox[3]};
  bool ok = true;
  if (prim == GX_QUADS) {
    for (u32 i = 0; ok && i + 3 < count; i += 4) ok = tri(vs[i], vs[i + 1], vs[i + 2]) && tri(vs[i], vs[i + 2], vs[i + 3]);
  } else if (prim == GX_TRIANGLES) {
    for (u32 i = 0; ok && i + 2 < count; i += 3) ok = tri(vs[i], vs[i + 1], vs[i + 2]);
  } else if (prim == GX_TRIANGLESTRIP) {
    for (u32 i = 0; ok && i + 2 < count; ++i) ok = tri(vs[i], vs[i + 1], vs[i + 2]);
  } else {
    for (u32 i = 1; ok && i + 1 < count; ++i) ok = tri(vs[0], vs[i], vs[i + 1]);
  }
  if (!ok) { sBBox[0] = saved[0]; sBBox[1] = saved[1]; sBBox[2] = saved[2]; sBBox[3] = saved[3]; return false; }
  return true;
}
