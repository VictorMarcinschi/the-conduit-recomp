// GX command-stream parser and register state, shared by the runtime and tools/gxreplay.
// Facts: YAGCD "GX" (command opcodes, CP / XF / BP registers, vertex descriptors and attribute
// formats, texture registers and formats), libogc gx.h register layouts as documented there.
//   Commands: 0x00 NOP, 0x08 CP load (reg, value), 0x10 XF load (count-1, address, data),
//   0x20 / 0x28 / 0x30 / 0x38 indexed XF loads from CP arrays 12-15 (index << 16 | (len-1) << 12
//   | address), 0x40 call display list (address, size), 0x44 metrics, 0x48 invalidate vertex
//   cache, 0x61 BP load (reg << 24 | value), 0x80-0xBF draw.
//   VCD: CP 0x50 (bit 0 PNMTXIDX, 1-8 TEXnMTXIDX, 9-10 POS, 11-12 NRM, 13-14 CLR0, 15-16 CLR1),
//   CP 0x60 (2 bits per TEXn); 0 none, 1 direct, 2 index8, 3 index16. VAT A / B / C at
//   CP 0x70 / 0x80 / 0x90 + n. Arrays: base CP 0xA0 + n, stride CP 0xB0 + n (POS 0, NRM 1,
//   CLR0 2, CLR1 3, TEX0-7 4-11, XF index loads 12-15).
//   BP: 0x00 GEN_MODE, 0x27 IREF, 0x28-0x2F TEV order, 0x45 draw done, 0x47 / 0x48 PE token,
//   0x52 EFB copy, 0x60-0x63 TMEM preload (0x63 starts it), 0x64 / 0x65 TLUT load,
//   0x80-0x9B / 0xA0-0xBB texture maps 0-3 / 4-7 (MODE0, MODE1, IMAGE0-3, TLUT), 0xFE mask.
#include <cstdio>
#include <cstring>
#include <vector>

#include "core/log.h"
#include "gx/gx.h"

