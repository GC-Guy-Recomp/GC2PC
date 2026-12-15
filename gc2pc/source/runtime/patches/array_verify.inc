// gc2pc_arrverify (T99z10): an upload in the per-frame vertex array cache (gc2pc_arrcache) is reused after GXInvalidateVtxCache only
// if the array's bytes are still the ones uploaded.  The cache keeps one upload per array address for the whole renderer frame.  It
// was meant to be emptied by every GXInvalidateVtxCache, but in a renderer copy that already had gc2pc_invalhash that step did not
// apply, and gc2pc_invalhash only re-checks an array while its attribute slot still points at it.  A game that draws from an
// array, points the slot elsewhere, rewrites the array with the CPU, invalidates and draws from it again got the first upload back:
// last frame's or empty positions (Super Mario Sunshine's FLUDD stream: its shadows on the ground were drawn, the water never was).
// GC2PC_NO_ARRVERIFY=1 = before.
struct Gc2pcArrSig { u64 hash; size_t size; uint32_t epoch; };
static std::unordered_map<const void*, Gc2pcArrSig> sGc2pcArrSigs;
static uint32_t sGc2pcArrEpoch = 1;
static bool gc2pc_arrverify_off() noexcept {
  static int off = -1;
  if (off < 0) { const char* e = std::getenv("GC2PC_NO_ARRVERIFY"); off = (e && *e == '1') ? 1 : 0; }
  return off != 0;
}
static void gc2pc_arrverify_bump() noexcept { ++sGc2pcArrEpoch; }
static void gc2pc_arrverify_note(const void* data, size_t size) noexcept {
  if (gc2pc_arrverify_off() || data == nullptr) return;
  if (sGc2pcArrSigs.size() > 65536) sGc2pcArrSigs.clear();
  sGc2pcArrSigs[data] = Gc2pcArrSig{XXH3_64bits(data, size), size, sGc2pcArrEpoch};
}
static bool gc2pc_arrverify_same(const void* data) noexcept {
  if (gc2pc_arrverify_off() || data == nullptr) return true;
  auto it = sGc2pcArrSigs.find(data);
  if (it == sGc2pcArrSigs.end()) return false;                 // no record of what was uploaded: upload again
  if (it->second.epoch == sGc2pcArrEpoch) return true;          // no invalidate since the upload (or since the last check)
  if (XXH3_64bits(data, it->second.size) != it->second.hash) {
    static unsigned nl = 0;
    if (nl++ < 3) std::fprintf(stderr, "[aurora] T99z10: a vertex array the game rewrote (%zu bytes) is uploaded again instead of reusing this frame's copy\n", it->second.size);
    return false;
  }
  it->second.epoch = sGc2pcArrEpoch;
  return true;
}
