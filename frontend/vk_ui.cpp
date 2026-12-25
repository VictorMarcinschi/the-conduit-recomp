// Launcher renderer (see vk_ui.h). Independent of the game's renderer (runtime/gpu): the launcher
// links no runtime code, so it starts in a moment and stays small.
#include "vk_ui.h"

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstring>

#include "ui_frag.h"
#include "ui_vert.h"

namespace fe {
namespace {
constexpr uint32_t kFrames = 2;
constexpr uint32_t kMaxQuads = 32768;
constexpr VkFormat kFormat = VK_FORMAT_B8G8R8A8_UNORM;

bool vk_ok(VkResult r, const char* what, std::string* err) {
  if (r == VK_SUCCESS) return true;
  if (err) *err = std::string(what) + " failed (VkResult " + std::to_string(int(r)) + ")";
  return false;
}
}  // namespace

struct VkUi::Impl {
  bool offscreen = false;
  HWND hwnd = nullptr;
  VkInstance inst = VK_NULL_HANDLE;
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  VkDevice dev = VK_NULL_HANDLE;
  uint32_t qfam = 0;
  VkQueue queue = VK_NULL_HANDLE;
  VkPhysicalDeviceMemoryProperties memprops{};
  VkSurfaceKHR surf = VK_NULL_HANDLE;
  VkSwapchainKHR sc = VK_NULL_HANDLE;
  VkExtent2D ext{};
  std::vector<VkImage> images;
  std::vector<VkImageView> views;
  std::vector<VkFramebuffer> fbs;
  std::vector<VkSemaphore> done;  // per swapchain image
  VkRenderPass rp = VK_NULL_HANDLE;
  VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
  VkPipelineLayout pl = VK_NULL_HANDLE;
  VkPipeline pipe = VK_NULL_HANDLE;
  VkDescriptorPool dpool = VK_NULL_HANDLE;
  VkDescriptorSet dset = VK_NULL_HANDLE;
  VkSampler sampler = VK_NULL_HANDLE;
  VkImage font = VK_NULL_HANDLE;
  VkDeviceMemory font_mem = VK_NULL_HANDLE;
  VkImageView font_view = VK_NULL_HANDLE;
  VkImage pics = VK_NULL_HANDLE;  // picture atlas (binding 1)
  VkDeviceMemory pics_mem = VK_NULL_HANDLE;
  VkImageView pics_view = VK_NULL_HANDLE;
  VkCommandPool pool = VK_NULL_HANDLE;
  VkBuffer ibuf = VK_NULL_HANDLE;
  VkDeviceMemory imem = VK_NULL_HANDLE;
  struct Frame {
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE;
    VkBuffer vbuf = VK_NULL_HANDLE;
    VkDeviceMemory vmem = VK_NULL_HANDLE;
    void* vmap = nullptr;
  } frames[kFrames];
  uint32_t frame = 0;
  bool sc_dirty = false;
  // offscreen target
  VkImage off_img = VK_NULL_HANDLE;
  VkDeviceMemory off_mem = VK_NULL_HANDLE;
  VkImageView off_view = VK_NULL_HANDLE;
  VkFramebuffer off_fb = VK_NULL_HANDLE;
  VkBuffer rb_buf = VK_NULL_HANDLE;
  VkDeviceMemory rb_mem = VK_NULL_HANDLE;
  uint32_t off_w = 0, off_h = 0;

  int32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) const {
    for (uint32_t i = 0; i < memprops.memoryTypeCount; ++i)
      if ((bits & (1u << i)) && (memprops.memoryTypes[i].propertyFlags & want) == want) return int32_t(i);
    return -1;
  }

