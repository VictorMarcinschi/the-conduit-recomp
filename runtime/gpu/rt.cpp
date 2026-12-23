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
#include <unordered_map>

#include "core/log.h"
#include "rt_ao_apply_comp.h"
#include "rt_ao_blur_comp.h"
#include "rt_ao_trace_comp.h"
#include "rt_refl_blur_comp.h"
#include "rt_refl_trace_comp.h"

namespace wrc::gpu::rt {
namespace {

// Capacity of one frame's scene. The world pass of level 03_01 has ~57,000 triangles.
constexpr uint32_t kMaxVerts = 1u << 20, kMaxTris = 1u << 19;
// Capacity of the kept level geometry (reflections, stage 2).
constexpr uint32_t kCacheVerts = 1u << 21, kCacheTris = 1u << 20;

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
  struct Attr {                // per vertex, read by the shaders at a hit (rt_ao_trace.comp, rt_refl_trace.comp)
    float u, v;                // base texture coordinate
    float u2, v2;              // light texture coordinate
    uint32_t tex;              // texture descriptor indices: base (low 16 bits), light (high), 0xFFFF none
    float gain[3];             // what the draw's stages make of base x light at this vertex (Material)
  };
  std::atomic<float> ambient[3] = {0.05f, 0.05f, 0.05f};  // set_ambient: any thread
  // The view matrix, taken to be the position matrix most vertices of the pass are drawn with
  // (the level's static geometry is in world space: its model matrix is the identity).
  struct MtxUse {
    float m[12];
    uint64_t verts;
  };
  std::vector<MtxUse> mtx_use;
  uint32_t mtx_last = 0;  // slot of the previous draw
  bool up_logged = false;
  std::vector<Attr> attr;
  bool overflow = false;
  // What a recorded pass keeps in use until the GPU has run it. Two sets: a frame can have two
  // world passes (level 01_01), and waiting for the first in the middle of the frame costs 10 fps.
  struct Slot {
    Buf vtx, ind, att, inst, blas_buf, tlas_buf, scratch;
    Buf lights;  // light_pos of the pass (rt_ao_trace.comp)
    VkDeviceAddress blas_scratch = 0, tlas_scratch = 0, blas_addr = 0;
    VkAccelerationStructureKHR blas = VK_NULL_HANDLE, tlas = VK_NULL_HANDLE;
    VkDescriptorSet s_trace = VK_NULL_HANDLE, s_refl = VK_NULL_HANDLE;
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
  // reflections (WRC_RT_REFL=1): the material target the world pass writes, the traced picture
  bool refl = false;
  float rf_strength = 1.0f, rf_dist = 400.0f, rf_cal = 1.0f, rf_ambient = 0.0f;
  Img mat, rf[2];
  VkDescriptorSetLayout l_refl = VK_NULL_HANDLE, l_rblur = VK_NULL_HANDLE;
  VkPipelineLayout pl_refl = VK_NULL_HANDLE, pl_rblur = VK_NULL_HANDLE;
  VkPipeline p_refl = VK_NULL_HANDLE, p_rblur = VK_NULL_HANDLE;
  VkDescriptorSet s_rblur[2] = {};
  bool refl_logged = false;
  // Stage 2: the level's static geometry seen so far, kept in world space. The game draws only
  // what is in view, so a mirror facing the camera had nothing to reflect. Static draws (the
  // world's matrix slot: model matrix = identity, so view positions x inverse view matrix are world
  // positions) are added once, keyed by a hash of their vertex positions, and stay until they
  // have not been drawn for a while. They form a second bottom-level structure, built only when
  // it has grown, that every pass's top-level structure instances with the pass's view matrix.
  // AO and shadow rays do not see it (instance masks): their pictures are as before.
  struct DrawRec {  // the pass's draws, for the cache
    uint32_t slot, v0, nv, i0, ni;
    uint64_t key;
  };
  std::vector<DrawRec> draws;
  struct CacheEnt {
    uint32_t v0, nv, i0, ni;
    uint64_t last;  // frame it was last drawn in
  };
  std::unordered_map<uint64_t, CacheEnt> cmap;
  // Seen once, not kept yet (key -> frame): a draw is kept when the same geometry comes again in a
  // later frame. Geometry animated in world space (level 05_03) has new positions, and so a new
  // key, every frame: kept at first sight it filled the million triangles within seconds.
  std::unordered_map<uint64_t, uint64_t> cprob;
  std::vector<float> cpos;      // world space, 3 per vertex
  std::vector<uint32_t> cidx;
  std::vector<Attr> cattr;
  Buf c_vtx, c_ind, c_att, c_blas_buf, c_scratch;
  VkAccelerationStructureKHR c_blas = VK_NULL_HANDLE;
  VkDeviceAddress c_blas_addr = 0, c_scratch_addr = 0;
  bool cache_on = true, c_dirty = false, c_full = false;
  uint32_t c_built_tris = 0;     // triangles in the built structure (0: none to instance)
  size_t c_up_v = 0, c_up_i = 0; // vertices / indices already in the GPU buffers
  uint64_t frame_no = 0, last_pass_frame = 0, c_last_build = 0, c_last_evict = 0, n_cache_builds = 0;
  uint32_t rf_res = 1;         // reflections are traced at this many times the EFB (WRC_RT_REFL_RES, default the internal resolution)
  float max_rough = 0.0f;      // roughest reflecting material of the pass
  bool any_refl = false;       // a draw of the pass has a reflecting material
  uint64_t n_refl = 0;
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
std::atomic<bool> g_on{true}, g_gi_on{true}, g_sh_on{true}, g_rf_on{true};
std::atomic<uint32_t> g_rf_debug{0};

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
VkAccelerationStructureGeometryKHR tri_geometry_at(VkDeviceAddress vtx, VkDeviceAddress ind, uint32_t nverts) {
  State::Slot tmp;
  tmp.vtx.addr = vtx;
  tmp.ind.addr = ind;
  return tri_geometry(tmp, nverts);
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

bool requested() { return env_on("WRC_RT_AO") || env_on("WRC_RT_SHADOWS") || env_on("WRC_RT_REFL"); }
bool refl_requested() { return env_on("WRC_RT_REFL"); }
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
  sl.inst = make_buf(2 * sizeof(VkAccelerationStructureInstanceKHR), in_use, true);  // the pass's geometry, the kept level geometry
  VkAccelerationStructureGeometryKHR tg = tri_geometry(sl, kMaxVerts), ig = inst_geometry(sl);
  VkAccelerationStructureBuildGeometryInfoKHR bb = build_info(false, &tg), tb = build_info(true, &ig);
  uint32_t max_tris = kMaxTris, one = 2;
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
  sl.blas_addr = g.as_address(dev, &ai);  // the instances are written per pass (record_ao)
  sl.lights = make_buf(sizeof g.light_pos, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
  }
  // The kept level geometry: full size only in runs with reflections (the buffers are bound either way).
  {
    const bool on = env_on("WRC_RT_REFL");
    const char* ce = std::getenv("WRC_RT_REFL_CACHE");
    g.cache_on = on && !(ce && *ce == '0');
    const uint32_t cv = g.cache_on ? kCacheVerts : 16, ct = g.cache_on ? kCacheTris : 16;
    g.c_vtx = make_buf(VkDeviceSize(cv) * 12, in_use, true);
    g.c_ind = make_buf(VkDeviceSize(ct) * 12, in_use | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
    g.c_att = make_buf(VkDeviceSize(cv) * sizeof(State::Attr), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
    if (g.cache_on) {
      VkAccelerationStructureGeometryKHR cg = tri_geometry_at(g.c_vtx.addr, g.c_ind.addr, cv);
      VkAccelerationStructureBuildGeometryInfoKHR cb = build_info(false, &cg);
      VkAccelerationStructureBuildSizesInfoKHR cs{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
      uint32_t n = ct;
      g.build_sizes(dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &cb, &n, &cs);
      g.c_blas_buf = make_buf(cs.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, false);
      const VkDeviceSize al = std::max<VkDeviceSize>(ap.minAccelerationStructureScratchOffsetAlignment, 16);
      g.c_scratch = make_buf(cs.buildScratchSize + al, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
      g.c_scratch_addr = (g.c_scratch.addr + al - 1) / al * al;
      VkAccelerationStructureCreateInfoKHR ci{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
      ci.buffer = g.c_blas_buf.buf;
      ci.size = cs.accelerationStructureSize;
      ci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
      RTCHECK(g.create_as(dev, &ci, nullptr, &g.c_blas));
      VkAccelerationStructureDeviceAddressInfoKHR ai{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
      ai.accelerationStructure = g.c_blas;
      g.c_blas_addr = g.as_address(dev, &ai);
      log_write(LogLevel::Info, "RT reflections: level geometry is kept across frames, up to %u triangles (%.0f MB structure)", ct,
                cs.accelerationStructureSize / 1048576.0);
    }
  }

  const uint32_t S = info.scale, fw = info.efb_w * S, fh = info.efb_h * S;
  g.normals = make_img(fw, fh, kNormalsFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
  image_barrier(cmd, g.normals.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
  g.share = make_img(fw, fh, kShareFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
  image_barrier(cmd, g.share.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
  g.mat = make_img(fw, fh, kMatFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
  image_barrier(cmd, g.mat.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
  g.refl = env_on("WRC_RT_REFL");
  g.rf_strength = env_float("WRC_RT_REFL_STRENGTH", 1.0f, 0.0f, 4.0f);
  g.rf_dist = env_float("WRC_RT_REFL_DIST", 400.0f, 1.0f, 1e5f);
  g.rf_cal = env_float("WRC_RT_REFL_CAL", 1.0f, 0.1f, 8.0f);
  g.rf_ambient = env_float("WRC_RT_REFL_AMBIENT", 0.0f, 0.0f, 2.0f);
  g_rf_debug.store(uint32_t(env_float("WRC_RT_REFL_DEBUG", 0, 0, 6)));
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
  // Reflections at up to 3x the EFB (1920 x 1584): at 2x like the AO, with the filter, they read as
  // smudges on a 4K picture; at the full 5x a mirror that fills the screen cost 3.7 ms of GPU and
  // took the frame rate from 60 to 36 (live run visrefl3, at the security gate).
  g.rf_res = std::min(S, 3u);
  if (const char* e = std::getenv("WRC_RT_REFL_RES")) g.rf_res = std::clamp(uint32_t(std::atoi(e)), 1u, S);
  for (Img& im : g.rf) {  // RGB: what the reflection ray saw, A: the surface's view distance
    im = make_img(info.efb_w * g.rf_res, info.efb_h * g.rf_res, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    image_barrier(cmd, im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_NONE, 0,
                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  }
  VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  si.magFilter = si.minFilter = VK_FILTER_NEAREST;
  si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  RTCHECK(vkCreateSampler(dev, &si, nullptr, &g.sampler));
  VkDescriptorPoolSize ps[4] = {{VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 4},
                                {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 40},
                                {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 16},
                                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 20}};
  VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dp.maxSets = 12;
  dp.poolSizeCount = 4;
  dp.pPoolSizes = ps;
  RTCHECK(vkCreateDescriptorPool(dev, &dp, nullptr, &g.pool));
  const VkDescriptorType kCis = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kSi = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  const VkDescriptorType kSb = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  const VkDescriptorType tt[9] = {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, kCis, kCis, kSi, kSb, kSb, kSb, kCis, kSi};
  const VkDescriptorType bt[2] = {kCis, kSi};
  const VkDescriptorType at[8] = {kSi, kCis, kCis, kCis, kCis, kCis, kCis, kCis};
  const VkDescriptorType rt[10] = {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, kCis, kCis, kCis, kSb, kSb, kCis, kSi, kSb, kSb};
  const VkDescriptorType rbt[3] = {kCis, kSi, kCis};
  g.l_trace = set_layout(tt, 9);
  g.l_blur = set_layout(bt, 2);
  g.l_apply = set_layout(at, 8);
  g.l_refl = set_layout(rt, 10);
  g.l_rblur = set_layout(rbt, 3);
  g.pl_trace = pipe_layout(g.l_trace, 92, info.tex_layout);
  g.pl_blur = pipe_layout(g.l_blur, 24);
  g.pl_apply = pipe_layout(g.l_apply, 120);
  g.pl_refl = pipe_layout(g.l_refl, 116, info.tex_layout);
  g.pl_rblur = pipe_layout(g.l_rblur, 32);
  g.p_trace = compute(rt_ao_trace_comp, sizeof rt_ao_trace_comp, g.pl_trace);
  g.p_blur = compute(rt_ao_blur_comp, sizeof rt_ao_blur_comp, g.pl_blur);
  g.p_apply = compute(rt_ao_apply_comp, sizeof rt_ao_apply_comp, g.pl_apply);
  g.p_refl = compute(rt_refl_trace_comp, sizeof rt_refl_trace_comp, g.pl_refl);
  g.p_rblur = compute(rt_refl_blur_comp, sizeof rt_refl_blur_comp, g.pl_rblur);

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
  sl.s_refl = alloc_set(g.l_refl);
  {
    VkWriteDescriptorSetAccelerationStructureKHR wa{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    wa.accelerationStructureCount = 1;
    wa.pAccelerationStructures = &sl.tlas;
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.pNext = &wa;
    w.dstSet = sl.s_refl;
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);
    VkDescriptorBufferInfo bi[2] = {{sl.ind.buf, 0, VK_WHOLE_SIZE}, {sl.att.buf, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet wb{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wb.dstSet = sl.s_refl;
    wb.dstBinding = 4;
    wb.descriptorCount = 2;
    wb.descriptorType = kSb;
    wb.pBufferInfo = bi;
    vkUpdateDescriptorSets(dev, 1, &wb, 0, nullptr);
    VkDescriptorBufferInfo ci2[2] = {{g.c_ind.buf, 0, VK_WHOLE_SIZE}, {g.c_att.buf, 0, VK_WHOLE_SIZE}};  // the kept level geometry
    wb.dstBinding = 8;
    wb.pBufferInfo = ci2;
    vkUpdateDescriptorSets(dev, 1, &wb, 0, nullptr);
  }
  write_image(sl.s_refl, 1, kCis, info.depth_view, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL);
  write_image(sl.s_refl, 2, kCis, g.normals.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  write_image(sl.s_refl, 3, kCis, g.mat.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  write_image(sl.s_refl, 6, kCis, info.color_view, VK_IMAGE_LAYOUT_GENERAL);
  write_image(sl.s_refl, 7, kSi, g.rf[0].view, VK_IMAGE_LAYOUT_GENERAL);
  }
  for (int i = 0; i < 2; ++i) {
    g.s_blur[i] = alloc_set(g.l_blur);
    write_image(g.s_blur[i], 0, kCis, g.ao[i].view, VK_IMAGE_LAYOUT_GENERAL);
    write_image(g.s_blur[i], 1, kSi, g.ao[1 - i].view, VK_IMAGE_LAYOUT_GENERAL);
    g.s_shblur[i] = alloc_set(g.l_blur);
    write_image(g.s_shblur[i], 0, kCis, g.sh[i].view, VK_IMAGE_LAYOUT_GENERAL);
    write_image(g.s_shblur[i], 1, kSi, g.sh[1 - i].view, VK_IMAGE_LAYOUT_GENERAL);
    g.s_rblur[i] = alloc_set(g.l_rblur);
    write_image(g.s_rblur[i], 0, kCis, g.rf[i].view, VK_IMAGE_LAYOUT_GENERAL);
    write_image(g.s_rblur[i], 1, kSi, g.rf[1 - i].view, VK_IMAGE_LAYOUT_GENERAL);
    write_image(g.s_rblur[i], 2, kCis, g.mat.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  }
  g.s_apply = alloc_set(g.l_apply);
  write_image(g.s_apply, 0, kSi, info.color_view, VK_IMAGE_LAYOUT_GENERAL);
  write_image(g.s_apply, 1, kCis, info.depth_view, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL);
  write_image(g.s_apply, 2, kCis, g.ao[0].view, VK_IMAGE_LAYOUT_GENERAL);
  write_image(g.s_apply, 3, kCis, g.sh[0].view, VK_IMAGE_LAYOUT_GENERAL);
  write_image(g.s_apply, 4, kCis, g.share.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  write_image(g.s_apply, 5, kCis, g.rf[0].view, VK_IMAGE_LAYOUT_GENERAL);
  write_image(g.s_apply, 6, kCis, g.mat.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  write_image(g.s_apply, 7, kCis, g.normals.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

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
  if (g.refl)
    log_write(LogLevel::Info, "RT reflections: ready, traced at %ux%u, rays up to %.0f units, strength %.2f; F9 toggles, F5 debug views",
              info.efb_w * g.rf_res, info.efb_h * g.rf_res, g.rf_dist, g.rf_strength);
}

bool ready() { return g.ready; }
namespace {
bool ao_on() { return g.want_ao && g_on.load(std::memory_order_relaxed); }
bool sh_on() { return g.shadows && g_sh_on.load(std::memory_order_relaxed); }
bool rf_on() { return g.refl && g_rf_on.load(std::memory_order_relaxed); }
}  // namespace
bool enabled() { return g.ready && (ao_on() || sh_on() || rf_on()); }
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

void toggle_refl() {
  if (!g.ready || !g.refl) {
    log_write(LogLevel::Info, "RT reflections: not available in this run (start with WRC_RT_REFL=1)");
    return;
  }
  bool on = !g_rf_on.load();
  g_rf_on.store(on);
  log_write(LogLevel::Info, "RT reflections: %s", on ? "on" : "off");
}

void cycle_refl_debug() {
  if (!g.ready || !g.refl) return;
  static const char* const names[5] = {"off", "material classes", "the scene's materials by primary rays", "reflections alone",
                                       "where reflection rays end (green: this frame's geometry, blue: kept level geometry, red: nothing)"};
  const uint32_t d = (g_rf_debug.load() + 1) % 5;
  g_rf_debug.store(d);
  log_write(LogLevel::Info, "RT reflections: debug view %u (%s)", d, names[d]);
}

VkImageView normals_view() { return g.normals.view; }
VkImageView mat_view() { return g.mat.view; }
VkImageView share_view() { return g.share.view; }

void scene_begin() {
  g.nlights = 0;
  g.pos.clear();
  g.idx.clear();
  g.attr.clear();
  g.mtx_use.clear();
  g.draws.clear();
  g.max_rough = 0.0f;
  g.any_refl = false;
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

uint32_t scene_add(const HostVertex* verts, uint32_t nverts, const uint32_t* indices, uint32_t nindices, const uint32_t* xf,
                   const Material& mat) {
  const uint32_t base = uint32_t(g.pos.size() / 3);
  // Development (docs/GX_RCJP8P.md "Ray-traced reflections"): which draw is the thing a ray hits?
  // WRC_RT_SCENE_LOG=1 lists the scene's draws in the order they come (stderr), WRC_RT_SCENE_SKIP=a-b
  // leaves draws a..b out (bisect on a replay), WRC_RT_SCENE_DUMP=n prints draw n's vertices.
  static const char* const skip_env = std::getenv("WRC_RT_SCENE_SKIP");
  static const bool list_env = std::getenv("WRC_RT_SCENE_LOG") != nullptr;
  static uint32_t ordinal = 0;
  const uint32_t ord = ordinal++;
  if (skip_env) {
    unsigned lo = 0, hi = 0;
    if (std::sscanf(skip_env, "%u-%u", &lo, &hi) == 2 && ord >= lo && ord <= hi) return 255;
  }
  if (list_env) {
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    uint32_t pmn = 255, pmx = 0;
    for (uint32_t i = 0; i < nverts; ++i) {
      uint32_t pm = verts[i].mtx[0] & 0xFF;
      pm = pm == 0xFF ? xf[0x1018] & 63 : pm & 63;
      pmn = std::min(pmn, pm), pmx = std::max(pmx, pm);
      const float* r = reinterpret_cast<const float*>(xf + pm * 4);
      for (int k = 0; k < 3; ++k) {
        const float q = r[4 * k] * verts[i].pos[0] + r[4 * k + 1] * verts[i].pos[1] + r[4 * k + 2] * verts[i].pos[2] + r[4 * k + 3];
        lo[k] = std::min(lo[k], q), hi[k] = std::max(hi[k], q);
      }
    }
    std::fprintf(stderr, "scene %u: %u tris mtx %u-%u tex %x x %.1f..%.1f y %.1f..%.1f z %.1f..%.1f gain %.2f %.2f %.2f\n", ord, nindices / 3, pmn,
                 pmx, mat.tex, lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], mat.gain1[0], mat.gain1[1], mat.gain1[2]);
    static const char* const dump_env = std::getenv("WRC_RT_SCENE_DUMP");  // one draw's vertices: position, normal (object space)
    if (dump_env && uint32_t(std::atoi(dump_env)) == ord) {
      std::fprintf(stderr, "  flags %x, normal matrix index %u\n", mat.vertex_flags, xf[0x1018] & 63);
      for (uint32_t i = 0; i < nverts; ++i)
        std::fprintf(stderr, "  v%u pos %.3f %.3f %.3f nrm %.3f %.3f %.3f\n", i, verts[i].pos[0], verts[i].pos[1], verts[i].pos[2], verts[i].nrm[0],
                     verts[i].nrm[1], verts[i].nrm[2]);
    }
  }
  if (base + nverts > kMaxVerts || g.idx.size() + nindices > size_t(kMaxTris) * 3) {
    if (!g.overflow) log_once(0x7E0A0001ull, LogLevel::Warn, "ray tracing: scene larger than %u triangles, the rest is left out", kMaxTris);
    g.overflow = true;
    return 255;
  }
  // Position matrix: per vertex (PNMTXIDX) or MATINDEX A bits 0-5; rows at XF memory index * 4.
  const uint32_t def = xf[0x1018] & 63;
  uint32_t slot = 255;
  if (g.refl && nverts && (verts[0].mtx[0] & 0xFF) == 0xFF) {
    // (the previous draw's slot first: the level's draws come in runs with one matrix, and the list
    // grows to 200 entries where many props and characters are in view)
    if (g.mtx_last < g.mtx_use.size() && !std::memcmp(g.mtx_use[g.mtx_last].m, xf + def * 4, sizeof g.mtx_use[0].m)) slot = g.mtx_last;
    for (size_t i = 0; i < g.mtx_use.size() && slot == 255; ++i)
      if (!std::memcmp(g.mtx_use[i].m, xf + def * 4, sizeof g.mtx_use[i].m)) slot = uint32_t(i);
    if (slot == 255 && g.mtx_use.size() < 200) {
      State::MtxUse u;
      std::memcpy(u.m, xf + def * 4, sizeof u.m);
      u.verts = 0;
      slot = uint32_t(g.mtx_use.size());
      g.mtx_use.push_back(u);
    }
    if (slot != 255) g.mtx_use[slot].verts += nverts, g.mtx_last = slot;
  }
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

  // What a ray sees at a hit. Channel colour: channel 0 as gx_uber.vert's lit() without the lights
  // (ctrl bit 0 material from vertex, 1 lighting on, 6 ambient from vertex); it picks the gain.
  const uint32_t ctrl = xf[0x100E], matreg = reg_rgba(xf[0x100C]), ambreg = reg_rgba(xf[0x100A]);
  const bool has_col = mat.vertex_flags & kHasCol0;
  // Texture coordinates: regular texgen from a texture coordinate (source 5-12), its matrix and the
  // optional post-transform, as gx_uber.vert.
  const bool post_on = xf[0x1012] & 1;
  struct Gen {
    bool ok;
    int tg;
    uint32_t gen, src, post;
  };
  auto setup = [&](int tg, uint32_t tex) {
    Gen q{};
    q.tg = tg;
    q.gen = tg >= 0 ? xf[0x1040 + tg] : 0;
    q.src = (q.gen >> 7) & 31;
    q.post = tg >= 0 ? xf[0x1050 + tg] : 0;
    q.ok = tg >= 0 && ((q.gen >> 4) & 7) == 0 && q.src >= 5 && q.src <= 12 && tex != 0xFFFF;
    return q;
  };
  // (per draw: the texgen's own matrix index and its post-transform's rows; per vertex only what
  // a vertex can change. The arithmetic is as before, value for value.)
  auto coord = [&](const Gen& q, uint32_t dflt, const HostVertex& v, float* uv) {
    const uint32_t t = q.src - 5, slot = 1 + uint32_t(q.tg);
    const float s[4] = {v.tc[2 * t], v.tc[2 * t + 1], 1.0f, 1.0f};
    uint32_t pv = slot <= 3 ? (v.mtx[0] >> (8 * slot)) & 255 : slot <= 7 ? (v.mtx[1] >> (8 * (slot - 4))) & 255 : v.mtx[2] & 255;
    if (pv == 255) pv = dflt;
    const uint32_t mi = (pv & 63) * 4;
    float r[4] = {row4(xf, mi, s), row4(xf, mi + 4, s), (q.gen & 2) ? row4(xf, mi + 8, s) : 1.0f, 1.0f};
    if (post_on) {
      const uint32_t pa = 0x500 + (q.post & 63) * 4;
      const float p3[3] = {row4(xf, pa, r), row4(xf, pa + 4, r), row4(xf, pa + 8, r)};
      r[0] = p3[0], r[1] = p3[1], r[2] = p3[2];
    }
    const float inv = r[2] != 0.0f ? 1.0f / r[2] : 1.0f;
    uv[0] = r[0] * inv;
    uv[1] = r[1] * inv;
  };
  const Gen g1 = setup(mat.texgen, mat.tex), g2 = setup(mat.texgen2, mat.tex2);
  auto dflt_of = [&](const Gen& q) {
    const uint32_t slot = 1 + uint32_t(q.tg);
    return q.tg < 0 ? 0u : slot <= 4 ? (xf[0x1018] >> (6 * slot)) & 63 : (xf[0x1019] >> (6 * (slot - 5))) & 63;
  };
  const uint32_t d1 = dflt_of(g1), d2 = dflt_of(g2);
  // The channel colour is the same on every vertex unless the draw takes its material or its
  // ambient colour from the vertices: then the gain is one value for the draw.
  const bool col_varies = has_col && ((ctrl & 1) || ((ctrl & 2) && (ctrl & 0x40)));
  auto gain_of = [&](uint32_t vcol, float* out) {
    const uint32_t m = (ctrl & 1) ? vcol : matreg;
    const uint32_t chan = (ctrl & 2) ? mul_rgba(m, (ctrl & 0x40) ? vcol : ambreg) : m;
    for (int k = 0; k < 3; ++k) {
      const float c = float((chan >> (8 * k)) & 255) * (1.0f / 255.0f);
      out[k] = mat.gain0[k] + (mat.gain1[k] - mat.gain0[k]) * c;
    }
  };
  float gain_draw[3];
  gain_of(0xFFFFFFFFu, gain_draw);
  const uint32_t texw = (g1.ok ? mat.tex & 0xFFFF : 0xFFFFu) | (g2.ok ? mat.tex2 & 0xFFFF : 0xFFFFu) << 16;
  g.attr.resize(g.attr.size() + nverts);
  State::Attr* a = g.attr.data() + base;
  for (uint32_t i = 0; i < nverts; ++i, ++a) {
    const HostVertex& v = verts[i];
    if (col_varies) gain_of(v.col0, a->gain);
    else a->gain[0] = gain_draw[0], a->gain[1] = gain_draw[1], a->gain[2] = gain_draw[2];
    a->tex = texw;
    a->u = a->v = a->u2 = a->v2 = 0;
    if (g1.ok) coord(g1, d1, v, &a->u);
    if (g2.ok) coord(g2, d2, v, &a->u2);
  }
  if (g.cache_on && slot != 255) {  // a candidate for the kept level geometry: its key is its vertex positions
    uint64_t h = 0x9E3779B97F4A7C15ull ^ (uint64_t(nverts) << 32 | nindices);
    for (uint32_t i = 0; i < nverts; ++i) {
      uint32_t w[3];
      std::memcpy(w, verts[i].pos, 12);
      h = (h ^ (uint64_t(w[0]) | uint64_t(w[1]) << 32)) * 0x9E3779B97F4A7C15ull;
      h = (h ^ w[2] ^ (h >> 29)) * 0xBF58476D1CE4E5B9ull;
    }
    g.draws.push_back({slot, base, nverts, uint32_t(i0), nindices, h});
  }
  return slot;
}

void note_frame() { ++g.frame_no; }

namespace {
void cache_clear() {
  g.cmap.clear();
  g.cprob.clear();
  g.cpos.clear();
  g.cidx.clear();
  g.cattr.clear();
  g.c_up_v = g.c_up_i = 0;
  g.c_built_tris = 0;
  g.c_dirty = g.c_full = false;
}

// Drops what has not been drawn for a minute (3,600 frames); everything, if that does not make room.
// Only while no pass of the frame is recorded: the GPU is idle then and the buffers may be rewritten.
void cache_evict() {
  g.c_last_evict = g.frame_no;
  // what was seen once and never again (animated geometry) is forgotten after 600 frames
  for (auto it = g.cprob.begin(); it != g.cprob.end();) it = it->second + 600 < g.frame_no ? g.cprob.erase(it) : std::next(it);
  const uint64_t oldest = g.frame_no > 3600 ? g.frame_no - 3600 : 0;
  bool any = false;
  for (auto& [key, e] : g.cmap) any |= e.last < oldest;
  if (!any && !g.c_full) return;
  std::vector<float> pos;
  std::vector<uint32_t> idx;
  std::vector<State::Attr> attr;
  for (auto it = g.cmap.begin(); it != g.cmap.end();) {
    State::CacheEnt& e = it->second;
    if (e.last < oldest) {
      it = g.cmap.erase(it);
      continue;
    }
    const uint32_t v0 = uint32_t(pos.size() / 3), i0 = uint32_t(idx.size());
    pos.insert(pos.end(), g.cpos.begin() + size_t(e.v0) * 3, g.cpos.begin() + size_t(e.v0 + e.nv) * 3);
    attr.insert(attr.end(), g.cattr.begin() + e.v0, g.cattr.begin() + e.v0 + e.nv);
    for (uint32_t i = 0; i < e.ni; ++i) idx.push_back(g.cidx[e.i0 + i] - e.v0 + v0);
    e.v0 = v0, e.i0 = i0;
    ++it;
  }
  g.cpos.swap(pos), g.cidx.swap(idx), g.cattr.swap(attr);
  g.c_up_v = g.c_up_i = 0;
  g.c_built_tris = 0;
  g.c_dirty = !g.cidx.empty();
  if (g.c_full && g.cidx.size() / 3 > size_t(kCacheTris) * 9 / 10) cache_clear();  // still full: start again
  g.c_full = false;
}

// Adds the pass's static draws that are new and decides whether the structure is rebuilt in this
// pass. m: the view matrix (the world slot's position matrix), a rotation and a translation.
bool cache_update(bool first_pass, uint32_t world_slot, const float* m) {
  // No world pass for half a second (a loading screen, a menu): another place may follow, and
  // the texture table the kept attributes point into may change.
  if (first_pass && g.frame_no - g.last_pass_frame > 30) cache_clear();
  g.last_pass_frame = g.frame_no;
  for (const State::DrawRec& d : g.draws) {
    if (d.slot != world_slot) continue;
    auto it = g.cmap.find(d.key);
    if (it != g.cmap.end()) {
      it->second.last = g.frame_no;
      continue;
    }
    auto pr = g.cprob.find(d.key);
    if (pr == g.cprob.end() || pr->second == g.frame_no) {  // first seen in this frame: not yet
      if (pr == g.cprob.end()) g.cprob[d.key] = g.frame_no;
      continue;
    }
    g.cprob.erase(pr);
    if (g.cpos.size() / 3 + d.nv > kCacheVerts || g.cidx.size() / 3 + d.ni / 3 > kCacheTris) {
      g.c_full = true;
      continue;
    }
    const uint32_t v0 = uint32_t(g.cpos.size() / 3), i0 = uint32_t(g.cidx.size());
    for (uint32_t i = 0; i < d.nv; ++i) {  // world = R^T (view - t)
      const float* p = &g.pos[size_t(d.v0 + i) * 3];
      const float x = p[0] - m[3], y = p[1] - m[7], z = p[2] - m[11];
      g.cpos.push_back(m[0] * x + m[4] * y + m[8] * z);
      g.cpos.push_back(m[1] * x + m[5] * y + m[9] * z);
      g.cpos.push_back(m[2] * x + m[6] * y + m[10] * z);
    }
    g.cattr.insert(g.cattr.end(), g.attr.begin() + d.v0, g.attr.begin() + d.v0 + d.nv);
    for (uint32_t i = 0; i < d.ni; ++i) g.cidx.push_back(g.idx[d.i0 + i] - d.v0 + v0);
    g.cmap[d.key] = {v0, d.nv, i0, d.ni, g.frame_no};
    g.c_dirty = true;
  }
  if (first_pass && (g.c_full || g.frame_no - g.c_last_evict > 1800 || g.cprob.size() > 200000)) cache_evict();
  // Rebuilt when it has grown, at most twice a second: what is new is in view, and in the pass's
  // own structure, anyway.
  return g.c_dirty && !g.cidx.empty() && (g.c_built_tris == 0 || g.frame_no - g.c_last_build >= 30);
}
}  // namespace

void note_roughness(float rough) {
  g.max_rough = std::max(g.max_rough, rough);
  g.any_refl = true;
}

void set_ambient(const float* rgb) {
  for (int k = 0; k < 3; ++k) g.ambient[k] = rgb[k];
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
  const uint32_t rf_debug = g.refl ? g_rf_debug.load(std::memory_order_relaxed) : 0;
  const bool refl = rf_on() || rf_debug != 0;
  if (gi || refl) std::memcpy(sl.att.map, g.attr.data(), g.attr.size() * sizeof(State::Attr));
  // A pass without a reflecting draw gets no reflection trace, filter or composite (04_01 draws a
  // small pass of distant scenery before the scene itself; many views have nothing that reflects).
  // The level geometry of the pass is kept all the same: a later mirror may look at it.
  const bool refl_trace = refl && (g.any_refl || rf_debug != 0);
  // The world's up direction in view space: the second column of the view matrix (the engine's Y
  // is up), when the most used position matrix is a rotation; the view's own up otherwise.
  float up[4] = {0.0f, 1.0f, 0.0f, 0.0f};
  uint32_t world_slot = 254;  // none
  float view_m[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
  bool view_rot = false;
  if (refl && !g.mtx_use.empty()) {
    const State::MtxUse* best = &g.mtx_use[0];
    for (const State::MtxUse& u : g.mtx_use)
      if (u.verts > best->verts) best = &u;
    world_slot = uint32_t(best - g.mtx_use.data());
    const float* m = best->m;
    const float c1 = m[1] * m[1] + m[5] * m[5] + m[9] * m[9], r0 = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
    if (std::fabs(c1 - 1.0f) < 0.01f && std::fabs(r0 - 1.0f) < 0.01f) {
      up[0] = m[1], up[1] = m[5], up[2] = m[9];
      std::memcpy(view_m, m, sizeof view_m);
      view_rot = true;
    }
    if (!g.up_logged) {
      g.up_logged = true;
      log_write(LogLevel::Info, "RT reflections: view matrix from %llu of %u vertices, rows %.3f %.3f %.3f %.2f / %.3f %.3f %.3f %.2f / %.3f %.3f %.3f %.2f; up %.3f %.3f %.3f",
                (unsigned long long)best->verts, nvert, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], up[0], up[1], up[2]);
    }
  }
  // What a reflection ray that sees nothing gives: part of the previous frame's average picture.
  const float ambient[3] = {g.ambient[0].load() * g.rf_ambient, g.ambient[1].load() * g.rf_ambient, g.ambient[2].load() * g.rf_ambient};

  vkCmdResetQueryPool(cmd, g.ts, q0, 3);
  vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g.ts, q0);

  // ---- scene: one bottom-level structure of the frame's triangles; with reflections a second
  // one, the kept level geometry in world space, instanced with the view matrix ----
  const VkPipelineStageFlags2 kBuild = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
  bool cache_build = false;
  if (refl && g.cache_on && view_rot) cache_build = cache_update(q0 == 0, world_slot, view_m);
  if (cache_build) {
    const size_t nv = g.cpos.size() / 3, ni = g.cidx.size();
    std::memcpy(g.c_vtx.map + g.c_up_v * 12, g.cpos.data() + g.c_up_v * 3, (nv - g.c_up_v) * 12);
    std::memcpy(g.c_att.map + g.c_up_v * sizeof(State::Attr), g.cattr.data() + g.c_up_v, (nv - g.c_up_v) * sizeof(State::Attr));
    std::memcpy(g.c_ind.map + g.c_up_i * 4, g.cidx.data() + g.c_up_i, (ni - g.c_up_i) * 4);
    g.c_up_v = nv, g.c_up_i = ni;
    VkAccelerationStructureGeometryKHR cg = tri_geometry_at(g.c_vtx.addr, g.c_ind.addr, uint32_t(nv));
    VkAccelerationStructureBuildGeometryInfoKHR cb = build_info(false, &cg);
    cb.dstAccelerationStructure = g.c_blas;
    cb.scratchData.deviceAddress = g.c_scratch_addr;
    VkAccelerationStructureBuildRangeInfoKHR cr{uint32_t(ni / 3), 0, 0, 0};
    const VkAccelerationStructureBuildRangeInfoKHR* pcr = &cr;
    // earlier passes' traces read the structure: they come before this in the queue
    mem_barrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR, kBuild,
                VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
    g.cmd_build(cmd, 1, &cb, &pcr);
    g.c_built_tris = uint32_t(ni / 3);
    g.c_last_build = g.frame_no;
    g.c_dirty = false;
    ++g.n_cache_builds;
  }
  // The pass's instances: its own geometry (mask 1: every ray), the kept geometry (mask 2: reflection rays).
  const bool cache_inst = refl && g.cache_on && view_rot && g.c_built_tris != 0;
  {
    VkAccelerationStructureInstanceKHR inst[2]{};
    inst[0].transform.matrix[0][0] = inst[0].transform.matrix[1][1] = inst[0].transform.matrix[2][2] = 1.0f;
    inst[0].mask = 0x01;
    inst[0].flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
    inst[0].accelerationStructureReference = sl.blas_addr;
    std::memcpy(inst[1].transform.matrix, view_m, sizeof view_m);
    inst[1].instanceCustomIndex = 1;
    inst[1].mask = 0x02;
    inst[1].flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
    inst[1].accelerationStructureReference = g.c_blas_addr;
    std::memcpy(sl.inst.map, inst, sizeof inst);
  }
  VkAccelerationStructureGeometryKHR tg = tri_geometry(sl, nvert), ig = inst_geometry(sl);
  VkAccelerationStructureBuildGeometryInfoKHR bb = build_info(false, &tg), tb = build_info(true, &ig);
  bb.dstAccelerationStructure = sl.blas;
  bb.scratchData.deviceAddress = sl.blas_scratch;
  tb.dstAccelerationStructure = sl.tlas;
  tb.scratchData.deviceAddress = sl.tlas_scratch;
  VkAccelerationStructureBuildRangeInfoKHR br{ntri, 0, 0, 0}, tr{cache_inst ? 2u : 1u, 0, 0, 0};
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
  image_barrier(cmd, g.mat.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kComp, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
  // the colour: read by the reflection rays (what a hit on screen looks like), read and written by the apply pass
  const VkPipelineStageFlags2 kColStage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
  const VkAccessFlags2 kColComp = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
  image_barrier(cmd, g.in.color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, kColStage,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kComp, kColComp);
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
  if (refl_trace) {
    const int32_t R = int32_t(g.rf_res);
    const uint32_t rw = uint32_t(x1 - x0) * R, rh = uint32_t(y1 - y0) * R;
    struct {
      float proj0[4], proj1[4], vp[4];
      int32_t rect[4];
      float ambient[4];
      float full_per_px, inv_scale, max_dist;
      uint32_t debug;
      float up[4];
      uint32_t world_slot;
    } rp{{tp.proj0[0], tp.proj0[1], tp.proj0[2], tp.proj0[3]}, {tp.proj1[0], tp.proj1[1], tp.proj1[2], tp.proj1[3]},
         {tp.vp[0], tp.vp[1], tp.vp[2], tp.vp[3]}, {x0 * R, y0 * R, x1 * R, y1 * R},
         {ambient[0], ambient[1], ambient[2], g.rf_cal}, float(S) / float(R), tp.inv_scale, g.rf_dist, rf_debug, {up[0], up[1], up[2], 0.0f}, world_slot};
    static_assert(sizeof rp == 116);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.p_refl);
    const VkDescriptorSet refl_sets[2] = {sl.s_refl, g.in.tex_set};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.pl_refl, 0, 2, refl_sets, 0, nullptr);
    vkCmdPushConstants(cmd, g.pl_refl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof rp, &rp);
    vkCmdDispatch(cmd, (rw + 7) / 8, (rh + 7) / 8, 1);
    // The filter: its first pair of passes when a surface is rough enough to be filtered
    // (rt_refl_blur.comp: 0.06), the wide pair for rough ones (0.2); never for the debug view of the materials.
    const int blur_passes = rf_debug == 2 || rf_debug == 4 || g.max_rough < 0.06f ? 0 : g.max_rough < 0.2f ? 2 : 4;
    if (blur_passes) {
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.p_rblur);
      for (int i = 0; i < blur_passes; ++i) {  // horizontal into rf[1], vertical back into rf[0]; then both again, twice as wide
        mem_barrier(cmd, kComp, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, kComp,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        struct {
          int32_t rect[4], dir[2];
          float full_per_px;
          int32_t step;
        } bp{{rp.rect[0], rp.rect[1], rp.rect[2], rp.rect[3]}, {(i & 1) == 0, (i & 1) == 1}, rp.full_per_px, 1 + (i >> 1)};
        static_assert(sizeof bp == 32);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.pl_rblur, 0, 1, &g.s_rblur[i & 1], 0, nullptr);
        vkCmdPushConstants(cmd, g.pl_rblur, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof bp, &bp);
        vkCmdDispatch(cmd, (rw + 7) / 8, (rh + 7) / 8, 1);
      }
    }
    ++g.n_refl;
    if (!g.refl_logged) {
      g.refl_logged = true;
      log_write(LogLevel::Info, "RT reflections: engaged. Ambient colour of rays that see nothing %.2f %.2f %.2f", ambient[0], ambient[1],
                ambient[2]);
    }
  }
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
  struct {
    float proj1[4];
    int32_t rect[4];
    float ao_per_full, strength, fade0, fade1;
    uint32_t debug;
    float shadow;
    float refl, inv_scale;  // reflection strength (0 off), EFB pixels per internal-resolution pixel
    float proj0[4], vp[4], up[4];
    uint32_t refl_debug, world_slot;
  } ap{{tp.proj1[0], tp.proj1[1], tp.proj1[2], tp.proj1[3]}, {x0 * S, y0 * S, x1 * S, y1 * S}, float(A) / float(S),
       ao ? g.strength : 0.0f, 60.0f, 120.0f, g.debug, shadows ? g.sh_strength : 0.0f, (rf_on() && refl_trace) || rf_debug >= 5 ? g.rf_strength : 0.0f, tp.inv_scale,
       {tp.proj0[0], tp.proj0[1], tp.proj0[2], tp.proj0[3]}, {tp.vp[0], tp.vp[1], tp.vp[2], tp.vp[3]}, {up[0], up[1], up[2], 0.0f}, rf_debug == 6 ? 3u : rf_debug == 5 ? 0u : rf_debug, world_slot};
  static_assert(sizeof ap == 120);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.p_apply);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.pl_apply, 0, 1, &g.s_apply, 0, nullptr);
  vkCmdPushConstants(cmd, g.pl_apply, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof ap, &ap);
  vkCmdDispatch(cmd, (uint32_t(x1 - x0) * S + 7) / 8, (uint32_t(y1 - y0) * S + 7) / 8, 1);
  image_barrier(cmd, g.in.color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kComp,
                kColComp, kColStage, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
  image_barrier(cmd, g.mat.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kComp, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, kColStage,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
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
                        g.want_ao && g.shadows ? "AO + shadows" : g.shadows ? "shadows" : g.want_ao ? "AO" : "reflections",
                        (g.ms_build + g.ms_ao) / f, g.ms_build / f,
                        g.ms_ao / f, (unsigned long long)(double(g.n_tris) / f), double(g.n_pass) / f);
  if (g.shadows) k += std::snprintf(buf + k, size - k, ", %.2f shadow lights", double(g.n_lights) / f);
  if (g.refl) k += std::snprintf(buf + k, size - k, ", reflections in %.2f passes", double(g.n_refl) / f);
  if (g.cache_on)
    k += std::snprintf(buf + k, size - k, ", %zu kept triangles in %zu draws, %llu rebuilds", g.cidx.size() / 3, g.cmap.size(),
                       (unsigned long long)g.n_cache_builds);
  g.n_cache_builds = 0;
  k += std::snprintf(buf + k, size - k, ")");
  g.n_pass = g.n_frames = g.n_tris = g.n_lights = g.n_refl = 0;
  g.ms_build = g.ms_ao = 0;
  return k;
}

}  // namespace wrc::gpu::rt
