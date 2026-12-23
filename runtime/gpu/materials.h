// Materials for ray-traced reflections (docs/GX_RCJP8P.md "Ray-traced reflections").
// The game's data says nothing about what a surface is made of: every opaque world draw is a base
// texture times baked vertex light. What a surface is gets inferred here, per base texture, from
// the texture's content and from how the game draws with it, and can be overridden per texture
// hash by a table (hashes and numbers only, nothing from the disc).
#pragma once
#include <cstdint>

namespace wrc::gpu::mat {

// Measured once per upload from level 0 (RGBA8, R in the low byte).
struct Stats {
  float mean[3] = {};     // linear average of R G B, 0-1
  float lum = 0;          // average luminance
  float lum_std = 0;      // its standard deviation over the texture (large-scale contrast)
  float detail = 0;       // average luminance difference between neighbouring texels (fine contrast)
  float sat = 0;          // average saturation (max - min) / max
  float alpha_mean = 1, alpha_min = 1;
  float bright = 0;       // part of the texels with a channel above 0.9
};
Stats measure(const uint32_t* rgba, uint32_t w, uint32_t h);

enum Class : uint8_t { kMatte = 0, kPainted, kFloor, kMetal, kGlass, kEmissive, kClasses };
const char* class_name(uint8_t c);

struct Material {
  uint8_t cls = kMatte;
  uint8_t from_table = 0;
  float refl = 0;    // reflectance looking straight at the surface, 0-1 (0: no reflection rays)
  float rough = 1;   // 0 mirror - 1 diffuse
};

// How a draw uses the texture (what the texture alone cannot tell).
struct Use {
  uint32_t tris = 0;
  float area = 0, area_up = 0, area_down = 0;  // view-space triangle area; facing up / down (|n.y| > 0.7)
  bool bump = false;       // indirect (bump) stages
  bool litsphere = false;  // samples an EFB copy (the game's lit-sphere lookup)
  bool cutout = false;     // alpha test that can fail
  bool skinned = false;    // per-vertex position matrices (characters)
  uint64_t mtx = 0;        // hash of the draw's default position matrix (the same for all world-space geometry of a frame)
  uint32_t stages = 0, chan_ctrl = 0;
  uint64_t tev_sig = 0;    // hash of the TEV registers
  uint64_t bump_tex = 0;   // content hash of the indirect texture (0 none)
  uint64_t tex1 = 0;       // content hash of the first other memory texture (0 none)
  Material mat;            // what classify() made of it
};

// The material of a draw. key: the base texture's content hash; shaded: the draw has the game's
// bump + specular (lit-sphere) stages, its own sign that the surface is not plain. The table
// (built in: tools/recomp/config/RCJP8P/materials.txt; then the file WRC_MATERIALS names) wins
// over what is inferred.
// bump_detail: fine contrast (Stats::detail) of the draw's bump texture, 0 without one.
Material classify(uint64_t key, const Stats& st, bool shaded, float bump_detail);
void load_tables();
// For the draw's push constant (gx_common.glsl rt_mat): reflectance | roughness << 8 |
// (class | 8 when it comes from the table) << 16. The renderer adds the draw's matrix slot << 24.
uint32_t pack(const Material& m);

// ---- survey (development: WRC_MAT_SURVEY=1) --------------------------------------------------
// Writes <run>/materials/survey.csv (one line per base texture of opaque world draws: stats and
// accumulated use) and tex_<hash>.png for each of them and for their bump textures.
bool survey_on();
void survey_texture(uint64_t hash, uint32_t w, uint32_t h, uint32_t fmt, const uint32_t* rgba, const Stats& st, bool is_bump);
void survey_draw(uint64_t hash, const Use& use);
void survey_frame(uint64_t frame);  // rewrites the csv every 300 frames
void survey_write();                // now (renderer shutdown: single-frame replays)

}  // namespace wrc::gpu::mat
