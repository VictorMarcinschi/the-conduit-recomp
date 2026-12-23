// Materials for ray-traced reflections (see materials.h).
#include "gpu/materials.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "core/log.h"
#include "core/png.h"

namespace wrc::gpu::mat {

Stats measure(const uint32_t* rgba, uint32_t w, uint32_t h) {
  Stats s;
  if (!w || !h) return s;
  // At most ~128 x 128 samples: enough for averages, cheap for 1024-texel textures.
  const uint32_t sx = std::max(1u, w / 128), sy = std::max(1u, h / 128);
  double sum[3] = {}, lum = 0, lum2 = 0, sat = 0, alpha = 0, detail = 0, amin = 1;
  uint64_t n = 0, nd = 0, nbright = 0;
  for (uint32_t y = 0; y < h; y += sy) {
    float prev = -1;
    for (uint32_t x = 0; x < w; x += sx) {
      const uint32_t p = rgba[size_t(y) * w + x];
      const float r = (p & 255) / 255.0f, g = ((p >> 8) & 255) / 255.0f, b = ((p >> 16) & 255) / 255.0f, a = (p >> 24) / 255.0f;
      const float l = 0.299f * r + 0.587f * g + 0.114f * b;
      const float mx = std::max(r, std::max(g, b)), mn = std::min(r, std::min(g, b));
      sum[0] += r, sum[1] += g, sum[2] += b;
      lum += l, lum2 += double(l) * l;
      sat += mx > 0.02f ? (mx - mn) / mx : 0.0f;
      alpha += a;
      amin = std::min<double>(amin, a);
      nbright += mx > 0.9f;
      if (prev >= 0) detail += std::fabs(l - prev), ++nd;
      prev = l;
      ++n;
    }
  }
  const double inv = 1.0 / double(n);
  for (int i = 0; i < 3; ++i) s.mean[i] = float(sum[i] * inv);
  s.lum = float(lum * inv);
  s.lum_std = float(std::sqrt(std::max(0.0, lum2 * inv - lum * inv * lum * inv)));
  s.detail = nd ? float(detail / double(nd)) : 0.0f;
  s.sat = float(sat * inv);
  s.alpha_mean = float(alpha * inv);
  s.alpha_min = float(amin);
  s.bright = float(double(nbright) * inv);
  return s;
}

const char* class_name(uint8_t c) {
  static const char* const n[kClasses] = {"matte", "painted", "floor", "metal", "glass", "emissive"};
  return c < kClasses ? n[c] : "?";
}

// ---- classification ------------------------------------------------------------------------------
namespace {
struct Default {
  float refl, rough;
};
// Reflectance looking straight at the surface and roughness of each class, when a table line
// gives only the class.
const Default kDefault[kClasses] = {{0.0f, 1.0f}, {0.06f, 0.05f}, {0.06f, 0.05f}, {0.5f, 0.05f}, {0.08f, 0.02f}, {0.0f, 1.0f}};
std::unordered_map<uint64_t, Material> g_table;
bool g_loaded = false;
const char kBuiltin[] =
#include "materials_table.h"
    ;

void parse_table(const char* text, const char* origin) {
  uint32_t n = 0, bad = 0;
  for (const char* p = text; *p;) {
    const char* e = p;
    while (*e && *e != '\n') ++e;
    char line[160];
    const size_t len = std::min<size_t>(size_t(e - p), sizeof line - 1);
    std::memcpy(line, p, len);
    line[len] = 0;
    p = *e ? e + 1 : e;
    if (char* c = std::strchr(line, '#')) *c = 0;
    unsigned long long key = 0;
    char cls[24] = {};
    float refl = -1, rough = -1;
    const int got = std::sscanf(line, "%llx %23s %f %f", &key, cls, &refl, &rough);
    if (got < 2) continue;
    int ci = -1;
    for (int i = 0; i < kClasses; ++i)
      if (!std::strcmp(cls, class_name(uint8_t(i)))) ci = i;
    if (ci < 0) {
      ++bad;
      continue;
    }
    Material m;
    m.cls = uint8_t(ci);
    m.from_table = 1;
    m.refl = got >= 3 ? std::clamp(refl, 0.0f, 1.0f) : kDefault[ci].refl;
    m.rough = got >= 4 ? std::clamp(rough, 0.0f, 1.0f) : kDefault[ci].rough;
    g_table[key] = m;
    ++n;
  }
  if (n || bad) log_write(LogLevel::Info, "materials: %u entries from %s%s", n, origin, bad ? " (lines with an unknown class left out)" : "");
}
}  // namespace

void load_tables() {
  if (g_loaded) return;
  g_loaded = true;
  parse_table(kBuiltin, "the built-in table");
  if (const char* path = std::getenv("WRC_MATERIALS")) {
    if (FILE* f = std::fopen(path, "rb")) {
      std::string text;
      char buf[4096];
      for (size_t k; (k = std::fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, k);
      std::fclose(f);
      parse_table(text.c_str(), path);
    } else {
      log_write(LogLevel::Warn, "materials: WRC_MATERIALS file %s not found", path);
    }
  }
}

Material classify(uint64_t key, const Stats& st, bool shaded, float bump_detail) {
  if (!g_table.empty()) {
    auto it = g_table.find(key);
    if (it != g_table.end()) return it->second;
  }
  Material m;
  // Lamps, screens, signs lit from inside: mostly bright texels. They show in reflections through
  // their own colour; they do not reflect.
  if (st.bright > 0.5f) {
    m.cls = kEmissive;
    return m;
  }
  // Nothing reflects without a table entry. The rules below were the default until live run
  // visrefl6 (04_01): they took the Library's plain stone walls for painted surfaces, the fourth
  // kind of wrong guess after carpet, bags and suits. They are kept as a hint for filling the
  // table: WRC_MAT_INFER=1 applies them (the class view and the survey's class column show what
  // they pick).
  static const bool infer = [] {
    const char* e = std::getenv("WRC_MAT_INFER");
    return e && *e && *e != '0';
  }();
  if (!infer) return m;
  // Wrong guesses cost more than missed ones (live run visrefl2: a carpet, bags and suits came
  // out shiny), so only what is clearly a smooth hard surface reflects without a table entry:
  //   - plain draws (texture x light, nothing else) never: concrete, plaster, dirt, decals, signs,
  //     and also table tops, bags, boxes. (A first rule made plain grey textures glossy where they
  //     face up, for floors: it caught every grey thing with a top. The floor class is for the table.)
  //   - grainy textures never: carpet, fabric, gravel, rough concrete, rust have fine contrast,
  //     in the base texture or in the bump texture (02_01's carpets and fabric wall panels share
  //     one weave bump texture over smooth base textures);
  //   - the renderer adds: nothing drawn with its own model matrix (characters, props).
  if (!shaded || st.detail >= 0.03f || bump_detail >= 0.04f) return m;
  // What is left is smooth: a sharp reflection, a little softer with the texture's fine contrast.
  // (Rough reflections are a blur of light over the surface: in the live runs they read as smudges.)
  const float grain = std::clamp(st.detail * 3.0f, 0.0f, 0.12f);
  const bool rusty = st.sat > 0.45f && st.mean[0] > st.mean[2] * 1.6f;  // orange / brown: rust, wood, earth
  // The game's bump + specular stages on a smooth texture: painted, tiled or metal surfaces.
  if (rusty) return m;
  // Never metal by itself: "grey, dark and smooth" is as often a bag, a seat cushion or a suit as
  // a steel door (live run visrefl2). What is left gets a coat of paint's reflectance: visible
  // at flat angles, where a lamp or a screen lies behind the surface. Metal comes from the table.
  m.cls = kPainted;
  m.refl = 0.05f;
  m.rough = 0.03f + grain;
  return m;
}

uint32_t pack(const Material& m) {
  return uint32_t(std::lround(std::clamp(m.refl, 0.0f, 1.0f) * 255.0f)) | uint32_t(std::lround(std::clamp(m.rough, 0.0f, 1.0f) * 255.0f)) << 8 |
         uint32_t(m.cls | (m.from_table ? 8u : 0u)) << 16;
}

// ---- survey ------------------------------------------------------------------------------------
namespace {
struct Rec {
  uint32_t w = 0, h = 0, fmt = 0;
  Stats st;
  bool bump_tex = false, have_tex = false;
  uint64_t draws = 0, tris = 0, bump = 0, litsphere = 0, cutout = 0, skinned = 0;
  std::unordered_map<uint64_t, uint32_t> mtx;  // default position matrix -> draws
  double area = 0, up = 0, down = 0;
  uint32_t stages = 0;
  std::unordered_set<uint32_t> ctrl;
  std::unordered_set<uint64_t> tev;
  uint64_t bump_hash = 0, tex1 = 0;
  Material mat;
};
struct Survey {
  int on = -1;
  std::unordered_map<uint64_t, Rec> recs;
  std::filesystem::path dir;
};
Survey sv;
}  // namespace

bool survey_on() {
  if (sv.on < 0) {
    const char* e = std::getenv("WRC_MAT_SURVEY");
    sv.on = e && *e == '1';
    if (sv.on) {
      sv.dir = std::filesystem::path(run_dir()) / "materials";
      std::error_code ec;
      std::filesystem::create_directories(sv.dir, ec);
      log_write(LogLevel::Info, "materials: survey on, writing %s", sv.dir.string().c_str());
    }
  }
  return sv.on == 1;
}

void survey_texture(uint64_t hash, uint32_t w, uint32_t h, uint32_t fmt, const uint32_t* rgba, const Stats& st, bool is_bump) {
  Rec& r = sv.recs[hash];
  r.bump_tex |= is_bump;
  if (r.have_tex) return;
  r.have_tex = true;
  r.w = w, r.h = h, r.fmt = fmt, r.st = st;
  char name[64];
  std::snprintf(name, sizeof name, "tex_%016llx.png", (unsigned long long)hash);
  write_png_rgba((sv.dir / name).string().c_str(), w, h, rgba);
}

void survey_draw(uint64_t hash, const Use& u) {
  Rec& r = sv.recs[hash];
  ++r.draws;
  r.tris += u.tris;
  r.area += u.area, r.up += u.area_up, r.down += u.area_down;
  r.bump += u.bump, r.litsphere += u.litsphere, r.cutout += u.cutout, r.skinned += u.skinned;
  if (r.mtx.size() < 64 || r.mtx.count(u.mtx)) ++r.mtx[u.mtx];
  r.stages = std::max(r.stages, u.stages);
  if (r.ctrl.size() < 8) r.ctrl.insert(u.chan_ctrl);
  if (r.tev.size() < 8) r.tev.insert(u.tev_sig);
  if (u.bump_tex) r.bump_hash = u.bump_tex;
  if (u.tex1) r.tex1 = u.tex1;
  r.mat = u.mat;
}

void survey_frame(uint64_t) {
  // every 300 calls (XFB copies): the renderer's frame number can step by more than one per copy
  static uint64_t calls = 0;
  if (++calls % 300 == 0) survey_write();
}

void survey_write() {
  if (sv.on != 1) return;
  const std::string path = (sv.dir / "survey.csv").string();
  FILE* f = std::fopen(path.c_str(), "w");
  if (!f) return;
  std::fprintf(f, "hash,w,h,fmt,is_bump_tex,r,g,b,lum,lum_std,detail,sat,alpha_mean,alpha_min,bright,draws,tris,area,up,down,"
                  "bump_draws,litsphere_draws,cutout_draws,stages,ctrls,tevs,bump_hash,tex1,class,refl,rough,from_table,skinned_draws,top_mtx,top_mtx_draws\n");
  for (auto& [hash, r] : sv.recs) {
    std::fprintf(f, "%016llx,%u,%u,%u,%d,%.3f,%.3f,%.3f,%.3f,%.3f,%.4f,%.3f,%.3f,%.3f,%.3f,%llu,%llu,%.1f,%.3f,%.3f,%llu,%llu,%llu,%u,",
                 (unsigned long long)hash, r.w, r.h, r.fmt, int(r.bump_tex), r.st.mean[0], r.st.mean[1], r.st.mean[2], r.st.lum, r.st.lum_std,
                 r.st.detail, r.st.sat, r.st.alpha_mean, r.st.alpha_min, r.st.bright, (unsigned long long)r.draws,
                 (unsigned long long)r.tris, r.area, r.area > 0 ? r.up / r.area : 0.0, r.area > 0 ? r.down / r.area : 0.0,
                 (unsigned long long)r.bump, (unsigned long long)r.litsphere, (unsigned long long)r.cutout, r.stages);
    for (uint32_t c : r.ctrl) std::fprintf(f, "%X ", c);
    std::fprintf(f, ",");
    for (uint64_t t : r.tev) std::fprintf(f, "%08llx ", (unsigned long long)(t & 0xFFFFFFFFull));
    uint64_t top = 0;
    uint32_t topn = 0;
    for (auto& [m, n] : r.mtx)
      if (n > topn) top = m, topn = n;
    std::fprintf(f, ",%016llx,%016llx,%s,%.2f,%.2f,%d,%llu,%016llx,%u\n", (unsigned long long)r.bump_hash, (unsigned long long)r.tex1,
                 class_name(r.mat.cls), r.mat.refl, r.mat.rough, int(r.mat.from_table), (unsigned long long)r.skinned,
                 (unsigned long long)top, topn);
  }
  std::fclose(f);
}

}  // namespace wrc::gpu::mat
