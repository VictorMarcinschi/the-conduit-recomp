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

// One component, format fixed at compile time (4 and the invalid 5-7: the raw f32 bits).
template <uint32_t Fmt> inline void comp(float* o, const uint8_t* p, float scale) {
  if constexpr (Fmt == 0) *o = p[0] * scale;
  else if constexpr (Fmt == 1) *o = int8_t(p[0]) * scale;
  else if constexpr (Fmt == 2) *o = be16(p) * scale;
  else if constexpr (Fmt == 3) *o = int16_t(be16(p)) * scale;
  else {
    const uint32_t v = be32(p);
    std::memcpy(o, &v, 4);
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

// The attributes are decoded one at a time over the whole draw (a column of the vertex stream), so
// type and format are chosen once per draw, not once per component of every vertex (the loader was a
// third of the command thread's time, run cpprof 2026-12-24).
struct Column {
  const uint8_t* src;     // the attribute's bytes (direct) or index in the first vertex
  uint32_t stride;        // vertex size in the stream
  uint32_t type;          // 1 direct, 2 index8, 3 index16
  uint32_t base, astride; // CP array
  uint32_t count;
};

// f(vertex number, attribute bytes) for every vertex of the column.
template <class F> inline void each(const Column& c, F&& f) {
  const uint8_t* p = c.src;
  if (c.type == 1) {
    for (uint32_t v = 0; v < c.count; ++v, p += c.stride) f(v, p);
    return;
  }
  const auto mem = gx::hooks().mem;
  if (c.type == 2)
    for (uint32_t v = 0; v < c.count; ++v, p += c.stride) f(v, mem((c.base + p[0] * c.astride) & 0x1FFFFFFF));
  else
    for (uint32_t v = 0; v < c.count; ++v, p += c.stride) f(v, mem((c.base + be16(p) * c.astride) & 0x1FFFFFFF));
}

// N floats per vertex, to `dst` of the first vertex and one HostVertex further each time.
template <uint32_t Fmt, uint32_t N> void floats_as(const Column& c, float* dst, float scale) {
  constexpr uint32_t cs = Fmt < 2 ? 1 : Fmt < 4 ? 2 : Fmt == 4 ? 4 : 0;
  each(c, [&](uint32_t v, const uint8_t* s) {
    float* o = dst + size_t(v) * (sizeof(HostVertex) / 4);
    comp<Fmt>(o, s, scale);
    if constexpr (N > 1) comp<Fmt>(o + 1, s + cs, scale);
    if constexpr (N > 2) comp<Fmt>(o + 2, s + 2 * cs, scale);
  });
}

template <uint32_t N> void floats(const Column& c, uint32_t fmt, float* dst, float scale) {
  switch (fmt) {
    case 0: return floats_as<0, N>(c, dst, scale);
    case 1: return floats_as<1, N>(c, dst, scale);
    case 2: return floats_as<2, N>(c, dst, scale);
    case 3: return floats_as<3, N>(c, dst, scale);
    case 4: return floats_as<4, N>(c, dst, scale);
    default: return floats_as<5, N>(c, dst, scale);
  }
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

  HostVertex blank;
  std::memset(&blank, 0, sizeof blank);
  blank.col0 = blank.col1 = 0xFFFFFFFFu;
  blank.mtx[0] = blank.mtx[1] = 0xFFFFFFFFu;
  blank.mtx[2] = 0xFF;
  const size_t base = out.size();
  out.insert(out.end(), d.count, blank);
  if (!d.count) return flags;
  HostVertex* const o = out.data() + base;

  const uint32_t stride = gx::vertex_layout(d.vat).size;
  const uint8_t* p = d.data;
  auto column = [&](const Attr& a, uint32_t direct_size) {  // the next attribute in the stream
    Column c{p, stride, a.type, g.cp[0xA0 + a.array], g.cp[0xB0 + a.array] & 0xFF, d.count};
    p += a.type == 1 ? direct_size : a.type == 2 ? 1 : 2;
    return c;
  };
  for (uint32_t i = 0; i < 9; ++i) {  // matrix indices, a byte each
    if (!((lo >> i) & 1)) continue;
    const uint32_t shift = 8 * (i & 3), keep = ~(0xFFu << shift);
    const uint8_t* s = p++;
    for (uint32_t v = 0; v < d.count; ++v, s += stride) o[v].mtx[i / 4] = (o[v].mtx[i / 4] & keep) | uint32_t(*s) << shift;
  }
  if (pos.type) {
    const Column c = column(pos, pcnt * kCompSize[pfmt]);
    if (pcnt == 3) floats<3>(c, pfmt, o->pos, pscale);
    else floats<2>(c, pfmt, o->pos, pscale);
  }
  if (nrm.type) {
    const uint32_t one = 3 * kCompSize[nfmt];
    float* const dst[3] = {o->nrm, o->bin, o->tan};
    if (nbt && idx3 && nrm.type >= 2) {
      for (float* t : dst) floats<3>(column(nrm, one), nfmt, t, nscale);
    } else {
      const Column c = column(nrm, nbt ? 3 * one : one);
      floats<3>(c, nfmt, dst[0], nscale);
      for (uint32_t n = 1; nbt && n < 3; ++n)
        each(c, [&](uint32_t v, const uint8_t* s) {
          Column at{s + n * one, 0, 1, 0, 0, 1};
          floats<3>(at, nfmt, dst[n] + size_t(v) * (sizeof(HostVertex) / 4), nscale);
        });
    }
  }
  for (uint32_t k = 0; k < 2; ++k) {
    if (!col[k].type) continue;
    each(column(col[k], kColSize[cfmt[k]]),
         [&](uint32_t v, const uint8_t* s) { (k ? o[v].col1 : o[v].col0) = color(s, cfmt[k]); });
  }
  for (uint32_t i = 0; i < 8; ++i) {
    if (!tex[i].type) continue;
    const Column c = column(tex[i], (tst[i] ? 2 : 1) * kCompSize[tfmt[i]]);
    const float scale = tfmt[i] == 4 ? 1.0f : 1.0f / float(1u << tshift[i]);
    if (tst[i]) floats<2>(c, tfmt[i], o->tc + 2 * i, scale);
    else floats<1>(c, tfmt[i], o->tc + 2 * i, scale);
  }
  return flags;
}

}  // namespace wrc::gpu
