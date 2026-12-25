// The Vulkan presenter's part of the controls overlay (input/controls_overlay.h).
#pragma once
#include <vulkan/vulkan.h>

#include <cstdint>

namespace wrc::gpu {

// Records the controls overlay (F1, input/controls_overlay.h), if shown, in the middle of the same
// picture, 80 % opaque: the picture under the panel is copied to a device buffer, blended with the
// panel there by a compute pass (shaders/overlay_blend.comp) and copied back. readable: dst has
// TRANSFER_SRC usage; without it the panel is copied opaque (logged once). The presenter waits for
// each frame before recording the next, so buffers may be replaced between calls.
void controls_record(VkCommandBuffer cmd, VkImage dst, VkFormat fmt, int px, int py, int pw, int ph, bool readable);

}  // namespace wrc::gpu
