// gc2pc_invalhash (T96 trial): GXInvalidateVtxCache no longer throws away every vertex array the renderer has already
// uploaded this frame.  On the console it only empties a small vertex cache, and the GPU reads RAM again; Aurora instead
// re-uploaded each array in full at the next draw.  A game that invalidates before every model (Tiger Woods PGA Tour 2005:
// ~500 KB course arrays, hundreds of display-list calls a frame) filled the 96 MB per-frame upload buffer ("staging buffer
// overflow ... draw dropped", frames ended early) and the match was drawn with pieces missing.  Now each array's bytes are
// compared with what was uploaded (a 64-bit hash taken at upload time) when it is next used, and uploaded again only if they
// changed: the same picture as before, without the copies.  GC2PC_NO_INVALHASH=1 = old behaviour.
static bool sTtydInvVerify[GX_VA_MAX_ATTR];
static u32 sTtydInvSize[GX_VA_MAX_ATTR];
static u64 sTtydInvHash[GX_VA_MAX_ATTR];
static bool sTtydInvSeen = false;
static bool ttyd_inval_hash_on() noexcept {
  static int on = -1;
  if (on < 0) on = std::getenv("GC2PC_NO_INVALHASH") == nullptr ? 1 : 0;
  return on != 0;
}
static void ttyd_inval_mark() noexcept {
  sTtydInvSeen = true;
  for (int k = 0; k < GX_VA_MAX_ATTR; ++k) sTtydInvVerify[k] = true;
}
static void ttyd_inval_check(int i, const void* data, gfx::Range& r) noexcept {
  if (i < 0 || i >= GX_VA_MAX_ATTR || !sTtydInvVerify[i]) return;
  sTtydInvVerify[i] = false;
  if (r.size == 0) return;
  if (data == nullptr || sTtydInvSize[i] != r.size || XXH3_64bits(data, r.size) != sTtydInvHash[i]) r = {};
}
static void ttyd_inval_note(int i, const void* data, const gfx::Range& r) noexcept {
  if (i < 0 || i >= GX_VA_MAX_ATTR) return;
  if (!sTtydInvSeen || r.size == 0 || data == nullptr) { sTtydInvSize[i] = 0; return; }
  sTtydInvHash[i] = XXH3_64bits(data, r.size);
  sTtydInvSize[i] = r.size;
}
