#pragma once
#include <cstdint>

namespace wrc {
// rgba: w * h pixels, bytes R G B A in memory order.
bool write_png_rgba(const char* path, uint32_t w, uint32_t h, const uint32_t* rgba);
}  // namespace wrc
