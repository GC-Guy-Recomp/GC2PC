// gc2pc_rtexgen (T99k): the widescreen correction for draws that read an EFB copy of a widened picture, made by the renderer as
// each draw's matrices are packed (lib/gx/shader_info.cpp fill_uniform).
// At a wide aspect every 3D draw is widened, so a copy of the screen holds the widened picture.  A game that reads such a copy at
// screen positions (heat haze, water refraction, FLUDD spray in Super Mario Sunshine; projected shadows in Pokemon Colosseum and
// DBZ Budokai) builds its texture matrix for the console's projection, so the lookup has to be squeezed about the centre:
// s' = f*s + (1-f)/2 (times q for a projective coordinate).  runtime/gx/gx_wrap.cpp tex_sync used to do this on the host, but it only
// saw matrices loaded with GXLoadTexMtxImm and draws made through the host's own calls: a matrix a display list loads (Sunshine's
// J3D materials) was never corrected, and the host could later send its older matrix over the list's one.
// The host now sends (a) the factor f for the current camera (0x7E05; 1 = no correction: orthographic, 4:3, kept camera ...) and
// (b) each EFB copy's destination with "drawn widened" (0x7E06).  Here, for each TEV stage that samples a copy drawn widened, the
// matrix its texture coordinate ends in (post matrix if any, else the texture matrix) is corrected in the packed copy only;
// the renderer's state keeps the game's matrix.  Matrix-indexed coordinates and matrices that one draw uses both ways are left alone.
// The log callbacks (runtime/gx/gx_wrap.cpp) name every copy read and every read of a copy the renderer no longer has (Test 113).
// GC2PC_NO_RTEXGENFIX=1: no correction here (the host's tex_sync does it as before T99k).
extern "C" void gc2pc_log_copy_read(const void* p, int wide, unsigned coord, unsigned type, unsigned mtx, unsigned post,
                                    float f, int corrected, const float* row0, const float* row2);
