// SDF font atlas (font.h). Each glyph is drawn by GDI at 4x the atlas size (antialiased, white on
// black), turned into an exact Euclidean distance field (Felzenszwalb & Huttenlocher's 1-D squared
// distance transform, run on the inside and the outside) and averaged down to the atlas size.
#include "font.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace fe {
namespace {
constexpr int kSuper = 4;
constexpr float kInf = 1e20f;
const uint32_t kExtras[] = {0x00B7, 0x2014, 0x2013, 0x2022, 0x2026, 0x00D7, 0x00B0, 0x00E9,
                            0x2039, 0x203A, 0x2190, 0x2191, 0x2192, 0x2193};

// 1-D squared distance transform of f (n samples) into d.
void dt1(const float* f, int n, float* d, int* v, float* z) {
  int k = 0;
  v[0] = 0;
  z[0] = -kInf;
  z[1] = kInf;
  for (int q = 1; q < n; ++q) {
    float s;
    for (;;) {
      s = ((f[q] + float(q) * q) - (f[v[k]] + float(v[k]) * v[k])) / (2.0f * q - 2.0f * v[k]);
      if (s > z[k]) break;
      --k;
    }
    ++k;
    v[k] = q;
    z[k] = s;
    z[k + 1] = kInf;
  }
  k = 0;
  for (int q = 0; q < n; ++q) {
    while (z[k + 1] < q) ++k;
    const float dq = float(q - v[k]);
    d[q] = dq * dq + f[v[k]];
  }
}

// grid: 0 where a feature pixel is, kInf elsewhere; result: squared distances.
void dt2(std::vector<float>& g, int w, int h) {
  const int n = std::max(w, h);
  std::vector<float> f(n), d(n), z(n + 1);
  std::vector<int> v(n);
  for (int x = 0; x < w; ++x) {
    for (int y = 0; y < h; ++y) f[y] = g[size_t(y) * w + x];
    dt1(f.data(), h, d.data(), v.data(), z.data());
    for (int y = 0; y < h; ++y) g[size_t(y) * w + x] = d[y];
  }
  for (int y = 0; y < h; ++y) {
    dt1(&g[size_t(y) * w], w, d.data(), v.data(), z.data());
    std::memcpy(&g[size_t(y) * w], d.data(), sizeof(float) * w);
  }
}

bool font_exists(const wchar_t* name) {
  HDC dc = GetDC(nullptr);
  LOGFONTW lf{};
  lf.lfCharSet = DEFAULT_CHARSET;
  wcsncpy_s(lf.lfFaceName, name, _TRUNCATE);
  bool found = false;
  EnumFontFamiliesExW(
      dc, &lf, [](const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM p) -> int {
        *reinterpret_cast<bool*>(p) = true;
        return 0;
      },
      LPARAM(&found), 0);
  ReleaseDC(nullptr, dc);
  return found;
}

std::string narrow(const wchar_t* w) {
  char buf[128];
  WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, sizeof buf, nullptr, nullptr);
  return buf;
}
}  // namespace

uint32_t next_codepoint(const std::string& s, size_t* i) {
  const unsigned char c = static_cast<unsigned char>(s[*i]);
  uint32_t cp = c;
  int extra = 0;
  if (c >= 0xF0) cp = c & 0x07, extra = 3;
  else if (c >= 0xE0) cp = c & 0x0F, extra = 2;
  else if (c >= 0xC0) cp = c & 0x1F, extra = 1;
  ++*i;
  for (int k = 0; k < extra && *i < s.size(); ++k, ++*i) cp = (cp << 6) | (static_cast<unsigned char>(s[*i]) & 0x3F);
  return cp;
}

