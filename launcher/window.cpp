// The game window, on its own host thread; closing it ends the program. Shows the latest VI frame
// (runtime/gx/present.cpp) with GDI, letterboxed to the display aspect (16:9 as set in the
// generated SYSCONF), or, with WRC_RES_SCALE > 1 / WRC_PRESENT=vulkan, hands the window to the
// Vulkan swapchain presenter (runtime/gpu/swapchain.cpp, same letterbox).
// Borderless fullscreen on the window's monitor: F11 or Alt+Enter toggles, WRC_FULLSCREEN=1
// starts in it. With the swapchain presenter the process is per-monitor DPI aware, so the
// swapchain has the monitor's real pixels (4K stays 4K under Windows display scaling).
#include "window.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "core/log.h"
#include "gx/capture.h"
#include "gx/present.h"
#include "input/controls_overlay.h"
#include "input/input.h"
#if WRC_HAVE_VULKAN
#include "gpu/renderer.h"
#endif

namespace wrc {
namespace {
gx::Frame g_frame;
uint64_t g_serial = 0;
constexpr double kAspect = 16.0 / 9.0;
bool g_vk = false;  // the swapchain presenter draws the window

void presenter_resized() {
#if WRC_HAVE_VULKAN
  if (g_vk) gpu::presenter_resized();
#endif
}

// Borderless fullscreen: a popup window covering the monitor; the windowed placement comes back.
bool g_fullscreen = false;
WINDOWPLACEMENT g_placement{sizeof(WINDOWPLACEMENT)};
void set_fullscreen(HWND hwnd, bool on) {
  if (on == g_fullscreen) return;
  g_fullscreen = on;
  if (on) {
    GetWindowPlacement(hwnd, &g_placement);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
    SetWindowLongPtrW(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
    SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                 mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
  } else {
    SetWindowLongPtrW(hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
    SetWindowPlacement(hwnd, &g_placement);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
  }
  RECT rc;
  GetClientRect(hwnd, &rc);
  log_write(LogLevel::Info, "window: %s (%ldx%ld)", on ? "fullscreen" : "windowed", rc.right, rc.bottom);
  presenter_resized();
}

// Mouse look (input_mouselook_enabled): the cursor is hidden and confined to the window while
// captured; raw mouse motion (WM_INPUT) goes to the input layer. The input layer's menu /
// gameplay mode asks for capture / release (Esc / Start pause, moving); F2 toggles by hand;
// focus loss releases. Clicks never capture, so menus keep left click = A.
bool g_captured = false;
// The Windows cursor is not drawn over the game (WM_SETCURSOR): gameplay has the crosshair, the
// menus the game's own pointer. F2 (manual release) brings it back until the next capture.
bool g_cursor_free = false;
void set_capture(HWND hwnd, bool on, bool manual = false) {
  if (on == g_captured) return;
  g_captured = on;
  g_cursor_free = !on && manual;
  if (on) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    POINT a{rc.left, rc.top}, b{rc.right, rc.bottom};
    ClientToScreen(hwnd, &a);
    ClientToScreen(hwnd, &b);
    RECT clip{a.x, a.y, b.x, b.y};
    ClipCursor(&clip);
    while (ShowCursor(FALSE) >= 0) {
    }
  } else {
    ClipCursor(nullptr);
    while (ShowCursor(TRUE) < 0) {
    }
  }
  input::input_set_captured(on, manual);
}

// The controls overlay (F1, input/controls_overlay.h) over the picture at input::kControlsAlpha, as the Vulkan
// presenter draws it (gpu/overlay_vk.cpp).
void draw_controls(HDC dc, int px, int py, int pw, int ph) {
  const input::ControlsImage* img = input::controls_image(ph);
  if (!img || img->w > pw) return;
  BITMAPINFO bi = {};
  bi.bmiHeader.biSize = sizeof bi.bmiHeader;
  bi.bmiHeader.biWidth = img->w;
  bi.bmiHeader.biHeight = -img->h;  // top-down
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  HDC src = bmp ? CreateCompatibleDC(dc) : nullptr;
  if (!src) {
    if (bmp) DeleteObject(bmp);
    return;
  }
  std::memcpy(bits, img->bgra.data(), img->bgra.size() * 4);
  HGDIOBJ old = SelectObject(src, bmp);
  const BLENDFUNCTION bf{AC_SRC_OVER, 0, BYTE(input::kControlsAlpha), 0};  // constant alpha, the panel's own ignored
  AlphaBlend(dc, px + (pw - img->w) / 2, py + (ph - img->h) / 2, img->w, img->h, src, 0, 0, img->w, img->h, bf);
  SelectObject(src, old);
  DeleteDC(src);
  DeleteObject(bmp);
}

void paint(HWND hwnd) {
  PAINTSTRUCT ps;
  HDC dc = BeginPaint(hwnd, &ps);
  RECT rc;
  GetClientRect(hwnd, &rc);
  int cw = rc.right, ch = rc.bottom;
  // Compose off-screen and copy once: filling the window black and then drawing the frame on
  // it directly showed the black between the two steps (flicker, live run win1).
  HDC screen = dc;
  dc = CreateCompatibleDC(screen);
  HBITMAP bmp = CreateCompatibleBitmap(screen, cw > 0 ? cw : 1, ch > 0 ? ch : 1);
  HGDIOBJ old = SelectObject(dc, bmp);
  FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
  if (!g_frame.rgba.empty() && cw > 0 && ch > 0) {
    int w = cw, h = int(cw / kAspect);
    if (h > ch) {
      h = ch;
      w = int(ch * kAspect);
    }
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = int(g_frame.width);
    bi.bmiHeader.biHeight = -int(g_frame.height);  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    SetStretchBltMode(dc, HALFTONE);
    StretchDIBits(dc, (cw - w) / 2, (ch - h) / 2, w, h, 0, 0, g_frame.width, g_frame.height, g_frame.rgba.data(), &bi,
                  DIB_RGB_COLORS, SRCCOPY);
    draw_controls(dc, (cw - w) / 2, (ch - h) / 2, w, h);
  }
  BitBlt(screen, 0, 0, cw, ch, dc, 0, 0, SRCCOPY);
  SelectObject(dc, old);
  DeleteObject(bmp);
  DeleteDC(dc);
  EndPaint(hwnd, &ps);
}

LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_TIMER:
      if (int r = input::input_take_capture_request()) set_capture(hwnd, r > 0);  // menu / gameplay mode changes
      if (!g_vk && gx::latest_frame(g_frame, g_serial)) {
        for (auto& p : g_frame.rgba) p = (p & 0xFF00FF00u) | ((p & 0xFF) << 16) | ((p >> 16) & 0xFF);  // RGBA -> BGRA
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    case WM_PAINT:
      if (g_vk) {
        ValidateRect(hwnd, nullptr);
        presenter_resized();  // shown again by the present thread
        return 0;
      }
      paint(hwnd);
      return 0;
    case WM_INPUT: {
      if (!g_captured) break;
      RAWINPUT ri;
      UINT size = sizeof ri;
      if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) != UINT(-1) &&
          ri.header.dwType == RIM_TYPEMOUSE && !(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE))
        input::input_mouse_delta(ri.data.mouse.lLastX, ri.data.mouse.lLastY);
      break;  // DefWindowProc cleans up
    }
    case WM_KEYDOWN:
      if (wp == VK_F1 && !(lp & 0x40000000)) {  // F1: the controls (input/controls_overlay.h)
        input::controls_toggle();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (wp == VK_F2 && !(lp & 0x40000000) && input::input_mouselook_enabled()) {
        set_capture(hwnd, !g_captured, true);
        return 0;
      }
      if (wp == VK_F11 && !(lp & 0x40000000)) {  // F11: borderless fullscreen (not mapped to the game)
        set_fullscreen(hwnd, !g_fullscreen);
        return 0;
      }
      if (wp == VK_F12 && !(lp & 0x40000000)) {  // F12: capture the next frame (not mapped to the game)
        log_write(LogLevel::Info, "window: F12, capturing the next frame");
        gx::capture_request_next(1);
        return 0;
      }
#if WRC_HAVE_VULKAN
      if (wp == VK_F6 && !(lp & 0x40000000)) {  // F6: ray-traced AO on / off (WRC_RT_AO=1 runs; not mapped to the game)
        gpu::rt_ao_toggle();
        return 0;
      }
      if (wp == VK_F7 && !(lp & 0x40000000)) {  // F7: ray-traced bounce light on / off (WRC_RT_GI=1 runs)
        gpu::rt_gi_toggle();
        return 0;
      }
      if (wp == VK_F8 && !(lp & 0x40000000)) {  // F8: ray-traced shadows on / off (WRC_RT_SHADOWS=1 runs)
        gpu::rt_shadows_toggle();
        return 0;
      }
      if (wp == VK_F9 && !(lp & 0x40000000)) {  // F9: ray-traced reflections on / off (WRC_RT_REFL=1 runs)
        gpu::rt_refl_toggle();
        return 0;
      }
      if (wp == VK_F5 && !(lp & 0x40000000)) {  // F5: next reflection debug view (material classes, ...)
        gpu::rt_refl_debug();
        return 0;
      }
#endif
      input::input_key(uint32_t(wp), true);
      return 0;
    case WM_KEYUP: input::input_key(uint32_t(wp), false); return 0;
    case WM_SYSKEYDOWN: case WM_SYSKEYUP:  // Alt+key: record, then default handling (Alt+F4 closes)
      if (wp == VK_RETURN) {  // Alt+Enter: borderless fullscreen (no beep, not passed to the game)
        if (msg == WM_SYSKEYDOWN && !(lp & 0x40000000)) set_fullscreen(hwnd, !g_fullscreen);
        return 0;
      }
      input::input_key(uint32_t(wp), msg == WM_SYSKEYDOWN);
      // Alt alone (spin 180 in gameplay) and F10 must not open the window menu (that freezes the
      // game loop's messages); Alt+F4 and other Alt+key combinations keep the default handling.
      if (wp == VK_MENU || wp == VK_F10) return 0;
      break;
    case WM_LBUTTONDOWN: input::input_mouse_button(0, true); return 0;  // clicks never capture (F2 / Esc do)
    case WM_LBUTTONUP: input::input_mouse_button(0, false); return 0;
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: input::input_mouse_button(1, msg == WM_RBUTTONDOWN); return 0;
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: input::input_mouse_button(2, msg == WM_MBUTTONDOWN); return 0;
    case WM_XBUTTONDOWN: case WM_XBUTTONUP:
      input::input_mouse_button(HIWORD(wp) == XBUTTON1 ? 3 : 4, msg == WM_XBUTTONDOWN);
      return TRUE;
    case WM_SETFOCUS: input::input_focus(true); return 0;
    case WM_KILLFOCUS:
      set_capture(hwnd, false);
      input::input_focus(false);
      return 0;
    case WM_SIZE: case WM_MOVE:
      if (msg == WM_SIZE) presenter_resized();
      if (g_captured) {  // keep the confinement on the window
        set_capture(hwnd, false);
        set_capture(hwnd, true);
      }
      break;
    case WM_MOUSEMOVE: {  // position inside the letterboxed picture, 0..1
      RECT rc;
      GetClientRect(hwnd, &rc);
      int cw = rc.right, ch = rc.bottom, w = cw, h = int(cw / kAspect);
      if (h > ch) { h = ch; w = int(ch * kAspect); }
      float x = (float(short(LOWORD(lp))) - (cw - w) / 2.0f) / float(w > 0 ? w : 1);
      float y = (float(short(HIWORD(lp))) - (ch - h) / 2.0f) / float(h > 0 ? h : 1);
      input::input_mouse_pos(x, y, x >= 0 && x <= 1 && y >= 0 && y <= 1);
      return 0;
    }
    case WM_SETCURSOR:
      if (LOWORD(lp) == HTCLIENT && !g_cursor_free && GetFocus() == hwnd) {
        SetCursor(nullptr);
        return TRUE;
      }
      break;
    case WM_ERASEBKGND: return 1;
    case WM_DESTROY:
      log_write(LogLevel::Info, "window closed: stopping");
      std::fflush(nullptr);
      TerminateProcess(GetCurrentProcess(), 0);  // no DLL shutdown: it can block in the GPU driver
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}
}  // namespace

void start_window() {
  std::thread([] {
    // Keep the display awake while the game window is open (recomp-test-runs safety rule).
    SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
    const char* fs = std::getenv("WRC_FULLSCREEN");
    bool want_fs = fs && *fs == '1';
#if WRC_HAVE_VULKAN
    // Real pixels for the swapchain (and a fullscreen window of the monitor's size). The GDI
    // path keeps Windows' scaling of the window as before.
    if (gpu::presenter_wanted()) SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
#endif
    WNDCLASSW wc = {};
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"wrc_conduit";
    RegisterClassW(&wc);
    RECT r = {0, 0, 1280, 720};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"The Conduit (recompiled)", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                              CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr,
                              wc.hInstance, nullptr);
    if (!hwnd) {
      log_write(LogLevel::Error, "window: CreateWindow failed (%lu)", GetLastError());
      return;
    }
#if WRC_HAVE_VULKAN
    g_vk = gpu::presenter_attach(hwnd);
#endif
    log_write(LogLevel::Info, "window: presenting with %s; F11 / Alt+Enter: fullscreen",
              g_vk ? "the Vulkan swapchain" : "GDI");
    log_write(LogLevel::Info, "window: F1 shows the controls");
    if (want_fs) set_fullscreen(hwnd, true);
    SetTimer(hwnd, 1, 8, nullptr);
    if (input::input_mouselook_enabled()) {
      RAWINPUTDEVICE rid{0x01, 0x02, 0, hwnd};  // generic desktop / mouse
      if (!RegisterRawInputDevices(&rid, 1, sizeof rid))
        log_write(LogLevel::Warn, "window: raw mouse input not available (%lu): no mouse look", GetLastError());
      log_write(LogLevel::Info, "window: mouse look: F2 captures / releases the mouse, Esc pauses and releases, Esc again resumes");
    }
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
      TranslateMessage(&m);
      DispatchMessageW(&m);
    }
  }).detach();
}

}  // namespace wrc
