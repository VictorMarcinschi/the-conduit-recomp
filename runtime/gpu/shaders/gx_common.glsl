// Shared declarations of the GX uber-shaders (runtime/gpu/renderer.cpp fills them).
// GX register facts: YAGCD "GX" (XF memory map, transform, lighting, texgen, TEV, BP registers).
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_scalar_block_layout : require

// XF snapshot: 0x1058 words (memory 0x000-0x0FFF, registers 0x1000-0x1057).
layout(set = 0, binding = 0, std430) readonly buffer XfBlocks { uint xfw[]; };
// BP snapshot: 0x100 BP words, then 8 konst words.
layout(set = 0, binding = 1, std430) readonly buffer BpBlocks { uint bpw[]; };
layout(set = 0, binding = 2) uniform sampler2D textures[];

layout(push_constant, scalar) uniform Push {
  uint xf_base;      // word offset of this draw's XF snapshot
  uint bp_base;      // word offset of this draw's BP snapshot
  uint flags;        // vertex components present (renderer.cpp kHas*)
  uint efb_w, efb_h;
  uint tex[8];       // per texture map: descriptor index (bits 0-15, 0xFFFF: none), image scale
                     // against the guest size (bits 16+, 0 = 1: EFB copies at the internal resolution)
  uint rt_light;     // ray-traced shadows: 1 + index of the draw's local light in the frame's list, 0 none
  uint rt_mat;       // ray-traced reflections: the draw's material (gpu/materials.h pack: reflectance | roughness << 8 | (class | 8 from the table) << 16 | position matrix slot << 24)
} pc;

uint TEXI(uint m) { return pc.tex[m] & 0xFFFFu; }
int TEXS(uint m) { return max(1, int(pc.tex[m] >> 16)); }

const uint kHasNormal = 1u, kHasNbt = 2u, kHasCol0 = 4u, kHasCol1 = 8u, kHasTex0 = 16u;  // tex: 8 bits

uint XF(uint a) { return xfw[pc.xf_base + a]; }
float XFf(uint a) { return uintBitsToFloat(XF(a)); }
uint BP(uint r) { return bpw[pc.bp_base + r] & 0xFFFFFFu; }
uint KONST(uint i) { return bpw[pc.bp_base + 0x100u + i]; }
