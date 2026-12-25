// Game controllers: see pads.h.
#include "input/pads.h"

#include <windows.h>
#include <hidsdi.h>
#include <setupapi.h>
#include <xinput.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "core/log.h"

#pragma comment(lib, "hid.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "xinput.lib")

namespace wrc::input {
namespace {
enum Model { kNoPad, kDualShock4, kDualSense };

std::mutex g_mx;
PadState g_ps;                       // the PlayStation pad's last report
std::atomic<bool> g_run{false};
std::thread g_thread;

Model model_of(uint16_t vid, uint16_t pid) {
  if (vid != 0x054C) return kNoPad;
  switch (pid) {
    case 0x05C4: case 0x09CC: case 0x0BA0: return kDualShock4;  // both revisions, the USB adapter
    case 0x0CE6: case 0x0DF2: return kDualSense;                // DualSense, DualSense Edge
    default: return kNoPad;
  }
}

float stick(uint8_t v) { return std::clamp((float(v) - 127.5f) / 127.5f, -1.0f, 1.0f); }

// The two button bytes and the system byte both pads share.
uint32_t buttons_of(uint8_t b0, uint8_t b1, uint8_t b2) {
  static const uint32_t hat[9] = {kPadUp, kPadUp | kPadRight, kPadRight, kPadRight | kPadDown, kPadDown, kPadDown | kPadLeft,
                                  kPadLeft, kPadLeft | kPadUp, 0};
  uint32_t b = hat[std::min(b0 & 15, 8)];
  if (b0 & 0x10) b |= kPadX;   // square
  if (b0 & 0x20) b |= kPadA;   // cross
  if (b0 & 0x40) b |= kPadB;   // circle
  if (b0 & 0x80) b |= kPadY;   // triangle
  if (b1 & 0x01) b |= kPadLB;
  if (b1 & 0x02) b |= kPadRB;
  if (b1 & 0x10) b |= kPadBack;   // share / create
  if (b1 & 0x20) b |= kPadStart;  // options
  if (b1 & 0x40) b |= kPadLS;
  if (b1 & 0x80) b |= kPadRS;
  if (b2 & 0x02) b |= kPadTouch;
  return b;
}

struct Device {
  HANDLE h = INVALID_HANDLE_VALUE;
  Model model = kNoPad;
  bool bt = false;
  uint32_t in_len = 0, out_len = 0;
  uint8_t seq = 0;
};

Device open_pad() {
  Device d;
  GUID guid;
  HidD_GetHidGuid(&guid);
  HDEVINFO set = SetupDiGetClassDevsW(&guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
  if (set == INVALID_HANDLE_VALUE) return d;
  SP_DEVICE_INTERFACE_DATA id{sizeof id};
  for (DWORD i = 0; d.model == kNoPad && SetupDiEnumDeviceInterfaces(set, nullptr, &guid, i, &id); ++i) {
    DWORD need = 0;
    SetupDiGetDeviceInterfaceDetailW(set, &id, nullptr, 0, &need, nullptr);
    if (!need) continue;
    std::vector<uint8_t> buf(need);
    auto* det = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
    det->cbSize = sizeof *det;
    if (!SetupDiGetDeviceInterfaceDetailW(set, &id, det, need, nullptr, nullptr)) continue;
    HANDLE h = CreateFileW(det->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) continue;
    HIDD_ATTRIBUTES at{sizeof at};
    const Model m = HidD_GetAttributes(h, &at) ? model_of(at.VendorID, at.ProductID) : kNoPad;
    CloseHandle(h);
    if (m == kNoPad) continue;
    h = CreateFileW(det->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_OVERLAPPED, nullptr);
    if (h == INVALID_HANDLE_VALUE) continue;
    PHIDP_PREPARSED_DATA pp = nullptr;
    HIDP_CAPS caps{};
    bool ok = HidD_GetPreparsedData(h, &pp) && HidP_GetCaps(pp, &caps) == HIDP_STATUS_SUCCESS;
    if (pp) HidD_FreePreparsedData(pp);
    if (!ok || caps.UsagePage != 1 || caps.Usage != 5) {  // the game pad interface only
      CloseHandle(h);
      continue;
    }
    d.h = h;
    d.model = m;
    d.in_len = caps.InputReportByteLength;
    d.out_len = caps.OutputReportByteLength;
    d.bt = d.in_len != 64;
  }
  SetupDiDestroyDeviceInfoList(set);
  return d;
}

void reader() {
  SetThreadDescription(GetCurrentThread(), L"wrc pad reader");
  HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  while (g_run) {
    Device d = open_pad();
    if (d.model == kNoPad) {
      for (int i = 0; i < 20 && g_run; ++i) Sleep(100);
      continue;
    }
    log_write(LogLevel::Info, "input: %s connected (%s)", d.model == kDualShock4 ? "DualShock 4" : "DualSense",
              d.bt ? "Bluetooth" : "USB");
    std::vector<uint8_t> buf(std::max<uint32_t>(d.in_len, 64));
    bool alive = true;
    while (g_run && alive) {
      OVERLAPPED ov{};
      ov.hEvent = ev;
      ResetEvent(ev);
      DWORD got = 0;
      if (!ReadFile(d.h, buf.data(), DWORD(d.in_len), nullptr, &ov) && GetLastError() != ERROR_IO_PENDING) break;
      while (g_run && WaitForSingleObject(ev, 20) == WAIT_TIMEOUT) {
      }
      if (!g_run) CancelIoEx(d.h, &ov);
      if (!GetOverlappedResult(d.h, &ov, &got, TRUE)) {
        alive = false;
        break;
      }
      PadState s;
      if (d.model == kDualShock4 ? parse_dualshock4(buf.data(), got, s) : parse_dualsense(buf.data(), got, s)) {
        std::lock_guard<std::mutex> lk(g_mx);
        g_ps = s;
      }
    }
    CloseHandle(d.h);
    {
      std::lock_guard<std::mutex> lk(g_mx);
      g_ps = PadState{};
    }
    log_write(LogLevel::Info, "input: PlayStation pad disconnected");
  }
  CloseHandle(ev);
}

bool active(const PadState& s) {
  auto off = [](float v) { return std::fabs(v) > 0.3f; };
  return s.buttons || s.lt > 0.25f || s.rt > 0.25f || off(s.lx) || off(s.ly) || off(s.rx) || off(s.ry);
}

int g_xi = -1;  // the XInput slot in use
PadState read_xinput() {
  PadState s;
  static uint64_t next = 0;
  XINPUT_STATE xs{};
  const uint64_t now = GetTickCount64();
  if (g_xi < 0 && now >= next) {  // an empty slot is slow to ask: every 2 s
    next = now + 2000;
    for (DWORD i = 0; i < 4 && g_xi < 0; ++i)
      if (XInputGetState(i, &xs) == ERROR_SUCCESS) {
        g_xi = int(i);
        log_write(LogLevel::Info, "input: Xbox pad %d connected", g_xi);
      }
  }
  if (g_xi < 0) return s;
  if (XInputGetState(DWORD(g_xi), &xs) != ERROR_SUCCESS) {
    log_write(LogLevel::Info, "input: Xbox pad %d disconnected", g_xi);
    g_xi = -1;
    return s;
  }
  auto ax = [](SHORT v) { return std::clamp(float(v) / 32767.0f, -1.0f, 1.0f); };
  s.connected = true;
  s.buttons = xs.Gamepad.wButtons;
  s.lx = ax(xs.Gamepad.sThumbLX);
  s.ly = ax(xs.Gamepad.sThumbLY);
  s.rx = ax(xs.Gamepad.sThumbRX);
  s.ry = ax(xs.Gamepad.sThumbRY);
  s.lt = xs.Gamepad.bLeftTrigger / 255.0f;
  s.rt = xs.Gamepad.bRightTrigger / 255.0f;
  return s;
}
}  // namespace

bool parse_dualshock4(const uint8_t* r, uint32_t n, PadState& s) {
  // USB and short Bluetooth reports: id 1, sticks at 1, buttons at 5-7, triggers at 8-9. Full Bluetooth
  // reports: id 0x11, the same two bytes later.
  if (n >= 13 && r[0] == 0x11) r += 2;
  else if (n < 10 || r[0] != 0x01) return false;
  s = PadState{};
  s.connected = true;
  s.style = kStylePlayStation;
  s.lx = stick(r[1]);
  s.ly = -stick(r[2]);
  s.rx = stick(r[3]);
  s.ry = -stick(r[4]);
  s.buttons = buttons_of(r[5], r[6], r[7]);
  s.lt = r[8] / 255.0f;
  s.rt = r[9] / 255.0f;
  return true;
}

bool parse_dualsense(const uint8_t* r, uint32_t n, PadState& s) {
  // Short Bluetooth reports have the DualShock 4's layout; the full ones (USB id 1, Bluetooth id 0x31, one
  // byte later) have the triggers at 5-6 and the buttons at 8-10.
  if (n >= 12 && r[0] == 0x31) r += 1;
  else if (r[0] == 0x01 && n >= 10 && n < 64) return parse_dualshock4(r, n, s);
  else if (r[0] != 0x01 || n < 64) return false;
  else if (n > 64) {  // Bluetooth's buffer length with a short report in it
    return parse_dualshock4(r, 10, s);
  }
  s = PadState{};
  s.connected = true;
  s.style = kStylePlayStation;
  s.lx = stick(r[1]);
  s.ly = -stick(r[2]);
  s.rx = stick(r[3]);
  s.ry = -stick(r[4]);
  s.lt = r[5] / 255.0f;
  s.rt = r[6] / 255.0f;
  s.buttons = buttons_of(r[8], r[9], r[10]);
  return true;
}

void pads_init() {
  if (g_run.exchange(true)) return;
  g_thread = std::thread(reader);
}

void pads_shutdown() {
  if (!g_run.exchange(false)) return;
  if (g_thread.joinable()) g_thread.join();
}

PadState pads_read() {
  PadState x = read_xinput(), p;
  {
    std::lock_guard<std::mutex> lk(g_mx);
    p = g_ps;
  }
  if (!p.connected) return x;
  if (!x.connected) return p;
  // Two pads, or one that a tool also shows as an Xbox pad: both work; the pictures follow the active one.
  static int style = kStylePlayStation;
  if (active(p)) style = kStylePlayStation;
  else if (active(x)) style = kStyleXbox;
  auto big = [](float a, float b) { return std::fabs(a) >= std::fabs(b) ? a : b; };
  p.style = style;
  p.buttons |= x.buttons;
  p.lx = big(p.lx, x.lx);
  p.ly = big(p.ly, x.ly);
  p.rx = big(p.rx, x.rx);
  p.ry = big(p.ry, x.ry);
  p.lt = std::max(p.lt, x.lt);
  p.rt = std::max(p.rt, x.rt);
  return p;
}

int selftest_pads() {
  int bad = 0;
  auto check = [&](bool ok, const char* what) {
    log_write(ok ? LogLevel::Info : LogLevel::Error, "pads: %s: %s", what, ok ? "ok" : "FAIL");
    bad += !ok;
  };
  PadState s;
  uint8_t r[78] = {0x01, 0xFF, 0x00, 0x80, 0x80, 0x28, 0x21, 0x02, 0x40, 0xFF};  // right + up, cross, L1, options, touchpad
  check(parse_dualshock4(r, 64, s) && s.lx == 1.0f && s.ly == 1.0f && std::fabs(s.rx) < 0.01f && s.rt == 1.0f &&
            s.buttons == (kPadA | kPadLB | kPadStart | kPadTouch), "DualShock 4 USB");
  uint8_t b[78] = {0x11, 0xC0, 0x00};
  std::memcpy(b + 3, r + 1, 9);
  check(parse_dualshock4(b, 78, s) && s.lx == 1.0f && s.rt == 1.0f && (s.buttons & kPadA), "DualShock 4 Bluetooth");
  uint8_t u[64] = {0x01, 0x00, 0xFF, 0x80, 0x80, 0xFF, 0x00, 0x00, 0x82, 0x12, 0x00};  // left + down, right + triangle, R1, create
  check(parse_dualsense(u, 64, s) && s.lx == -1.0f && s.ly == -1.0f && s.lt == 1.0f &&
            s.buttons == (kPadRight | kPadY | kPadRB | kPadBack), "DualSense USB");
  uint8_t v[78] = {0x31, 0x01};
  std::memcpy(v + 2, u + 1, 10);
  check(parse_dualsense(v, 78, s) && s.lt == 1.0f && (s.buttons & kPadY), "DualSense Bluetooth");
  check(parse_dualsense(r, 78, s) && s.rt == 1.0f && (s.buttons & kPadA), "DualSense Bluetooth, short report");
  uint8_t none[64] = {0x05};
  check(!parse_dualshock4(none, 64, s) && !parse_dualsense(none, 64, s), "other reports are refused");
  return bad;
}

}  // namespace wrc::input
