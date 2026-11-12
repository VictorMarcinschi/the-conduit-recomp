// What the renderer (renderer.cpp) and the swapchain presenter (swapchain.cpp) share.
#pragma once
#include <vulkan/vulkan.h>

#include <cstdint>
#include <mutex>

namespace wrc::gpu {

struct VkCore {
  VkInstance inst = VK_NULL_HANDLE;
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  VkDevice dev = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t qfam = 0;
  VkPhysicalDeviceMemoryProperties memprops{};
  bool swapchain = false;  // VK_KHR_swapchain + win32 surface enabled
};
extern VkCore g_core;
// The one queue is used by the CP thread (renderer) and the present thread: submits and
// presents hold this.
std::mutex& queue_mutex();

// Renderer -> presenter, on the CP thread at each EFB -> XFB copy. acquire: an image (GENERAL
// layout, at least the scaled EFB size) to copy the picture into, or VK_NULL_HANDLE when no
// swapchain window is attached. publish: after the copy's submission has completed; w x h is the
// picture, addr the XFB address in guest memory the copy went to.
VkImage presenter_slot_acquire(int* slot);
void presenter_slot_publish(int slot, uint32_t w, uint32_t h, uint32_t addr);

}  // namespace wrc::gpu
