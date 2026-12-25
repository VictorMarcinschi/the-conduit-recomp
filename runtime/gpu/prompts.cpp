// PC button prompts: see prompts.h and docs/PROMPTS.md.
#include "gpu/prompts.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>

#include "core/log.h"
#include "core/png.h"
#include "input/bindings.h"
#include "input/pads.h"

namespace wrc::gpu::prompts {
namespace {

// The game's pictures (GX CMPR): content hash of the colours, size. Found in memory dumps of the front end and of
// levels (docs/PROMPTS.md); the Flash library that holds them exports HelpIcon_A, B, 1, 2, DPad, Minus, Plus,
// Plus_Special, C, Z and AnalogStick, the four motions belong to the controller layout screen.
enum Kind { kA, kB, kOne, kTwo, kPlus, kPlusLit, kMinus, kZ, kC, kDpad, kStick, kSwing, kThrust, kNcShake, kNcTwist, kKinds };
struct Pic {
  uint64_t hash;
  uint32_t size;
  const char* name;
};
constexpr Pic kPic[kKinds] = {
    {0xF11F33331BAF76BFull, 32, "A"},         {0x3F256F7C825CC525ull, 32, "B"},        {0x4A1523B42AB05A84ull, 32, "1"},
    {0xD2418E9A01611671ull, 32, "2"},         {0x86A3C70AD92DED83ull, 32, "plus"},     {0xC7F75C6FAEC71119ull, 32, "plus_lit"},
    {0x933429338C6E3B72ull, 32, "minus"},     {0x9E58245DDA14BFEDull, 32, "z"},        {0xA36A17147BF11082ull, 32, "c"},
    {0xAA20944FACD38939ull, 32, "dpad"},      {0x8ED09B09BC74168Full, 32, "stick"},    {0xB1071F147EA004E6ull, 64, "swing"},
    {0xEB78305A963C7C46ull, 64, "thrust"},    {0x71D2BBA6BBEBC6D6ull, 64, "nc_shake"}, {0xF1C5F5D6AAD52CB8ull, 64, "nc_twist"},
};
struct Box {
  float x0, y0, x1, y1;
};

constexpr int kScale = int(kIconScale);

// ---- drawing: signed distances in canvas pixels (negative inside), 1-pixel antialiasing ----------
struct Rgb {
  float r, g, b;
};
constexpr Rgb kSilverTop{0.93f, 0.94f, 0.97f}, kSilverBottom{0.64f, 0.66f, 0.73f}, kEdge{0.33f, 0.35f, 0.42f},
    kLip{0.24f, 0.25f, 0.31f}, kLabel{0.15f, 0.16f, 0.21f}, kOrange{0.97f, 0.48f, 0.02f}, kDark{0.12f, 0.12f, 0.15f},
    kGreen{0.42f, 0.78f, 0.27f}, kRed{0.90f, 0.27f, 0.23f}, kBlue{0.25f, 0.56f, 0.90f}, kWhite{0.96f, 0.96f, 0.98f},
    kPanel{0.05f, 0.06f, 0.09f}, kPanelEdge{0.36f, 0.60f, 0.92f};

struct Canvas {
  int w = 0, h = 0;
  std::vector<float> c;  // premultiplied r, g, b, a
  Canvas(int w_, int h_) : w(w_), h(h_), c(size_t(w_) * h_ * 4, 0.0f) {}
  void over(int x, int y, Rgb col, float a) {
    if (a <= 0.0f || x < 0 || y < 0 || x >= w || y >= h) return;
    float* p = &c[(size_t(y) * w + x) * 4];
    const float k = 1.0f - a;
    p[0] = col.r * a + p[0] * k;
    p[1] = col.g * a + p[1] * k;
    p[2] = col.b * a + p[2] * k;
    p[3] = a + p[3] * k;
  }
};

// Unit space: the picture's own pixels (0..32 for a 32 x 32 icon); a context maps it to the canvas.
struct Ctx {
  Canvas& cv;
  float ox = 0, oy = 0, s = kScale;  // canvas = o + unit * s
  float X(float u) const { return ox + u * s; }
  float Y(float u) const { return oy + u * s; }
};

float sd_round_rect(float px, float py, float x0, float y0, float x1, float y1, float r) {
  const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, hw = (x1 - x0) * 0.5f, hh = (y1 - y0) * 0.5f;
  r = std::min(r, std::min(hw, hh));
  const float qx = std::fabs(px - cx) - (hw - r), qy = std::fabs(py - cy) - (hh - r);
  const float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
  return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - r;
}
float sd_circle(float px, float py, float cx, float cy, float r) { return std::hypot(px - cx, py - cy) - r; }
// Convex polygon (vertices clockwise in screen space, y down): the largest distance outside an edge.
float sd_convex(float px, float py, const float* xy, int n) {
  float d = -1e9f;
  for (int i = 0; i < n; ++i) {
    const float ax = xy[2 * i], ay = xy[2 * i + 1], bx = xy[2 * ((i + 1) % n)], by = xy[2 * ((i + 1) % n) + 1];
    const float ex = bx - ax, ey = by - ay, len = std::max(1e-6f, std::hypot(ex, ey));
    d = std::max(d, ((px - ax) * ey - (py - ay) * ex) / len);  // > 0 to the right of the edge = outside
  }
  return d;
}

// Fills the shape sd(x, y) (canvas pixels) with col(y) over its unit-space box [x0, x1] x [y0, y1].
template <class Sd, class Col>
void fill(Ctx& k, float x0, float y0, float x1, float y1, Sd sd, Col col) {
  const int ix0 = std::max(0, int(std::floor(k.X(x0))) - 2), ix1 = std::min(k.cv.w - 1, int(std::ceil(k.X(x1))) + 2);
  const int iy0 = std::max(0, int(std::floor(k.Y(y0))) - 2), iy1 = std::min(k.cv.h - 1, int(std::ceil(k.Y(y1))) + 2);
  for (int y = iy0; y <= iy1; ++y)
    for (int x = ix0; x <= ix1; ++x) {
      const float d = sd(x + 0.5f, y + 0.5f);
      const float a = std::clamp(0.5f - d, 0.0f, 1.0f);
      if (a > 0.0f) k.cv.over(x, y, col(float(y)), a);
    }
}
auto solid(Rgb c) {
  return [c](float) { return c; };
}
auto gradient(const Ctx& k, float y0, float y1, Rgb top, Rgb bottom) {
  const float a = k.Y(y0), b = k.Y(y1);
  return [=](float y) {
    const float t = std::clamp((y - a) / std::max(1.0f, b - a), 0.0f, 1.0f);
    return Rgb{top.r + (bottom.r - top.r) * t, top.g + (bottom.g - top.g) * t, top.b + (bottom.b - top.b) * t};
  };
}
void round_rect(Ctx& k, float x0, float y0, float x1, float y1, float r, Rgb top, Rgb bottom) {
  const float X0 = k.X(x0), Y0 = k.Y(y0), X1 = k.X(x1), Y1 = k.Y(y1), R = r * k.s;
  fill(k, x0, y0, x1, y1, [=](float x, float y) { return sd_round_rect(x, y, X0, Y0, X1, Y1, R); },
       gradient(k, y0, y1, top, bottom));
}
void circle(Ctx& k, float cx, float cy, float r, Rgb top, Rgb bottom) {
  const float X = k.X(cx), Y = k.Y(cy), R = r * k.s;
  fill(k, cx - r, cy - r, cx + r, cy + r, [=](float x, float y) { return sd_circle(x, y, X, Y, R); },
       gradient(k, cy - r, cy + r, top, bottom));
}
void polygon(Ctx& k, std::initializer_list<float> pts, Rgb col) {
  std::vector<float> xy(pts);
  float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
  for (size_t i = 0; i < xy.size(); i += 2) {
    x0 = std::min(x0, xy[i]);
    x1 = std::max(x1, xy[i]);
    y0 = std::min(y0, xy[i + 1]);
    y1 = std::max(y1, xy[i + 1]);
    xy[i] = k.X(xy[i]);
    xy[i + 1] = k.Y(xy[i + 1]);
  }
  const int n = int(xy.size() / 2);
  float area = 0;  // sd_convex wants the vertices clockwise on screen: turn the other winding round
  for (int i = 0; i < n; ++i)
    area += xy[2 * i] * xy[2 * ((i + 1) % n) + 1] - xy[2 * ((i + 1) % n)] * xy[2 * i + 1];
  if (area < 0)
    for (int i = 0, j = n - 1; i < j; ++i, --j) {
      std::swap(xy[2 * i], xy[2 * j]);
      std::swap(xy[2 * i + 1], xy[2 * j + 1]);
    }
  fill(k, x0, y0, x1, y1, [&](float x, float y) { return sd_convex(x, y, xy.data(), n); }, solid(col));
}

// Text: Windows' Bahnschrift SemiBold (Segoe UI Semibold where it is missing), grey antialiasing, as large
// as fits the unit-space box, its inked pixels centred there.
void text(Ctx& k, const wchar_t* s, float x0, float y0, float x1, float y1, Rgb col, bool bold = true) {
  const int bw = std::max(4, int(k.X(x1) - k.X(x0))), bh = std::max(4, int(k.Y(y1) - k.Y(y0)));
  const int cw = bw * 2, ch = bh * 2;  // room for the glyphs' side bearings
  HDC dc = CreateCompatibleDC(nullptr);
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof bi.bmiHeader;
  bi.bmiHeader.biWidth = cw;
  bi.bmiHeader.biHeight = -ch;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!bmp || !bits) {
    DeleteDC(dc);
    return;
  }
  HGDIOBJ old_bmp = SelectObject(dc, bmp);
  SetBkMode(dc, TRANSPARENT);
  SetTextColor(dc, RGB(255, 255, 255));
  const uint32_t* px = static_cast<const uint32_t*>(bits);
  int mx0 = 0, my0 = 0, mx1 = -1, my1 = -1;
  for (int size = bh; size >= 4; size = size * 9 / 10) {  // shrink until the ink fits the box
    HFONT font = CreateFontW(-size, 0, 0, 0, bold ? FW_SEMIBOLD : FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Bahnschrift");
    HGDIOBJ old_font = SelectObject(dc, font);
    std::memset(bits, 0, size_t(cw) * ch * 4);
    TextOutW(dc, bw / 2, bh / 2, s, int(wcslen(s)));
    GdiFlush();
    SelectObject(dc, old_font);
    DeleteObject(font);
    mx0 = cw, my0 = ch, mx1 = -1, my1 = -1;
    for (int y = 0; y < ch; ++y)
      for (int x = 0; x < cw; ++x)
        if ((px[size_t(y) * cw + x] >> 8) & 0xFF) {
          mx0 = std::min(mx0, x);
          mx1 = std::max(mx1, x);
          my0 = std::min(my0, y);
          my1 = std::max(my1, y);
        }
    if (mx1 < 0) break;
    if (mx1 - mx0 + 1 <= bw && my1 - my0 + 1 <= bh) break;
  }
  if (mx1 >= 0) {
    const int dx = int(std::lround(k.X(x0) + (bw - (mx1 - mx0 + 1)) * 0.5f)) - mx0;
    const int dy = int(std::lround(k.Y(y0) + (bh - (my1 - my0 + 1)) * 0.5f)) - my0;
    for (int y = my0; y <= my1; ++y)
      for (int x = mx0; x <= mx1; ++x) {
        const float a = float((px[size_t(y) * cw + x] >> 8) & 0xFF) / 255.0f;
        k.cv.over(x + dx, y + dy, col, a);
      }
  }
  SelectObject(dc, old_bmp);
  DeleteObject(bmp);
  DeleteDC(dc);
}

// ---- the icons, in the pictures' own pixels ---------------------------------------------------------------
struct Style {
  bool menu = false;  // flat blue icons instead of silver ones
};
constexpr Rgb kMenuBlue{0.04f, 0.22f, 0.58f}, kCyan{0.16f, 0.66f, 0.96f};

// A keyboard key filling the box.
void keycap(Ctx& k, Box b, const wchar_t* label, Style st, bool lit = false) {
  const float h = b.y1 - b.y0, r = h * 0.2f, t = std::max(0.6f, h * 0.05f);
  if (st.menu) {
    round_rect(k, b.x0, b.y0, b.x1, b.y1, r, kMenuBlue, kMenuBlue);
    text(k, label, b.x0 + h * 0.12f, b.y0 + h * 0.24f, b.x1 - h * 0.12f, b.y1 - h * 0.24f, kWhite);
    return;
  }
  round_rect(k, b.x0, b.y0, b.x1, b.y1, r, kEdge, kLip);
  round_rect(k, b.x0 + t, b.y0 + t, b.x1 - t, b.y1 - t * 2.6f, r * 0.8f, lit ? kOrange : kSilverTop, lit ? kOrange : kSilverBottom);
  const float fy0 = b.y0 + t, fy1 = b.y1 - t * 2.6f, pad = (fy1 - fy0) * 0.2f;
  text(k, label, b.x0 + t + pad * 0.6f, fy0 + pad, b.x1 - t - pad * 0.6f, fy1 - pad, kLabel);
}

Box fit(Box b, float aspect) {  // the largest box of w / h = aspect in the middle of b
  const float w = b.x1 - b.x0, h = b.y1 - b.y0, nw = std::min(w, h * aspect), nh = nw / aspect;
  const float cx = (b.x0 + b.x1) * 0.5f, cy = (b.y0 + b.y1) * 0.5f;
  return {cx - nw * 0.5f, cy - nh * 0.5f, cx + nw * 0.5f, cy + nh * 0.5f};
}

// A mouse with one button marked: 0 left, 1 right, 2 the wheel, -1 none.
void mouse(Ctx& k, Box box, int button, Style st) {
  box = fit(box, 0.68f);
  const float u = (box.y1 - box.y0) / 28.0f, x0 = box.x0, y0 = box.y0, x1 = box.x1, y1 = box.y1;
  const float mid = (x0 + x1) * 0.5f, split = y0 + 12.0f * u, r = (x1 - x0) * 0.5f, e = 1.3f * u;
  const Rgb line = st.menu ? kMenuBlue : kEdge, mark = st.menu ? kMenuBlue : kCyan;
  round_rect(k, x0, y0, x1, y1, r, line, st.menu ? kMenuBlue : kLip);
  round_rect(k, x0 + e, y0 + e, x1 - e, y1 - e, r - e, st.menu ? kWhite : kSilverTop, st.menu ? kWhite : kSilverBottom);
  if (button == 0 || button == 1) {
    const float X0 = k.X(x0 + e), Y0 = k.Y(y0 + e), X1 = k.X(x1 - e), Y1 = k.Y(y1 - e), R = (r - e) * k.s;
    const float M = k.X(mid), S = k.Y(split);
    fill(k, x0, y0, x1, split, [=](float x, float y) {
      const float body = sd_round_rect(x, y, X0, Y0, X1, Y1, R), side = button ? M - x : x - M;
      return std::max(std::max(body, side), y - S);
    }, solid(mark));
  }
  const float g = 0.55f * u;
  round_rect(k, mid - g, y0 + e, mid + g, split, 0.2f * u, line, line);
  round_rect(k, x0 + e, split - g, x1 - e, split + g, 0.2f * u, line, line);
  round_rect(k, mid - 1.6f * u, y0 + 3.6f * u, mid + 1.6f * u, y0 + 9.0f * u, 1.5f * u, button == 2 ? mark : line, line);
}

void arrow(Ctx& k, float cx, float cy, int dir, float s, Rgb col) {  // 1 left, 2 right, 3 up, 4 down; tip at (cx, cy)
  switch (dir) {
    case 1: polygon(k, {cx + s, cy - s, cx + s, cy + s, cx, cy}, col); break;
    case 2: polygon(k, {cx - s, cy + s, cx - s, cy - s, cx, cy}, col); break;
    case 3: polygon(k, {cx + s, cy + s, cx - s, cy + s, cx, cy}, col); break;
    case 4: polygon(k, {cx - s, cy - s, cx + s, cy - s, cx, cy}, col); break;
    default: break;
  }
}

// A thumbstick from above, its name on the cap.
void stick(Ctx& k, float cx, float cy, float r, const wchar_t* label, Style st) {
  if (st.menu) {
    circle(k, cx, cy, r, kMenuBlue, kMenuBlue);
    text(k, label, cx - r * 0.6f, cy - r * 0.45f, cx + r * 0.6f, cy + r * 0.45f, kWhite);
    return;
  }
  circle(k, cx, cy, r, kEdge, kLip);
  circle(k, cx, cy, r * 0.90f, Rgb{0.22f, 0.23f, 0.28f}, kDark);
  circle(k, cx, cy, r * 0.74f, kSilverTop, kSilverBottom);
  text(k, label, cx - r * 0.48f, cy - r * 0.36f, cx + r * 0.48f, cy + r * 0.36f, kLabel);
}

// The controller's D-pad; lit: bits 1 left, 2 right, 4 up, 8 down.
void dpad(Ctx& k, Box b, int lit, Style st) {
  b = fit(b, 1.0f);
  const float u = (b.x1 - b.x0) / 32.0f, cx = (b.x0 + b.x1) * 0.5f, cy = (b.y0 + b.y1) * 0.5f;
  const float a = 5.4f * u, h = 15.6f * u, t = 1.3f * u;
  const Rgb rim = st.menu ? kMenuBlue : kEdge, top = st.menu ? kWhite : kSilverTop, bot = st.menu ? kWhite : kSilverBottom;
  round_rect(k, cx - a, cy - h, cx + a, cy + h, 2 * u, rim, rim);
  round_rect(k, cx - h, cy - a, cx + h, cy + a, 2 * u, rim, rim);
  round_rect(k, cx - a + t, cy - h + t, cx + a - t, cy + h - t, 1.2f * u, top, bot);
  round_rect(k, cx - h + t, cy - a + t, cx + h - t, cy + a - t, 1.2f * u, top, bot);
  const Rgb m = st.menu ? kMenuBlue : kCyan;
  if (lit & 1) round_rect(k, cx - h + t, cy - a + t, cx - a + t, cy + a - t, 1.2f * u, m, m);
  if (lit & 2) round_rect(k, cx + a - t, cy - a + t, cx + h - t, cy + a - t, 1.2f * u, m, m);
  if (lit & 4) round_rect(k, cx - a + t, cy - h + t, cx + a - t, cy - a + t, 1.2f * u, m, m);
  if (lit & 8) round_rect(k, cx - a + t, cy + a - t, cx + a - t, cy + h - t, 1.2f * u, m, m);
}

// A controller button filling the box, by its PadButton bit.
void pad_button(Ctx& k, Box b, uint32_t bit, bool ps, Style st) {
  using namespace wrc::input;
  const float cx = (b.x0 + b.x1) * 0.5f, cy = (b.y0 + b.y1) * 0.5f, r = std::min(b.x1 - b.x0, b.y1 - b.y0) * 0.5f;
  if (bit & (kPadUp | kPadDown | kPadLeft | kPadRight)) {
    dpad(k, b, (bit & kPadLeft ? 1 : 0) | (bit & kPadRight ? 2 : 0) | (bit & kPadUp ? 4 : 0) | (bit & kPadDown ? 8 : 0), st);
    return;
  }
  if (bit & (kPadLS | kPadRS)) {
    stick(k, cx, cy, r, bit == kPadLS ? (ps ? L"L3" : L"LS") : (ps ? L"R3" : L"RS"), st);
    return;
  }
  if (bit & (kPadA | kPadB | kPadX | kPadY)) {
    static const Rgb xb[4] = {kGreen, kRed, kBlue, {0.95f, 0.76f, 0.15f}};
    static const Rgb pc[4] = {{0.55f, 0.70f, 0.95f}, {0.95f, 0.42f, 0.42f}, {0.90f, 0.55f, 0.80f}, {0.35f, 0.85f, 0.70f}};
    const int i = bit == kPadA ? 0 : bit == kPadB ? 1 : bit == kPadX ? 2 : 3;
    if (st.menu) circle(k, cx, cy, r, kMenuBlue, kMenuBlue);
    else {
      circle(k, cx, cy, r, kSilverTop, kSilverBottom);
      circle(k, cx, cy, r * 0.86f, Rgb{0.20f, 0.20f, 0.24f}, kDark);
    }
    const Rgb col = st.menu ? kWhite : ps ? pc[i] : xb[i];
    if (!ps) {
      static const wchar_t* const letter[4] = {L"A", L"B", L"X", L"Y"};
      text(k, letter[i], cx - r * 0.5f, cy - r * 0.54f, cx + r * 0.5f, cy + r * 0.54f, col);
      return;
    }
    const float s = r * 0.44f, w = r * 0.075f, X = k.X(cx), Y = k.Y(cy), S = s * k.s, W = w * k.s;
    auto seg = [](float x, float y, float ax, float ay, float bx, float by) {
      const float ex = bx - ax, ey = by - ay, t = std::clamp(((x - ax) * ex + (y - ay) * ey) / (ex * ex + ey * ey), 0.0f, 1.0f);
      return std::hypot(x - ax - ex * t, y - ay - ey * t);
    };
    fill(k, cx - r, cy - r, cx + r, cy + r, [=](float x, float y) {
      const float px = x - X, py = y - Y;
      switch (i) {
        case 0: return std::min(seg(px, py, -S, -S, S, S), seg(px, py, -S, S, S, -S)) - W;
        case 1: return std::fabs(std::hypot(px, py) - S * 1.1f) - W;
        case 2: return std::fabs(std::max(std::fabs(px), std::fabs(py)) - S * 0.95f) - W;
        default: {
          const float h = S * 1.15f, lx = S * 1.15f;
          return std::min({seg(px, py, 0, -h, lx, h * 0.72f), seg(px, py, lx, h * 0.72f, -lx, h * 0.72f), seg(px, py, -lx, h * 0.72f, 0, -h)}) - W;
        }
      }
    }, solid(col));
    return;
  }
  if (bit & (kPadStart | kPadBack)) {
    const Rgb ink = st.menu ? kWhite : kLabel;
    circle(k, cx, cy, r, st.menu ? kMenuBlue : kEdge, st.menu ? kMenuBlue : kLip);
    if (!st.menu) circle(k, cx, cy, r * 0.88f, kSilverTop, kSilverBottom);
    if (bit == kPadStart) {
      for (int i = -1; i <= 1; ++i)
        round_rect(k, cx - r * 0.45f, cy + i * r * 0.32f - r * 0.08f, cx + r * 0.45f, cy + i * r * 0.32f + r * 0.08f, r * 0.07f, ink, ink);
    } else if (ps) {  // Create / Share: three rays
      const float X = k.X(cx), Y = k.Y(cy), R = r * k.s;
      fill(k, cx - r, cy - r, cx + r, cy + r, [=](float x, float y) {
        float d = 1e9f;
        for (int i = -1; i <= 1; ++i) {
          const float ax = float(i) * 0.6f, dx = std::sin(ax), dy = -std::cos(ax), px = x - X, py = y - Y - R * 0.45f;
          const float t = std::clamp(px * dx + py * dy, R * 0.35f, R * 0.95f);
          d = std::min(d, std::hypot(px - dx * t, py - dy * t));
        }
        return d - R * 0.08f;
      }, solid(ink));
    } else {  // View: two windows
      auto frame = [&](float x0, float y0, float x1, float y1) {
        const float X0 = k.X(x0), Y0 = k.Y(y0), X1 = k.X(x1), Y1 = k.Y(y1), T = r * 0.07f * k.s;
        fill(k, x0, y0, x1, y1, [=](float x, float y) { return std::fabs(sd_round_rect(x, y, X0, Y0, X1, Y1, T)) - T; }, solid(ink));
      };
      frame(cx - r * 0.5f, cy - r * 0.42f, cx + r * 0.2f, cy + r * 0.15f);
      frame(cx - r * 0.2f, cy - r * 0.15f, cx + r * 0.5f, cy + r * 0.42f);
    }
    return;
  }
  // shoulders and triggers: a wide key with its name
  const std::string n = pad_name(bit, ps);
  const std::wstring w(n.begin(), n.end());
  const bool trig = bit & (kPadLT | kPadRT);
  Box c = fit(b, trig ? 1.12f : 1.5f);
  const float h = c.y1 - c.y0, e = h * 0.06f, rr = h * (trig ? 0.36f : 0.28f);
  round_rect(k, c.x0, c.y0, c.x1, c.y1, rr, st.menu ? kMenuBlue : kEdge, st.menu ? kMenuBlue : kLip);
  if (!st.menu) round_rect(k, c.x0 + e, c.y0 + e, c.x1 - e, c.y1 - e * 1.6f, rr - e, kSilverTop, kSilverBottom);
  text(k, w.c_str(), c.x0 + h * 0.2f, c.y0 + h * 0.26f, c.x1 - h * 0.2f, c.y1 - h * 0.26f, st.menu ? kWhite : kLabel);
}

// The label of a key small enough for a prompt.
std::wstring short_key(uint32_t code) {
  std::string n = wrc::input::key_name(code);
  if (n == "Backspace") n = "Bksp";
  else if (n == "Delete") n = "Del";
  else if (n == "Insert") n = "Ins";
  else if (n == "PageUp") n = "PgUp";
  else if (n == "PageDown") n = "PgDn";
  else if (n == "CapsLock") n = "Caps";
  else if (n == "Mouse4" || n == "Mouse5") n = n == "Mouse4" ? "M4" : "M5";
  if (n == "LeftArrow") return L"\u2190";
  if (n == "RightArrow") return L"\u2192";
  if (n == "UpArrow") return L"\u2191";
  if (n == "DownArrow") return L"\u2193";
  return std::wstring(n.begin(), n.end());
}

void key_icon(Ctx& k, Box b, uint32_t c, bool lit = false) {
  if (c >= wrc::input::kMouseBase && c <= wrc::input::kMouseBase + 2) return mouse(k, b, int(c - wrc::input::kMouseBase), Style{});
  const std::wstring w = short_key(c);
  keycap(k, fit(b, w.size() <= 1 ? 1.0f : std::min(1.7f, 0.75f + 0.2f * float(w.size()))), w.c_str(), Style{}, lit);
}
// What an action is bound to on a device, drawn into the box; false: nothing.
bool action_icon(Ctx& k, Box b, int action, int dev, bool lit = false) {
  const wrc::input::Binding& bd = wrc::input::binding(action);
  const uint32_t c = dev == kKeyboard ? (bd.key[0] ? bd.key[0] : bd.key[1]) : (bd.pad[0] ? bd.pad[0] : bd.pad[1]);
  if (!c) return false;
  if (dev == kKeyboard) key_icon(k, b, c, lit);
  else pad_button(k, b, c, dev == kPlayStation, Style{});
  return true;
}

// Four keys as they lie on the keyboard: up, left, down, right.
void four_keys(Ctx& k, const uint32_t (&c)[4]) {
  const float s = 10.4f, x = 16.0f, y = 10.0f;
  auto cap = [&](float cx, float cy, uint32_t code) { key_icon(k, {cx - s / 2, cy - s / 2, cx + s / 2, cy + s / 2}, code); };
  cap(x, y, c[0]);
  cap(x - s, y + s + 0.3f, c[1]);
  cap(x, y + s + 0.3f, c[2]);
  cap(x + s, y + s + 0.3f, c[3]);
}

void draw(Ctx& k, int kind, int dev, bool play) {
  using namespace wrc::input;
  const bool kb = dev == kKeyboard, ps = dev == kPlayStation;
  const Box b{0.75f, 0.75f, 31.25f, 31.25f};
  if (!play && (kind == kA || kind == kB || kind == kMinus)) {  // the menus' own inputs (input.cpp)
    if (!kb) pad_button(k, b, kind == kA ? kPadA : kind == kB ? kPadB : kPadX, ps, Style{});
    else key_icon(k, b, kind == kA ? kMouseBase : kind == kB ? kMenuBackKey : kMenuMinusKey);
    return;
  }
  switch (kind) {
    case kA: action_icon(k, b, kActJump, dev); break;
    case kB: action_icon(k, b, kActShoot, dev); break;
    case kOne: action_icon(k, b, kActScore, dev); break;
    case kTwo: action_icon(k, b, kActPause, dev); break;
    case kPlus: action_icon(k, b, kActAse, dev); break;
    case kPlusLit: action_icon(k, b, kActAse, dev, true); break;
    case kMinus: action_icon(k, b, kActReload, dev); break;
    case kZ: action_icon(k, b, kActLock, dev); break;
    case kC: action_icon(k, b, kActCrouch, dev); break;
    case kDpad:
      if (kb) four_keys(k, {VK_UP, VK_LEFT, VK_DOWN, VK_RIGHT});
      else dpad(k, b, 0, Style{});
      break;
    case kStick:
      if (kb) four_keys(k, {binding(kActForward).key[0], binding(kActLeft).key[0], binding(kActBackward).key[0], binding(kActRight).key[0]});
      else stick(k, 16, 16, 15.2f, ps ? L"L" : L"LS", Style{});
      break;
    default: {  // the motions: the remote's are melee, the Nunchuk's a grenade (input.cpp shakes them)
      action_icon(k, {10, 10, 54, 54}, kind == kSwing || kind == kThrust ? kActMelee : kActGrenade, dev);
      break;
    }
  }
}

Icon render(int kind, int dev, bool play) {
  const int size = int(kPic[kind].size) * kScale;
  Canvas cv(size, size);
  Ctx k{cv};
  draw(k, kind, dev, play);
  Icon ic;
  ic.w = ic.h = uint32_t(size);
  ic.px.resize(size_t(size) * size);
  for (size_t i = 0; i < ic.px.size(); ++i) {
    const float* p = &cv.c[i * 4];
    const float a = p[3], d = a > 0.0f ? 1.0f / a : 0.0f;
    auto q = [](float v) { return uint32_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
    ic.px[i] = q(p[0] * d) | q(p[1] * d) << 8 | q(p[2] * d) << 16 | q(a) << 24;
  }
  return ic;
}

std::mutex g_mutex;
std::map<int, Icon> g_icons;
std::atomic<int (*)()> g_device{nullptr};
std::atomic<bool (*)()> g_gameplay{nullptr};
const char* const kDeviceName[kDevices] = {"keyboard", "xbox", "playstation"};

constexpr int kFlip = 100;
int env_device() {
  static const int d = [] {
    const char* e = std::getenv("WRC_PROMPTS_DEVICE");
    if (!e) return -1;
    for (int i = 0; i < kDevices; ++i)
      if (!_stricmp(e, kDeviceName[i])) return i;
    if (!_stricmp(e, "flip")) return kFlip;  // test aid: every set by turns, 5 s each
    return -1;
  }();
  return d;
}
}  // namespace

bool on() {
  static const bool v = [] {
    const char* e = std::getenv("WRC_PROMPTS");
    const bool o = e && *e == '1';
    if (o)
      log_write(LogLevel::Info, "prompts: button pictures for %s",
                env_device() == kFlip ? "every device by turns (5 s each)" : env_device() >= 0 ? kDeviceName[env_device()] : "the last device used");
    return o;
  }();
  return v;
}

int kind_of(uint64_t hash, uint32_t fmt, uint32_t w, uint32_t h, uint32_t levels) {
  if (levels != 1 || fmt != 0xE || w != h || (w != 32 && w != 64)) return -1;
  for (int k = 0; k < kKinds; ++k)
    if (kPic[k].hash == hash && kPic[k].size == w) return k;
  return -1;
}
int kinds() { return kKinds; }

int device() {
  const int e = env_device();
  if (e == kFlip) return int(GetTickCount64() / 5000 % kDevices);
  if (e >= 0) return e;
  if (auto fn = g_device.load(std::memory_order_relaxed)) return std::clamp(fn(), 0, kDevices - 1);
  return kKeyboard;
}
bool gameplay() {
  const auto fn = g_gameplay.load(std::memory_order_relaxed);
  return fn && fn();
}
void set_sources(int (*device)(), bool (*gameplay)()) {
  g_device.store(device);
  g_gameplay.store(gameplay);
}

const char* kind_name(int kind) { return kind >= 0 && kind < kKinds ? kPic[kind].name : "?"; }
const char* device_name(int dev) { return dev >= 0 && dev < kDevices ? kDeviceName[dev] : "?"; }

const Icon& icon(int kind, int dev, bool play) {
  std::lock_guard<std::mutex> lk(g_mutex);
  const int key = (kind * kDevices + dev) * 2 + play;
  const auto it = g_icons.find(key);
  if (it != g_icons.end()) return it->second;
  return g_icons[key] = render(kind, dev, play);
}

int selftest(const char* dir) {
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  int bad = 0;
  for (int dev = 0; dev < kDevices; ++dev) {
    // one sheet per device: menus on top, gameplay below, over a dark ground
    constexpr uint32_t kCell = 264;
    const uint32_t W = kCell * kKinds, H = kCell * 2;
    std::vector<uint32_t> out(size_t(W) * H, 0xFF3A3230u);
    for (int kind = 0; kind < kKinds; ++kind)
      for (int play = 0; play < 2; ++play) {
        const Icon& ic = icon(kind, dev, play != 0);
        const uint32_t step = ic.w / 256;
        size_t ink = 0, edge = 0;
        for (uint32_t y = 0; y < ic.h; ++y)
          for (uint32_t x = 0; x < ic.w; ++x) {
            const uint32_t s = ic.px[size_t(y) * ic.w + x], a = s >> 24;
            ink += a > 128;
            edge += a && (!x || !y || x == ic.w - 1 || y == ic.h - 1);
            if (x % step || y % step) continue;
            uint32_t& d = out[size_t(play * kCell + 4 + y / step) * W + kind * kCell + 4 + x / step];
            uint32_t o = 0xFF000000u;
            for (int c = 0; c < 24; c += 8) o |= ((s >> c & 0xFF) * a + (d >> c & 0xFF) * (255 - a)) / 255 << c;
            d = o;
          }
        if (ink < ic.px.size() / 12 || edge) {
          ++bad;
          log_write(LogLevel::Error, "prompts: %s for the %s: %zu inked pixels, %zu at the edge", kind_name(kind), device_name(dev), ink, edge);
        }
      }
    bad += !write_png_rgba((std::string(dir) + "/prompts_" + kDeviceName[dev] + ".png").c_str(), W, H, out.data());
  }
  log_write(bad ? LogLevel::Error : LogLevel::Info, "prompts self-test: %s -> %s", bad ? "FAIL" : "PASS", dir);
  return bad ? 1 : 0;
}

}  // namespace wrc::gpu::prompts
