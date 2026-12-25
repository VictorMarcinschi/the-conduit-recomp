// gxreplay: runs a GX frame capture (runtime/gx/capture.h) through the same command parser as
// the game (runtime/gx/gx_core.cpp), without the game.
//   gxreplay <frame.gxcap> [--list] [--draw N]
// Checks: the end register state equals the game's, draw / vertex / display-list counts match,
// and every memory range the replay reads was stored in the capture (coverage).
// --list prints one line per draw (primitive, VAT, vertex count / size, texture maps in use).
// Phase 6 adds rendering through the Vulkan backend to PNG.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/png.h"
#include "gx/capture.h"
#include "gx/gx.h"
#if WRC_HAVE_VULKAN
#include "gpu/prompts.h"
#include "gpu/renderer.h"
#include "gpu/vertex_loader.h"
#include "gpu/texture_decode.h"
#endif

using namespace wrc;
using namespace wrc::gx;

namespace {
std::vector<uint8_t> g_mem1(0x01800000), g_mem2(0x04000000);
std::vector<uint8_t> g_have1(0x01800000), g_have2(0x04000000);  // byte provided by the capture
uint64_t g_uncovered = 0, g_draw_index = 0;
bool g_list = false, g_detail = false, g_dump_tex = false, g_dump_copies = false;
std::map<uint32_t, int> g_dumped;
uint32_t g_watch_addr = 0;
// Ranges this replay's own EFB copies wrote: captured memory there is the game's renderer output
// at capture time, so it is not restored over what the replay rendered itself.
std::vector<std::pair<uint32_t, uint32_t>> g_copied;
bool g_rendering = false;
bool copied_overlap(uint32_t lo, uint32_t hi) {
  for (auto& r : g_copied)
    if (lo < r.second && r.first < hi) return true;
  return false;
}
uint32_t g_watch_addr_unused = 0;  // --watch ADDR: dump that texture at every draw that has it bound
uint64_t g_skip_lo = 0, g_skip_hi = 0;  // --skip A-B: draws left out (1-based, inclusive)
void (*g_render_draw)(const Draw&) = nullptr;
void (*g_render_copy)(uint32_t) = nullptr;
std::string g_png_base;
int g_xfb_n = 0;
bool g_bench_rep = false;  // --bench: a repeat of the frame (no pictures, no notes)

void on_xfb_rgba(const uint32_t* px, uint32_t w, uint32_t h) {
  std::string path = g_png_base + ".xfb" + std::to_string(++g_xfb_n) + ".png";
  uint64_t sum = 0;
  for (uint32_t y = h / 4; y < h * 3 / 4; y += 4)
    for (uint32_t x = w / 6; x < w * 5 / 6; x += 4) sum += (px[y * w + x] & 255) + ((px[y * w + x] >> 8) & 255) + ((px[y * w + x] >> 16) & 255);
  std::printf("  XFB copy %d: mean brightness of the middle %.1f\n", g_xfb_n + 1, double(sum) / (3.0 * ((h / 2 + 3) / 4) * ((w * 2 / 3 + 3) / 4)));
  if (write_png_rgba(path.c_str(), w, h, px)) std::printf("  wrote %s (%ux%u)\n", path.c_str(), w, h);
}

uint8_t* replay_mem(uint32_t phys) {
  phys &= 0x1FFFFFFF;
  if (phys < 0x01800000) return &g_mem1[phys];
  if (phys >= 0x10000000 && phys < 0x14000000) return &g_mem2[phys - 0x10000000];
  static uint8_t dummy[1 << 16];
  return dummy;
}
uint8_t* have(uint32_t phys) {
  if (phys < 0x01800000) return &g_have1[phys];
  if (phys >= 0x10000000 && phys < 0x14000000) return &g_have2[phys - 0x10000000];
  return nullptr;
}

void on_read(uint32_t phys, uint32_t size) {
  for (uint32_t i = 0; i < size; ++i) {
    uint8_t* h = have(phys + i);
    if (!h || !*h) {
      if (++g_uncovered <= 5) std::printf("  uncovered read 0x%08X + 0x%X (first missing byte +0x%X)\n", phys, size, i);
      return;
    }
  }
}

const char* prim_name(uint8_t p) {
  switch (p) {
    case 0x80: return "quads";
    case 0x88: return "quads2";
    case 0x90: return "triangles";
    case 0x98: return "tri-strip";
    case 0xA0: return "tri-fan";
    case 0xA8: return "lines";
    case 0xB0: return "line-strip";
    case 0xB8: return "points";
    default: return "?";
  }
}

void on_copy(uint32_t c) {
  const GxState& g = state();
  if (g_list) {
    uint32_t tpf = (c >> 3) & 15;
    std::printf("copy after draw %llu: %s src %u,%u %ux%u -> %08X stride %u fmt %X%s%s%s pe %06X zmode %06X\n",
                (unsigned long long)g_draw_index, (c >> 14) & 1 ? "XFB" : "texture", g.bp[0x49] & 0x3FF,
                (g.bp[0x49] >> 10) & 0x3FF, (g.bp[0x4A] & 0x3FF) + 1, ((g.bp[0x4A] >> 10) & 0x3FF) + 1,
                (g.bp[0x4B] & 0xFFFFFF) << 5, (g.bp[0x4D] & 0x3FF) * 32, tpf / 2 + (tpf & 1) * 8,
                (c >> 9) & 1 ? " half" : "", (c >> 11) & 1 ? " clear" : "", (c >> 15) & 1 ? " intensity" : "",
                g.bp[0x43], g.bp[0x40]);
  }
  if (g_render_copy) {
    g_render_copy(c);
    uint32_t dest = (g.bp[0x4B] & 0xFFFFFF) << 5, stride = (g.bp[0x4D] & 0x3FF) * 32;
    uint32_t h = ((g.bp[0x4A] >> 10) & 0x3FF) + 1, tpf = (c >> 3) & 15, fmt = tpf / 2 + (tpf & 1) * 8;
    if ((c >> 9) & 1) h = h > 1 ? h / 2 : 1;
    uint32_t rows = (c >> 14) & 1 ? h : (h + (fmt == 0 ? 7 : 3)) / (fmt == 0 ? 8 : 4);
    if (!g_bench_rep) g_copied.push_back({dest & 0x1FFFFFFF, (dest & 0x1FFFFFFF) + rows * stride});
  }
#if WRC_HAVE_VULKAN
  if (g_dump_copies && !((c >> 14) & 1)) {  // decode what the copy wrote and save it
    static int n = 0;
    uint32_t tpf = (c >> 3) & 15, fmt = tpf / 2 + (tpf & 1) * 8;
    uint32_t w = (g.bp[0x4A] & 0x3FF) + 1, h = ((g.bp[0x4A] >> 10) & 0x3FF) + 1;
    if ((c >> 9) & 1) { w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1; }
    // copy formats read back as the texture format with the same block layout
    static const int as_tex[16] = {0, 1, 2, 3, 4, 5, 6, 1, 1, 1, 1, 3, 3, -1, -1, -1};
    int tf = as_tex[fmt & 15];
    std::vector<uint32_t> px(size_t(w) * h, 0);
    if (tf >= 0 && gpu::decode_texture(uint32_t(tf), w, h, replay_mem((g.bp[0x4B] & 0xFFFFFF) << 5), tmem(), 0, px.data())) {
      char name[96];
      std::snprintf(name, sizeof name, ".copy%03d_after%llu_fmt%X_%ux%u.png", ++n, (unsigned long long)g_draw_index, fmt, w, h);
      write_png_rgba((g_png_base + name).c_str(), w, h, px.data());
    }
  }
#endif
}

void dump_textures() {
#if WRC_HAVE_VULKAN
  const GxState& g = state();
  for (uint32_t m = 0; m < 8; ++m) {
    uint32_t i0 = g.bp[m < 4 ? 0x88 + m : 0xA8 + m - 4], i3 = g.bp[m < 4 ? 0x94 + m : 0xB4 + m - 4];
    uint32_t tl = g.bp[m < 4 ? 0x98 + m : 0xB8 + m - 4];
    uint32_t addr = (i3 & 0xFFFFFF) << 5, w = (i0 & 0x3FF) + 1, h = ((i0 >> 10) & 0x3FF) + 1, fmt = (i0 >> 20) & 0xF;
    bool watched = g_watch_addr && addr == g_watch_addr;
    if (!addr || (g_dumped.count(addr) && !watched)) continue;
    g_dumped[addr] = 1;
    std::vector<uint32_t> px(size_t(w) * h, 0);
    if (!gpu::decode_texture(fmt, w, h, replay_mem(addr), tmem() + ((tl & 0x3FF) << 9), (tl >> 10) & 3, px.data())) continue;
    char name[96];
    // The renderer's content hash (renderer.cpp hash64 over all levels' bytes): names a picture in tables
    // (gpu/prompts.cpp, materials.txt).
    uint32_t bytes = 0, levels = 1;
    if ((g.bp[m < 4 ? 0x80 + m : 0xA0 + m - 4] >> 5) & 3) levels = ((g.bp[m < 4 ? 0x84 + m : 0xA4 + m - 4] >> 8) & 0xFF) / 16 + 1;
    for (uint32_t l = 0; l < levels; ++l) bytes += gpu::level_bytes(fmt, std::max(1u, w >> l), std::max(1u, h >> l));
    uint64_t hh = 0xCBF29CE484222325ull;
    const uint8_t* tp = replay_mem(addr);
    size_t ti = 0;
    for (; ti + 8 <= bytes; ti += 8) {
      uint64_t q;
      std::memcpy(&q, tp + ti, 8);
      hh = (hh ^ q) * 0x100000001B3ull;
    }
    for (; ti < bytes; ++ti) hh = (hh ^ tp[ti]) * 0x100000001B3ull;
    if (watched) std::snprintf(name, sizeof name, ".watch_draw%llu_map%u_f%X_%ux%u.png", (unsigned long long)g_draw_index, m, fmt, w, h);
    else std::snprintf(name, sizeof name, ".tex_%08X_f%X_%ux%ux%u_%016llX.png", addr, fmt, w, h, levels, (unsigned long long)hh);
    std::string path = g_png_base + name;
    write_png_rgba(path.c_str(), w, h, px.data());
  }
#endif
}

void on_draw(const Draw& d) {
  ++g_draw_index;
  if (g_dump_tex) dump_textures();
  if (g_render_draw && !(g_draw_index >= g_skip_lo && g_draw_index <= g_skip_hi)) g_render_draw(d);
  if (!g_list) return;
  const GxState& g = state();
  std::printf("draw %5llu  %-10s vat %u  %5u verts x %2u B  vcd %05X/%04X  tev %u",
              (unsigned long long)g_draw_index, prim_name(d.primitive), d.vat, d.count, d.vertex_size,
              g.cp[0x50] & 0x1FFFF, g.cp[0x60] & 0xFFFF, ((g.bp[0x00] >> 10) & 0xF) + 1);
  for (uint32_t m = 0; m < 8; ++m) {
    uint32_t stages = ((g.bp[0x00] >> 10) & 0xF) + 1;
    bool used = false;
    for (uint32_t s = 0; s < stages; ++s) {
      uint32_t r = g.bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0);
      used |= (r & 0x40) && (r & 7) == m;
    }
    if (!used) continue;
    uint32_t i0 = g.bp[m < 4 ? 0x88 + m : 0xA8 + m - 4], i3 = g.bp[m < 4 ? 0x94 + m : 0xB4 + m - 4];
    std::printf("  t%u %ux%u f%X @%08X", m, (i0 & 0x3FF) + 1, ((i0 >> 10) & 0x3FF) + 1, (i0 >> 20) & 0xF,
                (i3 & 0xFFFFFF) << 5);
  }
  std::printf("\n");
  if (!g_detail) return;
  auto xf = [&](uint32_t a) {
    float f;
    std::memcpy(&f, &g.xf[a], 4);
    return f;
  };
  std::printf("    viewport wd %.1f ht %.1f zr %.0f xo %.1f yo %.1f fz %.0f  proj %s %.4g %.4g %.4g %.4g %.4g %.4g"
              "  matidx %08X %08X  scis %06X %06X off %06X\n",
              xf(0x101A), xf(0x101B), xf(0x101C), xf(0x101D), xf(0x101E), xf(0x101F), g.xf[0x1026] ? "ortho" : "persp",
              xf(0x1020), xf(0x1021), xf(0x1022), xf(0x1023), xf(0x1024), xf(0x1025), g.xf[0x1018], g.xf[0x1019],
              g.bp[0x20], g.bp[0x21], g.bp[0x59]);
  std::printf("    chan %X %X %X %X  ncol %u ntex %u  mat %08X amb %08X  zmode %06X blend %06X pe %06X alpha %06X\n",
              g.xf[0x100E], g.xf[0x100F], g.xf[0x1010], g.xf[0x1011], g.xf[0x1009], g.xf[0x103F], g.xf[0x100C],
              g.xf[0x100A], g.bp[0x40], g.bp[0x41], g.bp[0x43], g.bp[0xF3]);
  // lights the colour / alpha channels use (XF 0x600 + 16 n: colour, cos att, dist att, position, direction)
  for (uint32_t c = 0; c < 4; ++c) {
    const uint32_t ctrl = g.xf[0x100E + c];
    if (!(ctrl & 2)) continue;
    const uint32_t mask = ((ctrl >> 2) & 15) | (((ctrl >> 11) & 15) << 4);
    for (uint32_t l = 0; l < 8; ++l)
      if (mask & (1u << l)) {
        const uint32_t b = 0x600 + 16 * l;
        std::printf("    light %u (chan %u) col %08X  A %.4g %.4g %.4g  K %.4g %.4g %.4g  pos %.3f %.3f %.3f  dir %.3f %.3f %.3f\n", l, c,
                    g.xf[b + 3], xf(b + 4), xf(b + 5), xf(b + 6), xf(b + 7), xf(b + 8), xf(b + 9), xf(b + 10), xf(b + 11),
                    xf(b + 12), xf(b + 13), xf(b + 14), xf(b + 15));
      }
  }
  uint32_t stages = ((g.bp[0x00] >> 10) & 0xF) + 1;
  for (uint32_t s = 0; s < stages; ++s)
    std::printf("    tev %u order %03X color %06X alpha %06X\n", s, (g.bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0)) & 0xFFF,
                g.bp[0xC0 + 2 * s], g.bp[0xC1 + 2 * s]);
  {
    uint32_t nind = (g.bp[0x00] >> 16) & 7;
    std::printf("    indirect stages %u  iref %06X  ss %06X %06X  mtx", nind, g.bp[0x27], g.bp[0x25], g.bp[0x26]);
    for (uint32_t i = 0; i < 9; ++i) std::printf(" %06X", g.bp[0x06 + i]);
    std::printf("\n    indcmd");
    for (uint32_t st = 0; st < stages; ++st) std::printf(" %06X", g.bp[0x10 + st]);
    // coordinate scales (BP 0x30 / 0x31 + 2 * coord): what a stage without a texture lookup scales by
    std::printf("\n    su size");
    for (uint32_t c = 0; c < 8; ++c) std::printf(" %ux%u", (g.bp[0x30 + 2 * c] & 0xFFFF) + 1, (g.bp[0x31 + 2 * c] & 0xFFFF) + 1);
    std::printf("\n");
    for (uint32_t i = 0; i < nind; ++i) {
      uint32_t m = (g.bp[0x27] >> (6 * i)) & 7;
      uint32_t i0 = g.bp[m < 4 ? 0x88 + m : 0xA8 + m - 4], i3 = g.bp[m < 4 ? 0x94 + m : 0xB4 + m - 4];
      std::printf("    ind %u: map %u coord %u  %ux%u f%X @%08X\n", i, m, (g.bp[0x27] >> (6 * i + 3)) & 7, (i0 & 0x3FF) + 1,
                  ((i0 >> 10) & 0x3FF) + 1, (i0 >> 20) & 0xF, (i3 & 0xFFFFFF) << 5);
    }
  }
  std::printf("    ztex F4 %06X F5 %06X  zmode %06X  fog EE %06X EF %06X F0 %06X F1 %06X F2 %06X  E8 %06X\n", g.bp[0xF4],
              g.bp[0xF5], g.bp[0x40], g.bp[0xEE], g.bp[0xEF], g.bp[0xF0], g.bp[0xF1], g.bp[0xF2], g.bp[0xE8]);
  std::printf("    tevregs");
  for (uint32_t i = 0; i < 8; ++i) std::printf(" %06X", g.bp[0xE0 + i]);
  std::printf("\n");
  std::printf("    ksel");
  for (uint32_t i = 0; i < 8; ++i) std::printf(" %06X", g.bp[0xF6 + i]);
  std::printf("  konst");
  for (uint32_t i = 0; i < 8; ++i) std::printf(" %06X", g.konst[i]);
  std::printf("\n");
  for (uint32_t i = 0; i < g.xf[0x103F] && i < 8; ++i) {
    // the texgen's matrix (XF 0x1018 / 0x1019 MATINDEX, 6 bits per texcoord; row address 4 * index)
    const uint32_t mi = i < 4 ? (g.xf[0x1018] >> (6 + 6 * i)) & 63 : (g.xf[0x1019] >> (6 * (i - 4))) & 63, m = mi * 4;
    std::printf("    texgen %u %08X post %08X  mtx %u [%.3g %.3g %.3g %.3g] [%.3g %.3g %.3g %.3g]\n", i, g.xf[0x1040 + i],
                g.xf[0x1050 + i], mi, xf(m), xf(m + 1), xf(m + 2), xf(m + 3), xf(m + 4), xf(m + 5), xf(m + 6), xf(m + 7));
  }
