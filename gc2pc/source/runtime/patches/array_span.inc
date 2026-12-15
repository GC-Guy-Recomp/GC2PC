// gc2pc_arrspan (T99h): upload only the span of an indexed vertex array a draw reads, not everything from its first byte.
// ttyd_scan_indices sizes each upload as (highest index + 1) * stride, from the start of the array.  A game that draws many small pieces
// out of one big shared array, each reading a little further into it, uploaded a growing prefix of the array for every piece.
// Tak and the Power of Juju: about 3,400 one-triangle display lists a frame, each needing 10-11 KB of its array, filled the 96 MB
// per-frame upload buffer.  The runtime then finished frames early (half-drawn frames on screen: the flashing) and the renderer
// dropped draws ("staging buffer overflow").  Now an upload starts at the lowest index the draw reads (rounded down to 32 bytes).  The
// shader adds index * stride to the array's start, in 32-bit arithmetic that wraps, so the start is given as (where the span was put
// - the span's first byte).  Spans already uploaded this frame are reused when they cover the draw (the same array data
// pointer), as gc2pc_arrcache does for whole arrays.  GC2PC_NO_ARRSPAN=1 = old behaviour.
static u32 sGc2pcSpanLo[GX_VA_TEX7 + 1];   // lowest byte (32-byte aligned) the current draw reads, per attribute
struct Gc2pcSpanSlot { u32 offset, size, lo; };
static Gc2pcSpanSlot sGc2pcSpanSlot[GX_VA_TEX7 + 1];   // the span the slot's cachedRange holds (when the range is one of ours)
struct Gc2pcSpanUp { gfx::Range range; u32 lo, end; };
static std::unordered_map<const void*, Gc2pcSpanUp> sGc2pcSpanUps;
static uint32_t sGc2pcSpanFrame = UINT32_MAX;
static bool gc2pc_arrspan_on() noexcept {
  static int on = -1;
  if (on < 0) { const char* e = std::getenv("GC2PC_NO_ARRSPAN"); on = (e && *e == '1') ? 0 : 1; }
  return on != 0;
}
// the first byte of the array a slot's cached range starts with (0 = the range holds the array from its start)
static u32 gc2pc_span_lo(int i, const gfx::Range& r) noexcept {
  if (i < 0 || i > GX_VA_TEX7 || r.size == 0) return 0;
  const auto& s = sGc2pcSpanSlot[i];
  return (s.offset == r.offset && s.size == r.size) ? s.lo : 0;
}
// does the slot's cached range hold everything the current draw reads?
static bool gc2pc_span_covers(int i, const gfx::Range& r, u32 need) noexcept {
  if (need == 0) return r.size != 0 || i < GX_VA_POS;
  if (r.size == 0) return false;
  const u32 lo = gc2pc_span_lo(i, r);
  return lo <= sGc2pcSpanLo[i] && static_cast<u64>(lo) + r.size >= need;
}
static gfx::Range gc2pc_span_push(int i, const void* data, u32 end, u32 fullSize) noexcept {
  if (end == 0) end = fullSize;
  u32 lo = sGc2pcSpanLo[i];
  if (lo >= end) lo = 0;
  gfx::Range r;
  if (data == nullptr || lo < 256) {   // small offset: the whole prefix, as before (shared with gc2pc_arrcache)
    r = gc2pc_arrcache_push(data, end);
    lo = 0;
  } else {
    const uint32_t fr = gfx::current_frame();
    if (fr != sGc2pcSpanFrame) { sGc2pcSpanUps.clear(); sGc2pcSpanFrame = fr; }
    if (sGc2pcSpanUps.size() > 65536) sGc2pcSpanUps.clear();
    auto it = sGc2pcSpanUps.find(data);
    if (it != sGc2pcSpanUps.end() && it->second.range.size != 0 && it->second.lo <= lo && it->second.end >= end) {
      r = it->second.range; lo = it->second.lo;
    } else {
      if (it != sGc2pcSpanUps.end() && it->second.range.size != 0) {   // grow the span this array already has this frame
        if (it->second.lo < lo) lo = it->second.lo;
        if (it->second.end > end) end = it->second.end;
      }
      r = gfx::push_storage(static_cast<const uint8_t*>(data) + lo, end - lo);
      if (r.size != 0) sGc2pcSpanUps[data] = Gc2pcSpanUp{r, lo, end};
    }
  }
  sGc2pcSpanSlot[i] = Gc2pcSpanSlot{r.offset, r.size, lo};
  return r;
}
static void gc2pc_span_clear() noexcept { sGc2pcSpanUps.clear(); }
// the lowest index each indexed attribute is read at by this draw (same walk as ttyd_scan_indices)
static void gc2pc_span_scan(const uint8_t* d, u32 count, u32 vtxSize) noexcept {
  for (auto& n : sGc2pcSpanLo) n = 0;
  if (!gc2pc_arrspan_on() || vtxSize == 0 || count == 0) return;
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
    u32 mn = 0xffffffffu;
    for (u32 v = 0; v < count; ++v) {
      for (u8 k = 0; k < refs[r].n; ++k) {
        const uint8_t* p = d + static_cast<size_t>(v) * vtxSize + refs[r].off + k * refs[r].width;
        const u32 idx = refs[r].width == 1 ? p[0] : ((static_cast<u32>(p[0]) << 8) | p[1]);
        if (idx < mn) mn = idx;
      }
    }
    const auto& arr = g_gxState.arrays[refs[r].attr];
    if (mn == 0xffffffffu || arr.stride == 0) continue;
    sGc2pcSpanLo[refs[r].attr] = (mn * arr.stride) & ~31u;
  }
}
