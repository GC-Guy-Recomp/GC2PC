// gc2pc_arrgrow (T99i): an indexed vertex array that a frame keeps reading further into is uploaded in doubling steps.
// Tak and the Power of Juju draws ~3,400 one-triangle display lists a frame out of a few shared arrays, each piece a few
// vertices further in.  ttyd_scan_indices sizes an upload as (highest index + 1) x stride from the array's start, and
// gc2pc_arrcache (T99e) reuses an upload only while it is large enough, so every piece uploaded the array's whole start again,
// a few dozen bytes longer each time (~11 KB x 3 arrays x 3,400 pieces).  The 96 MB per-frame upload buffer filled, draws were
// dropped and the runtime finished frames early, which showed half-drawn pictures: rapid flashing in gameplay.
// Now, when a draw needs more of an array than this frame's upload holds, the new upload is at least twice as long (and at
// least 4 KB longer), up to the array's size, so each array is uploaded a handful of times per frame.  Addresses do not change:
// every upload still starts at the array's first byte, as before.
// A changed array found after GXInvalidateVtxCache (gc2pc_invalhash) also drops that array's upload from the cache, so the
// longer uploads cannot be reused once the game has rewritten the bytes.
// GC2PC_NO_ARRGROW=1 = T99e behaviour.
static size_t sGc2pcGrowBytes = 0, sGc2pcGrowLastBytes = 0;
static unsigned sGc2pcGrowCount = 0, sGc2pcGrowLastCount = 0;
static uint32_t sGc2pcGrowFrame = UINT32_MAX;
static bool gc2pc_arrgrow_off() noexcept {
  static int off = -1;
  if (off < 0) { const char* e = std::getenv("GC2PC_NO_ARRGROW"); off = (e && *e == '1') ? 1 : 0; }
  return off != 0;
}
static void gc2pc_arrcache_forget(const void* data) noexcept { if (!gc2pc_arrgrow_off()) sGc2pcArrUps.erase(data); }
static gfx::Range gc2pc_arrgrow_push(const void* data, size_t need, size_t cap) noexcept {
  if (gc2pc_arrgrow_off() || data == nullptr) return gc2pc_arrcache_push(data, need);
  const uint32_t fr = gfx::current_frame();
  if (fr != sGc2pcGrowFrame) {
    if (sGc2pcGrowFrame != UINT32_MAX) { sGc2pcGrowLastBytes = sGc2pcGrowBytes; sGc2pcGrowLastCount = sGc2pcGrowCount; }
    sGc2pcGrowBytes = 0; sGc2pcGrowCount = 0; sGc2pcGrowFrame = fr;
    static uint32_t nextLog = 600;
    if (fr >= nextLog) {
      nextLog = fr + 1800;
      std::fprintf(stderr, "[aurora] T99i: indexed vertex arrays uploaded %.1f MB in the last frame (%u uploads grown in doubling steps)\n",
                   static_cast<double>(sGc2pcGrowLastBytes) / 1048576.0, sGc2pcGrowLastCount);
    }
    if (fr != sGc2pcArrFrame) { sGc2pcArrUps.clear(); sGc2pcArrFrame = fr; }
  }
  auto it = sGc2pcArrUps.find(data);
  if (it != sGc2pcArrUps.end() && it->second.range.size != 0 && it->second.size < need) {
    const size_t old = it->second.size;
    size_t grown = old * 2 > old + 4096 ? old * 2 : old + 4096;
    if (grown > cap) grown = cap;
    if (grown > need) {
      static unsigned nl = 0;
      if (nl++ < 3)
        std::fprintf(stderr, "[aurora] T99i: a vertex array is read further in again in the same frame (%zu -> %zu bytes): uploading %zu bytes so the next pieces fit\n",
                     old, need, grown);
      need = grown;
    }
    sGc2pcGrowCount++;
  }
  const bool reuse = it != sGc2pcArrUps.end() && it->second.size >= need && it->second.range.size != 0;
  if (!reuse) sGc2pcGrowBytes += need;
  return gc2pc_arrcache_push(data, need);
}
