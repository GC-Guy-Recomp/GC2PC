#pragma once
#include <cstdint>
#include <cstddef>
extern "C" {
int hdtex_init(const char* dir);       /* index a texture-pack folder; returns number of PNG replacements (0 = disabled) */
const void* hdtex_find(const uint8_t* data, uint32_t w, uint32_t h, uint32_t fmt, int mip, const uint8_t* tlut,
                       uint32_t tlut_entries, uint32_t* out_w, uint32_t* out_h, int* pending);   /* GX RGBA8-encoded image or null; *pending=1: still decoding, ask again later */
void hdtex_stats(unsigned* hits, unsigned* misses);
}
uint64_t hdtex_xxh64(const uint8_t* p, size_t len);
uint32_t hdtex_texture_size(uint32_t w, uint32_t h, uint32_t fmt);