#if WRC_HAVE_VULKAN
  std::vector<gpu::HostVertex> vs;
  uint32_t fl = gpu::load_vertices(d, vs);
  for (size_t k = 0; k < vs.size() && k < 4; ++k) {
    const auto& o = vs[k];
    uint32_t pm = (o.mtx[0] & 255) != 255 ? (o.mtx[0] & 63) : (g.xf[0x1018] & 63);
    float P[3];
    for (int r = 0; r < 3; ++r)
      P[r] = xf(pm * 4 + r * 4) * o.pos[0] + xf(pm * 4 + r * 4 + 1) * o.pos[1] + xf(pm * 4 + r * 4 + 2) * o.pos[2] +
             xf(pm * 4 + r * 4 + 3);
    float cx, cy, cw;
    if (g.xf[0x1026]) { cx = xf(0x1020) * P[0] + xf(0x1021); cy = xf(0x1022) * P[1] + xf(0x1023); cw = 1; }
    else { cx = xf(0x1020) * P[0] + xf(0x1021) * P[2]; cy = xf(0x1022) * P[1] + xf(0x1023) * P[2]; cw = -P[2]; }
    float xoff = float((g.bp[0x59] & 0x3FF) * 2), yoff = float(((g.bp[0x59] >> 10) & 0x3FF) * 2);
    std::printf("    v%zu pos %.3g %.3g %.3g -> view %.3g %.3g %.3g -> px %.1f %.1f  col0 %08X tc0 %.3g %.3g tc1 %.4g %.4g tc2 %.4g %.4g tc3 %.4g %.4g flags %X\n", k,
                o.pos[0], o.pos[1], o.pos[2], P[0], P[1], P[2], xf(0x101D) - xoff + xf(0x101A) * cx / cw,
                xf(0x101E) - yoff + xf(0x101B) * cy / cw, o.col0, o.tc[0], o.tc[1], o.tc[2], o.tc[3], o.tc[4], o.tc[5], o.tc[6], o.tc[7], fl);
  }
