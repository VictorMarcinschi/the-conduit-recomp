// The controls overlay in the Vulkan presenter: see overlay_vk.h.
#include "gpu/overlay_vk.h"

#include <cstring>
#include <vector>

#include "core/log.h"
#include "gpu/vk_shared.h"
#include "input/controls_overlay.h"
#include "overlay_blend_comp.h"

namespace wrc::gpu {
namespace {
// Write after write: after the picture's blit into the same swapchain image.
void transfer_barrier(VkCommandBuffer cmd) {
  VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
  mb.srcStageMask = mb.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
  mb.srcAccessMask = mb.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
  VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  di.memoryBarrierCount = 1;
  di.pMemoryBarriers = &mb;
  vkCmdPipelineBarrier2(cmd, &di);
}

// The controls overlay's buffers: the panel in the swapchain's byte order on the host (refilled when it
// changes), and on the device the panel at [0, n) and the picture under it at [n, 2n) for the blend.
// The presenter waits for every frame, so a buffer that is too small is simply replaced.
struct Buf {
  VkBuffer buf = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  VkDeviceSize size = 0;
};
Buf g_ctl_host, g_ctl_dev;
uint64_t g_ctl_gen = 0;
VkFormat g_ctl_fmt = VK_FORMAT_UNDEFINED;
VkBuffer g_ctl_filled = VK_NULL_HANDLE;  // the host buffer that holds panel g_ctl_gen
bool g_ctl_dev_fresh = false;  // false: the device buffer's panel half is stale, copy it from the host buffer

void drop(Buf& b) {
  if (b.buf) vkDestroyBuffer(g_core.dev, b.buf, nullptr);
  if (b.mem) vkFreeMemory(g_core.dev, b.mem, nullptr);
  b = {};
}

bool make(Buf& b, VkDeviceSize need, VkBufferUsageFlags usage, VkMemoryPropertyFlags want) {
  if (b.buf != VK_NULL_HANDLE && b.size >= need) return true;
  drop(b);
  VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bi.size = need;
  bi.usage = usage;
  if (vkCreateBuffer(g_core.dev, &bi, nullptr, &b.buf) != VK_SUCCESS) return false;
  VkMemoryRequirements mr;
  vkGetBufferMemoryRequirements(g_core.dev, b.buf, &mr);
  uint32_t type = UINT32_MAX;
  for (uint32_t i = 0; i < g_core.memprops.memoryTypeCount; ++i)
    if ((mr.memoryTypeBits >> i & 1) && (g_core.memprops.memoryTypes[i].propertyFlags & want) == want) {
      type = i;
      break;
    }
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = mr.size;
  ai.memoryTypeIndex = type;
  if (type == UINT32_MAX || vkAllocateMemory(g_core.dev, &ai, nullptr, &b.mem) != VK_SUCCESS) {
    vkDestroyBuffer(g_core.dev, b.buf, nullptr);
    b = {};
    return false;
  }
  vkBindBufferMemory(g_core.dev, b.buf, b.mem, 0);
  b.size = need;
  return true;
}

// The blend pass: one storage buffer, push constants n and alpha. Made at the first use.
VkDescriptorSetLayout g_bl_dsl = VK_NULL_HANDLE;
VkPipelineLayout g_bl_layout = VK_NULL_HANDLE;
VkPipeline g_bl_pipe = VK_NULL_HANDLE;
VkDescriptorPool g_bl_pool = VK_NULL_HANDLE;
VkDescriptorSet g_bl_set = VK_NULL_HANDLE;
VkBuffer g_bl_set_buf = VK_NULL_HANDLE;  // the buffer g_bl_set points at
bool g_bl_failed = false;

bool blend_pipeline() {
  if (g_bl_pipe) return true;
  if (g_bl_failed) return false;
  g_bl_failed = true;
  VkDescriptorSetLayoutBinding b{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dci.bindingCount = 1;
  dci.pBindings = &b;
  if (vkCreateDescriptorSetLayout(g_core.dev, &dci, nullptr, &g_bl_dsl) != VK_SUCCESS) return false;
  VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
  VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  lci.setLayoutCount = 1;
  lci.pSetLayouts = &g_bl_dsl;
  lci.pushConstantRangeCount = 1;
  lci.pPushConstantRanges = &pr;
  if (vkCreatePipelineLayout(g_core.dev, &lci, nullptr, &g_bl_layout) != VK_SUCCESS) return false;
  VkShaderModuleCreateInfo sci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  sci.codeSize = sizeof overlay_blend_comp;
  sci.pCode = overlay_blend_comp;
  VkShaderModule m = VK_NULL_HANDLE;
  if (vkCreateShaderModule(g_core.dev, &sci, nullptr, &m) != VK_SUCCESS) return false;
  VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
  ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main"};
  ci.layout = g_bl_layout;
  const VkResult r = vkCreateComputePipelines(g_core.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &g_bl_pipe);
  vkDestroyShaderModule(g_core.dev, m, nullptr);
  if (r != VK_SUCCESS) {
    g_bl_pipe = VK_NULL_HANDLE;
    return false;
  }
  VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
  VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pci.maxSets = 1;
  pci.poolSizeCount = 1;
  pci.pPoolSizes = &ps;
  if (vkCreateDescriptorPool(g_core.dev, &pci, nullptr, &g_bl_pool) != VK_SUCCESS) return false;
  VkDescriptorSetAllocateInfo sai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  sai.descriptorPool = g_bl_pool;
  sai.descriptorSetCount = 1;
  sai.pSetLayouts = &g_bl_dsl;
  if (vkAllocateDescriptorSets(g_core.dev, &sai, &g_bl_set) != VK_SUCCESS) return false;
  g_bl_failed = false;
  return true;
}

void barrier(VkCommandBuffer cmd, VkPipelineStageFlags2 ss, VkAccessFlags2 sa, VkPipelineStageFlags2 ds, VkAccessFlags2 da) {
  VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
  mb.srcStageMask = ss;
  mb.srcAccessMask = sa;
  mb.dstStageMask = ds;
  mb.dstAccessMask = da;
  VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  di.memoryBarrierCount = 1;
  di.pMemoryBarriers = &mb;
  vkCmdPipelineBarrier2(cmd, &di);
}

void layout(VkCommandBuffer cmd, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags2 sa, VkAccessFlags2 da) {
  VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
  ib.srcStageMask = ib.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
  ib.srcAccessMask = sa;
  ib.dstAccessMask = da;
  ib.oldLayout = from;
  ib.newLayout = to;
  ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  ib.image = img;
  ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  di.imageMemoryBarrierCount = 1;
  di.pImageMemoryBarriers = &ib;
  vkCmdPipelineBarrier2(cmd, &di);
}
}  // namespace

void controls_record(VkCommandBuffer cmd, VkImage dst, VkFormat fmt, int px, int py, int pw, int ph, bool readable) {
  if (!input::controls_visible() || pw <= 0 || ph <= 0) return;
  if (fmt != VK_FORMAT_B8G8R8A8_UNORM && fmt != VK_FORMAT_R8G8B8A8_UNORM) {
    log_once(0x4354524Cull, LogLevel::Warn, "controls overlay: swapchain format %d not handled: not shown", int(fmt));
    return;
  }
  const input::ControlsImage* img = input::controls_image(ph);
  if (!img || img->w > pw || img->h > ph) return;
  const VkDeviceSize n = VkDeviceSize(img->w) * img->h, need = n * 4;
  if (!make(g_ctl_host, need, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
    log_once(0x43545242ull, LogLevel::Warn, "controls overlay: no staging buffer: not shown");
    return;
  }
  if (g_ctl_gen != img->gen || g_ctl_fmt != fmt || g_ctl_filled != g_ctl_host.buf) {  // refill: page, size, format or buffer changed
    uint32_t* map = nullptr;
    if (vkMapMemory(g_core.dev, g_ctl_host.mem, 0, need, 0, reinterpret_cast<void**>(&map)) != VK_SUCCESS) return;
    if (fmt == VK_FORMAT_B8G8R8A8_UNORM) {
      std::memcpy(map, img->bgra.data(), size_t(need));
    } else {
      for (size_t i = 0; i < img->bgra.size(); ++i) {
        const uint32_t p = img->bgra[i];
        map[i] = (p & 0xFF00FF00u) | (p >> 16 & 0xFF) | (p & 0xFF) << 16;
      }
    }
    vkUnmapMemory(g_core.dev, g_ctl_host.mem);
    g_ctl_gen = img->gen;
    g_ctl_fmt = fmt;
    g_ctl_filled = g_ctl_host.buf;
    g_ctl_dev_fresh = false;
  }
  VkBufferImageCopy bc{};
  bc.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  bc.imageOffset = {px + (pw - img->w) / 2, py + (ph - img->h) / 2, 0};
  bc.imageExtent = {uint32_t(img->w), uint32_t(img->h), 1};
  const bool dev_ok = make(g_ctl_dev, 2 * need,
                           VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (!readable || !dev_ok || !blend_pipeline()) {
    log_once(0x43544C4Full, LogLevel::Warn, "controls overlay: %s: the panel is drawn opaque",
             !readable ? "the swapchain cannot be read back" : !dev_ok ? "no device buffer" : "blend pipeline not made");
    transfer_barrier(cmd);
    vkCmdCopyBufferToImage(cmd, g_ctl_host.buf, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
    return;
  }
  if (g_bl_set_buf != g_ctl_dev.buf) {  // a new device buffer (the presenter's last frame has finished)
    VkDescriptorBufferInfo dbi{g_ctl_dev.buf, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = g_bl_set;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w.pBufferInfo = &dbi;
    vkUpdateDescriptorSets(g_core.dev, 1, &w, 0, nullptr);
    g_bl_set_buf = g_ctl_dev.buf;
    g_ctl_dev_fresh = false;
  }
  // the picture's blit wrote dst: read the region under the panel into [n, 2n)
  layout(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_2_TRANSFER_WRITE_BIT,
         VK_ACCESS_2_TRANSFER_READ_BIT);
  VkBufferImageCopy rb = bc;
  rb.bufferOffset = need;
  vkCmdCopyImageToBuffer(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_ctl_dev.buf, 1, &rb);
  layout(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_2_TRANSFER_WRITE_BIT);
  if (!g_ctl_dev_fresh) {
    VkBufferCopy cp{0, 0, need};
    vkCmdCopyBuffer(cmd, g_ctl_host.buf, g_ctl_dev.buf, 1, &cp);
    g_ctl_dev_fresh = true;
  }
  barrier(cmd, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
          VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_bl_pipe);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_bl_layout, 0, 1, &g_bl_set, 0, nullptr);
  const uint32_t push[2] = {uint32_t(n), input::kControlsAlpha};
  vkCmdPushConstants(cmd, g_bl_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, push);
  vkCmdDispatch(cmd, uint32_t((n + 255) / 256), 1, 1);
  barrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
          VK_ACCESS_2_TRANSFER_READ_BIT);
  vkCmdCopyBufferToImage(cmd, g_ctl_dev.buf, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rb);
}

}  // namespace wrc::gpu
