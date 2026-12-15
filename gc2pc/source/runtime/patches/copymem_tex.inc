/* T99z4 gc2pc_copymem: a texture read sees every EFB copy that was written into its memory (inserted into lib/gx/texture.cpp).
 *
 * On the console an EFB copy is just texels written to RAM, so a texture read from an address range shows whatever copies landed
 * in it, at the place their address puts them.  The renderer keeps each copy as a texture of its own, found only by the copy's
 * exact start address, and a later copy to the same address replaces the earlier one whatever its size and format.  Madagascar
 * lays one 640x480 RGBA8 texture (807480a0) over memory it fills with several copies: the copies at 807de0a0 and 807df4a0 are
 * its bottom-left and bottom-right quarters, and its depth-of-field pass "restores" each screen quarter by drawing that bottom
 * right quarter.  A Z24X8 copy made to 807480a0 in between had replaced the colour copy there, so each quarter showed its depth
 * as colour (pink and yellow bands over the whole picture).
 *
 * Now, when a draw reads a texture whose memory holds copies other than one plain copy at its start - several copies, a copy
 * further in, or a copy at its start in a different layout - the texture is composed on the GPU as the console's memory would
 * hold it: the memory's own bytes first when the start is not such a copy, then each copy in the order the copies were made,
 * at the texel position its address gives.  A copy counts when its texel layout is the read format's (same bytes per texel and
 * tile shape, same row length) and its values are what that format reads (RGBA8 <- RGBA8 / Z24X8 copies, I8 <- I8, R8, Z8...).
 * Palette (CI) reads and plain textures in RAM are not changed.  GC2PC_NO_COPYMEM=1 turns this off. */
namespace {
struct Gc2pcCmLayout {
  u32 bw = 0, bh = 0, bytes = 0;
};
Gc2pcCmLayout gc2pc_cm_layout(u32 fmt) noexcept {
  switch (fmt) {
  case GX_TF_I4:
    return {8, 8, 32};
  case GX_TF_I8:
  case GX_TF_IA4:
    return {8, 4, 32};
  case GX_TF_IA8:
  case GX_TF_RGB565:
  case GX_TF_RGB5A3:
    return {4, 4, 32};
  case GX_TF_RGBA8:
    return {4, 4, 64};
  default:
    return {};
  }
}
bool gc2pc_cm_compat(u32 rd, u32 cp) noexcept {
  switch (rd) {
  case GX_TF_RGBA8:
    return cp == GX_TF_RGBA8 || cp == GX_TF_Z24X8;
  case GX_TF_RGB565:
    return cp == GX_TF_RGB565;
  case GX_TF_RGB5A3:
    return cp == GX_TF_RGB5A3;
  case GX_TF_IA8:
    return cp == GX_TF_IA8 || cp == GX_TF_Z16 || cp == GX_CTF_RA8 || cp == GX_CTF_RG8 || cp == GX_CTF_GB8 || cp == GX_CTF_Z16L;
  case GX_TF_I8:
    return cp == GX_TF_I8 || cp == GX_TF_Z8 || cp == GX_CTF_A8 || cp == GX_CTF_R8 || cp == GX_CTF_G8 || cp == GX_CTF_B8 ||
           cp == GX_CTF_Z8M || cp == GX_CTF_Z8L;
  case GX_TF_IA4:
    return cp == GX_TF_IA4 || cp == GX_CTF_RA4;
  case GX_TF_I4:
    return cp == GX_TF_I4 || cp == GX_CTF_R4 || cp == GX_CTF_Z4;
  default:
    return false;
  }
}
struct Gc2pcCmPart {
  const GXState::CopyTextureRef* ref;
  u32 x, y, w, h;
};
struct Gc2pcCmEntry {
  gfx::TextureHandle dst;
  std::vector<uintptr_t> sig;
  uint64_t lastFrame = 0;
};
absl::flat_hash_map<std::tuple<uintptr_t, u32, u32, u32>, Gc2pcCmEntry> s_gc2pcCm;
} // namespace