#endif
}

template <class T> bool get(FILE* f, T& v) { return std::fread(&v, sizeof v, 1, f) == 1; }
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: gxreplay <frame.gxcap> [--list] [--no-render] [--bench N]\n");
    return 2;
  }
  bool render = true;
  int bench = 0;
  for (int i = 2; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--list")) g_list = true;
    if (!std::strcmp(argv[i], "--detail")) g_list = g_detail = true;
    if (!std::strcmp(argv[i], "--textures")) g_dump_tex = true;
    if (!std::strcmp(argv[i], "--copies")) g_dump_copies = true;
    if (!std::strcmp(argv[i], "--watch") && i + 1 < argc) { g_watch_addr = uint32_t(std::strtoul(argv[++i], nullptr, 16)); g_dump_tex = true; }
    if (!std::strcmp(argv[i], "--skip") && i + 1 < argc) {
      g_skip_lo = std::strtoull(argv[++i], nullptr, 10);
      const char* dash = std::strchr(argv[i], '-');
      g_skip_hi = dash ? std::strtoull(dash + 1, nullptr, 10) : g_skip_lo;
    }
    if (!std::strcmp(argv[i], "--no-render")) render = false;
    // --gameplay: button pictures (WRC_PROMPTS=1) by the gameplay bindings instead of the menus'
    if (!std::strcmp(argv[i], "--gameplay")) wrc::gpu::prompts::set_sources(nullptr, [] { return true; });
    // --bench N: the frame N more times in the same renderer, as fast as it goes, and the time per
    // frame (command processing + recording + waiting for the GPU at the frame's copies): a steady
    // measure of what a change costs, without the game. The first three repeats warm up.
    if (!std::strcmp(argv[i], "--bench") && i + 1 < argc) bench = std::atoi(argv[++i]);
  }
  g_png_base = argv[1];
  FILE* f = std::fopen(argv[1], "rb");
  if (!f) {
    std::fprintf(stderr, "cannot open %s\n", argv[1]);
    return 2;
  }
  char magic[4];
  uint32_t version;
  uint64_t xfb, vi_frame;
  if (std::fread(magic, 1, 4, f) != 4 || std::memcmp(magic, "WGXC", 4) || !get(f, version) || version != kCaptureVersion ||
      !get(f, xfb) || !get(f, vi_frame)) {
    std::fprintf(stderr, "%s: not a version %u GX capture\n", argv[1], kCaptureVersion);
    return 2;
  }
  std::printf("capture %s: XFB copy %llu, VI frame %llu\n", argv[1], (unsigned long long)xfb,
              (unsigned long long)vi_frame);

  core_reset();
  Hooks& h = hooks();
  h.mem = &replay_mem;
  h.mem_read = &on_read;
