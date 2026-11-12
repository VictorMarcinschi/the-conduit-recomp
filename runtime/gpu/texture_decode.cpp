// GX texture decoding (facts: YAGCD "Texture formats").
//   I4 8x8 4 bpp (high nibble first), I8 8x4, IA4 8x4 (alpha high nibble), IA8 4x4 (alpha, I),
//   RGB565 4x4, RGB5A3 4x4 (bit 15: RGB555 opaque, else ARGB3444), RGBA8 4x4 in two 32-byte
//   halves (AR pairs, then GB pairs), C4 8x8 / C8 8x4 / C14X2 4x4 palette indices, CMPR 8x8 made
//   of four DXT1-like 4x4 sub-blocks (TL, TR, BL, BR) with big-endian colours and 2-bit indices,
//   most significant first.
#include "gpu/texture_decode.h"

#include <cstring>

namespace wrc::gpu {
namespace {
inline uint32_t rgba(uint32_t r, uint32_t g, uint32_t b, uint32_t a) { return r | g << 8 | b << 16 | a << 24; }
inline uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
inline uint32_t x5(uint32_t v) { return (v << 3) | (v >> 2); }
inline uint32_t x6(uint32_t v) { return (v << 2) | (v >> 4); }
inline uint32_t x4(uint32_t v) { return v * 17; }
inline uint32_t x3(uint32_t v) { return (v << 5) | (v << 2) | (v >> 1); }

uint32_t rgb565(uint16_t v) { return rgba(x5(v >> 11), x6((v >> 5) & 63), x5(v & 31), 255); }
uint32_t rgb5a3(uint16_t v) {
  if (v & 0x8000) return rgba(x5((v >> 10) & 31), x5((v >> 5) & 31), x5(v & 31), 255);
  return rgba(x4((v >> 8) & 15), x4((v >> 4) & 15), x4(v & 15), x3((v >> 12) & 7));
}
uint32_t ia8(uint16_t v) {
  uint32_t i = v & 255;
  return rgba(i, i, i, v >> 8);
}
uint32_t palette(const uint8_t* tlut, uint32_t fmt, uint32_t index) {
  uint16_t v = be16(tlut + 2 * index);
  return fmt == 0 ? ia8(v) : fmt == 1 ? rgb565(v) : rgb5a3(v);
}

void block_dims(uint32_t fmt, uint32_t& bw, uint32_t& bh, uint32_t& bytes) {
  bw = 4, bh = 4, bytes = 32;
  switch (fmt) {
    case kI4: case kC4: case kCMPR: bw = 8; bh = 8; break;
    case kI8: case kIA4: case kC8: bw = 8; bh = 4; break;
    case kRGBA8: bytes = 64; break;
    default: break;
  }
}

void cmpr_sub(const uint8_t* s, uint32_t* out, uint32_t stride, uint32_t w, uint32_t h, uint32_t x0, uint32_t y0) {
  uint16_t c0 = be16(s), c1 = be16(s + 2);
  uint32_t p[4];
  uint32_t r0 = x5(c0 >> 11), g0 = x6((c0 >> 5) & 63), b0 = x5(c0 & 31);
  uint32_t r1 = x5(c1 >> 11), g1 = x6((c1 >> 5) & 63), b1 = x5(c1 & 31);
  p[0] = rgba(r0, g0, b0, 255);
  p[1] = rgba(r1, g1, b1, 255);
  if (c0 > c1) {
    p[2] = rgba((2 * r0 + r1) / 3, (2 * g0 + g1) / 3, (2 * b0 + b1) / 3, 255);
    p[3] = rgba((r0 + 2 * r1) / 3, (g0 + 2 * g1) / 3, (b0 + 2 * b1) / 3, 255);
  } else {
    p[2] = rgba((r0 + r1) / 2, (g0 + g1) / 2, (b0 + b1) / 2, 255);
    p[3] = rgba((r0 + r1) / 2, (g0 + g1) / 2, (b0 + b1) / 2, 0);
  }
  for (uint32_t y = 0; y < 4; ++y) {
    uint8_t bits = s[4 + y];
    for (uint32_t x = 0; x < 4; ++x) {
      uint32_t px = x0 + x, py = y0 + y;
      if (px < w && py < h) out[py * stride + px] = p[(bits >> (6 - 2 * x)) & 3];
    }
  }
}
}  // namespace

uint32_t level_bytes(uint32_t fmt, uint32_t w, uint32_t h) {
  uint32_t bw, bh, bytes;
  block_dims(fmt, bw, bh, bytes);
  return ((w + bw - 1) / bw) * ((h + bh - 1) / bh) * bytes;
}

bool decode_texture(uint32_t fmt, uint32_t w, uint32_t h, const uint8_t* src, const uint8_t* tlut, uint32_t tlut_fmt,
                    uint32_t* out) {
  uint32_t bw, bh, bytes;
  block_dims(fmt, bw, bh, bytes);
  switch (fmt) {
    case kI4: case kI8: case kIA4: case kIA8: case kRGB565: case kRGB5A3: case kRGBA8:
    case kC4: case kC8: case kC14X2: case kCMPR: break;
    default: return false;
  }
  uint32_t bx_n = (w + bw - 1) / bw, by_n = (h + bh - 1) / bh;
  for (uint32_t by = 0; by < by_n; ++by) {
    for (uint32_t bx = 0; bx < bx_n; ++bx) {
      const uint8_t* b = src + (by * bx_n + bx) * bytes;
      uint32_t x0 = bx * bw, y0 = by * bh;
      if (fmt == kCMPR) {
        cmpr_sub(b, out, w, w, h, x0, y0);
        cmpr_sub(b + 8, out, w, w, h, x0 + 4, y0);
        cmpr_sub(b + 16, out, w, w, h, x0, y0 + 4);
        cmpr_sub(b + 24, out, w, w, h, x0 + 4, y0 + 4);
        continue;
      }
      for (uint32_t y = 0; y < bh; ++y) {
        for (uint32_t x = 0; x < bw; ++x) {
          uint32_t px = x0 + x, py = y0 + y;
          uint32_t i = y * bw + x, c;
          switch (fmt) {
            case kI4: { uint32_t n = (b[i / 2] >> ((i & 1) ? 0 : 4)) & 15; c = rgba(x4(n), x4(n), x4(n), x4(n)); break; }
            case kI8: c = rgba(b[i], b[i], b[i], b[i]); break;
            case kIA4: { uint32_t v = b[i], l = x4(v & 15); c = rgba(l, l, l, x4(v >> 4)); break; }
            case kIA8: c = ia8(be16(b + 2 * i)); break;
            case kRGB565: c = rgb565(be16(b + 2 * i)); break;
            case kRGB5A3: c = rgb5a3(be16(b + 2 * i)); break;
            case kRGBA8: c = rgba(b[2 * i + 1], b[32 + 2 * i], b[32 + 2 * i + 1], b[2 * i]); break;
            case kC4: c = palette(tlut, tlut_fmt, (b[i / 2] >> ((i & 1) ? 0 : 4)) & 15); break;
            case kC8: c = palette(tlut, tlut_fmt, b[i]); break;
            default: c = palette(tlut, tlut_fmt, be16(b + 2 * i) & 0x3FFF); break;  // C14X2
          }
          if (px < w && py < h) out[py * w + px] = c;
        }
      }
    }
  }
  return true;
}

}  // namespace wrc::gpu
