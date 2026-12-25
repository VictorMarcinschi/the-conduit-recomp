// The controls overlay: see controls_overlay.h.
#include "input/controls_overlay.h"

#include <windows.h>
#include <wincodec.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <filesystem>

#include "core/log.h"
#include "core/png.h"
#include "input/bindings.h"
#include "input/input.h"
#include "input/pads.h"

#pragma comment(lib, "windowscodecs.lib")

namespace wrc::input {
namespace {
std::atomic<bool> g_visible{false};
std::atomic<uint64_t> g_gen{0};
ControlsImage g_img[kDevices];  // per page, so switching devices does not rebuild each time
std::atomic<int (*)()> g_probe{nullptr};  // input::last_device, set by input_init (gxreplay has none)
int device() {
  int (*p)() = g_probe.load();
  return p ? p() : kDeviceKeyboard;
}

const char* const kPageName[kDevices] = {"keyboard", "xbox", "playstation"};
struct Row {
  std::string action, key;
};
// The rows come from the bindings (input/bindings.h), so the page always shows what is really bound.
std::string inputs_of(int a, int page, bool menu = false) {
  const Binding& b = menu ? menu_binding(a) : binding(a);
  std::string r;
  for (int i = 0; i < 2; ++i) {
    std::string n = page == kDeviceKeyboard ? key_name(b.key[i]) : pad_name(b.pad[i], page - 1);
    if (n == "Mouse1") n = "Left mouse";
    else if (n == "Mouse2") n = "Right mouse";
    else if (n == "Mouse3") n = "Middle mouse";
    else if (n.size() > 5 && n.compare(n.size() - 5, 5, "Arrow") == 0) n = n.substr(0, n.size() - 5) + " arrow";
    else if (page != kDeviceKeyboard && (b.pad[i] & (kPadUp | kPadDown | kPadLeft | kPadRight))) n = "D-pad " + n;
    else if (page != kDeviceKeyboard && (b.pad[i] & (kPadLS | kPadRS))) n += " (click stick)";
    if (n.empty()) continue;
    r += (r.empty() ? "" : ", ") + n;
  }
  return r.empty() ? "not bound" : r;
}
std::string walk_keys() {
  return key_name(binding(kActForward).key[0]) + " " + key_name(binding(kActLeft).key[0]) + " " +
         key_name(binding(kActBackward).key[0]) + " " + key_name(binding(kActRight).key[0]);
}
std::vector<Row> playing_rows(int page) {
  std::vector<Row> r;
  const bool kb = page == kDeviceKeyboard;
  r.push_back({"Move", kb ? walk_keys() : "Left stick"});
  r.push_back({"Aim, look around", kb ? "Mouse" : "Right stick"});
  for (int a = kActShoot; a < kActions; ++a)
    if (a != kActUse || kb || binding(a).pad[0]) r.push_back({action_info(a).label, inputs_of(a, page)});
  return r;
}
std::vector<Row> menu_rows(int page) {
  if (page == kDeviceKeyboard)
    return {{"Point", "Mouse"}, {"Select", "Left mouse, Enter, Space"}, {"Back", "Esc, Right mouse"}, {"Delete a letter", "Backspace"}, {"Turn rings, scroll", "Arrow keys"},
            {"View player stats", inputs_of(kActLock, page, true)}};
  const int style = page == kDevicePlayStation;
  return {{"Point", "Right stick"}, {"Select", pad_name(kPadA, style)}, {"Back", pad_name(kPadB, style)}, {"Delete a letter", pad_name(kPadX, style)}, {"Turn rings, scroll", "D-pad"},
          {"View player stats", inputs_of(kActLock, page, true)}};
}
std::vector<Row> pc_rows(int page) {
  std::vector<Row> r;
  if (page != kDeviceKeyboard) r.push_back({"Show / hide this help", pad_name(kPadLS, page == kDevicePlayStation) + " (click stick), F1"});
  else r = {{"Show / hide this help", "F1"}, {"Release / capture the mouse", "F2"}};
  r.push_back({"Fullscreen", "F11, Alt+Enter"});
  r.push_back({"Ray-traced occlusion on / off *", "F6"});
  r.push_back({"Bounce light, shadows, reflections *", "F7, F8, F9"});
  if (page == kDeviceKeyboard) {
    r.push_back({"Capture a frame (bug reports)", "F12"});
    r.push_back({"Quit straight away", "Alt+F4"});
  }
  return r;
}

std::wstring widen(const std::string& str) {
  const char* s = str.c_str();
  const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
  std::wstring w(n > 0 ? size_t(n) : 1, L'\0');
  if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
  w.resize(w.size() - 1);
  return w;
}

HFONT font(int px, bool semibold) {
  return CreateFontW(-px, 0, 0, 0, semibold ? FW_SEMIBOLD : FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                     CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, semibold ? L"Segoe UI Semibold" : L"Segoe UI");
}

SIZE extent(HDC dc, HFONT f, const std::wstring& s) {
  SelectObject(dc, f);
  SIZE sz{};
  GetTextExtentPoint32W(dc, s.c_str(), int(s.size()), &sz);
  return sz;
}

struct Block {
  const char* head;
  std::vector<Row> rows;
  int n;
};

void build(ControlsImage& img, int page, int pic_h) {
  img.page = page;
  img.pic_h = pic_h;
  img.w = img.h = 0;
  img.bgra.clear();
  img.gen = ++g_gen;
  const int pic_w = pic_h * 16 / 9;
  Block left{"Playing", playing_rows(page), 0};
  Block right{"In menus", menu_rows(page), 0};
  right.rows.push_back({"", ""});
  right.rows.push_back({"On this PC", ""});
  for (Row& r : pc_rows(page)) right.rows.push_back(r);
  left.n = int(left.rows.size());
  right.n = int(right.rows.size());
  static const char* const kTitle[kDevices] = {"Controls: keyboard and mouse", "Controls: Xbox controller", "Controls: PlayStation controller"};
  const std::wstring title = widen(kTitle[page]);
  const std::wstring closes = widen(page == kDeviceKeyboard ? "F1 closes" : pad_name(kPadLS, page == kDevicePlayStation) + " closes");
  const std::wstring foot = widen("* if turned on in the settings.   This page follows the device you used last.");
  HDC dc = CreateCompatibleDC(nullptr);
  int th = std::max(12, int(std::lround(pic_h * 0.021)));
  for (int attempt = 0; attempt < 12; ++attempt, th = std::max(10, th * 9 / 10)) {
    HFONT f_title = font(th * 135 / 100, true), f_head = font(th * 105 / 100, true), f_act = font(th, false),
          f_key = font(th, true), f_dim = font(th * 9 / 10, false);
    const int rh = th * 3 / 2, pad = th * 13 / 10, gap_ak = th * 3 / 2, gap_b = th * 3, border = std::max(1, th / 12);
    auto block_w = [&](const Block& b, int& act_w) {
      act_w = extent(dc, f_head, widen(b.head)).cx;
      int key_w = 0;
      for (int i = 0; i < b.n; ++i) {
        act_w = std::max<int>(act_w, extent(dc, f_act, widen(b.rows[i].action)).cx);
        key_w = std::max<int>(key_w, extent(dc, f_key, widen(b.rows[i].key)).cx);
      }
      return act_w + gap_ak + key_w;
    };
    int act_l = 0, act_r = 0;
    const int wl = block_w(left, act_l), wr = block_w(right, act_r);
    const SIZE st = extent(dc, f_title, title), sc = extent(dc, f_dim, closes), sf = extent(dc, f_dim, foot);
    const int inner = std::max({wl + gap_b + wr, int(st.cx + th * 2 + sc.cx), int(sf.cx)});
    const int W = inner + 2 * pad;
    const int title_h = st.cy, head_h = rh;
    const int rows = std::max(left.n, right.n);
    const int H = pad + title_h + th / 2 + border + th * 3 / 4 + head_h + rows * rh + th * 3 / 4 + sf.cy + pad;
    if ((W > pic_w * 96 / 100 || H > pic_h * 94 / 100) && attempt < 11) {
      for (HFONT f : {f_title, f_head, f_act, f_key, f_dim}) DeleteObject(f);
      continue;
    }
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = -H;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bmp && bits) {
      HGDIOBJ old_bmp = SelectObject(dc, bmp);
      auto fill = [&](int x, int y, int w, int h, COLORREF c) {
        RECT r{x, y, x + w, y + h};
        HBRUSH br = CreateSolidBrush(c);
        FillRect(dc, &r, br);
        DeleteObject(br);
      };
      auto text = [&](int x, int y, HFONT f, COLORREF c, const std::wstring& s) {
        SelectObject(dc, f);
        SetTextColor(dc, c);
        TextOutW(dc, x, y, s.c_str(), int(s.size()));
      };
      const COLORREF accent = RGB(70, 140, 185);
      fill(0, 0, W, H, accent);  // border
      fill(border, border, W - 2 * border, H - 2 * border, RGB(12, 14, 18));
      SetBkMode(dc, TRANSPARENT);
      int y = pad;
      text(pad, y, f_title, RGB(240, 240, 240), title);
      text(W - pad - sc.cx, y + (title_h - sc.cy) / 2, f_dim, RGB(130, 136, 144), closes);
      y += title_h + th / 2;
      fill(pad, y, W - 2 * pad, border, accent);
      y += border + th * 3 / 4;
      auto draw_block = [&](const Block& b, int x0, int bw, int act_w) {
        const SIZE sh = extent(dc, f_head, widen(b.head));
        text(x0, y + (head_h - sh.cy) / 2, f_head, RGB(120, 190, 235), widen(b.head));
        for (int i = 0; i < b.n; ++i) {
          const int ry = y + head_h + i * rh;
          if (b.rows[i].key.empty()) {  // a gap, or a second heading
            const std::wstring h2 = widen(b.rows[i].action);
            text(x0, ry + (rh - sh.cy) / 2, f_head, RGB(120, 190, 235), h2);
            continue;
          }
          if (i % 2 == 0) fill(x0 - th / 3, ry, bw + 2 * (th / 3), rh, RGB(20, 24, 30));
          const std::wstring a = widen(b.rows[i].action), k = widen(b.rows[i].key);
          const SIZE sa = extent(dc, f_act, a), sk = extent(dc, f_key, k);
          text(x0, ry + (rh - sa.cy) / 2, f_act, RGB(178, 184, 192), a);
          text(x0 + act_w + gap_ak, ry + (rh - sk.cy) / 2, f_key, RGB(246, 246, 246), k);
        }
      };
      draw_block(left, pad, wl, act_l);
      draw_block(right, W - pad - wr, wr, act_r);
      y += head_h + rows * rh + th * 3 / 4;
      text(pad, y, f_dim, RGB(130, 136, 144), foot);
      GdiFlush();
      img.w = W;
      img.h = H;
      img.bgra.assign(static_cast<const uint32_t*>(bits), static_cast<const uint32_t*>(bits) + size_t(W) * H);
      for (uint32_t& p : img.bgra) p |= 0xFF000000u;  // GDI leaves alpha at 0
      SelectObject(dc, old_bmp);
    }
    if (bmp) DeleteObject(bmp);
    for (HFONT f : {f_title, f_head, f_act, f_key, f_dim}) DeleteObject(f);
    break;
  }
  DeleteDC(dc);
  log_write(LogLevel::Info, "controls overlay: %s page %d x %d for %d lines (text %d px)", kPageName[page], img.w,
            img.h, pic_h, th);
}
}  // namespace

