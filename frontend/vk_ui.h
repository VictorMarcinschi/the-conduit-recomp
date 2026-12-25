// A small Vulkan renderer for the launcher's menus (docs/LAUNCHER.md): one pipeline, quads with
// per-vertex shape parameters (frontend/shaders/ui.frag), a font atlas, a FIFO (vsync) swapchain
// on a Win32 window or an offscreen image read back to memory (PNG previews).
#pragma once
#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace fe {

struct Vertex {
  float x, y;     // window pixels
  float u, v;
  uint32_t rgba;  // R G B A bytes in memory order
  float p[4];     // p[0] = mode
  float q[4];
};

struct FrameParams {
  float time = 0.0f;
  float scale = 1.0f;
};

class VkUi {
 public:
  // hwnd = nullptr: offscreen at w x h.
  bool init(HWND hwnd, uint32_t w, uint32_t h, std::string* err);
  void shutdown();
  bool upload_font(const uint8_t* r8, uint32_t w, uint32_t h, std::string* err);
  // Pictures (save thumbnails): one RGBA atlas of kImageAtlas x kImageAtlas texels at binding 1, drawn with
  // shader mode 5. upload_image writes a w x h region at (x, y); rows top-down, 4 bytes per texel.
  static constexpr uint32_t kImageAtlas = 2048;
  bool upload_image(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t* rgba, std::string* err);
  void resize(uint32_t w, uint32_t h);  // window size changed (or offscreen size)
  // Draws the quads (4 vertices each: top-left, top-right, bottom-left, bottom-right) and presents.
  // Returns false when nothing could be drawn (minimised window).
  bool draw(const std::vector<Vertex>& quads, const FrameParams& fp);
  // Offscreen only: the last frame as RGBA bytes.
  bool read_back(std::vector<uint32_t>* rgba);
  uint32_t width() const { return w_; }
  uint32_t height() const { return h_; }
  std::string device_name() const { return device_name_; }

 private:
  struct Impl;
  Impl* d_ = nullptr;
  uint32_t w_ = 0, h_ = 0;
  std::string device_name_;
};

}  // namespace fe
