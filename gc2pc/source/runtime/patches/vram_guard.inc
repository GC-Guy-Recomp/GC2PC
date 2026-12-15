/* gc2pc_vramguard (inserted into Aurora lib/gx/texture.cpp before texture::end_frame).
 *
 * 1. Texture statistics summed over 300 frames (the old line showed one frame only, so a burst between two prints was
 *    invisible) plus every live GPU texture (gfx::gc2pc_live_tex_*, counted in TextureRef).
 * 2. A video-memory guard: when the live textures pass the budget (GC2PC_VRAM_MB, default 3072) or the GPU reported
 *    out-of-memory (webgpu error callback -> gc2pc_request_vram_purge(2)), every cached texture is released and rebuilt
 *    on demand: a hitch instead of a crash (Super Mario Strikers ran a 16 GB card out of memory at match start).  If the
 *    live total does not fall afterwards, the textures are held outside these caches and the log says so. */
std::atomic<int> s_gc2pcPurge{0};
void gc2pc_request_vram_purge(int why) noexcept {
  int cur = s_gc2pcPurge.load();
  while (cur < why && !s_gc2pcPurge.compare_exchange_weak(cur, why)) {}
}
static void gc2pc_frame_stats() noexcept {
  static TextureStats acc{};
  static uint64_t frames = 0;
  acc.uploadBytes += s_stats.uploadBytes;
  acc.hashedBytes += s_stats.hashedBytes;
  acc.misses += s_stats.misses;
  acc.evictions += s_stats.evictions;
  acc.objectHits += s_stats.objectHits;
  acc.contentHits += s_stats.contentHits;
  ++frames;
  const int64_t liveBytes = gfx::gc2pc_live_tex_bytes.load(), liveCount = gfx::gc2pc_live_tex_count.load();
  if (frames >= 300) {
    fprintf(stderr, "[texstats] frames %llu-%llu: upload %llu MB, hashed %llu MB, new textures %llu, object hits %llu, content hits %llu, "
                    "evictions %llu | content cache %llu MB / %llu, copy cache %llu MB / %llu, objects %zu | live GPU textures %lld (%lld MB)\n",
            (unsigned long long)(s_frameCount + 1 - frames), (unsigned long long)s_frameCount, (unsigned long long)(acc.uploadBytes >> 20),
            (unsigned long long)(acc.hashedBytes >> 20), (unsigned long long)acc.misses, (unsigned long long)acc.objectHits,
            (unsigned long long)acc.contentHits, (unsigned long long)acc.evictions, (unsigned long long)(s_stats.contentCacheBytes >> 20),
            (unsigned long long)s_stats.contentCacheEntries, (unsigned long long)(s_stats.copyCacheBytes >> 20),
            (unsigned long long)s_stats.copyCacheEntries, (size_t)s_textureObjectCaches.size(), (long long)liveCount, (long long)(liveBytes >> 20));
    acc = {};
    frames = 0;
  }
  static const int64_t budget = [] {
    const char* e = getenv("GC2PC_VRAM_MB");
    const long v = e ? atol(e) : 0;
    return (int64_t)(v >= 256 ? v : 3072) << 20;
  }();
  static uint64_t lastPurge = 0, nLog = 0;
  static int64_t afterPurge = -1;
  if (afterPurge >= 0 && s_frameCount == lastPurge + 3) {   /* a few frames later: did it help? */
    if (nLog < 60)
      fprintf(stderr, "[vram] after releasing: %lld MB in %lld textures%s\n", (long long)(liveBytes >> 20), (long long)liveCount,
              liveBytes > afterPurge * 3 / 4 ? " - still held elsewhere (not by the texture caches)" : "");
    afterPurge = -1;
  }
  int why = s_gc2pcPurge.exchange(0);
  if (!why && liveBytes > budget && s_frameCount > lastPurge + 300) why = 1;
  if (!why) return;
  if (nLog++ < 60)
    fprintf(stderr, "[vram] %s: %lld MB in %lld live textures (budget %lld MB) - releasing all cached textures\n",
            why == 2 ? "the GPU ran out of video memory" : "over the video-memory budget", (long long)(liveBytes >> 20),
            (long long)liveCount, (long long)(budget >> 20));
  lastPurge = s_frameCount;
  afterPurge = liveBytes;
  s_textureObjectCaches.clear();
  s_replacementUsers.clear();
  s_tlutObjectCaches.clear();
  s_sourceKeyCache.clear();
  s_contentCache.clear();
  if (why == 2) {
    g_gxState.copyTextures.clear();
    s_copyCache.clear();
  }
  for (auto& b : g_gxState.textures) b = {};
  update_cache_stats();
  ++s_bindGeneration;
}
