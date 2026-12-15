// gc2pc_arrcache (T99e): one upload per indexed vertex array (guest address) per renderer frame.
// Aurora keeps an uploaded range per attribute slot and drops it whenever the slot points at another array, so a game that switches
// arrays between hundreds of draws or display lists every frame (Tak and the Power of Juju: ~1300 GXSetArray and ~1150 list calls a
// frame, Tiger Woods PGA Tour 2005) uploaded the same arrays again and again: the per-frame upload buffer overflowed, draws were dropped
// and the runtime finished frames early (partial frames on screen: flashing).  An array already uploaded this frame, at least as far as
// the draw needs, is reused.  GXInvalidateVtxCache (the game rewrote vertex data) and a new frame empty the cache.
// GC2PC_NO_ARRCACHE=1 = old behaviour.
// (the includes it needs - <cstdlib>, <unordered_map>, ../gfx/frame.hpp - are added at the top of the file by the CMake step)
struct Gc2pcArrUp { gfx::Range range; size_t size; };
static std::unordered_map<const void*, Gc2pcArrUp> sGc2pcArrUps;
static uint32_t sGc2pcArrFrame = UINT32_MAX;
static void gc2pc_arrcache_clear() noexcept { sGc2pcArrUps.clear(); }
static gfx::Range gc2pc_arrcache_push(const void* data, size_t size) noexcept {
  static int off = -1;
  if (off < 0) { const char* e = std::getenv("GC2PC_NO_ARRCACHE"); off = (e && *e == '1') ? 1 : 0; }
  if (off || data == nullptr) return gfx::push_storage(static_cast<const uint8_t*>(data), size);
  const uint32_t fr = gfx::current_frame();
  if (fr != sGc2pcArrFrame) { sGc2pcArrUps.clear(); sGc2pcArrFrame = fr; }
  if (sGc2pcArrUps.size() > 65536) sGc2pcArrUps.clear();
  auto it = sGc2pcArrUps.find(data);
  if (it != sGc2pcArrUps.end() && it->second.size >= size && it->second.range.size != 0) return it->second.range;
  const gfx::Range r = gfx::push_storage(static_cast<const uint8_t*>(data), size);
  sGc2pcArrUps[data] = Gc2pcArrUp{r, size};
  return r;
}