  bool make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props, VkBuffer* b,
                   VkDeviceMemory* m, std::string* err) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    if (!vk_ok(vkCreateBuffer(dev, &bi, nullptr, b), "vkCreateBuffer", err)) return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, *b, &req);
    int32_t t = mem_type(req.memoryTypeBits, props);
    if (t < 0) {
      if (err) *err = "no memory type for a buffer";
      return false;
    }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = uint32_t(t);
    if (!vk_ok(vkAllocateMemory(dev, &ai, nullptr, m), "vkAllocateMemory", err)) return false;
    vkBindBufferMemory(dev, *b, *m, 0);
    return true;
  }

  bool make_image(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, VkImage* img, VkDeviceMemory* m,
                  VkImageView* view, std::string* err) {
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = fmt;
    ii.extent = {w, h, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!vk_ok(vkCreateImage(dev, &ii, nullptr, img), "vkCreateImage", err)) return false;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(dev, *img, &req);
    int32_t t = mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t < 0) t = mem_type(req.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = uint32_t(t);
    if (!vk_ok(vkAllocateMemory(dev, &ai, nullptr, m), "vkAllocateMemory", err)) return false;
    vkBindImageMemory(dev, *img, *m, 0);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = *img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return vk_ok(vkCreateImageView(dev, &vi, nullptr, view), "vkCreateImageView", err);
  }

  VkCommandBuffer one_shot_begin() {
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cb;
    vkAllocateCommandBuffers(dev, &ai, &cb);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &bi);
    return cb;
  }
  void one_shot_end(VkCommandBuffer cb) {
    vkEndCommandBuffer(cb);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(queue);
    vkFreeCommandBuffers(dev, pool, 1, &cb);
  }

  void destroy_swapchain_views() {
    for (auto f : fbs) vkDestroyFramebuffer(dev, f, nullptr);
    for (auto v : views) vkDestroyImageView(dev, v, nullptr);
    for (auto s : done) vkDestroySemaphore(dev, s, nullptr);
    fbs.clear();
    views.clear();
    done.clear();
  }

  bool make_swapchain(uint32_t w, uint32_t h, std::string* err) {
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surf, &caps);
    if (caps.currentExtent.width != 0xFFFFFFFFu) ext = caps.currentExtent;
    else ext = {std::clamp(w, caps.minImageExtent.width, caps.maxImageExtent.width),
                std::clamp(h, caps.minImageExtent.height, caps.maxImageExtent.height)};
    if (ext.width == 0 || ext.height == 0) return true;  // minimised: no swapchain until restored
    uint32_t n = std::max(caps.minImageCount, 2u) + 1;
    if (caps.maxImageCount) n = std::min(n, caps.maxImageCount);
    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = surf;
    ci.minImageCount = n;
    ci.imageFormat = kFormat;
    ci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    ci.imageExtent = ext;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;  // vsync
    ci.clipped = VK_TRUE;
    VkSwapchainKHR old = sc;
    ci.oldSwapchain = old;
    if (!vk_ok(vkCreateSwapchainKHR(dev, &ci, nullptr, &sc), "vkCreateSwapchainKHR", err)) return false;
    if (old) vkDestroySwapchainKHR(dev, old, nullptr);
    uint32_t count = 0;
    vkGetSwapchainImagesKHR(dev, sc, &count, nullptr);
    images.resize(count);
    vkGetSwapchainImagesKHR(dev, sc, &count, images.data());
    for (VkImage img : images) {
      VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      vi.image = img;
      vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
      vi.format = kFormat;
      vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      VkImageView v;
      if (!vk_ok(vkCreateImageView(dev, &vi, nullptr, &v), "vkCreateImageView", err)) return false;
      views.push_back(v);
      VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
      fi.renderPass = rp;
      fi.attachmentCount = 1;
      fi.pAttachments = &v;
      fi.width = ext.width;
      fi.height = ext.height;
      fi.layers = 1;
      VkFramebuffer fb;
      if (!vk_ok(vkCreateFramebuffer(dev, &fi, nullptr, &fb), "vkCreateFramebuffer", err)) return false;
      fbs.push_back(fb);
      VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      VkSemaphore s;
      vkCreateSemaphore(dev, &si, nullptr, &s);
      done.push_back(s);
    }
    return true;
  }

  void destroy_offscreen() {
    if (off_fb) vkDestroyFramebuffer(dev, off_fb, nullptr);
    if (off_view) vkDestroyImageView(dev, off_view, nullptr);
    if (off_img) vkDestroyImage(dev, off_img, nullptr);
    if (off_mem) vkFreeMemory(dev, off_mem, nullptr);
    if (rb_buf) vkDestroyBuffer(dev, rb_buf, nullptr);
    if (rb_mem) vkFreeMemory(dev, rb_mem, nullptr);
    off_fb = VK_NULL_HANDLE;
    off_view = VK_NULL_HANDLE;
    off_img = VK_NULL_HANDLE;
    off_mem = VK_NULL_HANDLE;
    rb_buf = VK_NULL_HANDLE;
    rb_mem = VK_NULL_HANDLE;
  }

  bool make_offscreen(uint32_t w, uint32_t h, std::string* err) {
    destroy_offscreen();
    off_w = w;
    off_h = h;
    if (!make_image(w, h, kFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &off_img,
                    &off_mem, &off_view, err))
      return false;
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = rp;
    fi.attachmentCount = 1;
    fi.pAttachments = &off_view;
    fi.width = w;
    fi.height = h;
    fi.layers = 1;
    if (!vk_ok(vkCreateFramebuffer(dev, &fi, nullptr, &off_fb), "vkCreateFramebuffer", err)) return false;
    return make_buffer(VkDeviceSize(w) * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &rb_buf, &rb_mem, err);
  }

  bool make_pipeline(std::string* err) {
    VkAttachmentDescription att{};
    att.format = kFormat;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = offscreen ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    VkSubpassDependency deps[2] = {dep, {}};
    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1;
    rpi.pAttachments = &att;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    rpi.dependencyCount = offscreen ? 2 : 1;
    rpi.pDependencies = deps;
    if (!vk_ok(vkCreateRenderPass(dev, &rpi, nullptr, &rp), "vkCreateRenderPass", err)) return false;

    VkDescriptorSetLayoutBinding b[2] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},   // font
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}};  // pictures
    VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dli.bindingCount = 2;
    dli.pBindings = b;
    if (!vk_ok(vkCreateDescriptorSetLayout(dev, &dli, nullptr, &dsl), "vkCreateDescriptorSetLayout", err)) return false;
    VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &dsl;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    if (!vk_ok(vkCreatePipelineLayout(dev, &pli, nullptr, &pl), "vkCreatePipelineLayout", err)) return false;

    auto module = [&](const uint32_t* code, size_t bytes) {
      VkShaderModuleCreateInfo si{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      si.codeSize = bytes;
      si.pCode = code;
      VkShaderModule m = VK_NULL_HANDLE;
      vkCreateShaderModule(dev, &si, nullptr, &m);
      return m;
    };
    VkShaderModule vs = module(ui_vert, sizeof ui_vert), fs = module(ui_frag, sizeof ui_frag);
    VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                 {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs;
    stages[1].pName = "main";
    VkVertexInputBindingDescription vb{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription va[5] = {
        {0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, x)},
        {1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, u)},
        {2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(Vertex, rgba)},
        {3, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Vertex, p)},
        {4, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Vertex, q)},
    };
    VkPipelineVertexInputStateCreateInfo vin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vin.vertexBindingDescriptionCount = 1;
    vin.pVertexBindingDescriptions = &vb;
    vin.vertexAttributeDescriptionCount = 5;
    vin.pVertexAttributeDescriptions = va;
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState ba{};
    ba.blendEnable = VK_TRUE;  // premultiplied alpha
    ba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    ba.colorBlendOp = VK_BLEND_OP_ADD;
    ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    ba.alphaBlendOp = VK_BLEND_OP_ADD;
    ba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &ba;
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.stageCount = 2;
    gi.pStages = stages;
    gi.pVertexInputState = &vin;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &ds;
    gi.layout = pl;
    gi.renderPass = rp;
    VkResult r = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gi, nullptr, &pipe);
    vkDestroyShaderModule(dev, vs, nullptr);
    vkDestroyShaderModule(dev, fs, nullptr);
    return vk_ok(r, "vkCreateGraphicsPipelines", err);
  }
};