void controls_set_device_probe(int (*probe)()) { g_probe = probe; }

void controls_toggle() {
  const bool v = !g_visible.load();
  g_visible = v;
  log_write(LogLevel::Info, "controls overlay: %s (F1), %s page", v ? "shown" : "hidden",
            kPageName[device()]);
}

bool controls_visible() { return g_visible.load(); }

const ControlsImage& controls_image_page(int page, int pic_h) {
  page = std::clamp(page, 0, kDevices - 1);
  ControlsImage& img = g_img[page];
  if (img.page != page || img.pic_h != pic_h) build(img, page, pic_h);
  return img;
}

const ControlsImage* controls_image(int pic_h) {
  if (!g_visible.load() || pic_h <= 0) return nullptr;
  const ControlsImage& img = controls_image_page(device(), pic_h);
  return img.w > 0 ? &img : nullptr;
}

namespace {
// The self-test's picture: WRC_CONTROLS_BG's image stretched to pw x ph (WIC), else a grey grid.
// Pixels 0xAABBGGRR (the PNG writer's R G B A).
std::vector<uint32_t> test_picture(int pw, int ph) {
  std::vector<uint32_t> img(size_t(pw) * ph);
  bool loaded = false;
  if (const char* bg = std::getenv("WRC_CONTROLS_BG"); bg && *bg) {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory* f = nullptr;
    IWICBitmapDecoder* d = nullptr;
    IWICBitmapFrameDecode* fr = nullptr;
    IWICBitmapScaler* sc = nullptr;
    IWICFormatConverter* cv = nullptr;
    const std::wstring path = widen(bg);
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
        SUCCEEDED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &d)) &&
        SUCCEEDED(d->GetFrame(0, &fr)) && SUCCEEDED(f->CreateBitmapScaler(&sc)) &&
        SUCCEEDED(sc->Initialize(fr, UINT(pw), UINT(ph), WICBitmapInterpolationModeFant)) &&
        SUCCEEDED(f->CreateFormatConverter(&cv)) &&
        SUCCEEDED(cv->Initialize(sc, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                 WICBitmapPaletteTypeCustom)) &&
        SUCCEEDED(cv->CopyPixels(nullptr, UINT(pw) * 4, UINT(img.size() * 4), reinterpret_cast<BYTE*>(img.data())))) {
      loaded = true;
      for (uint32_t& p : img) p |= 0xFF000000u;
    } else {
      log_write(LogLevel::Warn, "controls overlay: WRC_CONTROLS_BG=%s not readable: grey grid instead", bg);
    }
    for (IUnknown* u : {static_cast<IUnknown*>(cv), static_cast<IUnknown*>(sc), static_cast<IUnknown*>(fr),
                        static_cast<IUnknown*>(d), static_cast<IUnknown*>(f)})
      if (u) u->Release();
    if (SUCCEEDED(co)) CoUninitialize();
  }
  if (!loaded) {
    const int cell = std::max(8, ph / 18);
    for (int y = 0; y < ph; ++y)
      for (int x = 0; x < pw; ++x) {
        const uint32_t v = (x / cell + y / cell) % 2 ? 150 : 90;
        img[size_t(y) * pw + x] = 0xFF000000u | v << 16 | v << 8 | v;
      }
  }
  return img;
}
}  // namespace

