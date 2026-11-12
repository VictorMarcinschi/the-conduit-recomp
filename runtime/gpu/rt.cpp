// Ray tracing for the GX renderer (see rt.h). Vulkan ray queries from compute shaders; no ray
// tracing pipelines. The scene is rebuilt every frame: the game hands the renderer view-space
// geometry (per-draw XF position matrices are model * view), so nothing is static for us.
#include "gpu/rt.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "core/log.h"
#include "rt_ao_apply_comp.h"
#include "rt_ao_blur_comp.h"
#include "rt_ao_trace_comp.h"

namespace wrc::gpu::rt {
namespace {

// Capacity of one frame's scene. The world pass of level 03_01 has ~57,000 triangles.
constexpr uint32_t kMaxVerts = 1u << 20, kMaxTris = 1u << 19;

#define RTCHECK(x)                                                                              \
  do {                                                                                          \
    VkResult r_ = (x);                                                                          \
    if (r_ != VK_SUCCESS) fatal("Vulkan (rt): %s failed (%d) at %s:%d", #x, r_, __FILE__, __LINE__); \
  } while (0)

struct Buf {
  VkBuffer buf = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  uint8_t* map = nullptr;
  VkDeviceAddress addr = 0;
};
struct Img {
  VkImage img = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
};

struct State {
  bool ready = false;
  InitInfo in{};
  VkPhysicalDeviceMemoryProperties memprops{};
  VkPhysicalDeviceAccelerationStructureFeaturesKHR f_as{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
  VkPhysicalDeviceRayQueryFeaturesKHR f_rq{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
  PFN_vkCreateAccelerationStructureKHR create_as = nullptr;
  PFN_vkGetAccelerationStructureBuildSizesKHR build_sizes = nullptr;
  PFN_vkCmdBuildAccelerationStructuresKHR cmd_build = nullptr;
  PFN_vkGetAccelerationStructureDeviceAddressKHR as_address = nullptr;

  // scene
  std::vector<float> pos;      // view space, 3 per vertex
  std::vector<uint32_t> idx;   // 3 per triangle
  struct Attr {                // per vertex, read by the shaders at a hit (rt_ao_trace.comp)
    float u, v;
    uint32_t color;            // RGBA8, R in the low byte
    uint32_t tex;              // texture descriptor index, 0xFFFF none
  };
  std::vector<Attr> attr;
  bool overflow = false;
  // What a recorded pass keeps in use until the GPU has run it. Two sets: a frame can have two
  // world passes (level 01_01), and waiting for the first in the middle of the frame costs 10 fps.
  struct Slot {
    Buf vtx, ind, att, inst, blas_buf, tlas_buf, scratch;
    Buf lights;  // light_pos of the pass (rt_ao_trace.comp)
    VkDeviceAddress blas_scratch = 0, tlas_scratch = 0;
    VkAccelerationStructureKHR blas = VK_NULL_HANDLE, tlas = VK_NULL_HANDLE;
    VkDescriptorSet s_trace = VK_NULL_HANDLE;
  };
  static constexpr uint32_t kSlots = 2;
  Slot slot[kSlots];
  uint32_t used = 0;  // passes recorded and not collected
  Img normals, share;

  // AO
  bool want_ao = false;       // WRC_RT_AO=1
  uint32_t ao_res = 1, rays = 4, debug = 0;
  float radius = 1.5f, strength = 1.0f;
  bool gi = false;            // WRC_RT_GI=1
  float gi_strength = 1.0f;
  Img ao[2];
  // shadows of local lights (WRC_RT_SHADOWS=1)
  bool shadows = false;
  float sh_soft = 0.15f, sh_lamp = 0.5f, sh_strength = 1.0f;
  Img sh[2];                  // visibility, traced and filtered like the AO
  float light_pos[8][4] = {}; // this frame's local lights, view space
  uint32_t nlights = 0;
  bool light_logged = false;
  VkDescriptorSet s_shblur[2] = {};
  VkSampler sampler = VK_NULL_HANDLE;
  VkDescriptorPool pool = VK_NULL_HANDLE;
  VkDescriptorSetLayout l_trace = VK_NULL_HANDLE, l_blur = VK_NULL_HANDLE, l_apply = VK_NULL_HANDLE;
  VkPipelineLayout pl_trace = VK_NULL_HANDLE, pl_blur = VK_NULL_HANDLE, pl_apply = VK_NULL_HANDLE;
  VkPipeline p_trace = VK_NULL_HANDLE, p_blur = VK_NULL_HANDLE, p_apply = VK_NULL_HANDLE;
  VkDescriptorSet s_blur[2] = {}, s_apply = VK_NULL_HANDLE;
  VkQueryPool ts = VK_NULL_HANDLE;
  double ts_period_ns = 1.0;
  bool engaged_logged = false;

  // since the last stats line
  uint64_t n_pass = 0, n_frames = 0, n_tris = 0, n_lights = 0;
  double ms_build = 0, ms_ao = 0;
};
State g;
std::atomic<bool> g_on{true}, g_gi_on{true}, g_sh_on{true};

uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
  for (uint32_t i = 0; i < g.memprops.memoryTypeCount; ++i)
    if ((bits & (1u << i)) && (g.memprops.memoryTypes[i].propertyFlags & want) == want) return i;
  fatal("Vulkan (rt): no memory type 0x%X with flags 0x%X", bits, want);
}

Buf make_buf(VkDeviceSize size, VkBufferUsageFlags usage, bool host) {
  Buf b;
  VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  ci.size = size;
  ci.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
  RTCHECK(vkCreateBuffer(g.in.dev, &ci, nullptr, &b.buf));
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(g.in.dev, b.buf, &req);
  VkMemoryAllocateFlagsInfo fi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
  fi.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.pNext = &fi;
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = mem_type(req.memoryTypeBits, host ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                                         : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  RTCHECK(vkAllocateMemory(g.in.dev, &ai, nullptr, &b.mem));
  RTCHECK(vkBindBufferMemory(g.in.dev, b.buf, b.mem, 0));
  if (host) RTCHECK(vkMapMemory(g.in.dev, b.mem, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&b.map)));
  VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
  da.buffer = b.buf;
  b.addr = vkGetBufferDeviceAddress(g.in.dev, &da);
  return b;
}

Img make_img(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage) {
  Img im;
  VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.imageType = VK_IMAGE_TYPE_2D;
  ci.format = fmt;
  ci.extent = {w, h, 1};
  ci.mipLevels = ci.arrayLayers = 1;
  ci.samples = VK_SAMPLE_COUNT_1_BIT;
  ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  ci.usage = usage;
  RTCHECK(vkCreateImage(g.in.dev, &ci, nullptr, &im.img));
  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(g.in.dev, im.img, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  RTCHECK(vkAllocateMemory(g.in.dev, &ai, nullptr, &im.mem));
  RTCHECK(vkBindImageMemory(g.in.dev, im.img, im.mem, 0));
  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = im.img;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = fmt;
  vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  RTCHECK(vkCreateImageView(g.in.dev, &vi, nullptr, &im.view));
  return im;
}

void image_barrier(VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to,
                   VkPipelineStageFlags2 src, VkAccessFlags2 srca, VkPipelineStageFlags2 dst, VkAccessFlags2 dsta) {
  VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
  b.srcStageMask = src;
  b.srcAccessMask = srca;
  b.dstStageMask = dst;
  b.dstAccessMask = dsta;
  b.oldLayout = from;
  b.newLayout = to;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {aspect, 0, 1, 0, 1};
  VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  di.imageMemoryBarrierCount = 1;
  di.pImageMemoryBarriers = &b;
  vkCmdPipelineBarrier2(cmd, &di);
}

void mem_barrier(VkCommandBuffer cmd, VkPipelineStageFlags2 src, VkAccessFlags2 srca, VkPipelineStageFlags2 dst,
                 VkAccessFlags2 dsta) {
  VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
  b.srcStageMask = src;
  b.srcAccessMask = srca;
  b.dstStageMask = dst;
  b.dstAccessMask = dsta;
  VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  di.memoryBarrierCount = 1;
  di.pMemoryBarriers = &b;
  vkCmdPipelineBarrier2(cmd, &di);
}

VkDescriptorSetLayout set_layout(const VkDescriptorType* types, uint32_t n) {
  VkDescriptorSetLayoutBinding b[12]{};
  for (uint32_t i = 0; i < n; ++i) b[i] = {i, types[i], 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  ci.bindingCount = n;
  ci.pBindings = b;
  VkDescriptorSetLayout l;
  RTCHECK(vkCreateDescriptorSetLayout(g.in.dev, &ci, nullptr, &l));
  return l;
}

VkPipelineLayout pipe_layout(VkDescriptorSetLayout l, uint32_t push_bytes, VkDescriptorSetLayout second = VK_NULL_HANDLE) {
  VkPushConstantRange r{VK_SHADER_STAGE_COMPUTE_BIT, 0, push_bytes};
  VkDescriptorSetLayout ls[2] = {l, second};
  VkPipelineLayoutCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  ci.setLayoutCount = second ? 2 : 1;
  ci.pSetLayouts = ls;
  ci.pushConstantRangeCount = 1;
  ci.pPushConstantRanges = &r;
  VkPipelineLayout pl;
  RTCHECK(vkCreatePipelineLayout(g.in.dev, &ci, nullptr, &pl));
  return pl;
}

VkPipeline compute(const uint32_t* code, size_t bytes, VkPipelineLayout layout) {
  VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  mi.codeSize = bytes;
  mi.pCode = code;
  VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
  ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  RTCHECK(vkCreateShaderModule(g.in.dev, &mi, nullptr, &ci.stage.module));
  ci.stage.pName = "main";
  ci.layout = layout;
  VkPipeline p;
  RTCHECK(vkCreateComputePipelines(g.in.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &p));
  return p;
}

VkDescriptorSet alloc_set(VkDescriptorSetLayout l) {
  VkDescriptorSetAllocateInfo a{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  a.descriptorPool = g.pool;
  a.descriptorSetCount = 1;
  a.pSetLayouts = &l;
  VkDescriptorSet s;
  RTCHECK(vkAllocateDescriptorSets(g.in.dev, &a, &s));
  return s;
}

void write_image(VkDescriptorSet set, uint32_t binding, VkDescriptorType type, VkImageView view, VkImageLayout layout) {
  VkDescriptorImageInfo ii{type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ? g.sampler : VK_NULL_HANDLE, view, layout};
  VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  w.dstSet = set;
  w.dstBinding = binding;
  w.descriptorCount = 1;
  w.descriptorType = type;
  w.pImageInfo = &ii;
  vkUpdateDescriptorSets(g.in.dev, 1, &w, 0, nullptr);
}

float env_float(const char* name, float def, float lo, float hi) {
  const char* e = std::getenv(name);
  return e && *e ? std::clamp(float(std::atof(e)), lo, hi) : def;
}

// The two build descriptions; sizes are asked for the capacity, builds give the frame's counts.
VkAccelerationStructureGeometryKHR tri_geometry(const State::Slot& sl, uint32_t nverts) {
  VkAccelerationStructureGeometryKHR geo{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
  geo.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
  geo.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
  auto& t = geo.geometry.triangles;
  t.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
  t.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
  t.vertexData.deviceAddress = sl.vtx.addr;
  t.vertexStride = 12;
  t.maxVertex = nverts ? nverts - 1 : 0;
  t.indexType = VK_INDEX_TYPE_UINT32;
  t.indexData.deviceAddress = sl.ind.addr;
  return geo;
}
VkAccelerationStructureGeometryKHR inst_geometry(const State::Slot& sl) {
  VkAccelerationStructureGeometryKHR geo{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
  geo.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
  geo.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
  geo.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
  geo.geometry.instances.data.deviceAddress = sl.inst.addr;
  return geo;
}
VkAccelerationStructureBuildGeometryInfoKHR build_info(bool top, const VkAccelerationStructureGeometryKHR* geo) {
  VkAccelerationStructureBuildGeometryInfoKHR bi{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
  bi.type = top ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
  bi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;  // rebuilt every frame
  bi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
  bi.geometryCount = 1;
  bi.pGeometries = geo;
  return bi;
}
}  // namespace

namespace {
bool env_on(const char* name) {
  const char* e = std::getenv(name);
  return e && *e == '1';
}
}  // namespace

bool requested() { return env_on("WRC_RT_AO") || env_on("WRC_RT_SHADOWS"); }
bool shadows_requested() { return env_on("WRC_RT_SHADOWS"); }

bool device_support(VkPhysicalDevice phys) {
  uint32_t n = 0;
  vkEnumerateDeviceExtensionProperties(phys, nullptr, &n, nullptr);
  std::vector<VkExtensionProperties> ep(n);
  vkEnumerateDeviceExtensionProperties(phys, nullptr, &n, ep.data());
  const char* need[] = {VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME,
                        VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME};
  for (const char* name : need) {
    bool have = false;
    for (auto& e : ep) have |= std::strcmp(e.extensionName, name) == 0;
    if (!have) {
      log_write(LogLevel::Warn, "ray tracing: off, the GPU has no %s", name);
      return false;
    }
  }
  VkPhysicalDeviceAccelerationStructureFeaturesKHR fa{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
  VkPhysicalDeviceRayQueryFeaturesKHR fr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
  VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  fa.pNext = &fr;
  fr.pNext = &f12;
  VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  f2.pNext = &fa;
  vkGetPhysicalDeviceFeatures2(phys, &f2);
  if (!fa.accelerationStructure || !fr.rayQuery || !f12.bufferDeviceAddress) {
    log_write(LogLevel::Warn, "ray tracing: off, the GPU lacks a feature (acceleration structures %u, ray query %u, buffer device address %u)",
              fa.accelerationStructure, fr.rayQuery, f12.bufferDeviceAddress);
    return false;
  }
  return true;
}

void device_enable(std::vector<const char*>& exts, void** chain) {
  exts.push_back(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
  exts.push_back(VK_KHR_RAY_QUERY_EXTENSION_NAME);
  exts.push_back(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
  g.f_as.accelerationStructure = VK_TRUE;
  g.f_rq.rayQuery = VK_TRUE;
  g.f_as.pNext = &g.f_rq;
  g.f_rq.pNext = *chain;
  *chain = &g.f_as;
}

void init(const InitInfo& info, VkCommandBuffer cmd) {
  g.in = info;
  VkDevice dev = info.dev;
  vkGetPhysicalDeviceMemoryProperties(info.phys, &g.memprops);
  g.create_as = reinterpret_cast<PFN_vkCreateAccelerationStructureKHR>(vkGetDeviceProcAddr(dev, "vkCreateAccelerationStructureKHR"));
  g.build_sizes = reinterpret_cast<PFN_vkGetAccelerationStructureBuildSizesKHR>(
      vkGetDeviceProcAddr(dev, "vkGetAccelerationStructureBuildSizesKHR"));
  g.cmd_build = reinterpret_cast<PFN_vkCmdBuildAccelerationStructuresKHR>(vkGetDeviceProcAddr(dev, "vkCmdBuildAccelerationStructuresKHR"));
  g.as_address = reinterpret_cast<PFN_vkGetAccelerationStructureDeviceAddressKHR>(
      vkGetDeviceProcAddr(dev, "vkGetAccelerationStructureDeviceAddressKHR"));
  if (!g.create_as || !g.build_sizes || !g.cmd_build || !g.as_address) fatal("Vulkan (rt): acceleration structure functions missing");

  VkPhysicalDeviceAccelerationStructurePropertiesKHR ap{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
  VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
  p2.pNext = &ap;
  vkGetPhysicalDeviceProperties2(info.phys, &p2);
  g.ts_period_ns = p2.properties.limits.timestampPeriod;

  // ---- scene ----
  const VkBufferUsageFlags in_use = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
  VkAccelerationStructureBuildSizesInfoKHR bs{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR}, ts = bs;
  for (State::Slot& sl : g.slot) {
  sl.vtx = make_buf(VkDeviceSize(kMaxVerts) * 12, in_use, true);
  sl.ind = make_buf(VkDeviceSize(kMaxTris) * 12, in_use | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
  sl.att = make_buf(VkDeviceSize(kMaxVerts) * sizeof(State::Attr), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
  sl.inst = make_buf(sizeof(VkAccelerationStructureInstanceKHR), in_use, true);
  VkAccelerationStructureGeometryKHR tg = tri_geometry(sl, kMaxVerts), ig = inst_geometry(sl);
  VkAccelerationStructureBuildGeometryInfoKHR bb = build_info(false, &tg), tb = build_info(true, &ig);
  uint32_t max_tris = kMaxTris, one = 1;
  g.build_sizes(dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bb, &max_tris, &bs);
  g.build_sizes(dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &tb, &one, &ts);
  const VkBufferUsageFlags as_use = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR;
  sl.blas_buf = make_buf(bs.accelerationStructureSize, as_use, false);
  sl.tlas_buf = make_buf(ts.accelerationStructureSize, as_use, false);
  const VkDeviceSize al = std::max<VkDeviceSize>(ap.minAccelerationStructureScratchOffsetAlignment, 16);
  auto up = [al](VkDeviceSize x) { return (x + al - 1) / al * al; };
  sl.scratch = make_buf(up(bs.buildScratchSize) + up(ts.buildScratchSize) + al, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
  sl.blas_scratch = up(sl.scratch.addr);
  sl.tlas_scratch = sl.blas_scratch + up(bs.buildScratchSize);
  VkAccelerationStructureCreateInfoKHR ci{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
  ci.buffer = sl.blas_buf.buf;
  ci.size = bs.accelerationStructureSize;
  ci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
  RTCHECK(g.create_as(dev, &ci, nullptr, &sl.blas));
  ci.buffer = sl.tlas_buf.buf;
  ci.size = ts.accelerationStructureSize;
  ci.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
  RTCHECK(g.create_as(dev, &ci, nullptr, &sl.tlas));
  VkAccelerationStructureDeviceAddressInfoKHR ai{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
  ai.accelerationStructure = sl.blas;
  VkAccelerationStructureInstanceKHR inst{};
  inst.transform.matrix[0][0] = inst.transform.matrix[1][1] = inst.transform.matrix[2][2] = 1.0f;
  inst.mask = 0xFF;
  inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
  inst.accelerationStructureReference = g.as_address(dev, &ai);
  std::memcpy(sl.inst.map, &inst, sizeof inst);
  sl.lights = make_buf(sizeof g.light_pos, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
  }

  const uint32_t S = info.scale, fw = info.efb_w * S, fh = info.efb_h * S;
  g.normals = make_img(fw, fh, kNormalsFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
  image_barrier(cmd, g.normals.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
  g.share = make_img(fw, fh, kShareFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
  image_barrier(cmd, g.share.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
  g.want_ao = env_on("WRC_RT_AO");
  g.shadows = env_on("WRC_RT_SHADOWS");
  g.sh_soft = env_float("WRC_RT_SHADOW_SOFT", 0.15f, 0.001f, 5.0f);
  g.sh_lamp = env_float("WRC_RT_SHADOW_LAMP", 0.5f, 0.0f, 10.0f);
  g.sh_strength = env_float("WRC_RT_SHADOW_STRENGTH", 1.0f, 0.0f, 1.0f);

  // ---- AO ----
  // Traced at up to 2x the EFB (WRC_RT_AO_RES=n: n x, at most the internal resolution).
  uint32_t res = std::min(S, 2u);
  if (const char* e = std::getenv("WRC_RT_AO_RES")) res = std::clamp(uint32_t(std::atoi(e)), 1u, S);
  g.ao_res = res;
  g.rays = uint32_t(env_float("WRC_RT_AO_RAYS", 4, 1, 64));
  g.radius = env_float("WRC_RT_AO_RADIUS", 1.5f, 0.05f, 50.0f);
  g.strength = env_float("WRC_RT_AO_STRENGTH", 1.0f, 0.0f, 1.0f);
  g.debug = std::getenv("WRC_RT_AO_DEBUG") ? 1 : 0;
  if (const char* e = std::getenv("WRC_RT_GI")) g.gi = *e == '1';
  g.gi_strength = env_float("WRC_RT_GI_STRENGTH", 1.0f, 0.0f, 4.0f);
  for (Img& im : g.ao) {  // RGB: what the colour is multiplied by (visibility + bounce), A: view distance
    im = make_img(info.efb_w * res, info.efb_h * res, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    image_barrier(cmd, im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_NONE, 0,
                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  }
  for (Img& im : g.sh) {  // RGB: visibility of the pixel's local light, A: view distance
    im = make_img(info.efb_w * res, info.efb_h * res, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    image_barrier(cmd, im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_NONE, 0,
                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  }
  VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  si.magFilter = si.minFilter = VK_FILTER_NEAREST;
  si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  RTCHECK(vkCreateSampler(dev, &si, nullptr, &g.sampler));
  VkDescriptorPoolSize ps[4] = {{VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 2},
                                {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 14},
                                {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 8},
                                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 6}};
  VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dp.maxSets = 7;
  dp.poolSizeCount = 4;
  dp.pPoolSizes = ps;
  RTCHECK(vkCreateDescriptorPool(dev, &dp, nullptr, &g.pool));
  const VkDescriptorType kCis = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kSi = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  const VkDescriptorType kSb = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  const VkDescriptorType tt[9] = {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, kCis, kCis, kSi, kSb, kSb, kSb, kCis, kSi};
  const VkDescriptorType bt[2] = {kCis, kSi};
  const VkDescriptorType at[5] = {kSi, kCis, kCis, kCis, kCis};
  g.l_trace = set_layout(tt, 9);
  g.l_blur = set_layout(bt, 2);
  g.l_apply = set_layout(at, 5);
  g.pl_trace = pipe_layout(g.l_trace, 92, info.tex_layout);
  g.pl_blur = pipe_layout(g.l_blur, 24);
  g.pl_apply = pipe_layout(g.l_apply, 56);
  g.p_trace = compute(rt_ao_trace_comp, sizeof rt_ao_trace_comp, g.pl_trace);
  g.p_blur = compute(rt_ao_blur_comp, sizeof rt_ao_blur_comp, g.pl_blur);
  g.p_apply = compute(rt_ao_apply_comp, sizeof rt_ao_apply_comp, g.pl_apply);

  for (State::Slot& sl : g.slot) {
  sl.s_trace = alloc_set(g.l_trace);
  {
    VkWriteDescriptorSetAccelerationStructureKHR wa{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    wa.accelerationStructureCount = 1;
    wa.pAccelerationStructures = &sl.tlas;
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.pNext = &wa;
    w.dstSet = sl.s_trace;
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);
  }
  write_image(sl.s_trace, 1, kCis, info.depth_view, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL);
  write_image(sl.s_trace, 2, kCis, g.normals.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  write_image(sl.s_trace, 3, kSi, g.ao[0].view, VK_IMAGE_LAYOUT_GENERAL);
  {
    VkDescriptorBufferInfo bi[3] = {{sl.ind.buf, 0, VK_WHOLE_SIZE}, {sl.att.buf, 0, VK_WHOLE_SIZE}, {sl.lights.buf, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = sl.s_trace;
    w.dstBinding = 4;
    w.descriptorCount = 3;
    w.descriptorType = kSb;
    w.pBufferInfo = bi;
    vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);
  }
  write_image(sl.s_trace, 7, kCis, g.share.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  write_image(sl.s_trace, 8, kSi, g.sh[0].view, VK_IMAGE_LAYOUT_GENERAL);
  }
  for (int i = 0; i < 2; ++i) {
    g.s_blur[i] = alloc_set(g.l_blur);
    write_image(g.s_blur[i], 0, kCis, g.ao[i].view, VK_IMAGE_LAYOUT_GENERAL);
    write_image(g.s_blur[i], 1, kSi, g.ao[1 - i].view, VK_IMAGE_LAYOUT_GENERAL);
    g.s_shblur[i] = alloc_set(g.l_blur);
    write_image(g.s_shblur[i], 0, kCis, g.sh[i].view, VK_IMAGE_LAYOUT_GENERAL);
    write_image(g.s_shblur[i], 1, kSi, g.sh[1 - i].view, VK_IMAGE_LAYOUT_GENERAL);
  }
  g.s_apply = alloc_set(g.l_apply);
  write_image(g.s_apply, 0, kSi, info.color_view, VK_IMAGE_LAYOUT_GENERAL);
  write_image(g.s_apply, 1, kCis, info.depth_view, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL);
  write_image(g.s_apply, 2, kCis, g.ao[0].view, VK_IMAGE_LAYOUT_GENERAL);
  write_image(g.s_apply, 3, kCis, g.sh[0].view, VK_IMAGE_LAYOUT_GENERAL);
  write_image(g.s_apply, 4, kCis, g.share.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

  VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
  qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
  qi.queryCount = 3 * State::kSlots;
  RTCHECK(vkCreateQueryPool(dev, &qi, nullptr, &g.ts));

  g.pos.reserve(size_t(kMaxVerts) * 3);
  g.idx.reserve(size_t(kMaxTris) * 3);
  g.attr.reserve(kMaxVerts);
  g.ready = true;
  log_write(LogLevel::Info,
            "ray tracing: on (ray queries). Scene up to %u triangles (%.0f MB structure, %.0f MB scratch), normals target %ux%u",
            kMaxTris, bs.accelerationStructureSize / 1048576.0, bs.buildScratchSize / 1048576.0, fw, fh);
  if (g.want_ao)
    log_write(LogLevel::Info, "RT AO: ready, traced at %ux%u (%ux the EFB), %u rays per pixel, radius %.2f, strength %.2f%s; F6 toggles",
              info.efb_w * res, info.efb_h * res, res, g.rays, g.radius, g.strength, g.debug ? ", debug view" : "");
  if (g.shadows)
    log_write(LogLevel::Info,
              "RT shadows: ready (the game's local lights), traced at %ux%u, source radius %.2f, lamp housing %.2f, strength %.2f; F8 toggles",
              info.efb_w * res, info.efb_h * res, g.sh_soft, g.sh_lamp, g.sh_strength);
  if (g.gi) log_write(LogLevel::Info, "RT bounce light: ready (with the AO rays), strength %.2f; F7 toggles", g.gi_strength);
}

bool ready() { return g.ready; }
namespace {
bool ao_on() { return g.want_ao && g_on.load(std::memory_order_relaxed); }
bool sh_on() { return g.shadows && g_sh_on.load(std::memory_order_relaxed); }
}  // namespace
bool enabled() { return g.ready && (ao_on() || sh_on()); }
void toggle() {
  if (!g.ready || !g.want_ao) {
    log_write(LogLevel::Info, "RT AO: not available in this run (start with WRC_RT_AO=1)");
    return;
  }
  bool on = !g_on.load();
  g_on.store(on);
  log_write(LogLevel::Info, "RT AO: %s", on ? "on" : "off");
}

void toggle_gi() {
  if (!g.ready || !g.gi || !g.want_ao) {
    log_write(LogLevel::Info, "RT bounce light: not available in this run (start with WRC_RT_AO=1 WRC_RT_GI=1)");
    return;
  }
  bool on = !g_gi_on.load();
  g_gi_on.store(on);
  log_write(LogLevel::Info, "RT bounce light: %s", on ? "on" : "off");
}

void toggle_shadows() {
  if (!g.ready || !g.shadows) {
    log_write(LogLevel::Info, "RT shadows: not available in this run (start with WRC_RT_SHADOWS=1)");
    return;
  }
  bool on = !g_sh_on.load();
  g_sh_on.store(on);
  log_write(LogLevel::Info, "RT shadows: %s", on ? "on" : "off");
}

VkImageView normals_view() { return g.normals.view; }
VkImageView share_view() { return g.share.view; }

void scene_begin() {
  g.nlights = 0;
  g.pos.clear();
  g.idx.clear();
  g.attr.clear();
  g.overflow = false;
}

namespace {
inline float xff(const uint32_t* xf, uint32_t a) {
  float f;
  std::memcpy(&f, &xf[a], 4);
  return f;
}
inline float row4(const uint32_t* xf, uint32_t a, const float* s) {
  return xff(xf, a) * s[0] + xff(xf, a + 1) * s[1] + xff(xf, a + 2) * s[2] + xff(xf, a + 3) * s[3];
}
// XF register colour (R in the high byte) -> RGBA8 with R in the low byte
inline uint32_t reg_rgba(uint32_t v) { return (v >> 24) | ((v >> 8) & 0xFF00) | ((v << 8) & 0xFF0000) | (v << 24); }
inline uint32_t mul_rgba(uint32_t a, uint32_t b) {
  uint32_t r = 0;
  for (int s = 0; s < 32; s += 8) r |= ((((a >> s) & 255) * ((b >> s) & 255) + 127) / 255) << s;
  return r;
}
}  // namespace

void scene_add(const HostVertex* verts, uint32_t nverts, const uint32_t* indices, uint32_t nindices, const uint32_t* xf,
               const Material& mat) {
  const uint32_t base = uint32_t(g.pos.size() / 3);
  if (base + nverts > kMaxVerts || g.idx.size() + nindices > size_t(kMaxTris) * 3) {
    if (!g.overflow) log_once(0x7E0A0001ull, LogLevel::Warn, "ray tracing: scene larger than %u triangles, the rest is left out", kMaxTris);
    g.overflow = true;
    return;
  }
  // Position matrix: per vertex (PNMTXIDX) or MATINDEX A bits 0-5; rows at XF memory index * 4.
  const uint32_t def = xf[0x1018] & 63;
  uint32_t cur = ~0u;
  float m[12];
  g.pos.resize(g.pos.size() + size_t(nverts) * 3);
  float* out = g.pos.data() + size_t(base) * 3;
  for (uint32_t i = 0; i < nverts; ++i, out += 3) {
    const HostVertex& v = verts[i];
    uint32_t pm = v.mtx[0] & 0xFF;
    pm = pm == 0xFF ? def : pm & 63;
    if (pm != cur) {
      std::memcpy(m, xf + pm * 4, sizeof m);
      cur = pm;
    }
    out[0] = m[0] * v.pos[0] + m[1] * v.pos[1] + m[2] * v.pos[2] + m[3];
    out[1] = m[4] * v.pos[0] + m[5] * v.pos[1] + m[6] * v.pos[2] + m[7];
    out[2] = m[8] * v.pos[0] + m[9] * v.pos[1] + m[10] * v.pos[2] + m[11];
  }
  const size_t i0 = g.idx.size();
  g.idx.resize(i0 + nindices);
  for (uint32_t i = 0; i < nindices; ++i) g.idx[i0 + i] = base + indices[i];

  // What a ray sees at a hit. Colour: channel 0 as gx_uber.vert's lit() without the lights
  // (ctrl bit 0 material from vertex, 1 lighting on, 6 ambient from vertex).
  const uint32_t ctrl = xf[0x100E], matreg = reg_rgba(xf[0x100C]), ambreg = reg_rgba(xf[0x100A]);
  const bool has_col = mat.vertex_flags & kHasCol0;
  // Texture coordinate: regular texgen from a texture coordinate (source 5-12), its matrix and the
  // optional post-transform, as gx_uber.vert.
  const int tg = mat.texgen;
  const uint32_t gen = tg >= 0 ? xf[0x1040 + tg] : 0, src = (gen >> 7) & 31;
  const bool uv_ok = tg >= 0 && ((gen >> 4) & 7) == 0 && src >= 5 && src <= 12 && mat.tex != 0xFFFF;
  const bool post_on = xf[0x1012] & 1;
  const uint32_t post = tg >= 0 ? xf[0x1050 + tg] : 0;
  g.attr.resize(g.attr.size() + nverts);
  State::Attr* a = g.attr.data() + base;
  for (uint32_t i = 0; i < nverts; ++i, ++a) {
    const HostVertex& v = verts[i];
    const uint32_t vcol = has_col ? v.col0 : 0xFFFFFFFFu;
    const uint32_t m = (ctrl & 1) ? vcol : matreg;
    a->color = (ctrl & 2) ? mul_rgba(m, (ctrl & 0x40) ? vcol : ambreg) : m;
    a->tex = uv_ok ? mat.tex : 0xFFFF;
    a->u = a->v = 0;
    if (!uv_ok) continue;
    const uint32_t t = src - 5, slot = 1 + uint32_t(tg);
    const float s[4] = {v.tc[2 * t], v.tc[2 * t + 1], 1.0f, 1.0f};
    uint32_t pv = slot <= 3 ? (v.mtx[0] >> (8 * slot)) & 255 : slot <= 7 ? (v.mtx[1] >> (8 * (slot - 4))) & 255 : v.mtx[2] & 255;
    if (pv == 255) pv = slot <= 4 ? (xf[0x1018] >> (6 * slot)) & 63 : (xf[0x1019] >> (6 * (slot - 5))) & 63;
    const uint32_t mi = (pv & 63) * 4;
    float r[4] = {row4(xf, mi, s), row4(xf, mi + 4, s), (gen & 2) ? row4(xf, mi + 8, s) : 1.0f, 1.0f};
    if (post_on) {
      const uint32_t pa = 0x500 + (post & 63) * 4;
      const float q[3] = {row4(xf, pa, r), row4(xf, pa + 4, r), row4(xf, pa + 8, r)};
      r[0] = q[0], r[1] = q[1], r[2] = q[2];
    }
    const float inv = r[2] != 0.0f ? 1.0f / r[2] : 1.0f;
    a->u = r[0] * inv;
    a->v = r[1] * inv;
  }
}

uint32_t scene_triangles() { return uint32_t(g.idx.size() / 3); }

uint32_t light_slot(const uint32_t* xf) {
  if (!sh_on()) return 0;
  const uint32_t ctrl = xf[0x100E];
  if (!(ctrl & 2) || ((ctrl >> 9) & 3) != 3) return 0;  // lighting off, or no distance attenuation
  const uint32_t mask = ((ctrl >> 2) & 15) | (((ctrl >> 11) & 15) << 4);
  for (uint32_t l = 0; l < 8; ++l) {
    const uint32_t base = 0x600 + 16 * l;
    if (!(mask & (1u << l)) || (xff(xf, base + 8) == 0.0f && xff(xf, base + 9) == 0.0f)) continue;
    const float p[3] = {xff(xf, base + 10), xff(xf, base + 11), xff(xf, base + 12)};
    if (!(std::fabs(p[0]) + std::fabs(p[1]) + std::fabs(p[2]) < 1e4f)) continue;  // a direction, not a place
    for (uint32_t i = 0; i < g.nlights; ++i) {
      const float* q = g.light_pos[i];
      if (std::fabs(q[0] - p[0]) + std::fabs(q[1] - p[1]) + std::fabs(q[2] - p[2]) < 0.05f) return i + 1;
    }
    if (g.nlights == 8) {
      log_once(0x7E0A0003ull, LogLevel::Warn, "RT shadows: more than 8 local lights in a frame, the rest cast none");
      return 0;
    }
    std::memcpy(g.light_pos[g.nlights], p, sizeof p);
    if (!g.light_logged) {
      g.light_logged = true;
      log_write(LogLevel::Info,
                "RT shadows: engaged. First local light at view (%.2f, %.2f, %.2f), colour 0x%06X, distance attenuation %.4g %.4g %.4g",
                p[0], p[1], p[2], xf[base + 3] >> 8, xff(xf, base + 7), xff(xf, base + 8), xff(xf, base + 9));
    }
    return ++g.nlights;
  }
  return 0;
}

bool record_ao(VkCommandBuffer cmd, const View& view) {
  const uint32_t ntri = scene_triangles(), nvert = uint32_t(g.pos.size() / 3);
  if (!ntri) return false;
  if (g.used == State::kSlots) {
    log_once(0x7E0A0002ull, LogLevel::Warn, "RT AO: a second pass before the first was submitted and waited for: left out");
    return false;
  }
  State::Slot& sl = g.slot[g.used];
  const uint32_t q0 = 3 * g.used++;
  std::memcpy(sl.vtx.map, g.pos.data(), g.pos.size() * 4);
  std::memcpy(sl.ind.map, g.idx.data(), g.idx.size() * 4);
  const bool ao = ao_on(), gi = ao && g.gi && g_gi_on.load(std::memory_order_relaxed);
  const bool shadows = sh_on() && g.nlights != 0;
  if (shadows) std::memcpy(sl.lights.map, g.light_pos, sizeof g.light_pos);
  if (gi) std::memcpy(sl.att.map, g.attr.data(), g.attr.size() * sizeof(State::Attr));

  vkCmdResetQueryPool(cmd, g.ts, q0, 3);
  vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g.ts, q0);

  // ---- scene: one bottom-level structure of the frame's triangles, one instance ----
  const VkPipelineStageFlags2 kBuild = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
  VkAccelerationStructureGeometryKHR tg = tri_geometry(sl, nvert), ig = inst_geometry(sl);
  VkAccelerationStructureBuildGeometryInfoKHR bb = build_info(false, &tg), tb = build_info(true, &ig);
  bb.dstAccelerationStructure = sl.blas;
  bb.scratchData.deviceAddress = sl.blas_scratch;
  tb.dstAccelerationStructure = sl.tlas;
  tb.scratchData.deviceAddress = sl.tlas_scratch;
  VkAccelerationStructureBuildRangeInfoKHR br{ntri, 0, 0, 0}, tr{1, 0, 0, 0};
  const VkAccelerationStructureBuildRangeInfoKHR* pbr = &br;
  const VkAccelerationStructureBuildRangeInfoKHR* ptr = &tr;
  // the previous frame's trace read the structures (already complete: every pass is waited for)
  g.cmd_build(cmd, 1, &bb, &pbr);
  mem_barrier(cmd, kBuild, VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR, kBuild, VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
  g.cmd_build(cmd, 1, &tb, &ptr);
  mem_barrier(cmd, kBuild, VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
              VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
  vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g.ts, q0 + 1);

  // ---- AO ----
  const VkPipelineStageFlags2 kComp = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
  const VkPipelineStageFlags2 kDepthStages = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
  image_barrier(cmd, g.in.depth, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL, kDepthStages, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, kComp,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
  image_barrier(cmd, g.normals.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kComp, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
  image_barrier(cmd, g.share.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kComp, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
  const int32_t S = int32_t(g.in.scale), A = int32_t(g.ao_res);
  const int32_t x0 = std::clamp(view.rect[0], 0, int32_t(g.in.efb_w)), y0 = std::clamp(view.rect[1], 0, int32_t(g.in.efb_h));
  const int32_t x1 = std::clamp(view.rect[2], x0, int32_t(g.in.efb_w)), y1 = std::clamp(view.rect[3], y0, int32_t(g.in.efb_h));
  const float inv24 = 1.0f / 16777216.0f;
  struct {
    float proj0[4], proj1[4], vp[4];
    int32_t rect[4];
    float full_per_ao, inv_scale, radius;
    uint32_t rays;
    float gi;  // bounce light strength, 0 off
    float soft, lamp;  // shadows: source radius (0 off), lamp housing distance
  } tp{{view.proj[0], view.proj[1], view.proj[2], view.proj[3]},
       {view.proj[4], view.proj[5], view.zr * inv24, view.fz * inv24},
       {view.wd, view.ht, view.xo, view.yo},
       {x0 * A, y0 * A, x1 * A, y1 * A},
       float(S) / float(A), 1.0f / float(S), g.radius, ao ? g.rays : 0u, gi ? g.gi_strength : 0.0f,
       shadows ? g.sh_soft : 0.0f, g.sh_lamp};
  static_assert(sizeof tp == 92);
  const uint32_t aw = uint32_t(x1 - x0) * A, ah = uint32_t(y1 - y0) * A;
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.p_trace);
  const VkDescriptorSet trace_sets[2] = {sl.s_trace, g.in.tex_set};
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.pl_trace, 0, 2, trace_sets, 0, nullptr);
  vkCmdPushConstants(cmd, g.pl_trace, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof tp, &tp);
  vkCmdDispatch(cmd, (aw + 7) / 8, (ah + 7) / 8, 1);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.p_blur);
  for (int i = 0; i < 2; ++i) {  // horizontal into ao[1], vertical back into ao[0]
    mem_barrier(cmd, kComp, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, kComp,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    int32_t bp[6] = {tp.rect[0], tp.rect[1], tp.rect[2], tp.rect[3], i == 0, i == 1};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.pl_blur, 0, 1, &g.s_blur[i], 0, nullptr);
    vkCmdPushConstants(cmd, g.pl_blur, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof bp, bp);
    vkCmdDispatch(cmd, (aw + 7) / 8, (ah + 7) / 8, 1);
    if (shadows) {
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.pl_blur, 0, 1, &g.s_shblur[i], 0, nullptr);
      vkCmdDispatch(cmd, (aw + 7) / 8, (ah + 7) / 8, 1);
    }
  }
  mem_barrier(cmd, kComp, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, kComp, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
  const VkPipelineStageFlags2 kColStage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
  image_barrier(cmd, g.in.color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, kColStage,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kComp, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  struct {
    float proj1[4];
    int32_t rect[4];
    float ao_per_full, strength, fade0, fade1;
    uint32_t debug;
    float shadow;
  } ap{{tp.proj1[0], tp.proj1[1], tp.proj1[2], tp.proj1[3]}, {x0 * S, y0 * S, x1 * S, y1 * S}, float(A) / float(S),
       ao ? g.strength : 0.0f, 60.0f, 120.0f, g.debug, shadows ? g.sh_strength : 0.0f};
  static_assert(sizeof ap == 56);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.p_apply);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.pl_apply, 0, 1, &g.s_apply, 0, nullptr);
  vkCmdPushConstants(cmd, g.pl_apply, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof ap, &ap);
  vkCmdDispatch(cmd, (uint32_t(x1 - x0) * S + 7) / 8, (uint32_t(y1 - y0) * S + 7) / 8, 1);
  image_barrier(cmd, g.in.color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kComp,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, kColStage,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
  image_barrier(cmd, g.in.depth, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, kComp, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, kDepthStages,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
  image_barrier(cmd, g.normals.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kComp, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, kColStage,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
  image_barrier(cmd, g.share.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kComp, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, kColStage,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
  vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g.ts, q0 + 2);

  ++g.n_pass;
  g.n_tris += ntri;
  if (shadows) g.n_lights += g.nlights;
  if (ao && !g.engaged_logged) {
    g.engaged_logged = true;
    log_write(LogLevel::Info,
              "RT AO: engaged. World pass %dx%d at (%d,%d), projection %.3f %.3f near %.3f, %u triangles / %u vertices in the scene",
              x1 - x0, y1 - y0, x0, y0, view.proj[0], view.proj[2], -view.proj[5], ntri, nvert);
  }
  return true;
}

bool pass_pending() { return g.used == State::kSlots; }

void collect() {
  if (!g.used) return;
  for (uint32_t k = 0; k < g.used; ++k) {
    uint64_t t[3] = {};
    if (vkGetQueryPoolResults(g.in.dev, g.ts, 3 * k, 3, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[2] >= t[1] &&
        t[1] >= t[0]) {
      g.ms_build += double(t[1] - t[0]) * g.ts_period_ns / 1e6;
      g.ms_ao += double(t[2] - t[1]) * g.ts_period_ns / 1e6;
    }
  }
  g.used = 0;
  ++g.n_frames;
}

int stats_line(char* buf, size_t size) {
  if (!g.n_pass || !g.n_frames) return 0;
  const double f = double(g.n_frames);  // waits with a pass: one per frame, or one per pass when a third pass forced a wait
  int k = std::snprintf(buf, size, " | RT %s %.2f ms GPU per frame (scene build %.2f, trace + filter + apply %.2f; %llu triangles, %.2f passes",
                        g.want_ao && g.shadows ? "AO + shadows" : g.shadows ? "shadows" : "AO", (g.ms_build + g.ms_ao) / f, g.ms_build / f,
                        g.ms_ao / f, (unsigned long long)(double(g.n_tris) / f), double(g.n_pass) / f);
  if (g.shadows) k += std::snprintf(buf + k, size - k, ", %.2f shadow lights", double(g.n_lights) / f);
  k += std::snprintf(buf + k, size - k, ")");
  g.n_pass = g.n_frames = g.n_tris = g.n_lights = 0;
  g.ms_build = g.ms_ao = 0;
  return k;
}

}  // namespace wrc::gpu::rt
