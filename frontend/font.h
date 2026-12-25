// Signed-distance font atlas made at start-up from a font installed with Windows (Bahnschrift,
// fallback Segoe UI) through GDI: nothing is bundled. Two faces: 0 body, 1 display (bold).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace fe {

struct Glyph {
  float u0 = 0, v0 = 0, u1 = 0, v1 = 0;  // atlas uv of the cell
  float w = 0, h = 0;                    // cell size in atlas px
  float ox = 0, oy = 0;                  // cell top-left relative to the pen at the baseline, atlas px
  float advance = 0;                     // atlas px
  bool valid = false;
};

class Font {
 public:
  static constexpr float kEm = 48.0f;      // atlas px per em
  static constexpr float kSpread = 8.0f;   // distance range each way, atlas px
  bool build(std::string* err);
  const Glyph& glyph(int face, uint32_t cp) const;
  bool has(int face, uint32_t cp) const;
  float ascent(int face) const { return ascent_[face]; }  // atlas px
  // Width of a UTF-8 string at `size` px per em, with `tracking` extra px between letters.
  float measure(int face, const std::string& s, float size, float tracking = 0.0f) const;
  const std::vector<uint8_t>& atlas() const { return atlas_; }
  uint32_t atlas_w() const { return aw_; }
  uint32_t atlas_h() const { return ah_; }
  std::string face_name(int face) const { return names_[face]; }

 private:
  std::vector<uint8_t> atlas_;
  uint32_t aw_ = 1024, ah_ = 1024;
  std::vector<Glyph> glyphs_[2];  // index = codepoint for ASCII; extras after 128
  std::vector<uint32_t> extra_cps_;
  float ascent_[2] = {0, 0};
  std::string names_[2];
  Glyph none_;
};

// UTF-8 decoding for the text drawing loops.
uint32_t next_codepoint(const std::string& s, size_t* i);

}  // namespace fe
