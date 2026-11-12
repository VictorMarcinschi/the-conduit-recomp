// GX vertices (any VCD / VAT) -> one host vertex layout read by gx_uber.vert.
#pragma once
#include <cstdint>
#include <vector>

#include "gx/gx.h"

namespace wrc::gpu {

struct HostVertex {  // 132 bytes; locations in gx_uber.vert
  float pos[3];
  float nrm[3];
  float bin[3];
  float tan[3];
  uint32_t col0, col1;  // RGBA8, R in the low byte
  float tc[16];         // 8 x (s, t)
  uint32_t mtx[3];      // pn | t0 << 8 | t1 << 16 | t2 << 24, t3..t6, t7 (0xFF: use MATINDEX)
};
static_assert(sizeof(HostVertex) == 132);

// Flags for the shader (gx_common.glsl kHas*).
constexpr uint32_t kHasNormal = 1, kHasNbt = 2, kHasCol0 = 4, kHasCol1 = 8, kHasTex0 = 16;

// Decodes d.count vertices of d (current CP state, guest memory through gx::hooks().mem) into
// out; returns the flags.
uint32_t load_vertices(const gx::Draw& d, std::vector<HostVertex>& out);

}  // namespace wrc::gpu