namespace wrc::gx {
namespace {
GxState g;
GxStats g_stats;
Hooks g_hooks;
uint8_t g_tmem[kTmemSize];

uint8_t* mem(uint32_t phys) { return g_hooks.mem(phys & 0x1FFFFFFF); }
void read_note(uint32_t phys, uint32_t size) {
  if (g_hooks.mem_read && size) g_hooks.mem_read(phys & 0x1FFFFFFF, size);
}
uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

// ---- texture memory used by a draw ----------------------------------------------------------------
uint32_t tex_reg(uint32_t map, uint32_t base) { return map < 4 ? base + map : base + 0x20 + (map - 4); }

void note_texture(uint32_t map) {
  uint32_t mode0 = g.bp[tex_reg(map, 0x80)], mode1 = g.bp[tex_reg(map, 0x84)];
  uint32_t img0 = g.bp[tex_reg(map, 0x88)], img1 = g.bp[tex_reg(map, 0x8C)], img3 = g.bp[tex_reg(map, 0x94)];
  if (img1 & (1u << 21)) return;  // preloaded in TMEM: read at preload time
  uint32_t w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1, fmt = (img0 >> 20) & 0xF;
  uint32_t levels = 1;
  if ((mode0 >> 5) & 3) levels = ((mode1 >> 8) & 0xFF) / 16 + 1;  // mip filter: up to max LOD
  read_note((img3 & 0xFFFFFF) << 5, texture_bytes(fmt, w, h, levels));
}

void note_draw_textures() {
  uint32_t gen = g.bp[0x00];
  uint32_t stages = ((gen >> 10) & 0xF) + 1, ind = (gen >> 16) & 7;
  uint32_t used = 0;
  for (uint32_t s = 0; s < stages; ++s) {
    uint32_t r = g.bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0);
    if (r & 0x40) used |= 1u << (r & 7);
  }
  for (uint32_t i = 0; i < ind; ++i) used |= 1u << ((g.bp[0x27] >> (6 * i)) & 7);
  for (uint32_t m = 0; m < 8; ++m)
    if (used & (1u << m)) note_texture(m);
}

// ---- loads ----------------------------------------------------------------------------------
void xf_store(uint32_t a, uint32_t v) {
  if (g_hooks.xf_changed) g_hooks.xf_changed();
  if (a < 0x1058) g.xf[a] = v;
  else log_once(0x6F000000ull | a, LogLevel::Warn, "GX: XF load to 0x%04X outside XF memory / registers", a);
}

void bp_load(uint32_t w) {
  uint32_t r = w >> 24, v = w & 0xFFFFFF;
  if (r == 0xFE) {
    g.bp_mask = v;
    g.bp[r] = v;
    return;
  }
  if (r >= 0xE0 && r <= 0xE7 && (v & 0x800000)) {  // konst colour (bit 23), not a TEV register
    g.konst[r - 0xE0] = (g.konst[r - 0xE0] & ~g.bp_mask) | (v & g.bp_mask);
    g.bp_mask = 0xFFFFFF;
    return;
  }
  g.bp[r] = (g.bp[r] & ~g.bp_mask) | (v & g.bp_mask);
  g.bp_mask = 0xFFFFFF;
  v = g.bp[r];
  switch (r) {
    case 0x45:
      if ((v & 0xFF) == 2) {
        ++g_stats.draw_done;
        if (g_hooks.draw_done) g_hooks.draw_done();
      }
      break;
    case 0x47:
    case 0x48:
      if (g_hooks.token) g_hooks.token(uint16_t(v), r == 0x48);
      break;
    case 0x52:
      ++g_stats.efb_copies;
      if ((v >> 14) & 1) ++g_stats.xfb_copies;
      if (g_hooks.efb_copy) g_hooks.efb_copy(v);
      break;
    case 0x63: {  // TMEM preload: count (bits 0-14) 32-byte lines from BP 0x60 to TMEM BP 0x61 << 5
      uint32_t src = (g.bp[0x60] & 0xFFFFFF) << 5, n = (v & 0x7FFF) * 32, dst = (g.bp[0x61] & 0x7FFF) << 5;
      read_note(src, n);
      if (dst + n > kTmemSize) n = dst < kTmemSize ? kTmemSize - dst : 0;
      std::memcpy(g_tmem + dst, mem(src), n);
      if (g_hooks.tmem_changed) g_hooks.tmem_changed(dst, n);
      log_once(0x6F800000ull, LogLevel::Info, "GX: TMEM preload used (0x%X bytes to TMEM 0x%X)", n, dst);
      break;
    }
    case 0x65: {  // TLUT load: count (bits 10-20) 32-byte lines from BP 0x64 to TMEM (bits 0-9) << 9
      uint32_t src = (g.bp[0x64] & 0xFFFFFF) << 5, n = ((v >> 10) & 0x7FF) * 32, dst = (v & 0x3FF) << 9;
      read_note(src, n);
      if (dst + n > kTmemSize) n = dst < kTmemSize ? kTmemSize - dst : 0;
      std::memcpy(g_tmem + dst, mem(src), n);
      if (g_hooks.tmem_changed) g_hooks.tmem_changed(dst, n);
      break;
    }
    default: break;
  }
}

// Indexed XF load: words from CP array 12 + k into XF memory.
void xf_indexed(uint32_t k, uint32_t w) {
  uint32_t index = w >> 16, n = ((w >> 12) & 0xF) + 1, addr = w & 0xFFF;
  uint32_t src = g.cp[0xA0 + 12 + k] + index * g.cp[0xB0 + 12 + k];
  read_note(src, n * 4);
  const uint8_t* p = mem(src);
  for (uint32_t i = 0; i < n; ++i) xf_store(addr + i, be32(p + 4 * i));
}

// ---- streams --------------------------------------------------------------------------------
struct Stream {
  const uint8_t* a;
  uint32_t na;
  const uint8_t* b;
  uint32_t nb;
  uint32_t avail() const { return na + nb; }
  uint8_t at(uint32_t i) const { return i < na ? a[i] : b[i - na]; }
  uint16_t u16(uint32_t i) const { return uint16_t(at(i) << 8 | at(i + 1)); }
  uint32_t u32(uint32_t i) const { return uint32_t(u16(i)) << 16 | u16(i + 2); }
  Stream skip(uint32_t n) const {
    if (n < na) return {a + n, na - n, b, nb};
    return {b + (n - na), nb - (n - na), nullptr, 0};
  }
};

constexpr uint32_t kIncomplete = 0, kBad = ~0u;
uint32_t run(Stream s, bool in_dl, uint32_t where);
std::vector<uint8_t> g_draw_buf;

void draw(const Stream& s, uint8_t op, uint32_t count, const VertexLayout& L) {
  ++g_stats.draws;
  g_stats.vertices += count;
  const uint8_t* data;
  uint32_t bytes = count * L.size;
  if (s.na >= 3 + bytes) {
    data = s.a + 3;
  } else {
    g_draw_buf.resize(bytes);
    for (uint32_t i = 0; i < bytes; ++i) g_draw_buf[i] = s.at(3 + i);
    data = g_draw_buf.data();
  }
  if (g_hooks.mem_read) {
    for (uint32_t k = 0; k < L.n_idx; ++k) {
      const auto& x = L.idx[k];
      uint32_t lo = ~0u, hi = 0, skip = x.bytes == 1 ? 0xFF : 0xFFFF;
      for (uint32_t v = 0; v < count; ++v) {
        const uint8_t* p = data + v * L.size + x.offset;
        uint32_t i = x.bytes == 1 ? p[0] : (uint32_t(p[0]) << 8 | p[1]);
        if (i == skip) continue;
        lo = i < lo ? i : lo;
        hi = i > hi ? i : hi;
      }
      if (lo <= hi) {
        uint32_t base = g.cp[0xA0 + x.array], stride = g.cp[0xB0 + x.array] & 0xFF;
        read_note(base + lo * stride, (hi - lo) * stride + x.elem);
      }
    }
    note_draw_textures();
  }
  if (g_hooks.draw) g_hooks.draw({uint8_t(op & 0xF8), uint8_t(op & 7), uint16_t(count), L.size, data});
}

uint32_t command(const Stream& s, bool in_dl, uint32_t where) {
  if (!s.avail()) return kIncomplete;
  uint8_t op = s.at(0);
  auto need = [&](uint32_t n) { return s.avail() >= n; };
  switch (op) {
    case 0x00: return 1;
    case 0x08:
      if (!need(6)) return kIncomplete;
      g.cp[s.at(1)] = s.u32(2);
      return 6;
    case 0x10: {
      if (!need(5)) return kIncomplete;
      uint32_t n = uint32_t(s.u16(1)) + 1, addr = s.u16(3);
      if (!need(5 + 4 * n)) return kIncomplete;
      for (uint32_t i = 0; i < n; ++i) xf_store(addr + i, s.u32(5 + 4 * i));
      return 5 + 4 * n;
    }
    case 0x20: case 0x28: case 0x30: case 0x38:
      if (!need(5)) return kIncomplete;
      xf_indexed((op - 0x20) / 8, s.u32(1));
      return 5;
    case 0x40: {
      if (!need(9)) return kIncomplete;
      if (in_dl) {
        log_once(0x6F100000ull, LogLevel::Error, "GX: display list called from inside a display list (ignored)");
        return 9;
      }
      uint32_t addr = s.u32(1) & 0x1FFFFFFF, size = s.u32(5);
      ++g_stats.display_lists;
      read_note(addr, size);
      uint32_t used = run({mem(addr), size, nullptr, 0}, true, addr);
      if (used < size) {
        bool pad = true;  // padding NOPs are fine; anything else is a cut command
        for (uint32_t i = used; i < size; ++i) pad &= mem(addr)[i] == 0;
        if (!pad)
          log_once(0x6F300000ull, LogLevel::Warn, "GX: display list 0x%08X (0x%X bytes) ends inside a command at +0x%X",
                   addr, size, used);
      }
      return 9;
    }
    case 0x44: return 1;
    case 0x48: return 1;
    case 0x61:
      if (!need(5)) return kIncomplete;
      bp_load(s.u32(1));
      return 5;
    default:
      if (op >= 0x80 && op < 0xC0) {
        if (!need(3)) return kIncomplete;
        VertexLayout L = vertex_layout(op & 7);
        uint32_t count = s.u16(1), size = 3 + count * L.size;
        if (!need(size)) return kIncomplete;
        draw(s, op, count, L);
        return size;
      }
      return kBad;
  }
  (void)where;
}

uint32_t run(Stream s, bool in_dl, uint32_t where) {
  uint32_t used = 0;
  while (s.avail()) {
    uint32_t n = command(s, in_dl, where + used);
    if (n == kIncomplete) break;
    if (n == kBad) {
      char hex[64] = {};
      for (uint32_t i = 0; i < 16 && i < s.avail(); ++i) std::snprintf(hex + 3 * i, 4, "%02X ", s.at(i));
      log_once(0x6F200000ull | s.at(0), LogLevel::Error,
               "GX: unknown command 0x%02X at %s 0x%08X + 0x%X (%s); rest of the batch dropped", s.at(0),
               in_dl ? "display list" : "FIFO", where, used, hex);
      return used + s.avail();
    }
    ++g_stats.commands;
    if (!in_dl && g_hooks.command) {
      if (n <= s.na) g_hooks.command(s.a, n, nullptr, 0);
      else g_hooks.command(s.a, s.na, s.b, n - s.na);
    }
    used += n;
    if (!in_dl) g_stats.fifo_bytes += n;
    s = s.skip(n);
  }
  return used;
}
}  // namespace

