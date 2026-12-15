/* gc2pc_rawtex: textures and palettes the game sets with raw GPU register writes (inserted into lib/gx/texture.cpp).
 *
 * The renderer learns where a texture's data lives from a side command that its own GXLoadTexObj/GXLoadTlut emit after
 * the register writes; those always carry a zero address in the TX_SETIMAGE3 register.  Code that writes the registers
 * itself - display lists built by the game (JSystem's J3DGDSetTexImgPtr / J3DGDLoadTlut in Super Mario Sunshine and the
 * other JSystem games), or the game's own translated copy of an SDK texture function - puts the real physical address
 * there and sends no side command.  Without this the renderer kept the previous texture's pointer and decoded it with
 * the new size and format (Sunshine's noise / rainbow / solid-colour textures).
 *
 * Raw textures are flagged 0x40 in the slot; their data is the guest memory at the register's address, and their
 * palette is whatever was loaded into the texture-memory location named by the map's TLUT register (BP 0x98-0x9B,
 * 0xB8-0xBB), the way the hardware does it. */
extern "C" const void* gc2pc_guest_ptr(unsigned int addr, unsigned int* avail);
extern "C" unsigned gc2pc_raw_version(const void* p, unsigned bytes);
struct Gc2pcRawTlut { const void* data = nullptr; u16 n = 0; };
static Gc2pcRawTlut s_gc2pcRawTlut[1024];
static constexpr u8 kGc2pcTlutReg[8] = {0x98, 0x99, 0x9A, 0x9B, 0xB8, 0xB9, 0xBA, 0xBB};

void gc2pc_rawtlut_load(unsigned idx, unsigned load0, unsigned n) noexcept {   /* BP 0x65 with an SDK texture-memory offset */
  auto& t = s_gc2pcRawTlut[idx & 1023];
  t.data = gc2pc_guest_ptr((load0 & 0x1fffffu) << 5, nullptr);
  t.n = static_cast<u16>(n);
  g_gxState.dirty |= DirtyTextures;
}

void gc2pc_rawtex_image3(unsigned map, unsigned value) noexcept {   /* BP TX_SETIMAGE3 */
  if (map >= MaxTextures) return;
  auto& slot = g_gxState.loadedTextures[map];
  const u32 addr = (value & 0x1fffffu) << 5;
  if (addr == 0) {   /* the renderer's own texture object: its side command follows with the host pointer */
    slot.flags &= ~0x40u;
    return;
  }
  const void* p = gc2pc_guest_ptr(addr, nullptr);
  if (p == nullptr) return;
  slot.data = p;
  slot.mWidth = 0;
  slot.mHeight = 0;
  slot.mFormat = gfx::InvalidTextureFormat;
  slot.texObjId = 0;
  slot.texDataVersion = 0;
  slot.flags = static_cast<u8>((slot.flags & ~0x80u) | 0x40u);
  g_gxState.dirty |= DirtyTextures;
}

/* the state a raw slot is resolved from at draw time: mip flag from the min filter, palette from texture memory */
static bool gc2pc_raw_prepare(GXTexObj_& obj, u32 map, GXTlutObj_& tlut) noexcept {
  if ((obj.flags & 0x40u) == 0) return false;
  const u32 code = (obj.mode0 >> 5) & 7;   /* hardware min filter: 1,2,5,6 use mipmaps */
  obj.flags = static_cast<u8>((obj.flags & ~1u) | ((code == 1 || code == 2 || code == 5 || code == 6) ? 1u : 0u));
  const u32 reg = g_gxState.bpRegCache[kGc2pcTlutReg[map & 7]];
  obj.userData = reinterpret_cast<const void*>(static_cast<uintptr_t>(reg & 0xfffu));
  const auto& rt = s_gc2pcRawTlut[reg & 0x3ffu];
  tlut = {};
  tlut.data = rt.data;
  tlut.numEntries = rt.n;
  tlut.format = static_cast<GXTlutFmt>((reg >> 10) & 3u);
  return true;
}
