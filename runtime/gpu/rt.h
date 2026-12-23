// Ray tracing for the GX renderer (opt-in, docs/GX_RCJP8P.md "Ray-traced ambient occlusion").
// Three parts, the first two meant for every ray-traced effect:
//   - device: ray query + acceleration structure support, enabled only when a feature asks;
//   - scene: the world pass's opaque triangles in view space, collected per frame from the
//     renderer's draws and built into an acceleration structure, plus a view-space normals
//     target the world pass draws into (gx_uber with WRC_GBUF);
//   - ambient occlusion (WRC_RT_AO=1): trace, filter, multiply into the scene colour;
//   - bounce light (WRC_RT_GI=1, with the AO): what the AO rays hit gives light back instead of
//     black, tinted by its base texture;
//   - shadows (WRC_RT_SHADOWS=1): one ray per pixel to the local light its draw is lit by, taking
//     away that light's part of the colour where it is blocked.
// All calls come from the thread that records the renderer's commands, except toggle().
#pragma once
#include <vulkan/vulkan.h>

#include <cstdint>
#include <vector>

#include "gpu/vertex_loader.h"

namespace wrc::gpu::rt {

// WRC_RT_AO=1, WRC_RT_SHADOWS=1 or WRC_RT_REFL=1: the device, the scene and the world pass's extra targets.
bool requested();
// WRC_RT_REFL=1: the world pass also writes the material target (a fourth colour attachment).
bool refl_requested();
// WRC_RT_SHADOWS=1: the world pass also writes the share target (a third colour attachment).
bool shadows_requested();

// Device creation. device_support: the GPU has what ray tracing needs; logs the reason when not.
// device_enable: adds the extensions and chains the feature structures (kept alive in the
// module) in front of *chain. The caller also enables bufferDeviceAddress.
bool device_support(VkPhysicalDevice phys);
void device_enable(std::vector<const char*>& exts, void** chain);

struct InitInfo {
  VkPhysicalDevice phys;
  VkDevice dev;
  uint32_t scale;           // internal resolution, n x the EFB
  uint32_t efb_w, efb_h;    // native EFB size
  VkImage color, depth;     // the scaled EFB (colour: RGBA8 with storage usage; depth: D32)
  VkImageView color_view, depth_view;
  // The renderer's texture table (binding 2: sampler2D array indexed by descriptor index), for
  // shading what rays hit. Its layout must allow the compute stage.
  VkDescriptorSetLayout tex_layout;
  VkDescriptorSet tex_set;
};
// cmd: an open command buffer for the images' first layout transitions.
void init(const InitInfo& info, VkCommandBuffer cmd);
bool ready();    // init done
bool enabled();  // ready and switched on (the window's key toggles)
void toggle();   // any thread
void toggle_gi();  // bounce light on / off (any thread)
void toggle_shadows();  // shadows of local lights on / off (any thread)
void toggle_refl();     // reflections on / off (any thread)
void cycle_refl_debug();  // reflections: next debug view (any thread)

// The normals target: view-space normal * 0.5 + 0.5, at the internal resolution, kept in
// COLOR_ATTACHMENT_OPTIMAL between uses.
VkImageView normals_view();
constexpr VkFormat kNormalsFormat = VK_FORMAT_A2B10G10R10_UNORM_PACK32;

// The share target (shadows): per pixel what is left of the colour when the draw's local lights
// are blocked (RGB: gx_uber.frag runs the TEV with and without them) and which light of the frame's list that is (A * 255, 0 none). Same size and
// layout rule as the normals target; bound with it, written only when shadows_requested().
VkImageView share_view();
constexpr VkFormat kShareFormat = VK_FORMAT_R8G8B8A8_UNORM;

// The material target (reflections): per pixel the draw's material as gpu/materials.h packs it
// (R reflectance looking straight on, G roughness, B class + 8 from the table, A matrix slot). Same size and layout rule as the
// normals target; bound with it, written only when refl_requested().
VkImageView mat_view();
constexpr VkFormat kMatFormat = VK_FORMAT_R8G8B8A8_UNORM;

// What a hit on a draw's triangles looks like: base texture x light texture x gain.
//   - base texture: TEV stage 0's map, with the texgen that addresses it;
//   - light texture: a second texture the stages multiply in through coordinates that stay inside
//     0-1 (a lightmap atlas: the walls and floors of this game are lit that way; pipes, props and
//     characters by vertex colours);
//   - gain: what the draw's TEV stages make of base x light, measured by the renderer by running
//     the stages on the CPU with the channel colour at 0 (gain0) and at 1 (gain1); per vertex the
//     channel colour (the baked vertex light) picks between them.
struct Material {
  uint32_t tex = 0xFFFF;   // renderer texture descriptor index (0xFFFF: none, white)
  int32_t texgen = -1;     // XF texgen 0-7 giving the texture coordinate (-1: none)
  uint32_t tex2 = 0xFFFF;  // the light texture
  int32_t texgen2 = -1;
  float gain0[3] = {0.0f, 0.0f, 0.0f}, gain1[3] = {1.0f, 1.0f, 1.0f};
  uint32_t vertex_flags = 0;  // kHas* of the draw
};

// Scene of the frame. scene_begin: at the first draw of the world pass. scene_add: one opaque
// draw's vertices as loaded (model space), its triangle list and the XF state it is drawn with;
// positions, texture coordinates and channel colour are computed as gx_uber.vert does (lights
// left out: in this game they are two faint fill lights, the light is in the vertex colours).
void scene_begin();
// Returns the draw's position matrix slot (reflections; 255: per-vertex matrices or too many):
// draws that share a matrix share a slot, and the slot most vertices use is the level's static
// geometry (its model matrix is the identity, so the matrix is the view matrix).
uint32_t scene_add(const HostVertex* verts, uint32_t nverts, const uint32_t* indices, uint32_t nindices, const uint32_t* xf,
                   const Material& mat);
uint32_t scene_triangles();
// Once per frame (XFB copy), in runs with reflections: the kept level geometry ages by frames.
void note_frame();
// Reflections: a draw of the pass reflects with this roughness (the filter passes run only when a
// surface is rough enough to need them).
void note_roughness(float rough);
// Reflections: the colour of a ray that sees nothing (the previous frame's average picture).
void set_ambient(const float* rgb);

// Shadows: the draw's local light, from its XF state. A local light is one of colour channel 0
// with spot / distance attenuation whose distance terms K1 or K2 are not zero (a lamp in the
// scene; the game's far fill lights have none). Returns 1 + its index in the frame's list of light
// positions (up to 8, reset by scene_begin), 0 when the draw has none or shadows are off. The
// vertex shader uses the same test (gx_uber.vert light_term).
uint32_t light_slot(const uint32_t* xf);

// The world pass's camera: XF projection (perspective) and viewport, as the vertex shader uses them.
struct View {
  float proj[6];             // XF 0x1020-0x1025
  float wd, ht, xo, yo;      // viewport scale and origin in EFB pixels (scissor offset applied)
  float zr, fz;              // viewport z range and far z (of 2^24)
  int32_t rect[4];           // EFB pixels the pass draws to: x0 y0 x1 y1
};

// Builds the scene's acceleration structure and applies the AO to the colour image. Outside
// rendering; colour in COLOR_ATTACHMENT_OPTIMAL, depth in DEPTH_ATTACHMENT_OPTIMAL, both as left
// by the draws, and returned in those layouts. False: nothing recorded (empty scene, or this
// submission already holds a pass).
bool record_ao(VkCommandBuffer cmd, const View& view);

// Two passes are recorded and not collected yet (there are two sets of scene buffers): another
// one needs a submit + wait + collect() first.
bool pass_pending();

// After a wait for everything submitted: reads the pass's GPU timestamps, frees the scene
// buffers for the next pass.
void collect();

// Text for the renderer's 5-second line (empty when nothing ran); resets the counters.
int stats_line(char* buf, size_t size);

}  // namespace wrc::gpu::rt
