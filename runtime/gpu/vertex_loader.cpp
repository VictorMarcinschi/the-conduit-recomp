// GX vertex loader. Facts: YAGCD "Vertex descriptors / attribute formats" (component types u8 s8
// u16 s16 f32, fixed-point shift per attribute in the VAT, normals with 6 / 14 fraction bits,
// colour formats 565 888 888x 4444 6666 8888, order in a vertex: PNMTXIDX, TEX0-7MTXIDX, POS,
// NRM, CLR0, CLR1, TEX0-7; indexed attributes read from CP array base + index * stride).
#include "gpu/vertex_loader.h"

#include <cstring>

namespace wrc::gpu {
namespace {
inline uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
inline uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

const uint32_t kCompSize[8] = {1, 1, 2, 2, 4, 0, 0, 0};
const uint32_t kColSize[8] = {2, 3, 4, 2, 3, 4, 0, 0};

float comp(const uint8_t* p, uint32_t fmt, float scale) {
  switch (fmt) {
    case 0: return p[0] * scale;
    case 1: return int8_t(p[0]) * scale;
    case 2: return be16(p) * scale;
    case 3: return int16_t(be16(p)) * scale;
    default: {
      uint32_t v = be32(p);
      float f;
      std::memcpy(&f, &v, 4);
      return f;
    }
  }
}

uint32_t color(const uint8_t* p, uint32_t fmt) {
  auto rgba = [](uint32_t r, uint32_t g, uint32_t b, uint32_t a) { return r | g << 8 | b << 16 | a << 24; };
  switch (fmt) {
    case 0: {
      uint16_t v = be16(p);
      uint32_t r = v >> 11, g = (v >> 5) & 63, b = v & 31;
      return rgba(r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2, 255);
    }
    case 1: case 2: return rgba(p[0], p[1], p[2], 255);
    case 3: {
      uint16_t v = be16(p);
      return rgba(((v >> 12) & 15) * 17, ((v >> 8) & 15) * 17, ((v >> 4) & 15) * 17, (v & 15) * 17);
    }
    case 4: {
      uint32_t v = uint32_t(p[0]) << 16 | p[1] << 8 | p[2];
      auto e = [](uint32_t x) { return (x << 2) | (x >> 4); };
      return rgba(e((v >> 18) & 63), e((v >> 12) & 63), e((v >> 6) & 63), e(v & 63));
    }
    default: return rgba(p[0], p[1], p[2], p[3]);
  }
}

struct Attr {
  uint32_t type = 0;  // 0 none, 1 direct, 2 index8, 3 index16
  uint32_t array = 0;
};

const uint8_t* fetch(const gx::GxState& g, const uint8_t*& p, const Attr& a, uint32_t direct_size) {
  if (a.type == 1) {
    const uint8_t* r = p;
    p += direct_size;
    return r;
  }
  uint32_t idx = a.type == 2 ? p[0] : be16(p);
  p += a.type == 2 ? 1 : 2;
  uint32_t addr = g.cp[0xA0 + a.array] + idx * (g.cp[0xB0 + a.array] & 0xFF);
  return gx::hooks().mem(addr & 0x1FFFFFFF);
}
}  // namespace

uint32_t load_vertices(const gx::Draw& d, std::vector<HostVertex>& out) {
  const gx::GxState& g = gx::state();
  uint32_t lo = g.cp[0x50], hi = g.cp[0x60];
  uint32_t A = g.cp[0x70 + d.vat], B = g.cp[0x80 + d.vat], C = g.cp[0x90 + d.vat];
  Attr pos{(lo >> 9) & 3, 0}, nrm{(lo >> 11) & 3, 1}, col[2] = {{(lo >> 13) & 3, 2}, {(lo >> 15) & 3, 3}};
  Attr tex[8];
  uint32_t tst[8], tfmt[8], tshift[8];
  for (uint32_t i = 0; i < 8; ++i) {
    tex[i] = {(hi >> (2 * i)) & 3, 4 + i};
    switch (i) {
      case 0: tst[i] = (A >> 21) & 1; tfmt[i] = (A >> 22) & 7; tshift[i] = (A >> 25) & 31; break;
      case 1: tst[i] = B & 1; tfmt[i] = (B >> 1) & 7; tshift[i] = (B >> 4) & 31; break;
      case 2: tst[i] = (B >> 9) & 1; tfmt[i] = (B >> 10) & 7; tshift[i] = (B >> 13) & 31; break;
      case 3: tst[i] = (B >> 18) & 1; tfmt[i] = (B >> 19) & 7; tshift[i] = (B >> 22) & 31; break;
      case 4: tst[i] = (B >> 27) & 1; tfmt[i] = (B >> 28) & 7; tshift[i] = C & 31; break;
      case 5: tst[i] = (C >> 5) & 1; tfmt[i] = (C >> 6) & 7; tshift[i] = (C >> 9) & 31; break;
      case 6: tst[i] = (C >> 14) & 1; tfmt[i] = (C >> 15) & 7; tshift[i] = (C >> 18) & 31; break;
      default: tst[i] = (C >> 23) & 1; tfmt[i] = (C >> 24) & 7; tshift[i] = (C >> 27) & 31; break;
    }
  }
  uint32_t pcnt = (A & 1) ? 3 : 2, pfmt = (A >> 1) & 7;
  float pscale = pfmt == 4 ? 1.0f : 1.0f / float(1u << ((A >> 4) & 31));
  bool nbt = (A >> 9) & 1, idx3 = (A >> 31) & 1;
  uint32_t nfmt = (A >> 10) & 7;
  float nscale = (nfmt == 1 || nfmt == 0) ? 1.0f / 64.0f : (nfmt == 3 || nfmt == 2) ? 1.0f / 16384.0f : 1.0f;
  uint32_t cfmt[2] = {(A >> 14) & 7, (A >> 18) & 7};

  uint32_t flags = 0;
  if (nrm.type) flags |= kHasNormal | (nbt ? kHasNbt : 0);
  if (col[0].type) flags |= kHasCol0;
  if (col[1].type) flags |= kHasCol1;
  for (uint32_t i = 0; i < 8; ++i)
    if (tex[i].type) flags |= kHasTex0 << i;

  size_t base = out.size();
  out.resize(base + d.count);
  const uint8_t* p = d.data;
  for (uint32_t v = 0; v < d.count; ++v) {
    HostVertex& o = out[base + v];
    std::memset(&o, 0, sizeof o);
    o.col0 = o.col1 = 0xFFFFFFFFu;
    uint8_t mi[9];
    for (uint32_t i = 0; i < 9; ++i) mi[i] = ((lo >> i) & 1) ? *p++ : 0xFF;
    o.mtx[0] = mi[0] | mi[1] << 8 | mi[2] << 16 | uint32_t(mi[3]) << 24;
    o.mtx[1] = mi[4] | mi[5] << 8 | mi[6] << 16 | uint32_t(mi[7]) << 24;
    o.mtx[2] = mi[8];
    if (pos.type) {
      uint32_t cs = kCompSize[pfmt];
      const uint8_t* s = fetch(g, p, pos, pcnt * cs);
      for (uint32_t k = 0; k < pcnt; ++k) o.pos[k] = comp(s + k * cs, pfmt, pscale);
    }
    if (nrm.type) {
      uint32_t cs = kCompSize[nfmt], one = 3 * cs;
      float* dst[3] = {o.nrm, o.bin, o.tan};
      if (nbt && idx3 && nrm.type >= 2) {
        for (uint32_t n = 0; n < 3; ++n) {
          const uint8_t* s = fetch(g, p, nrm, one);
          for (uint32_t k = 0; k < 3; ++k) dst[n][k] = comp(s + k * cs, nfmt, nscale);
        }
      } else {
        const uint8_t* s = fetch(g, p, nrm, nbt ? 3 * one : one);
        for (uint32_t n = 0; n < (nbt ? 3u : 1u); ++n)
          for (uint32_t k = 0; k < 3; ++k) dst[n][k] = comp(s + n * one + k * cs, nfmt, nscale);
      }
    }
    for (uint32_t c = 0; c < 2; ++c) {
      if (!col[c].type) continue;
      const uint8_t* s = fetch(g, p, col[c], kColSize[cfmt[c]]);
      (c ? o.col1 : o.col0) = color(s, cfmt[c]);
    }
    for (uint32_t i = 0; i < 8; ++i) {
      if (!tex[i].type) continue;
      uint32_t cs = kCompSize[tfmt[i]], n = tst[i] ? 2 : 1;
      float scale = tfmt[i] == 4 ? 1.0f : 1.0f / float(1u << tshift[i]);
      const uint8_t* s = fetch(g, p, tex[i], n * cs);
      o.tc[2 * i] = comp(s, tfmt[i], scale);
      if (n == 2) o.tc[2 * i + 1] = comp(s + cs, tfmt[i], scale);
    }
  }
  return flags;
}

}  // namespace wrc::gpu