bool VkUi::init(HWND hwnd, uint32_t w, uint32_t h, std::string* err) {
  d_ = new Impl;
  Impl& d = *d_;
  d.offscreen = hwnd == nullptr;
  d.hwnd = hwnd;
  w_ = w;
  h_ = h;
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "TheConduit";
  app.apiVersion = VK_API_VERSION_1_1;
  const char* exts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ici.pApplicationInfo = &app;
  ici.enabledExtensionCount = d.offscreen ? 0 : 2;
  ici.ppEnabledExtensionNames = exts;
  if (!vk_ok(vkCreateInstance(&ici, nullptr, &d.inst), "vkCreateInstance", err)) return false;
  if (!d.offscreen) {
    VkWin32SurfaceCreateInfoKHR si{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    si.hinstance = GetModuleHandleW(nullptr);
    si.hwnd = hwnd;
    if (!vk_ok(vkCreateWin32SurfaceKHR(d.inst, &si, nullptr, &d.surf), "vkCreateWin32SurfaceKHR", err)) return false;
  }
  uint32_t n = 0;
  vkEnumeratePhysicalDevices(d.inst, &n, nullptr);
  std::vector<VkPhysicalDevice> devs(n);
  vkEnumeratePhysicalDevices(d.inst, &n, devs.data());
  // prefer a discrete GPU with a graphics queue that can present to the window
  int best = -1;
  for (uint32_t i = 0; i < n; ++i) {
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(devs[i], &props);
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qs(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qn, qs.data());
    for (uint32_t q = 0; q < qn; ++q) {
      VkBool32 present = VK_TRUE;
      if (!d.offscreen) vkGetPhysicalDeviceSurfaceSupportKHR(devs[i], q, d.surf, &present);
      if (!(qs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !present) continue;
      int score = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : 1;
      if (score > best) {
        best = score;
        d.phys = devs[i];
        d.qfam = q;
        device_name_ = props.deviceName;
      }
      break;
    }
  }
  if (!d.phys) {
    if (err) *err = "no Vulkan GPU with a graphics queue";
    return false;
  }
  vkGetPhysicalDeviceMemoryProperties(d.phys, &d.memprops);
  float prio = 1.0f;
  VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qci.queueFamilyIndex = d.qfam;
  qci.queueCount = 1;
  qci.pQueuePriorities = &prio;
  const char* dexts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.queueCreateInfoCount = 1;
  dci.pQueueCreateInfos = &qci;
  dci.enabledExtensionCount = d.offscreen ? 0 : 1;
  dci.ppEnabledExtensionNames = dexts;
  if (!vk_ok(vkCreateDevice(d.phys, &dci, nullptr, &d.dev), "vkCreateDevice", err)) return false;
  vkGetDeviceQueue(d.dev, d.qfam, 0, &d.queue);

  VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  cpi.queueFamilyIndex = d.qfam;
  if (!vk_ok(vkCreateCommandPool(d.dev, &cpi, nullptr, &d.pool), "vkCreateCommandPool", err)) return false;
  if (!d.make_pipeline(err)) return false;

  // quads: indices 0 1 2, 2 1 3 per four vertices
  {
    const VkDeviceSize bytes = VkDeviceSize(kMaxQuads) * 6 * 4;
    if (!d.make_buffer(bytes, VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &d.ibuf, &d.imem, err))
      return false;
    uint32_t* p = nullptr;
    vkMapMemory(d.dev, d.imem, 0, bytes, 0, reinterpret_cast<void**>(&p));
    for (uint32_t q = 0; q < kMaxQuads; ++q) {
      const uint32_t b = q * 4;
      p[q * 6 + 0] = b;
      p[q * 6 + 1] = b + 1;
      p[q * 6 + 2] = b + 2;
      p[q * 6 + 3] = b + 2;
      p[q * 6 + 4] = b + 1;
      p[q * 6 + 5] = b + 3;
    }
    vkUnmapMemory(d.dev, d.imem);
  }
  for (auto& f : d.frames) {
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = d.pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    vkAllocateCommandBuffers(d.dev, &ai, &f.cb);
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    vkCreateFence(d.dev, &fi, nullptr, &f.fence);
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    vkCreateSemaphore(d.dev, &si, nullptr, &f.acquired);
    const VkDeviceSize bytes = VkDeviceSize(kMaxQuads) * 4 * sizeof(Vertex);
    if (!d.make_buffer(bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &f.vbuf, &f.vmem, err))
      return false;
    vkMapMemory(d.dev, f.vmem, 0, bytes, 0, &f.vmap);
  }
  VkSamplerCreateInfo smi{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  smi.magFilter = VK_FILTER_LINEAR;
  smi.minFilter = VK_FILTER_LINEAR;
  smi.addressModeU = smi.addressModeV = smi.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  smi.maxLod = 0.0f;
  if (!vk_ok(vkCreateSampler(d.dev, &smi, nullptr, &d.sampler), "vkCreateSampler", err)) return false;
  VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2};
  VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dpi.maxSets = 1;
  dpi.poolSizeCount = 1;
  dpi.pPoolSizes = &ps;
  if (!vk_ok(vkCreateDescriptorPool(d.dev, &dpi, nullptr, &d.dpool), "vkCreateDescriptorPool", err)) return false;
  VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  dai.descriptorPool = d.dpool;
  dai.descriptorSetCount = 1;
  dai.pSetLayouts = &d.dsl;
  if (!vk_ok(vkAllocateDescriptorSets(d.dev, &dai, &d.dset), "vkAllocateDescriptorSets", err)) return false;
  // the picture atlas, cleared to transparent
  if (!d.make_image(kImageAtlas, kImageAtlas, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &d.pics, &d.pics_mem, &d.pics_view, err))
    return false;
  {
    VkCommandBuffer cb = d.one_shot_begin();
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = d.pics;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr,
                         1, &b);
    VkClearColorValue zero{};
    vkCmdClearColorImage(cb, d.pics, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &b.subresourceRange);
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
    d.one_shot_end(cb);
    VkDescriptorImageInfo ii{d.sampler, d.pics_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wds{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wds.dstSet = d.dset;
    wds.dstBinding = 1;
    wds.descriptorCount = 1;
    wds.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wds.pImageInfo = &ii;
    vkUpdateDescriptorSets(d.dev, 1, &wds, 0, nullptr);
  }
  if (d.offscreen) return d.make_offscreen(w, h, err);
  return d.make_swapchain(w, h, err);
}

bool VkUi::upload_font(const uint8_t* r8, uint32_t w, uint32_t h, std::string* err) {
  Impl& d = *d_;
  if (!d.make_image(w, h, VK_FORMAT_R8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &d.font,
                    &d.font_mem, &d.font_view, err))
    return false;
  VkBuffer sb;
  VkDeviceMemory sm;
  if (!d.make_buffer(VkDeviceSize(w) * h, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &sb, &sm, err))
    return false;
  void* p = nullptr;
  vkMapMemory(d.dev, sm, 0, VkDeviceSize(w) * h, 0, &p);
  std::memcpy(p, r8, size_t(w) * h);
  vkUnmapMemory(d.dev, sm);
  VkCommandBuffer cb = d.one_shot_begin();
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = d.font;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr,
                       1, &b);
  VkBufferImageCopy c{};
  c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  c.imageExtent = {w, h, 1};
  vkCmdCopyBufferToImage(cb, sb, d.font, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
  b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                       nullptr, 1, &b);
  d.one_shot_end(cb);
  vkDestroyBuffer(d.dev, sb, nullptr);
  vkFreeMemory(d.dev, sm, nullptr);
  VkDescriptorImageInfo ii{d.sampler, d.font_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkWriteDescriptorSet wds{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  wds.dstSet = d.dset;
  wds.descriptorCount = 1;
  wds.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  wds.pImageInfo = &ii;
  vkUpdateDescriptorSets(d.dev, 1, &wds, 0, nullptr);
  return true;
}

bool VkUi::upload_image(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t* rgba, std::string* err) {
  if (!d_ || !w || !h || x + w > kImageAtlas || y + h > kImageAtlas) {
    if (err) *err = "upload_image: region outside the atlas";
    return false;
  }
  Impl& d = *d_;
  vkDeviceWaitIdle(d.dev);  // frames in flight may sample the atlas (pictures change rarely)
  const VkDeviceSize bytes = VkDeviceSize(w) * h * 4;
  VkBuffer sb;
  VkDeviceMemory sm;
  if (!d.make_buffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &sb, &sm, err))
    return false;
  void* p = nullptr;
  vkMapMemory(d.dev, sm, 0, bytes, 0, &p);
  std::memcpy(p, rgba, size_t(bytes));
  vkUnmapMemory(d.dev, sm);
  VkCommandBuffer cb = d.one_shot_begin();
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = d.pics;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;  // keeps the other pictures
  b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
  b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                       nullptr, 1, &b);
  VkBufferImageCopy c{};
  c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  c.imageOffset = {int32_t(x), int32_t(y), 0};
  c.imageExtent = {w, h, 1};
  vkCmdCopyBufferToImage(cb, sb, d.pics, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
  b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                       nullptr, 1, &b);
  d.one_shot_end(cb);
  vkDestroyBuffer(d.dev, sb, nullptr);
  vkFreeMemory(d.dev, sm, nullptr);
  return true;
}

void VkUi::resize(uint32_t w, uint32_t h) {
  if (w == w_ && h == h_) return;
  w_ = w;
  h_ = h;
  if (!d_) return;  // WM_SIZE arrives during CreateWindowEx, before init()
  Impl& d = *d_;
  vkDeviceWaitIdle(d.dev);
  if (d.offscreen) {
    d.make_offscreen(w, h, nullptr);
  } else {
    d.sc_dirty = true;
  }
}

bool VkUi::draw(const std::vector<Vertex>& quads, const FrameParams& fp) {
  Impl& d = *d_;
  if (!d.offscreen) {
    if (d.sc_dirty || !d.sc) {
      vkDeviceWaitIdle(d.dev);
      d.destroy_swapchain_views();
      if (!d.make_swapchain(w_, h_, nullptr)) return false;
      d.sc_dirty = false;
    }
    if (d.ext.width == 0 || d.ext.height == 0 || d.fbs.empty()) {
      d.sc_dirty = true;
      return false;
    }
  }
  Impl::Frame& f = d.frames[d.frame];
  vkWaitForFences(d.dev, 1, &f.fence, VK_TRUE, UINT64_MAX);
  uint32_t image = 0;
  if (!d.offscreen) {
    VkResult r = vkAcquireNextImageKHR(d.dev, d.sc, UINT64_MAX, f.acquired, VK_NULL_HANDLE, &image);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
      d.sc_dirty = true;
      return false;
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) return false;
  }
  vkResetFences(d.dev, 1, &f.fence);
  const uint32_t nquads = std::min<uint32_t>(uint32_t(quads.size() / 4), kMaxQuads);
  std::memcpy(f.vmap, quads.data(), size_t(nquads) * 4 * sizeof(Vertex));
  const uint32_t W = d.offscreen ? d.off_w : d.ext.width, H = d.offscreen ? d.off_h : d.ext.height;

  vkResetCommandBuffer(f.cb, 0);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(f.cb, &bi);
  VkClearValue clear{};
  clear.color = {{0.0f, 0.0f, 0.0f, 1.0f}};
  VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  rbi.renderPass = d.rp;
  rbi.framebuffer = d.offscreen ? d.off_fb : d.fbs[image];
  rbi.renderArea = {{0, 0}, {W, H}};
  rbi.clearValueCount = 1;
  rbi.pClearValues = &clear;
  vkCmdBeginRenderPass(f.cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
  VkViewport vp{0.0f, 0.0f, float(W), float(H), 0.0f, 1.0f};
  VkRect2D scissor{{0, 0}, {W, H}};
  vkCmdSetViewport(f.cb, 0, 1, &vp);
  vkCmdSetScissor(f.cb, 0, 1, &scissor);
  if (nquads) {
    vkCmdBindPipeline(f.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, d.pipe);
    vkCmdBindDescriptorSets(f.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, d.pl, 0, 1, &d.dset, 0, nullptr);
    const float pc[4] = {float(W), float(H), fp.time, fp.scale};
    vkCmdPushConstants(f.cb, d.pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
    VkDeviceSize off = 0;
    vkCmdBindVertexBuffers(f.cb, 0, 1, &f.vbuf, &off);
    vkCmdBindIndexBuffer(f.cb, d.ibuf, 0, VK_INDEX_TYPE_UINT32);
    vkCmdDrawIndexed(f.cb, nquads * 6, 1, 0, 0, 0);
  }
  vkCmdEndRenderPass(f.cb);
  if (d.offscreen) {
    VkBufferImageCopy c{};
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageExtent = {W, H, 1};
    vkCmdCopyImageToBuffer(f.cb, d.off_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.rb_buf, 1, &c);
  }
  vkEndCommandBuffer(f.cb);
  VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &f.cb;
  if (!d.offscreen) {
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &f.acquired;
    si.pWaitDstStageMask = &wait_stage;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &d.done[image];
  }
  if (vkQueueSubmit(d.queue, 1, &si, f.fence) != VK_SUCCESS) return false;
  if (!d.offscreen) {
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &d.done[image];
    pi.swapchainCount = 1;
    pi.pSwapchains = &d.sc;
    pi.pImageIndices = &image;
    VkResult r = vkQueuePresentKHR(d.queue, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) d.sc_dirty = true;
  } else {
    vkWaitForFences(d.dev, 1, &f.fence, VK_TRUE, UINT64_MAX);
  }
  d.frame = (d.frame + 1) % kFrames;
  return true;
}

bool VkUi::read_back(std::vector<uint32_t>* rgba) {
  Impl& d = *d_;
  if (!d.offscreen) return false;
  vkDeviceWaitIdle(d.dev);
  const size_t n = size_t(d.off_w) * d.off_h;
  rgba->resize(n);
  void* p = nullptr;
  vkMapMemory(d.dev, d.rb_mem, 0, VkDeviceSize(n) * 4, 0, &p);
  const uint8_t* s = static_cast<const uint8_t*>(p);
  uint8_t* o = reinterpret_cast<uint8_t*>(rgba->data());
  for (size_t i = 0; i < n; ++i) {  // BGRA -> RGBA, opaque
    o[i * 4 + 0] = s[i * 4 + 2];
    o[i * 4 + 1] = s[i * 4 + 1];
    o[i * 4 + 2] = s[i * 4 + 0];
    o[i * 4 + 3] = 255;
  }
  vkUnmapMemory(d.dev, d.rb_mem);
  return true;
}

void VkUi::shutdown() {
  if (!d_) return;
  Impl& d = *d_;
  if (d.dev) {
    vkDeviceWaitIdle(d.dev);
    for (auto& f : d.frames) {
      if (f.vbuf) vkDestroyBuffer(d.dev, f.vbuf, nullptr);
      if (f.vmem) vkFreeMemory(d.dev, f.vmem, nullptr);
      if (f.fence) vkDestroyFence(d.dev, f.fence, nullptr);
      if (f.acquired) vkDestroySemaphore(d.dev, f.acquired, nullptr);
    }
    d.destroy_swapchain_views();
    if (d.sc) vkDestroySwapchainKHR(d.dev, d.sc, nullptr);
    d.destroy_offscreen();
    if (d.ibuf) vkDestroyBuffer(d.dev, d.ibuf, nullptr);
    if (d.imem) vkFreeMemory(d.dev, d.imem, nullptr);
    if (d.font_view) vkDestroyImageView(d.dev, d.font_view, nullptr);
    if (d.font) vkDestroyImage(d.dev, d.font, nullptr);
    if (d.font_mem) vkFreeMemory(d.dev, d.font_mem, nullptr);
    if (d.pics_view) vkDestroyImageView(d.dev, d.pics_view, nullptr);
    if (d.pics) vkDestroyImage(d.dev, d.pics, nullptr);
    if (d.pics_mem) vkFreeMemory(d.dev, d.pics_mem, nullptr);
    if (d.sampler) vkDestroySampler(d.dev, d.sampler, nullptr);
    if (d.dpool) vkDestroyDescriptorPool(d.dev, d.dpool, nullptr);
    if (d.pipe) vkDestroyPipeline(d.dev, d.pipe, nullptr);
    if (d.pl) vkDestroyPipelineLayout(d.dev, d.pl, nullptr);
    if (d.dsl) vkDestroyDescriptorSetLayout(d.dev, d.dsl, nullptr);
    if (d.rp) vkDestroyRenderPass(d.dev, d.rp, nullptr);
    if (d.pool) vkDestroyCommandPool(d.dev, d.pool, nullptr);
    vkDestroyDevice(d.dev, nullptr);
  }
  if (d.surf) vkDestroySurfaceKHR(d.inst, d.surf, nullptr);
  if (d.inst) vkDestroyInstance(d.inst, nullptr);
  delete d_;
  d_ = nullptr;
}

}  // namespace fe