gfx::TextureHandle gc2pc_copymem(const GXTexObj_& obj, const GXState::CopyTextureRef* exact) noexcept {
  static int gc2pcOff = -1;
  if (gc2pcOff < 0) {
    gc2pcOff = std::getenv("GC2PC_NO_COPYMEM") != nullptr ? 1 : 0;
  }
  if (gc2pcOff != 0 || obj.data == nullptr || g_gxState.copyTextures.empty()) {
    return {};
  }
  const u32 fmt = obj.format();
  const auto lay = gc2pc_cm_layout(fmt);
  const u32 W = obj.width(), H = obj.height();
  if (lay.bytes == 0 || W == 0 || H == 0) {
    return {};
  }
  const uintptr_t stride = static_cast<uintptr_t>((W + lay.bw - 1) / lay.bw) * lay.bytes;
  const uintptr_t A = reinterpret_cast<uintptr_t>(obj.data);
  const uintptr_t total = stride * ((H + lay.bh - 1) / lay.bh);
  std::vector<Gc2pcCmPart> parts;
  for (const auto& [p, ref] : g_gxState.copyTextures) {
    const uintptr_t d = reinterpret_cast<uintptr_t>(p);
    if (d < A || d >= A + total || !ref || ref.width == 0 || ref.height == 0 || !gc2pc_cm_compat(fmt, ref.key.format)) {
      continue;
    }
    if (static_cast<uintptr_t>((ref.width + lay.bw - 1) / lay.bw) * lay.bytes != stride || (d - A) % lay.bytes != 0) {
      continue; /* another row length: on the console its rows land scattered over this texture; not composed */
    }
    const u32 y = static_cast<u32>((d - A) / stride) * lay.bh;
    const u32 x = static_cast<u32>(((d - A) % stride) / lay.bytes) * lay.bw;
    if (x >= W || y >= H) {
      continue;
    }
    const u32 cw = std::min<u32>(W - x, std::max<u32>(1u, static_cast<u32>(std::lround(ref.gc2pcFracS * static_cast<float>(ref.width)))));
    const u32 ch = std::min<u32>(H - y, std::max<u32>(1u, static_cast<u32>(std::lround(ref.gc2pcFracT * static_cast<float>(ref.height)))));
    parts.push_back({&ref, x, y, cw, ch});
  }
  if (parts.empty()) {
    return {};
  }
  const bool exactPart = exact != nullptr && parts.size() == 1 && parts[0].ref == exact;
  if (exactPart && exact->width == W && exact->height == H) {
    return {}; /* one copy at the start in the read's own layout: the ordinary case */
  }
  std::sort(parts.begin(), parts.end(), [](const Gc2pcCmPart& a, const Gc2pcCmPart& b) { return a.ref->gc2pcSerial < b.ref->gc2pcSerial; });
  bool baseIsCopy = false;
  for (const auto& part : parts) {
    baseIsCopy = baseIsCopy || (part.x == 0 && part.y == 0 && part.ref == exact);
  }
  /* the memory's own bytes under the copies, when the start of the range is not one of them */
  gfx::TextureHandle base;
  if (!baseIsCopy && obj.has_data()) {
    base = texture::resolve_static_texture(obj);
  }
  const auto& first = *parts[0].ref;
  const float sx = static_cast<float>(first.handle->size.width) / static_cast<float>(first.width);
  const float sy = static_cast<float>(first.handle->size.height) / static_cast<float>(first.height);
  const u32 dw = std::max<u32>(1u, static_cast<u32>(std::lround(static_cast<float>(W) * sx)));
  const u32 dh = std::max<u32>(1u, static_cast<u32>(std::lround(static_cast<float>(H) * sy)));
  std::vector<uintptr_t> sig;
  sig.push_back(reinterpret_cast<uintptr_t>(base.get()));
  for (const auto& part : parts) {
    sig.push_back(reinterpret_cast<uintptr_t>(part.ref->handle.get()));
    sig.push_back(part.ref->revision);
    sig.push_back(part.ref->gc2pcSerial);
    sig.push_back((static_cast<uintptr_t>(part.x) << 32) | (static_cast<uintptr_t>(part.y) << 16) | part.w);
  }
  std::vector<Gc2pcCmPart> use;
  for (const auto& part : parts) {
    const float px = static_cast<float>(part.ref->handle->size.width) / static_cast<float>(part.ref->width);
    const float py = static_cast<float>(part.ref->handle->size.height) / static_cast<float>(part.ref->height);
    if (std::fabs(px - sx) <= 0.01f * sx && std::fabs(py - sy) <= 0.01f * sy) {
      use.push_back(part); /* (a copy made at another resolution scale is left out) */
    }
  }
  if (use.empty() && !base) {
    return {};
  }
  auto& entry = s_gc2pcCm[std::make_tuple(A, W, H, fmt)];
  entry.lastFrame = s_frameCount;
  if (entry.dst && entry.sig == sig && entry.dst->size.width == dw && entry.dst->size.height == dh) {
    return entry.dst;
  }
  if (!entry.dst || entry.dst->size.width != dw || entry.dst->size.height != dh) {
    entry.dst = gfx::new_render_texture(dw, dh, first.handle->gxFormat, "gc2pc copy memory");
  }
  entry.sig = std::move(sig);
  bool clear = true;
  if (base) {
    gfx::tex_copy_conv::gc2pc_queue_stitch({.src = base,
                             .dst = entry.dst,
                             .dstRect = {0.f, 0.f, static_cast<float>(dw), static_cast<float>(dh)},
                             .srcRect = {0.f, 0.f, static_cast<float>(base->size.width), static_cast<float>(base->size.height)},
                             .clear = true});
    clear = false;
  }
  unsigned used = 0;
  for (const auto& part : use) {
    const auto& ref = *part.ref;
    const float px = static_cast<float>(ref.handle->size.width) / static_cast<float>(ref.width);
    const float py = static_cast<float>(ref.handle->size.height) / static_cast<float>(ref.height);
    gfx::tex_copy_conv::gc2pc_queue_stitch({.src = ref.handle,
                             .dst = entry.dst,
                             .dstRect = {std::round(static_cast<float>(part.x) * sx), std::round(static_cast<float>(part.y) * sy),
                                         std::round(static_cast<float>(part.w) * sx), std::round(static_cast<float>(part.h) * sy)},
                             .srcRect = {0.f, 0.f, std::round(static_cast<float>(part.w) * px), std::round(static_cast<float>(part.h) * py)},
                             .clear = clear});
    clear = false;
    ++used;
  }
  static unsigned gc2pcLogged = 0;
  if (gc2pcLogged < 8) {
    ++gc2pcLogged;
    std::fprintf(stderr, "[aurora] T99z4: texture %p %ux%u (format %u) is read over %u EFB cop%s in its memory%s: composed as the console's memory holds it\n",
                 obj.data, W, H, fmt, used, used == 1 ? "y" : "ies", base ? " (and the memory's own bytes)" : "");
  }
  if (s_gc2pcCm.size() > 64) {
    for (auto it = s_gc2pcCm.begin(); it != s_gc2pcCm.end();) {
      if (it->second.lastFrame + 120 < s_frameCount) {
        s_gc2pcCm.erase(it++);
      } else {
        ++it;
      }
    }
  }
  return entry.dst;
}