GxState& state() { return g; }
uint8_t* tmem() { return g_tmem; }
GxStats& stats() { return g_stats; }
Hooks& hooks() { return g_hooks; }

void core_reset() {
  std::memset(&g, 0, sizeof g);
  std::memset(g_tmem, 0, sizeof g_tmem);
  g.bp_mask = 0xFFFFFF;
  g_stats = {};
}

uint32_t run_commands(const uint8_t* a, uint32_t na, const uint8_t* b, uint32_t nb, uint32_t where) {
  return run({a, na, b, nb}, false, where);
}

VertexLayout vertex_layout(uint32_t vat) {
  static const uint8_t comp[8] = {1, 1, 2, 2, 4, 0, 0, 0};  // u8 s8 u16 s16 f32
  static const uint8_t col[8] = {2, 3, 4, 2, 3, 4, 0, 0};   // 565 888 888x 4444 6666 8888
  VertexLayout L;
  uint32_t lo = g.cp[0x50], hi = g.cp[0x60];
  uint32_t A = g.cp[0x70 + vat], B = g.cp[0x80 + vat], C = g.cp[0x90 + vat];
  auto add = [&](uint32_t type, uint32_t array, uint32_t direct, uint32_t elem) {
    if (type == 1) {
      L.size += direct;
    } else if (type >= 2) {
      uint8_t bytes = uint8_t(type == 2 ? 1 : 2);
      if (L.n_idx < 16) L.idx[L.n_idx++] = {uint8_t(array), uint8_t(L.size), bytes, uint8_t(elem)};
      L.size += bytes;
    }
  };
  for (uint32_t i = 0; i < 9; ++i) L.size += (lo >> i) & 1;  // matrix indices
  uint32_t pos = ((A & 1) ? 3 : 2) * comp[(A >> 1) & 7];
  add((lo >> 9) & 3, 0, pos, pos);
  uint32_t nt = (lo >> 11) & 3;
  if (nt) {
    bool nbt = (A >> 9) & 1, idx3 = (A >> 31) & 1;
    uint32_t one = 3 * comp[(A >> 10) & 7];
    if (nt == 1) L.size += nbt ? 3 * one : one;
    else if (nbt && idx3) for (int k = 0; k < 3; ++k) add(nt, 1, 0, one);
    else add(nt, 1, 0, nbt ? 3 * one : one);
  }
  for (uint32_t ci = 0; ci < 2; ++ci) {
    uint32_t c = col[(A >> (14 + 4 * ci)) & 7];
    add((lo >> (13 + 2 * ci)) & 3, 2 + ci, c, c);
  }
  for (uint32_t i = 0; i < 8; ++i) {
    uint32_t st, fmt;
    switch (i) {
      case 0: st = (A >> 21) & 1; fmt = (A >> 22) & 7; break;
      case 1: st = B & 1; fmt = (B >> 1) & 7; break;
      case 2: st = (B >> 9) & 1; fmt = (B >> 10) & 7; break;
      case 3: st = (B >> 18) & 1; fmt = (B >> 19) & 7; break;
      case 4: st = (B >> 27) & 1; fmt = (B >> 28) & 7; break;
      case 5: st = (C >> 5) & 1; fmt = (C >> 6) & 7; break;
      case 6: st = (C >> 14) & 1; fmt = (C >> 15) & 7; break;
      default: st = (C >> 23) & 1; fmt = (C >> 24) & 7; break;
    }
    uint32_t t = (st ? 2 : 1) * comp[fmt];
    add((hi >> (2 * i)) & 3, 4 + i, t, t);
  }
  return L;
}

uint32_t texture_bytes(uint32_t fmt, uint32_t w, uint32_t h, uint32_t levels) {
  // block width, height, bytes per block (YAGCD "Texture formats")
  uint32_t bw = 4, bh = 4, bytes = 32;
  switch (fmt) {
    case 0x0: case 0x8: case 0xE: bw = 8; bh = 8; break;  // I4, C4, CMPR
    case 0x1: case 0x2: case 0x9: bw = 8; bh = 4; break;  // I8, IA4, C8
    case 0x6: bytes = 64; break;                          // RGBA8: two 32-byte halves
    default: break;                                       // IA8, RGB565, RGB5A3, C14X2
  }
  uint32_t total = 0;
  for (uint32_t l = 0; l < levels && l < 12; ++l) {
    total += ((w + bw - 1) / bw) * ((h + bh - 1) / bh) * bytes;
    if (w == 1 && h == 1) break;
    w = w > 1 ? w / 2 : 1;
    h = h > 1 ? h / 2 : 1;
  }
  return total;
}

}  // namespace wrc::gx
