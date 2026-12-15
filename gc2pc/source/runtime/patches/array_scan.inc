// ttyd: exact-size upload of indexed GX vertex arrays (instead of the whole array per draw).
static u32 sTtydNeed[GX_VA_TEX7 + 1];
static void ttyd_scan_indices(const uint8_t* d, u32 count, u32 vtxSize) noexcept {
  for (auto& n : sTtydNeed) n = 0;
  if (vtxSize == 0 || count == 0) return;
  struct Ref { int attr; u32 off; u8 width; u8 n; };
  Ref refs[GX_VA_TEX7 + 1];
  int nrefs = 0;
  u32 off = 0;
  const auto& vtxFmt = g_gxState.vtxFmts[g_gxState.lastVtxFmt];
  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {
    const auto& attrFmt = vtxFmt.attrs[i];
    switch (g_gxState.vtxDesc[i]) {
    case GX_DIRECT:
      off += comp_type_size(static_cast<GXAttr>(i), attrFmt.type) * comp_cnt_count(static_cast<GXAttr>(i), attrFmt.cnt);
      break;
    case GX_INDEX8: case GX_INDEX16: {
      const u8 w = g_gxState.vtxDesc[i] == GX_INDEX8 ? 1 : 2;
      const u8 n = (i == GX_VA_NRM && attrFmt.cnt == GX_NRM_NBT3) ? 3 : 1;
      if (i >= GX_VA_POS) refs[nrefs++] = {i, off, w, n};
      off += static_cast<u32>(w) * n;
      break;
    }
    default: break;
    }
  }
  for (int r = 0; r < nrefs; ++r) {
    u32 mx = 0;
    for (u32 v = 0; v < count; ++v) {
      for (u8 k = 0; k < refs[r].n; ++k) {
        const uint8_t* p = d + static_cast<size_t>(v) * vtxSize + refs[r].off + k * refs[r].width;
        const u32 idx = refs[r].width == 1 ? p[0] : ((static_cast<u32>(p[0]) << 8) | p[1]);
        if (idx > mx) mx = idx;
      }
    }
    const auto& arr = g_gxState.arrays[refs[r].attr];
    u32 need = (mx + 1) * (arr.stride ? arr.stride : 1);
    if (need > arr.size) need = arr.size;
    sTtydNeed[refs[r].attr] = need;
  }
}
static bool ttyd_arrays_cover() noexcept {
  for (int i = GX_VA_POS; i <= GX_VA_TEX7; ++i)
    if (sTtydNeed[i] > g_gxState.arrays[i].cachedRange.size) return false;
  return true;
}