extern "C" void gc2pc_log_copy_missing(const void* p, unsigned w, unsigned h, unsigned fmt);
static float s_gc2pcF = 1.f;
static std::unordered_map<const void*, bool> s_gc2pcCopy;   // EFB copy destinations the host told about -> drawn widened
static std::array<Mat3x4<float>, MaxTexMtx> s_gc2pcTex;
static std::array<Mat3x4<float>, MaxPTTexMtx> s_gc2pcPt;
static int gc2pc_rtexgen_off() noexcept {
  static int off = -1;
  if (off < 0) { const char* e = std::getenv("GC2PC_NO_RTEXGENFIX"); off = (e && *e == '1') ? 1 : 0; }
  return off;
}
extern "C" void gc2pc_rtexgen_factor(float f) noexcept {
  if (f != s_gc2pcF) { s_gc2pcF = f; g_gxState.dirty |= DirtyUniform; }
}
extern "C" void gc2pc_rtexgen_copy(const void* dest, int wide) noexcept {
  if (dest == nullptr) return;
  if (s_gc2pcCopy.size() > 8192 && !s_gc2pcCopy.count(dest)) s_gc2pcCopy.clear();   // a game that copies into fresh buffers forever
  auto [it, added] = s_gc2pcCopy.try_emplace(dest, wide != 0);
  if (added || it->second != (wide != 0)) { it->second = wide != 0; g_gxState.dirty |= DirtyUniform; }
}
extern "C" void gc2pc_rtexgen_alias(const void* src, const void* dst) noexcept {
  const auto it = src != nullptr ? s_gc2pcCopy.find(src) : s_gc2pcCopy.end();
  if (it != s_gc2pcCopy.end() && dst != nullptr) { const bool w = it->second; s_gc2pcCopy[dst] = w; g_gxState.dirty |= DirtyUniform; }
}
extern "C" void gc2pc_rtexgen_missing(const void* p, unsigned w, unsigned h, unsigned fmt) noexcept {
  if (p != nullptr && s_gc2pcCopy.count(p)) gc2pc_log_copy_missing(p, w, h, fmt);
}
static void gc2pc_rtexgen_prepare(const ShaderInfo& info) noexcept {
  s_gc2pcTex = g_gxState.texMtxs;
  s_gc2pcPt = g_gxState.ptTexMtxs;
  if (s_gc2pcCopy.empty()) return;
  const float f = gc2pc_rtexgen_off() ? 1.f : s_gc2pcF;
  const float k = 0.5f * (1.f - f);
  u8 kTex[MaxTexMtx] = {}, kPt[MaxPTTexMtx] = {};   // 2 = affine coordinate, 3 = projective, 0xff = used both ways: left alone
  for (u32 s = 0; s < g_gxState.numTevStages && s < MaxTevStages; ++s) {
    const auto& st = g_gxState.tevStages[s];
    const u32 mapRaw = static_cast<u32>(st.texMapId), coord = static_cast<u32>(st.texCoordId);
    if ((mapRaw & 0x100u) != 0 || mapRaw >= MaxTextures || coord >= MaxTexCoord) continue;
    const void* data = g_gxState.textures[mapRaw].texObj.data;
    const auto it = data != nullptr ? s_gc2pcCopy.find(data) : s_gc2pcCopy.end();
    if (it == s_gc2pcCopy.end()) continue;
    const auto& tcg = g_gxState.tcgs[coord];
    const bool aff = tcg.type == GX_TG_MTX2x4, proj = tcg.type == GX_TG_MTX3x4;
    int slot = -1;
    bool pt = false;
    if (!(aff || proj) || info.indexAttr.test(GX_VA_TEX0MTXIDX + coord)) {
      slot = -1;
    } else if (tcg.postMtx != GX_PTIDENTITY && tcg.postMtx >= GX_PTTEXMTX0) {
      slot = (static_cast<int>(tcg.postMtx) - static_cast<int>(GX_PTTEXMTX0)) / 3;
      pt = true;
      if (slot >= static_cast<int>(MaxPTTexMtx)) slot = -1;
    } else if (tcg.mtx >= GX_TEXMTX0 && tcg.mtx <= GX_TEXMTX9) {
      slot = (static_cast<int>(tcg.mtx) - static_cast<int>(GX_TEXMTX0)) / 3;
      if (slot >= static_cast<int>(MaxTexMtx)) slot = -1;
    }
    const bool fix = it->second && f != 1.f && slot >= 0;
    if (fix) {
      u8& kk = pt ? kPt[slot] : kTex[slot];
      const u8 want = aff ? 2 : 3;
      kk = (kk == 0 || kk == want) ? want : 0xff;
    }
    float r0[4] = {0.f, 0.f, 0.f, 0.f}, r2[4] = {0.f, 0.f, 0.f, 0.f};
    if (slot >= 0) {
      const Mat3x4<float>& m = pt ? g_gxState.ptTexMtxs[slot] : g_gxState.texMtxs[slot];
      for (int j = 0; j < 4; ++j) { r0[j] = m.m0[j]; r2[j] = m.m2[j]; }
    }
    gc2pc_log_copy_read(data, it->second ? 1 : 0, coord, static_cast<unsigned>(tcg.type), static_cast<unsigned>(tcg.mtx),
                        static_cast<unsigned>(tcg.postMtx), f, fix ? 1 : 0, r0, r2);
  }
  const auto apply = [f, k](Mat3x4<float>& m, u8 kind) {
    if (kind == 2) {          // s = row0 . p, no divide: s' = f*s + k
      for (int j = 0; j < 4; ++j) m.m0[j] *= f;
      m.m0[3] += k;
    } else if (kind == 3) {   // s/q with q = row2 . p: s' = f*s + k*q
      for (int j = 0; j < 4; ++j) m.m0[j] = f * m.m0[j] + k * m.m2[j];
    }
  };
  for (u32 i = 0; i < MaxTexMtx; ++i) apply(s_gc2pcTex[i], kTex[i]);
  for (u32 i = 0; i < MaxPTTexMtx; ++i) apply(s_gc2pcPt[i], kPt[i]);
}