#if WRC_HAVE_VULKAN
  if (render) {
    std::string err;
    if (!gpu::renderer_init(&err)) {
      std::fprintf(stderr, "renderer: %s\n", err.c_str());
      return 2;
    }
    gpu::set_xfb_rgba_hook(&on_xfb_rgba);
    g_render_draw = h.draw;
    g_rendering = true;
  }
  g_render_copy = h.efb_copy;
  h.efb_copy = &on_copy;
#else
  (void)render;
#endif
  h.draw = &on_draw;
  std::map<uint64_t, std::vector<uint8_t>> blocks;  // hash ^ size -> data
  uint64_t cmds = 0, mems = 0;
  GxState end_state{};
  uint64_t want_draws = 0, want_verts = 0, want_dls = 0;
  bool ended = false;
  std::vector<uint8_t> buf;
  const long records_at = std::ftell(f);
  std::vector<double> bench_ms;
  for (int pass = 0; pass <= bench; ++pass) {
  if (pass) {  // again from the first record, quietly
    std::fseek(f, records_at, SEEK_SET);
    ended = false;
    g_bench_rep = true;
    g_list = g_detail = g_dump_tex = g_dump_copies = false;
#if WRC_HAVE_VULKAN
    if (render) gpu::set_xfb_rgba_hook(nullptr);
#endif
  }
  const auto t0 = std::chrono::steady_clock::now();
  for (uint8_t type; !ended && get(f, type);) {
    switch (type) {
      case kRecState:
        if (std::fread(&state(), sizeof(GxState), 1, f) != 1 || std::fread(tmem(), 1, kTmemSize, f) != kTmemSize)
          return std::fprintf(stderr, "truncated state\n"), 1;
        break;
      case kRecMem: {
        uint32_t phys, size;
        uint64_t hash;
        uint8_t has;
        if (!get(f, phys) || !get(f, size) || !get(f, hash) || !get(f, has)) return std::fprintf(stderr, "truncated\n"), 1;
        uint64_t key = hash ^ (uint64_t(size) << 40);
        if (has) {
          buf.resize(size);
          if (size && std::fread(buf.data(), 1, size, f) != size) return std::fprintf(stderr, "truncated mem\n"), 1;
          blocks[key] = buf;
        }
        auto it = blocks.find(key);
        if (it == blocks.end()) return std::fprintf(stderr, "memory block 0x%08X refers to unknown data\n", phys), 1;
        if (g_rendering && copied_overlap(phys, phys + size)) {
          static int skipped = 0;
          if (++skipped <= 3 && !g_bench_rep) std::printf("  kept the replay's own EFB copy at 0x%08X (+0x%X) instead of the captured memory\n",
                                          phys, size);
        } else {
          std::memcpy(replay_mem(phys), it->second.data(), size);
        }
        for (uint32_t i = 0; i < size; ++i)
          if (uint8_t* hv = have(phys + i)) *hv = 1;
        ++mems;
        break;
      }
      case kRecCmd: {
        uint32_t n;
        if (!get(f, n)) return 1;
        buf.resize(n);
        if (std::fread(buf.data(), 1, n, f) != n) return std::fprintf(stderr, "truncated command\n"), 1;
        uint32_t used = run_commands(buf.data(), n, nullptr, 0, 0);
        if (used != n) std::printf("  command %llu: parser used %u of %u bytes\n", (unsigned long long)cmds, used, n);
        ++cmds;
        break;
      }
      case kRecEnd:
        if (std::fread(&end_state, sizeof end_state, 1, f) != 1 || !get(f, want_draws) || !get(f, want_verts) ||
            !get(f, want_dls))
          return std::fprintf(stderr, "truncated end\n"), 1;
        ended = true;
        break;
      default:
        std::fprintf(stderr, "unknown record %u\n", type);
        return 1;
    }
  }
  if (pass) bench_ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
  }
  std::fclose(f);
  if (bench_ms.size() > 3) {
    std::vector<double> t(bench_ms.begin() + 3, bench_ms.end());
    std::sort(t.begin(), t.end());
    double sum = 0;
    for (double x : t) sum += x;
    std::printf("bench: %zu frames after 3 warm-up: median %.2f ms, mean %.2f, fastest %.2f, 90 %% within %.2f\n", t.size(), t[t.size() / 2],
                sum / double(t.size()), t.front(), t[t.size() * 9 / 10]);
  }
  if (!ended) return std::fprintf(stderr, "capture has no end record\n"), 1;

  const GxState& g = state();
  const GxStats& st = stats();
  auto diff = [](const uint32_t* a, const uint32_t* b, uint32_t n, const char* name) {
    uint32_t d = 0;
    for (uint32_t i = 0; i < n; ++i)
      if (a[i] != b[i] && ++d <= 3) std::printf("  %s[0x%X]: replay 0x%X, game 0x%X\n", name, i, a[i], b[i]);
    return d;
  };
  uint32_t dcp = diff(g.cp, end_state.cp, 0x100, "CP"), dbp = diff(g.bp, end_state.bp, 0x100, "BP"),
           dxf = diff(g.xf, end_state.xf, 0x1058, "XF");
  std::printf("replayed %llu commands, %llu memory blocks\n", (unsigned long long)cmds, (unsigned long long)mems);
  std::printf("draws %llu (game %llu), vertices %llu (game %llu), display lists %llu (game %llu)\n",
              (unsigned long long)st.draws, (unsigned long long)want_draws, (unsigned long long)st.vertices,
              (unsigned long long)want_verts, (unsigned long long)st.display_lists, (unsigned long long)want_dls);
  std::printf("end state differences: CP %u, BP %u, XF %u; uncovered memory reads %llu\n", dcp, dbp, dxf,
              (unsigned long long)g_uncovered);
  bool ok = !dcp && !dbp && !dxf && !g_uncovered && st.draws == want_draws && st.vertices == want_verts &&
            st.display_lists == want_dls;
#if WRC_HAVE_VULKAN
  if (render) {
    gpu::renderer_shutdown();
    const auto& rs = gpu::renderer_stats();
    std::printf("rendered %llu draws (%llu skipped), %llu textures (%llu uploads), %llu pipelines, %llu submits\n",
                (unsigned long long)rs.draws, (unsigned long long)rs.skipped_draws, (unsigned long long)rs.textures_created,
                (unsigned long long)rs.texture_uploads, (unsigned long long)rs.pipelines, (unsigned long long)rs.submits);
  }
#endif
  std::printf("%s\n", ok ? "REPLAY MATCHES" : "REPLAY DIFFERS");
  return ok ? 0 : 1;
}
