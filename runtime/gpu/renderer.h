// GX -> Vulkan renderer (Phase 6). Draws arrive through gx::hooks() on the thread that runs
// the command processor; EFB copies are written back to guest memory (XFB as YUYV, textures in
// their GX format), so presenting and render-to-texture go through the same paths as on the
// console. First version: synchronous (each EFB copy submits and waits).
#pragma once
#include <cstdint>
#include <string>

namespace wrc::gpu {

bool renderer_init(std::string* err);
void renderer_shutdown();
// Any thread: returns once every XFB copy made so far is in guest memory (WRC_FRAME_DEFER=1 lets
// the frame's write-back finish behind the command processor; a no-op otherwise).
void renderer_xfb_settle();

// Called with the RGBA pixels (bytes R G B A) of each EFB -> XFB copy, before conversion (replay
// tool: PNG output).
void set_xfb_rgba_hook(void (*fn)(const uint32_t* rgba, uint32_t w, uint32_t h));

// Called with the mean brightness (0-255) of the 3D area of each XFB copy (dark-frame trigger).
void set_xfb_brightness_hook(void (*fn)(uint32_t mean));

struct RendererStats {
  uint64_t draws = 0, skipped_draws = 0, vertices = 0, textures_created = 0, texture_uploads = 0, pipelines = 0,
           submits = 0, efb_copies = 0;
};
const RendererStats& renderer_stats();

// Ray-traced ambient occlusion (gpu/rt.h, WRC_RT_AO=1): live on / off from the window (any thread).
void rt_ao_toggle();
void rt_gi_toggle();  // bounce light (WRC_RT_GI=1)
void rt_shadows_toggle();
void rt_refl_toggle();  // F9: ray-traced reflections on / off (WRC_RT_REFL=1 runs)
void rt_refl_debug();   // F5: next reflection debug view (off, material classes, materials by primary rays, reflections alone)  // shadows of the game's local lights (WRC_RT_SHADOWS=1)

// PC display (docs/GX_RCJP8P.md "Internal resolution and presenting").
// Internal resolution: WRC_RES_SCALE (1-8, or 720p / 1080p / 1440p / 4k); 1 = the Wii's EFB.
uint32_t renderer_scale();
// Swapchain presenter (swapchain.cpp): wanted for windowed runs with WRC_RES_SCALE > 1 or
// WRC_PRESENT=vulkan. attach: from the window thread once the window exists (false: GDI stays).
bool presenter_wanted();
bool presenter_attach(void* hwnd);
void presenter_resized();                                   // window size or mode changed
void presenter_retrace(uint32_t xfb_top, bool enabled);     // VI scanout, at every retrace
bool presenter_wants_cpu_frame();                           // VI shows an XFB no copy went to
void presenter_cpu_frame(const uint32_t* rgba, uint32_t w, uint32_t h);

}  // namespace wrc::gpu