bool Font::build(std::string* err) {
  atlas_.assign(size_t(aw_) * ah_, 0);
  extra_cps_.assign(std::begin(kExtras), std::end(kExtras));
  const wchar_t* face_names[2][2] = {{L"Bahnschrift", L"Segoe UI"}, {L"Bahnschrift SemiBold", L"Segoe UI Semibold"}};
  const int weights[2] = {FW_NORMAL, FW_SEMIBOLD};
  const int em = int(kEm) * kSuper;
  const int pad = int(kSpread) * kSuper + kSuper;

  HDC dc = CreateCompatibleDC(nullptr);
  int pen_x = 1, pen_y = 1, row_h = 0;
  for (int face = 0; face < 2; ++face) {
    const wchar_t* name = font_exists(face_names[face][0]) ? face_names[face][0]
                          : font_exists(L"Bahnschrift")    ? L"Bahnschrift"
                                                           : face_names[face][1];
    names_[face] = narrow(name);
    HFONT font = CreateFontW(-em, 0, 0, 0, weights[face], FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                             CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, name);
    if (!font) {
      if (err) *err = "CreateFont failed";
      DeleteDC(dc);
      return false;
    }
    HGDIOBJ old_font = SelectObject(dc, font);
    TEXTMETRICW tm;
    GetTextMetricsW(dc, &tm);
    ascent_[face] = float(tm.tmAscent) / kSuper;
    const int cell_h = tm.tmHeight + 2 * pad;
    glyphs_[face].assign(128 + extra_cps_.size(), Glyph{});
    std::vector<uint32_t> cps;
    for (uint32_t c = 32; c < 127; ++c) cps.push_back(c);
    for (uint32_t c : extra_cps_) cps.push_back(c);
    for (uint32_t cp : cps) {
      wchar_t wc = wchar_t(cp);
      WORD gi = 0;
      if (GetGlyphIndicesW(dc, &wc, 1, &gi, GGI_MARK_NONEXISTING_GLYPHS) == GDI_ERROR || gi == 0xFFFF) continue;
      ABC abc{};
      SIZE sz{};
      GetTextExtentPoint32W(dc, &wc, 1, &sz);
      if (!GetCharABCWidthsW(dc, cp, cp, &abc)) abc = {0, UINT(sz.cx), 0};
      const int left = std::min(0, abc.abcA);
      const int ink_w = std::max<int>(int(abc.abcB) + std::max(0, abc.abcA), sz.cx) - left;
      const int cw = ink_w + 2 * pad;
      // draw
      BITMAPINFO bi{};
      bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
      bi.bmiHeader.biWidth = cw;
      bi.bmiHeader.biHeight = -cell_h;
      bi.bmiHeader.biPlanes = 1;
      bi.bmiHeader.biBitCount = 32;
      void* bits = nullptr;
      HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
      HGDIOBJ old_bmp = SelectObject(dc, bmp);
      std::memset(bits, 0, size_t(cw) * cell_h * 4);
      SetBkMode(dc, TRANSPARENT);
      SetTextColor(dc, RGB(255, 255, 255));
      TextOutW(dc, pad - left, pad, &wc, 1);
      GdiFlush();
      const uint32_t* px = static_cast<const uint32_t*>(bits);
      // distance field at full resolution: + inside, - outside, in super px
      const size_t n = size_t(cw) * cell_h;
      std::vector<float> in(n), out(n);
      for (size_t i = 0; i < n; ++i) {
        const bool ink = ((px[i] >> 8) & 0xFF) >= 128;
        out[i] = ink ? 0.0f : kInf;  // distance to the ink
        in[i] = ink ? kInf : 0.0f;   // distance to the background
      }
      dt2(out, cw, cell_h);
      dt2(in, cw, cell_h);
      SelectObject(dc, old_bmp);
      DeleteObject(bmp);
      // average down to atlas px
      const int aw = (cw + kSuper - 1) / kSuper, ah = (cell_h + kSuper - 1) / kSuper;
      if (pen_x + aw + 1 > int(aw_)) {
        pen_x = 1;
        pen_y += row_h + 1;
        row_h = 0;
      }
      if (pen_y + ah + 1 > int(ah_)) {
        if (err) *err = "font atlas full";
        SelectObject(dc, old_font);
        DeleteObject(font);
        DeleteDC(dc);
        return false;
      }
      for (int y = 0; y < ah; ++y)
        for (int x = 0; x < aw; ++x) {
          float acc = 0.0f;
          int cnt = 0;
          for (int sy = 0; sy < kSuper; ++sy)
            for (int sx = 0; sx < kSuper; ++sx) {
              const int X = x * kSuper + sx, Y = y * kSuper + sy;
              if (X >= cw || Y >= cell_h) continue;
              const size_t i = size_t(Y) * cw + X;
              acc += std::sqrt(in[i]) - std::sqrt(out[i]);
              ++cnt;
            }
          const float dist = acc / float(std::max(cnt, 1)) / kSuper;  // atlas px, + inside
          const float v = std::clamp(0.5f + dist / (2.0f * kSpread), 0.0f, 1.0f);
          atlas_[size_t(pen_y + y) * aw_ + pen_x + x] = uint8_t(std::lround(v * 255.0f));
        }
      Glyph g;
      g.u0 = float(pen_x) / aw_;
      g.v0 = float(pen_y) / ah_;
      g.u1 = float(pen_x + aw) / aw_;
      g.v1 = float(pen_y + ah) / ah_;
      g.w = float(aw);
      g.h = float(ah);
      g.ox = float(left - pad) / kSuper;
      g.oy = -float(tm.tmAscent + pad) / kSuper;
      g.advance = float(sz.cx) / kSuper;
      g.valid = true;
      size_t idx = cp;
      if (cp >= 128) idx = 128 + size_t(std::find(extra_cps_.begin(), extra_cps_.end(), cp) - extra_cps_.begin());
      glyphs_[face][idx] = g;
      pen_x += aw + 1;
      row_h = std::max(row_h, ah);
    }
    SelectObject(dc, old_font);
    DeleteObject(font);
  }
  DeleteDC(dc);
  return true;
}

bool Font::has(int face, uint32_t cp) const {
  const auto& g = glyphs_[face];
  if (cp < 128) return g[cp].valid;
  auto it = std::find(extra_cps_.begin(), extra_cps_.end(), cp);
  return it != extra_cps_.end() && g[128 + size_t(it - extra_cps_.begin())].valid;
}

const Glyph& Font::glyph(int face, uint32_t cp) const {
  const auto& g = glyphs_[face];
  if (cp < 128) return g[cp].valid ? g[cp] : (g['?'].valid ? g['?'] : none_);
  auto it = std::find(extra_cps_.begin(), extra_cps_.end(), cp);
  if (it != extra_cps_.end() && g[128 + size_t(it - extra_cps_.begin())].valid) return g[128 + size_t(it - extra_cps_.begin())];
  return g['?'].valid ? g['?'] : none_;
}

float Font::measure(int face, const std::string& s, float size, float tracking) const {
  const float k = size / kEm;
  float w = 0.0f;
  int n = 0;
  for (size_t i = 0; i < s.size();) {
    const uint32_t cp = next_codepoint(s, &i);
    w += glyph(face, cp).advance * k + tracking;
    ++n;
  }
  return n ? w - tracking : 0.0f;
}

}  // namespace fe
