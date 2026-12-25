// The controls overlay: F1 shows / hides a panel in the middle of the picture listing the current bindings
// (input/bindings.h) for the device the player used last: keyboard and mouse, Xbox or PlayStation controller.
// The game keeps running underneath and shows through (the panel is 80 % opaque). Built with GDI (Segoe UI)
// as an opaque image and blended at kControlsAlpha by the Vulkan presenter (gpu/overlay_vk.cpp, a compute pass)
// or the GDI window (launcher/window.cpp, AlphaBlend).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace wrc::input {

constexpr uint32_t kControlsAlpha = 204;  // of 255: the panel is 80 % opaque
// One pixel of the blend (bytes in any order, the 4th byte is alpha): the presenter's shader
// (gpu/shaders/overlay_blend.comp) does the same; the self-test uses this.
inline uint32_t controls_blend(uint32_t over, uint32_t pic) {
  uint32_t r = 0xFF000000u;
  for (int s = 0; s < 24; s += 8)
    r |= ((over >> s & 0xFF) * kControlsAlpha + (pic >> s & 0xFF) * (255 - kControlsAlpha) + 127) / 255 << s;
  return r;
}

void controls_toggle();  // F1 (window thread)
void controls_set_device_probe(int (*probe)());  // input_init: input::last_device (keyboard page without it)
bool controls_visible();

struct ControlsImage {
  int page = -1, pic_h = 0, w = 0, h = 0;
  uint64_t gen = 0;            // changes with every rebuild
  std::vector<uint32_t> bgra;  // w * h, rows top-down, 0xAARRGGBB (GDI's / B8G8R8A8's byte order), before the blend
};
// The overlay for a picture pic_h pixels high (16:9), or nullptr while it is hidden. Rebuilt when
// the page or the size changes. Called from one presenter thread at a time.
const ControlsImage* controls_image(int pic_h);
// The same for a given page (input::Device), visible or not (self-test).
const ControlsImage& controls_image_page(int page, int pic_h);

// --selftest controls: every page blended over a picture at 1080 and 2160 lines, as PNGs. The picture is the
// image file WRC_CONTROLS_BG names (e.g. a gxreplay PNG of a game frame, stretched; read with WIC), or a
// grey grid as a stand-in.
int selftest_controls(const std::string& dir);

}  // namespace wrc::input