int selftest_controls(const std::string& dir) {
  std::filesystem::create_directories(dir);
  int fails = 0;
  for (int ph : {1080, 2160})
    for (int page : {0, 1, 2}) {
      const int pw = ph * 16 / 9;
      std::vector<uint32_t> img = test_picture(pw, ph);
      const ControlsImage& c = controls_image_page(page, ph);
      if (c.w <= 0 || c.h <= 0 || c.w > pw || c.h > ph) {
        log_write(LogLevel::Error, "controls overlay: page %d at %d lines: no image or too big (%d x %d)", page, ph, c.w, c.h);
        ++fails;
        continue;
      }
      const int x0 = (pw - c.w) / 2, y0 = (ph - c.h) / 2;
      size_t bright = 0;
      for (int y = 0; y < c.h; ++y)
        for (int x = 0; x < c.w; ++x) {
          const uint32_t p = c.bgra[size_t(y) * c.w + x];  // 0xAARRGGBB -> 0xAABBGGRR, then the presenter's blend
          uint32_t& d = img[size_t(y0 + y) * pw + x0 + x];
          d = controls_blend((p & 0xFF00FF00u) | (p >> 16 & 0xFF) | (p & 0xFF) << 16, d);
          if ((p & 0xFF) > 200 && (p >> 8 & 0xFF) > 200) ++bright;
        }
      const std::string path = dir + "/controls_" + std::string(kPageName[page]) + "_" + std::to_string(ph) + ".png";
      write_png_rgba(path.c_str(), uint32_t(pw), uint32_t(ph), img.data());
      log_write(LogLevel::Info, "controls overlay: %s page at %d lines: %d x %d at (%d, %d), %zu bright text pixels, %u / 255 opaque -> %s",
                kPageName[page], ph, c.w, c.h, x0, y0, bright, kControlsAlpha, path.c_str());
      if (bright < size_t(ph) * 10) ++fails;
    }
  log_write(fails ? LogLevel::Error : LogLevel::Info, "controls overlay self-test: %s", fails ? "FAIL" : "PASS");
  return fails ? 1 : 0;
}

}  // namespace wrc::input
