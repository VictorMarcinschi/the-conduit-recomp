// Presenting what VI scans out: the XFB (YUYV 4:2:2 in guest memory) as RGBA, per retrace.
// Headless screenshots: WRC_SHOTS=frame,frame,... and / or WRC_SHOT_EVERY=N (VI frames) write
// <run folder>/shots/frame_NNNNNN.png. The window (when not headless) shows the latest frame.
// Colour conversion: ITU-R BT.601, limited range (Y 16-235, Cb / Cr 16-240), as the console's
// video encoder expects (YAGCD "XFB": Y0 Cb Y1 Cr per two pixels).
#include "gx/present.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <set>
#include <string>

#include "core/log.h"
#include "core/png.h"
#include "cpu/guest.h"
#include "hw/vi.h"

namespace wrc::gx {
namespace {
std::set<uint64_t> g_shot_frames;
uint64_t g_shot_every = 0;
hw::Scanout g_last;
std::mutex g_frame_mutex;
Frame g_frame;
uint64_t g_frame_serial = 0;
bool g_want_frames = false;  // the window consumes frames
void (*g_scanout_listener)(uint32_t, bool) = nullptr;
void (*g_frame_listener)(const Frame&) = nullptr;
bool (*g_frame_wanted)() = nullptr;
void (*g_before_read)() = nullptr;

uint8_t clamp8(int v) { return uint8_t(std::clamp(v, 0, 255)); }

void yuyv_line(const uint8_t* src, uint32_t w, uint32_t* dst) {
  for (uint32_t x = 0; x < w; x += 2) {
    int y0 = src[0] - 16, cb = src[1] - 128, y1 = src[2] - 16, cr = src[3] - 128;
    src += 4;
    // fixed point, 16.16
    int r = 104597 * cr, g = -25675 * cb - 53279 * cr, b = 132201 * cb;
    for (int k = 0; k < 2 && x + k < w; ++k) {
      int yy = 76309 * (k ? y1 : y0);
      dst[x + k] = uint32_t(clamp8((yy + r + 32768) >> 16)) | uint32_t(clamp8((yy + g + 32768) >> 16)) << 8 |
                   uint32_t(clamp8((yy + b + 32768) >> 16)) << 16 | 0xFF000000u;
    }
  }
}

bool convert(const hw::Scanout& s, Frame& f) {
  if (!s.enabled || !s.width || !s.field_lines || !s.stride || s.width > 1024 || s.field_lines > 1024) return false;
  uint32_t lines = s.interlaced ? 2 * s.field_lines : s.field_lines;
  f.width = s.width;
  f.height = lines;
  f.rgba.resize(size_t(f.width) * f.height);
  for (uint32_t y = 0; y < lines; ++y) {
    uint32_t field = s.interlaced ? (y & 1) : 0, line = s.interlaced ? y >> 1 : y;
    uint32_t addr = (field ? s.bottom : s.top) + line * s.stride;
    if ((addr & 0x1FFFFFFF) + s.width * 2 > 0x14000000) return false;
    yuyv_line(host(0x80000000u | (addr & 0x1FFFFFFF)), s.width, &f.rgba[size_t(y) * f.width]);
  }
  return true;
}

void on_retrace(uint64_t frame) {
  hw::Scanout s = hw::vi_scanout();
  hw::Scanout mode = s, last_mode = g_last;
  mode.top = mode.bottom = last_mode.top = last_mode.bottom = 0;
  static int addr_logs = 0;
  if (!(mode == last_mode) || (!(s == g_last) && addr_logs < 4)) {  // mode changes; first buffer flips
    if (mode == last_mode) ++addr_logs;
    log_write(LogLevel::Info, "VI scanout: %s, %s, %ux%u (field lines %u), top 0x%08X bottom 0x%08X stride %u",
              s.enabled ? "on" : "off", s.interlaced ? "interlaced" : "progressive", s.width,
              s.interlaced ? 2 * s.field_lines : s.field_lines, s.field_lines, s.top, s.bottom, s.stride);
  }
  g_last = s;
  if (g_scanout_listener) g_scanout_listener(s.top, s.enabled);
  bool shot = g_shot_frames.count(frame) || (g_shot_every && frame % g_shot_every == 0);
  bool listener = g_frame_listener && g_frame_wanted && g_frame_wanted();
  if (!shot && !g_want_frames && !listener) return;
  if (g_before_read) g_before_read();
  Frame f;
  if (!convert(s, f)) return;
  if (shot) {
    std::filesystem::path dir = std::filesystem::path(run_dir()) / "shots";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    char name[64];
    std::snprintf(name, sizeof name, "frame_%06llu.png", (unsigned long long)frame);
    std::string path = (dir / name).string();
    if (write_png_rgba(path.c_str(), f.width, f.height, f.rgba.data()))
      log_write(LogLevel::Info, "screenshot %s (%ux%u)", path.c_str(), f.width, f.height);
    else
      log_write(LogLevel::Warn, "screenshot %s could not be written", path.c_str());
  }
  if (listener) g_frame_listener(f);
  if (g_want_frames) {
    std::lock_guard<std::mutex> lk(g_frame_mutex);
    g_frame = std::move(f);
    ++g_frame_serial;
  }
}
}  // namespace

void present_init(bool window) {
  if (const char* e = std::getenv("WRC_SHOTS")) {
    for (const char* p = e; *p;) {
      char* end;
      unsigned long long v = std::strtoull(p, &end, 10);
      if (end == p) break;
      g_shot_frames.insert(v);
      p = *end ? end + 1 : end;
    }
  }
  if (const char* e = std::getenv("WRC_SHOT_EVERY")) g_shot_every = std::strtoull(e, nullptr, 10);
  g_want_frames = window;
  hw::vi_set_retrace_hook(&on_retrace);
}

bool latest_frame(Frame& out, uint64_t& serial) {
  std::lock_guard<std::mutex> lk(g_frame_mutex);
  if (g_frame_serial == serial || g_frame.rgba.empty()) return false;
  out = g_frame;
  serial = g_frame_serial;
  return true;
}

void set_scanout_listener(void (*fn)(uint32_t, bool)) { g_scanout_listener = fn; }
void set_frame_listener(void (*fn)(const Frame&), bool (*wants)()) {
  g_frame_listener = fn;
  g_frame_wanted = wants;
}
void set_before_read(void (*fn)()) { g_before_read = fn; }

}  // namespace wrc::gx
