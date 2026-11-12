// GX texture formats -> RGBA8 (YAGCD "Texture formats"; tiled blocks, big-endian texels).
#pragma once
#include <cstdint>

namespace wrc::gpu {

enum TexFmt : uint32_t {
  kI4 = 0x0, kI8 = 0x1, kIA4 = 0x2, kIA8 = 0x3, kRGB565 = 0x4, kRGB5A3 = 0x5, kRGBA8 = 0x6,
  kC4 = 0x8, kC8 = 0x9, kC14X2 = 0xA, kCMPR = 0xE,
};

// Decodes one level (w x h) from src into out (w * h RGBA8, bytes R G B A). tlut: TMEM palette
// (big-endian u16 entries) for C4 / C8 / C14X2 with tlut_fmt 0 IA8, 1 RGB565, 2 RGB5A3.
// Returns false for an unknown format (out untouched).
bool decode_texture(uint32_t fmt, uint32_t w, uint32_t h, const uint8_t* src, const uint8_t* tlut, uint32_t tlut_fmt,
                    uint32_t* out);

// Bytes one level occupies in memory (whole blocks).
uint32_t level_bytes(uint32_t fmt, uint32_t w, uint32_t h);

}  // namespace wrc::gpu
