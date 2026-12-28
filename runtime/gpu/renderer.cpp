// GX -> Vulkan 1.3 renderer (see renderer.h). Facts for the BP state it maps: YAGCD "GX"
//   BP 0x00 GEN_MODE (14-15 cull: none / back / front / all), 0x20 / 0x21 scissor (x 12-22,
//   y 0-10, + 342 offset as set by BP 0x59), 0x40 Z mode (0 enable, 1-3 func, 4 update), 0x41
//   blend (0 blend, 1 logic op, 3 colour update, 4 alpha update, 5-7 dst factor, 8-10 src factor,
//   11 subtract, 12-15 logic op), 0x43 PE control (0-2 EFB format), 0x49 / 0x4A copy source
//   (x 0-9, y 10-19; width-1, height-1), 0x4B copy destination >> 5, 0x4D destination stride in
//   32-byte units, 0x4E XFB y scale (256 = 1:1), 0x4F / 0x50 clear colour (AR, GB), 0x51 clear Z,
//   0x52 copy control (3-6 target format, 9 half scale, 11 clear, 14 to XFB, 15 intensity),
//   0x80-0xBB texture maps (TEX_MODE0 / 1, TEX_IMAGE0-3, TLUT).
#include "gpu/renderer.h"
#include "gpu/materials.h"
#include "gpu/prompts.h"
#include "gpu/rt.h"

#include <windows.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <thread>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <filesystem>
#include <string>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "core/log.h"
#include "core/png.h"
#include "gpu/texture_decode.h"
#include "gpu/vk_shared.h"
#include "gpu/vertex_loader.h"
#include "gx/gx.h"
#include "efb_copy_hi_comp.h"
#include "efb_decode_comp.h"
#include "efb_down_comp.h"
#include "efb_down_lin_comp.h"
#include "efb_down_z_comp.h"
#include "efb_encode_comp.h"
#include "efb_encode_z_comp.h"
#include "efb_tile_comp.h"
#include "gx_uber_frag.h"
#include "gx_uber_g_frag.h"
#include "gx_uber_g_vert.h"
#include "gx_uber_m_frag.h"
#include "gx_uber_vert.h"

namespace wrc::gpu {
namespace {

// Per-category CPU time, logged every 5 s with the XFB copy rate (WRC_RENDER_STATS=0 silences).
// Rates count every EFB copy (XFB and render-to-texture).
enum Timer { kTexture, kVertex, kRecord, kFlush, kSubmit, kCopyOut, kTimers };
const char* const kTimerName[kTimers] = {"textures", "vertices", "record", "submit+wait", "(of it submit)", "copy-out"};
double g_time[kTimers];
LARGE_INTEGER g_qpf;
struct Scoped {
  Timer t;
  LARGE_INTEGER a;
  explicit Scoped(Timer tt) : t(tt) { QueryPerformanceCounter(&a); }
  ~Scoped() {
    LARGE_INTEGER b;
    QueryPerformanceCounter(&b);
    g_time[t] += double(b.QuadPart - a.QuadPart) / double(g_qpf.QuadPart);
  }
};

constexpr uint32_t kEfbW = 640, kEfbH = 528;
constexpr uint32_t kMaxTextures = 4096;
constexpr VkDeviceSize kVertexRing = 64ull << 20, kIndexRing = 16ull << 20, kXfRing = 64ull << 20,
                       kBpRing = 8ull << 20, kUploadRing = 64ull << 20;
constexpr uint32_t kXfWords = 0x1058, kBpWords = 0x108;

struct Buffer {
  VkBuffer buf = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  uint8_t* map = nullptr;
  VkDeviceSize size = 0, used = 0;
  VkDeviceSize lo = 0, hi = 0;  // the part in use as a ring: all of it, or one half per frame (Vk::defer)
};
struct Image {
  VkImage img = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
};
struct Texture {
  Image im;
  uint32_t w = 0, h = 0, levels = 1;
  uint64_t hash = 0;
  uint64_t checked = ~0ull;  // frame the content was last verified
  uint64_t used = 0;         // Vk::xfb_copies when a draw last looked it up (evict_textures)
  // materials (gpu/materials.h): content key (hash, with the palette's for paletted formats),
  // level 0's measurements, and (survey only) its texels
  uint64_t mat_key = 0;
  uint32_t fmt = 0;
  mat::Stats st;
  std::vector<uint32_t> px0;
  int prompt = -1;  // the button picture this is the colours of (gpu/prompts.h)
  std::unordered_map<uint64_t, uint32_t> desc;  // sampler key -> descriptor index
};

// EFB copies to textures stay on the GPU (WRC_EFB_GPU_TEX=0 off, =check compares every decode
// with the CPU path): at the copy, efb_encode.comp writes the texel values the CPU path would write
// to guest memory; a draw that samples the copy gets them decoded by efb_decode.comp in the
// texture format it reads. Guest memory is written from a readback at the next resolve point
// (XFB copy, draw done / token, a texture overlapping a copy the GPU path cannot serve, readback
// ring full), so a frame waits for the GPU once instead of once per copy.
struct DecodedTex {
  Image im;
  VkDescriptorSet set = VK_NULL_HANDLE;
  VkDescriptorSet fused_set = VK_NULL_HANDLE;  // scaled EFB -> im in one pass (efb_copy_hi.comp)
  uint64_t gen = ~0ull;  // copy generation decoded
  std::unordered_map<uint64_t, uint32_t> desc;
};
struct CopyTex {
  Image enc;
  VkDescriptorSet enc_set = VK_NULL_HANDLE, tile_set = VK_NULL_HANDLE;
  VkDescriptorSet encz_set = VK_NULL_HANDLE;  // depth copies: depth buffer -> enc (efb_encode_z.comp)
  // Internal resolution above 1x: what draws sample comes from the scaled EFB, by one of two
  // routes. enc_hi: the copy encoded at the scaled size (valid for generation enc_hi_gen), decoded
  // when sampled. Or, when the previous copy here was sampled in exactly one texture format,
  // efb_copy_hi.comp writes that format's decoded image directly. A copy whose predecessor no draw
  // sampled gets neither (most are read by the CPU only); if it is sampled after all, that
  // generation is decoded from the native encode (dec key without kHiKey).
  Image enc_hi;
  VkDescriptorSet enc_hi_set = VK_NULL_HANDLE;
  uint64_t enc_hi_gen = ~0ull, sampled_gen = ~0ull;
  uint8_t sampled_hist = 0xFF;  // bit n: the copy n + 1 generations ago was sampled by a draw (debug dump)
  std::unordered_map<uint64_t, uint8_t> sampled_by_sig;  // copy signature -> was sampled, newest in bit 0
  uint64_t sig = 0, frame = ~0ull;
  uint32_t ordinal = 0;
  bool force_enc = false;
  uint32_t dbg_route = 0;  // WRC_RES_COPY_DEBUG: per generation, 2 bits: 0 none, 1 one pass, 2 encoded; newest low
  uint32_t dbg_native = 0, dbg_hidec = 0;  // sampled at native size / decoded from enc_hi, since the last dump  // sampled in more than one texture format: always through enc_hi
  uint32_t tw = 0, th = 0, cfmt = 0, stride = 0, bytes = 0;
  uint64_t gen = 0;
  bool pending = false;  // newest copy not written to guest memory yet
  bool valid = false;    // written, and guest memory still holds what was written
  uint64_t mem_hash = 0, mem_checked = ~0ull;
  std::unordered_map<uint32_t, DecodedTex> dec;  // by sampled texture format
  uint64_t used = 0;  // Vk::xfb_copies when last copied to or sampled (evict_copies)
};
struct PendingCopy {
  VkDeviceSize off;        // EFB pixels (CPU encode path, and check mode)
  VkDeviceSize tiled_off;  // guest bytes tiled on the GPU (efb_tile.comp), when tiled
  uint32_t w, h, fmt, dest, stride, bytes;
  uint32_t row_bytes, rows;
  bool half, intensity, tiled, efb;
  bool depth;  // a Z24 copy: readback holds float depth, converted at the resolve
  CopyTex* ct;
  uint64_t gen;
};
// A token whose copies the completion thread writes to guest memory once the GPU has made them
// (see defer_token). Owned by the CP thread; the completion thread works on it between queueing
// and the end of its service, and only reads `copies`.
struct Batch {
  VkFence fence = VK_NULL_HANDLE;  // signalled when the copies are in the readback buffer (none: no copies)
  std::vector<PendingCopy> copies;
  std::vector<uint64_t> hashes;  // guest bytes of each copy as written
  uint16_t token = 0;
  bool irq = false;
  uint32_t tile_ok = 0, tile_bad = 0;
  LARGE_INTEGER t0{};
  double latency_ms = 0;  // queued -> interrupt raised
  // A frame handed over at its XFB copy (Vk::defer) instead of a token: after the copies the
  // completion thread writes the XFB to guest memory from the readback.
  bool frame = false;
  VkDeviceSize xfb_off = 0;
  uint32_t xfb_w = 0, xfb_h = 0, xfb_dest = 0, xfb_stride = 0, xfb_yscale = 0;
  uint64_t xfb_n = 0;
  uint32_t set = 0, ncmds = 0;  // its half of the command buffers (GPU time, read when it is taken over)
  std::atomic<bool> done{false};  // served (set under g_cq_mu)
};
constexpr uint32_t kHiKey = 0x100;  // CopyTex::dec key bit: decoded at the internal resolution
enum WaitReason { kWaitXfb, kWaitSample, kWaitSync, kWaitFull, kWaitReasons };
const char* const kWaitName[kWaitReasons] = {"XFB", "sampled", "sync", "ring"};
// Wait probe (WRC_WAIT_PROBE=1): what each GPU wait costs and whether the CP had or got more
// commands to parse meanwhile (= what a completion thread could overlap). Kinds: the wait
// reasons with "sync" split into draw done and token.
enum ProbeKind { kPkXfb, kPkSample, kPkDone, kPkToken, kPkFull, kPkKinds };
const char* const kPkName[kPkKinds] = {"XFB", "sampled", "draw done", "token", "ring"};
struct WaitProbe {
  uint64_t n = 0, with_backlog = 0, grew = 0, backlog_bytes = 0, grown_bytes = 0;
  double ms = 0, max_ms = 0;
};
WaitProbe g_probe[kPkKinds];
bool g_probe_on = false;
bool g_sync_token = false;  // the sync wait in progress is a token's

struct Vk {
  VkInstance inst = VK_NULL_HANDLE;
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  VkDevice dev = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t qfam = 0;
  VkPhysicalDeviceMemoryProperties memprops{};
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  // Early submits (WRC_EARLY_SUBMIT=0 off): the open command buffer goes to the GPU after every
  // texture copy and every kEarlyDraws draws without waiting, so the GPU works while the CP thread
  // records on; the waits at the sync points (flush) then only wait for the rest. cmd is
  // cmds[cmd_i]; buffers 0 .. cmd_i - 1 are in flight until the next flush, which waits for all of
  // them (one queue: the last submit's fence covers the earlier ones) and only then resets the
  // rings. Two timestamp queries per buffer.
  static constexpr uint32_t kCmds = 128, kEarlyDraws = 48;
  VkCommandBuffer cmds[2 * kCmds] = {};
  uint32_t cmd_i = 0, draws_in_cmd = 0;
  bool early = true;
  // Frames in flight (WRC_FRAME_DEFER=1, docs/PERFORMANCE.md "The wait at the frame's XFB copy"):
  // the XFB copy does not wait for the GPU. The frame's last command buffer goes out with a fence
  // and the completion thread writes the pending texture copies and the XFB to guest memory; the
  // game's draw done that follows the copy is answered once the frame's own tokens are (see the
  // draw-done hook), so the game builds the next frame while the GPU finishes this one's last
  // part. One frame is in flight at most: the rings, the readback ring
  // and the command buffers have two halves (fset), a frame records into one, and the next hand-over
  // first waits until the frame before has left the other (normally long done). Every other wait
  // (flush) still ends with nothing in flight.
  bool defer = false;
  uint32_t fset = 0, cmd_base = 0;  // this frame's half; cmd is cmds[cmd_base + cmd_i]
  Batch* inflight = nullptr;        // the frame handed over last, until it is taken over (reap)
  uint64_t n_handed = 0, n_settle_waits = 0, n_early_done = 0;
  double settle_ms = 0, token_wait_ms = 0;
  bool xfb_hash = false;  // WRC_XFB_HASH=1: a log line with a hash of every XFB copy's pixels
  uint64_t early_submits = 0;
  // Completion thread (WRC_COMPLETION=0 off): a token does not make the CP wait for the GPU. Its
  // pending copies go to the GPU with a fence and to the completion thread, which waits, writes
  // them to guest memory and then delivers the token; the CP records on. Order is kept: batches
  // are served first in, first out, and every other wait (flush) and the draw done drain them
  // first. The readback ring is not reset while batches are in flight.
  bool completion = true;
  std::vector<VkFence> free_fences;
  std::vector<Batch*> batches;  // queued and not reaped yet (CP thread)
  uint64_t n_tok_deferred = 0;
  double tok_ms = 0, tok_ms_max = 0;
  VkFence fence = VK_NULL_HANDLE;
  VkDescriptorSetLayout cdsl = VK_NULL_HANDLE;
  VkDescriptorPool cpool = VK_NULL_HANDLE;
  VkPipelineLayout clayout = VK_NULL_HANDLE;
  VkPipeline enc_pipe = VK_NULL_HANDLE, dec_pipe = VK_NULL_HANDLE, tile_pipe = VK_NULL_HANDLE;
  VkDescriptorSetLayout tdsl = VK_NULL_HANDLE;
  VkPipelineLayout tlayout = VK_NULL_HANDLE;
  uint64_t tile_bad = 0, tile_ok = 0;
  std::unordered_map<uint64_t, CopyTex> copytex;
  std::vector<VkDescriptorSet> free_csets, free_tsets, free_zsets;  // of evicted copies, by layout (cdsl, tdsl, ezdsl)
  uint64_t copies_evicted = 0;
  std::vector<PendingCopy> pending;
  VkDeviceSize rb_used = 0;
  int gpu_tex = 1;  // 0 off, 1 on, 2 check
  uint64_t waits[kWaitReasons] = {}, xfb_copies = 0, check_ok = 0, check_bad = 0;
  Buffer check;
  VkQueryPool ts_pool = VK_NULL_HANDLE;  // two GPU timestamps per submit (busy time in the 5 s line)
  double ts_period_ns = 1.0;
  double gpu_ms = 0;
  uint64_t draws_logged = 0;
  VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
  VkDescriptorPool dpool = VK_NULL_HANDLE;
  VkDescriptorSet set = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
  // Ray tracing (gpu/rt.h, WRC_RT_AO=1; all of this idle otherwise). The world pass = the frame's
  // first perspective pass with a large viewport; while it runs and until the AO is applied
  // (world == 1) draws go to two colour targets, the second taking view-space normals (shader
  // variant vs_g / fs_g), and opaque draws are added to the frame's ray-tracing scene.
  bool rt_on = false;
  VkShaderModule vs_g = VK_NULL_HANDLE, fs_g = VK_NULL_HANDLE;
  int world = 0;              // this frame: 0 not seen yet, 1 running (before the AO point), 2 done, 3 done and the EFB cleared since
  bool gbuf = false;          // rendering with the normals target bound
  bool rt_share = false;      // WRC_RT_SHADOWS=1: opaque world draws also write the share target (third attachment)
  bool world_opaque = false;  // the pass has drawn an opaque draw
  // Opaque draws with the world's camera per world pass of the frame (in the order the passes
  // start), this frame so far and in the whole previous frame: tells an early blended draw (a sky
  // layer before the scene: level 02_01) from the transparent draws that follow the scene.
  uint32_t world_pass_i = 0, world_n[4] = {}, world_prev_n[4] = {};
  bool mat_on = false;        // textures are measured for materials (reflections, or the survey)
  bool rt_mat = false;        // WRC_RT_REFL=1: opaque world draws also write the material target (fourth attachment)
  bool prompts_on = false;    // WRC_PROMPTS: button pictures for the player's device
  std::unordered_map<int, Texture> prompt_tex;  // prompt_desc: by picture, device, bindings, colours / mask
  Texture* map_tex[8] = {};   // texture_for_map's last answer per map (nullptr: none, or an EFB copy)
  uint32_t world_xf[12] = {}; // its viewport (XF 0x101A-0x101F) and projection (0x1020-0x1025)
  rt::View world_view{};
  Image efb_color, efb_depth;
  // Internal resolution (WRC_RES_SCALE): the EFB images are scale x 640 x 528; copies the CPU reads
  // are made from native-size images (efb_native colour, depth_native float depth) that
  // efb_down.comp / efb_down_z.comp fill from the scaled ones. scale 1: efb_src is efb_color.
  uint32_t scale = 1;
  Image efb_native, depth_native;
  const Image* efb_src = nullptr;
  // efb_native / depth_native hold the downsample of this region of the current EFB content
  // (no draw or clear since): consecutive copies of the same picture downsample once.
  bool native_ok = false, depth_ok = false;
  uint32_t native_rect[4] = {}, depth_rect[4] = {};
  // Depth copies on the GPU path (WRC_DEPTH_GPU=0: through guest memory with a GPU wait when a
  // draw samples one, as before).
  bool depth_gpu = true;
  VkDescriptorSetLayout ezdsl = VK_NULL_HANDLE;
  VkPipelineLayout ezlayout = VK_NULL_HANDLE;
  VkDescriptorPool ezpool = VK_NULL_HANDLE;
  VkSampler ezsampler = VK_NULL_HANDLE;
  VkPipeline encz_pipe = VK_NULL_HANDLE;
  uint64_t n_depth_gpu = 0;
  bool hi_opt = true;  // WRC_RES_COPY_OPT=0: every copy downsamples and encodes at both sizes
  VkPipeline copy_hi_pipe = VK_NULL_HANDLE;
  uint64_t n_down = 0, n_down_skip = 0, n_hi_fused = 0, n_hi_enc = 0, n_hi_skip = 0, n_hi_dec = 0, n_native_fallback = 0;
  VkPipeline down_pipe = VK_NULL_HANDLE, downz_pipe = VK_NULL_HANDLE;
  VkDescriptorSetLayout zdsl = VK_NULL_HANDLE;
  VkPipelineLayout zlayout = VK_NULL_HANDLE;
  VkDescriptorSet down_set = VK_NULL_HANDLE, downz_set = VK_NULL_HANDLE;
  // The colour downsample with linear taps (efb_down_lin.comp, default) instead of one read per
  // scaled pixel; WRC_RES_DOWN=exact keeps efb_down.comp.
  VkPipeline down_lin_pipe = VK_NULL_HANDLE;
  VkDescriptorSet down_lin_set = VK_NULL_HANDLE;
  VkSampler lin_sampler = VK_NULL_HANDLE;
  bool down_lin = true;
  // texture cache cost since the last 5-second line
  double tex_hash_s = 0, tex_upload_s = 0;
  uint64_t tex_hash_bytes = 0, tex_hashes = 0, tex_uploads = 0, tex_upload_bytes = 0;
  VkSampler zsampler = VK_NULL_HANDLE;
  uint64_t shot_every = 0;  // WRC_SHOT_HIRES=N: every N-th XFB copy at the internal resolution as PNG
  Buffer shot;
  Buffer vtx, idx, xf, bp, upload, readback;
  std::unordered_map<uint64_t, VkPipeline> pipelines;
  std::unordered_map<uint64_t, VkSampler> samplers;
  std::unordered_map<uint64_t, Texture> textures;
  uint32_t next_desc = 0;
  std::vector<uint32_t> free_desc;  // indices of released textures' and copies' descriptors, used again first
  uint32_t desc_limit = kMaxTextures;  // WRC_TEX_TABLE (tests): run out earlier
  uint32_t tex_budget = 2048;          // WRC_TEX_BUDGET: descriptors in use above which textures are released (0: never)
  uint64_t textures_evicted = 0;
  bool recording = false, rendering = false;
  bool xf_dirty = true;
  uint32_t xf_base = 0, bp_base = 0;
  bool have_bp = false;
  uint32_t last_bp[kBpWords];
  uint64_t frame = 0;
  std::vector<HostVertex> verts;
  std::vector<uint32_t> indices;
  RendererStats stats;
  void (*xfb_hook)(const uint32_t*, uint32_t, uint32_t) = nullptr;
  void (*bright_hook)(uint32_t) = nullptr;
  void (*prev_efb_copy)(uint32_t) = nullptr;
};
Vk v;

#define VKCHECK(x)                                                                         \
  do {                                                                                     \
    VkResult r_ = (x);                                                                     \
    if (r_ != VK_SUCCESS) fatal("Vulkan: %s failed (%d) at %s:%d", #x, r_, __FILE__, __LINE__); \
  } while (0)

uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
  for (uint32_t i = 0; i < v.memprops.memoryTypeCount; ++i)
    if ((bits & (1u << i)) && (v.memprops.memoryTypes[i].propertyFlags & want) == want) return i;
  fatal("Vulkan: no memory type 0x%X with flags 0x%X", bits, want);
}

// readback: host-cached memory. Plain host-visible memory is write-combined on NVIDIA, and the
// CPU read 1.1 MB of EFB copy per frame from it at ~25 ms (run perf1 / perf2).
// vram: video memory the CPU can write (resizable BAR), when there is some to spare: the first
// host-visible type is system memory, and the GPU then fetches ~21 MB of vertices per frame and the
// shaders' XF / BP snapshots over PCIe. Written once, front to back, never read by the CPU.
// Without resizable BAR (a 256 MB window) or with WRC_VRAM_RINGS=0: system memory.
Buffer make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, bool readback = false, bool vram = false) {
  Buffer b;
  b.size = b.hi = size;
  VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  ci.size = size;
  ci.usage = usage;
  VKCHECK(vkCreateBuffer(v.dev, &ci, nullptr, &b.buf));
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(v.dev, b.buf, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  if (readback) want |= VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  ai.memoryTypeIndex = mem_type(req.memoryTypeBits, want);
  if (vram) {
    const char* e = std::getenv("WRC_VRAM_RINGS");
    const VkMemoryPropertyFlags dw = want | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    for (uint32_t i = 0; i < v.memprops.memoryTypeCount && !(e && *e == '0'); ++i) {
      const VkMemoryType& t = v.memprops.memoryTypes[i];
      if (!(req.memoryTypeBits & (1u << i)) || (t.propertyFlags & dw) != dw || v.memprops.memoryHeaps[t.heapIndex].size < (2ull << 30))
        continue;
      VkMemoryAllocateInfo va = ai;
      va.memoryTypeIndex = i;
      if (vkAllocateMemory(v.dev, &va, nullptr, &b.mem) == VK_SUCCESS) break;
      b.mem = VK_NULL_HANDLE;
    }
    log_once(0x7E900000ull, LogLevel::Info, "renderer: vertices and draw state in %s",
             b.mem ? "video memory" : "system memory (no resizable BAR, or WRC_VRAM_RINGS=0)");
  }
  if (!b.mem) VKCHECK(vkAllocateMemory(v.dev, &ai, nullptr, &b.mem));
  VKCHECK(vkBindBufferMemory(v.dev, b.buf, b.mem, 0));
  VKCHECK(vkMapMemory(v.dev, b.mem, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&b.map)));
  return b;
}

Image make_image(uint32_t w, uint32_t h, uint32_t levels, VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags aspect) {
  Image im;
  VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.imageType = VK_IMAGE_TYPE_2D;
  ci.format = fmt;
  ci.extent = {w, h, 1};
  ci.mipLevels = levels;
  ci.arrayLayers = 1;
  ci.samples = VK_SAMPLE_COUNT_1_BIT;
  ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  ci.usage = usage;
  ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VKCHECK(vkCreateImage(v.dev, &ci, nullptr, &im.img));
  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(v.dev, im.img, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  VKCHECK(vkAllocateMemory(v.dev, &ai, nullptr, &im.mem));
  VKCHECK(vkBindImageMemory(v.dev, im.img, im.mem, 0));
  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = im.img;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = fmt;
  vi.subresourceRange = {aspect, 0, levels, 0, 1};
  VKCHECK(vkCreateImageView(v.dev, &vi, nullptr, &im.view));
  return im;
}

uint32_t evict_textures(uint32_t most);

// A free index of the bindless texture table; kMaxTextures: none left.
uint32_t alloc_desc() {
  if (v.free_desc.empty() && v.next_desc >= v.desc_limit) evict_textures(64);
  if (!v.free_desc.empty()) {
    const uint32_t i = v.free_desc.back();
    v.free_desc.pop_back();
    return i;
  }
  return v.next_desc < v.desc_limit ? v.next_desc++ : kMaxTextures;
}

void destroy_image(Image& im) {
  if (im.view) vkDestroyImageView(v.dev, im.view, nullptr);
  if (im.img) vkDestroyImage(v.dev, im.img, nullptr);
  if (im.mem) vkFreeMemory(v.dev, im.mem, nullptr);
  im = {};
}

// Textures are kept per guest address, size, format and palette. Every level part, and every reload of a
// checkpoint, puts its textures at other addresses, so the table only grew: after 34 minutes of play
// all 4096 descriptors were taken and every new texture was drawn as none (broken lighting and
// textures until the game was restarted). Above the budget the least recently used go, at most
// `most` per call, none that a draw used in the last frames (at most one frame is in flight).
// One that is needed again is decoded from guest memory again.
uint32_t evict_textures(uint32_t most) {
  if (!v.tex_budget) return 0;
  // Reflections: the kept level geometry (rt.cpp) names descriptors of draws up to 3,600 frames
  // old and looks for older ones every 1,800.
  const uint64_t keep = v.rt_mat ? 6000 : 8;
  std::vector<std::pair<uint64_t, uint64_t>> old;  // last use, key
  for (auto& kv : v.textures)
    if (kv.second.used + keep <= v.xfb_copies) old.push_back({kv.second.used, kv.first});
  if (old.size() > most) {
    std::nth_element(old.begin(), old.begin() + most, old.end());
    old.resize(most);
  }
  for (auto& o : old) {
    auto it = v.textures.find(o.second);
    Texture& t = it->second;
    for (auto& d : t.desc) v.free_desc.push_back(d.second);
    for (Texture*& m : v.map_tex)
      if (m == &t) m = nullptr;
    destroy_image(t.im);
    v.textures.erase(it);
    ++v.textures_evicted;
  }
  return uint32_t(old.size());
}

void barrier(VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 src,
             VkAccessFlags2 srca, VkPipelineStageFlags2 dst, VkAccessFlags2 dsta, uint32_t levels = 1) {
  VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
  b.srcStageMask = src;
  b.srcAccessMask = srca;
  b.dstStageMask = dst;
  b.dstAccessMask = dsta;
  b.oldLayout = from;
  b.newLayout = to;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {aspect, 0, levels, 0, 1};
  VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  di.imageMemoryBarrierCount = 1;
  di.pImageMemoryBarriers = &b;
  vkCmdPipelineBarrier2(v.cmd, &di);
}

void mem_barrier(VkPipelineStageFlags2 src, VkAccessFlags2 srca, VkPipelineStageFlags2 dst, VkAccessFlags2 dsta) {
  VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
  b.srcStageMask = src;
  b.srcAccessMask = srca;
  b.dstStageMask = dst;
  b.dstAccessMask = dsta;
  VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  di.memoryBarrierCount = 1;
  di.pMemoryBarriers = &b;
  vkCmdPipelineBarrier2(v.cmd, &di);
}

// ---- command buffer lifecycle -------------------------------------------------------------------
// WRC_GPU_PROFILE=1 (dev, WRC_FRAME_DEFER off): GPU time per kind of pass, for the replay tool's
// --bench. A mark is a timestamp once everything before it is done; the time up to the next mark in
// the same command buffer belongs to it. The marks keep passes from overlapping: compare the parts,
// not the sum with an unprofiled run.
struct GpuMarks {
  static constexpr uint32_t kMax = 8192;
  bool on = false;
  VkQueryPool pool = VK_NULL_HANDLE;
  std::vector<std::string> names;  // of this flush; "" ends a command buffer
  std::map<std::string, std::pair<double, uint64_t>> total;
  uint32_t copies = 0;             // since the last XFB copy: names the draw passes
} g_marks;

void gpu_mark(const std::string& name) {
  GpuMarks& m = g_marks;
  if (!m.on || !v.recording || m.names.size() >= GpuMarks::kMax) return;
  vkCmdWriteTimestamp2(v.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, m.pool, uint32_t(m.names.size()));
  m.names.push_back(name);
}

void gpu_marks_collect() {  // after the flush's fence
  GpuMarks& m = g_marks;
  if (!m.on || m.names.empty()) return;
  std::vector<uint64_t> t(m.names.size());
  if (vkGetQueryPoolResults(v.dev, m.pool, 0, uint32_t(t.size()), t.size() * 8, t.data(), 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
    for (size_t i = 0; i + 1 < t.size(); ++i)
      if (!m.names[i].empty() && t[i + 1] > t[i]) {
        auto& e = m.total[m.names[i]];
        e.first += double(t[i + 1] - t[i]) * v.ts_period_ns / 1e6;
        ++e.second;
      }
  m.names.clear();
}

void gpu_marks_print() {
  if (!g_marks.on || !v.xfb_copies) return;
  const double n = double(v.xfb_copies);
  for (auto& [k, e] : g_marks.total)
    log_write(LogLevel::Info, "GPU profile: %-44s %7.3f ms per frame, %6.1f x", k.c_str(), e.first / n, double(e.second) / n);
}

void begin_cmd() {
  if (v.recording) return;
  v.cmd = v.cmds[v.cmd_base + v.cmd_i];
  VKCHECK(vkResetCommandBuffer(v.cmd, 0));
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  VKCHECK(vkBeginCommandBuffer(v.cmd, &bi));
  vkCmdResetQueryPool(v.cmd, v.ts_pool, 2 * (v.cmd_base + v.cmd_i), 2);
  vkCmdWriteTimestamp2(v.cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, v.ts_pool, 2 * (v.cmd_base + v.cmd_i));
  v.recording = true;
  v.draws_in_cmd = 0;
  if (g_marks.on && g_marks.names.empty()) vkCmdResetQueryPool(v.cmd, g_marks.pool, 0, GpuMarks::kMax);
}

void end_rendering() {
  if (!v.rendering) return;
  vkCmdEndRendering(v.cmd);
  v.rendering = false;
}

void begin_rendering() {
  begin_cmd();
  if (v.rendering) return;
  VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
  ca.imageView = v.efb_color.view;
  ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  VkRenderingAttachmentInfo da = ca;
  da.imageView = v.efb_depth.view;
  da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
  VkRenderingAttachmentInfo cas[4] = {ca, ca, ca, ca};
  if (v.gbuf) cas[1].imageView = rt::normals_view(), cas[2].imageView = rt::share_view(), cas[3].imageView = rt::mat_view();
  const uint32_t gbuf_targets = v.rt_mat ? 4 : 3;  // the material target only in runs with reflections
  VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
  ri.renderArea = {{0, 0}, {kEfbW * v.scale, kEfbH * v.scale}};
  ri.layerCount = 1;
  ri.colorAttachmentCount = v.gbuf ? gbuf_targets : 1;
  ri.pColorAttachments = cas;
  ri.pDepthAttachment = &da;
  if (g_marks.on) gpu_mark("draws after copy " + std::to_string(100 + g_marks.copies));
  vkCmdBeginRendering(v.cmd, &ri);
  v.rendering = true;
  VkDescriptorSet set = v.set;
  vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v.layout, 0, 1, &set, 0, nullptr);
}

// Submits what is recorded and waits; resets the rings.
void flush();
void drain_completions();
void settle_frame();

// Hands what is recorded to the GPU without waiting (see Vk::cmds). The rings keep their
// contents: the buffers in flight still read them.
void submit_early() {
  if (!v.early || !v.recording) return;
  if (v.cmd_i + 1 >= Vk::kCmds) {  // out of buffers: a full flush frees them
    flush();
    return;
  }
  end_rendering();
  gpu_mark("");
  vkCmdWriteTimestamp2(v.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, v.ts_pool, 2 * (v.cmd_base + v.cmd_i) + 1);
  VKCHECK(vkEndCommandBuffer(v.cmd));
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &v.cmd;
  {
    Scoped ts(kSubmit);
    std::lock_guard<std::mutex> lk(queue_mutex());
    VKCHECK(vkQueueSubmit(v.queue, 1, &si, VK_NULL_HANDLE));
  }
  v.recording = false;
  ++v.cmd_i;
  ++v.early_submits;
}

// GPU busy time: the sum over n command buffers from `first` (not the gaps between them).
void add_gpu_time(uint32_t first, uint32_t n) {
  uint64_t ts[2 * Vk::kCmds] = {};
  const uint32_t nq = 2 * n;
  if (vkGetQueryPoolResults(v.dev, v.ts_pool, 2 * first, nq, sizeof(uint64_t) * nq, ts, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
    for (uint32_t i = 0; i < nq; i += 2)
      if (ts[i + 1] > ts[i]) v.gpu_ms += double(ts[i + 1] - ts[i]) * v.ts_period_ns / 1e6;
}

void flush() {
  if (!v.recording && v.cmd_i == 0) return;
  begin_cmd();  // nothing open but buffers in flight: an empty one carries the fence
  Scoped timer(kFlush);
  end_rendering();
  gpu_mark("");
  vkCmdWriteTimestamp2(v.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, v.ts_pool, 2 * (v.cmd_base + v.cmd_i) + 1);
  VKCHECK(vkEndCommandBuffer(v.cmd));
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &v.cmd;
  VKCHECK(vkResetFences(v.dev, 1, &v.fence));
  {
    Scoped ts(kSubmit);
    std::lock_guard<std::mutex> lk(queue_mutex());  // the present thread shares the queue
    VKCHECK(vkQueueSubmit(v.queue, 1, &si, v.fence));
  }
  VKCHECK(vkWaitForFences(v.dev, 1, &v.fence, VK_TRUE, UINT64_MAX));
  if (v.rt_on) rt::collect();
  drain_completions();  // their copies leave the readback ring before it is reused
  add_gpu_time(v.cmd_base, v.cmd_i + 1);  // this flush's command buffers
  gpu_marks_collect();
  v.recording = false;
  v.cmd_i = 0;
  ++v.stats.submits;
  for (Buffer* b : {&v.vtx, &v.idx, &v.xf, &v.bp, &v.upload}) b->used = b->lo;
  v.xf_dirty = true;
  v.have_bp = false;
}

bool fits(const Buffer& b, VkDeviceSize n, VkDeviceSize align) {
  return ((b.used + align - 1) & ~(align - 1)) + n <= b.hi;
}

// Space in a ring (flushes when full). Returns the offset.
VkDeviceSize ring(Buffer& b, VkDeviceSize n, VkDeviceSize align) {
  VkDeviceSize off = (b.used + align - 1) & ~(align - 1);
  if (off + n > b.hi) {
    if (n > b.hi - b.lo)
      fatal("Vulkan: %llu bytes do not fit a %llu-byte ring", (unsigned long long)n, (unsigned long long)(b.hi - b.lo));
    flush();
    off = b.lo;
  }
  b.used = off + n;
  return off;
}

// ---- samplers / textures ------------------------------------------------------------------------
VkSampler sampler(uint32_t mode0, uint32_t mode1) {
  uint64_t key = uint64_t(mode0 & 0xFFFFFF) | uint64_t(mode1 & 0xFFFFFF) << 24;
  auto it = v.samplers.find(key);
  if (it != v.samplers.end()) return it->second;
  auto wrap = [](uint32_t w) {
    return w == 1 ? VK_SAMPLER_ADDRESS_MODE_REPEAT : w == 2 ? VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT
                                                            : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  };
  uint32_t minf = (mode0 >> 5) & 7;
  VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  ci.addressModeU = wrap(mode0 & 3);
  ci.addressModeV = wrap((mode0 >> 2) & 3);
  ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  ci.magFilter = (mode0 >> 4) & 1 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
  ci.minFilter = (minf & 4) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;  // 0 near, 1/2 near+mip, 4 lin, 5/6 lin+mip
  ci.mipmapMode = (minf & 3) == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
  ci.mipLodBias = float(int32_t((mode0 >> 9) & 0xFF) << 24 >> 24) / 32.0f;
  ci.minLod = float(mode1 & 0xFF) / 16.0f;
  ci.maxLod = (minf & 3) ? float((mode1 >> 8) & 0xFF) / 16.0f : 0.0f;
  VkSampler s;
  VKCHECK(vkCreateSampler(v.dev, &ci, nullptr, &s));
  v.samplers[key] = s;
  return s;
}

uint64_t hash64(const uint8_t* p, size_t n, uint64_t h = 0xCBF29CE484222325ull) {
  // FNV-1a over 8-byte words (texture content check once per frame).
  size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    uint64_t w;
    std::memcpy(&w, p + i, 8);
    h = (h ^ w) * 0x100000001B3ull;
  }
  for (; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
  return h;
}

uint32_t tex_reg(uint32_t map, uint32_t base) { return map < 4 ? base + map : base + 0x20 + (map - 4); }

void upload_texture(Texture& t, uint32_t fmt, const uint8_t* src, const uint8_t* tlut, uint32_t tlut_fmt) {
  std::vector<uint32_t> px;
  std::vector<VkBufferImageCopy> regions;
  bool in_render = v.rendering;
  end_rendering();
  begin_cmd();
  uint32_t w = t.w, h = t.h;
  VkDeviceSize total = 0;
  for (uint32_t l = 0; l < t.levels; ++l) total += VkDeviceSize(std::max(1u, w >> l)) * std::max(1u, h >> l) * 4;
  VkDeviceSize off = ring(v.upload, total, 16);
  // ring() may have flushed: rendering state is reset then
  begin_cmd();
  VkDeviceSize o = off;
  for (uint32_t l = 0; l < t.levels; ++l) {
    uint32_t lw = std::max(1u, w >> l), lh = std::max(1u, h >> l);
    px.assign(size_t(lw) * lh, 0xFFFF00FFu);
    if (!decode_texture(fmt, lw, lh, src, tlut, tlut_fmt, px.data()))
      log_once(0x7E000000ull | fmt, LogLevel::Error, "renderer: texture format 0x%X not decoded", fmt);
    std::memcpy(v.upload.map + o, px.data(), px.size() * 4);
    if (l == 0 && v.mat_on) {
      t.st = mat::measure(px.data(), lw, lh);
      if (mat::survey_on()) t.px0 = px;
    }
    VkBufferImageCopy r{};
    r.bufferOffset = o;
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1};
    r.imageExtent = {lw, lh, 1};
    regions.push_back(r);
    o += px.size() * 4;
    src += level_bytes(fmt, lw, lh);
  }
  barrier(t.im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
          t.levels);
  vkCmdCopyBufferToImage(v.cmd, v.upload.buf, t.im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(regions.size()),
                         regions.data());
  barrier(t.im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, t.levels);
  ++v.stats.texture_uploads;
  if (in_render) begin_rendering();
}

void resolve_all(int reason);
void reap_done();
uint64_t copy_key(uint32_t addr, uint32_t w, uint32_t h);
CopyTex* copy_for_texture(uint32_t addr, uint32_t w, uint32_t h, uint32_t fmt, uint32_t levels, bool pal, uint32_t bytes);
uint32_t copy_texture_desc(CopyTex& ct, uint32_t tfmt, uint32_t mode0, uint32_t mode1, uint32_t addr);

// Descriptor index of texture map m for the current state (0xFFFF: none).
uint32_t texture_for_map(uint32_t m) {
  Scoped timer(kTexture);
  const gx::GxState& g = gx::state();
  uint32_t mode0 = g.bp[tex_reg(m, 0x80)], mode1 = g.bp[tex_reg(m, 0x84)];
  uint32_t img0 = g.bp[tex_reg(m, 0x88)], img1 = g.bp[tex_reg(m, 0x8C)], img3 = g.bp[tex_reg(m, 0x94)],
           tlutr = g.bp[tex_reg(m, 0x98)];
  if (img1 & (1u << 21)) {
    log_once(0x7E100000ull, LogLevel::Warn, "renderer: texture preloaded in TMEM (map %u) not drawn yet", m);
    return 0xFFFF;
  }
  uint32_t w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1, fmt = (img0 >> 20) & 0xF;
  uint32_t addr = (img3 & 0xFFFFFF) << 5;
  uint32_t levels = 1;
  if ((mode0 >> 5) & 3) {
    levels = ((mode1 >> 8) & 0xFF) / 16 + 1;
    uint32_t maxl = 1;
    for (uint32_t s = std::max(w, h); s > 1; s >>= 1) ++maxl;
    levels = std::min(levels, maxl);
  }
  bool pal = fmt == kC4 || fmt == kC8 || fmt == kC14X2;
  uint32_t tlut_off = (tlutr & 0x3FF) << 9, tlut_fmt = (tlutr >> 10) & 3;
  uint32_t tlut_n = fmt == kC4 ? 16 : fmt == kC8 ? 256 : 16384;
  const uint8_t* tlut = gx::tmem() + std::min<uint32_t>(tlut_off, gx::kTmemSize - 2 * 16384);
  uint64_t key = uint64_t(addr) | uint64_t(fmt) << 32 | uint64_t(w) << 36 | uint64_t(h) << 46 | uint64_t(levels) << 56;
  const uint64_t pal_hash = pal ? hash64(tlut, 2 * tlut_n) ^ (uint64_t(tlut_fmt) << 62) : 0;
  key ^= pal_hash;
  v.map_tex[m] = nullptr;
  uint32_t bytes = 0;
  {
    uint32_t lw = w, lh = h;
    for (uint32_t l = 0; l < levels; ++l) {
      bytes += level_bytes(fmt, lw, lh);
      lw = std::max(1u, lw / 2);
      lh = std::max(1u, lh / 2);
    }
  }
  if (v.gpu_tex)
    if (CopyTex* ct = copy_for_texture(addr, w, h, fmt, levels, pal, bytes)) return copy_texture_desc(*ct, fmt, mode0, mode1, addr);
  const uint8_t* src = gx::hooks().mem(addr);
  Texture& t = v.textures[key];
  t.used = v.xfb_copies;
  if (!t.im.img) {
    t.w = w;
    t.h = h;
    t.levels = levels;
    t.im = make_image(w, h, levels, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                      VK_IMAGE_ASPECT_COLOR_BIT);
    ++v.stats.textures_created;
  }
  if (t.checked != v.frame) {
    LARGE_INTEGER q0, q1, q2;
    QueryPerformanceCounter(&q0);
    uint64_t hh = hash64(src, bytes);
    QueryPerformanceCounter(&q1);
    v.tex_hash_s += double(q1.QuadPart - q0.QuadPart) / double(g_qpf.QuadPart);
    v.tex_hash_bytes += bytes;
    ++v.tex_hashes;
    if (hh != t.hash || t.checked == ~0ull) {
      t.hash = hh;
      t.prompt = v.prompts_on ? prompts::kind_of(hh, fmt, w, h, levels) : -1;
      upload_texture(t, fmt, src, tlut, tlut_fmt);
      QueryPerformanceCounter(&q2);
      v.tex_upload_s += double(q2.QuadPart - q1.QuadPart) / double(g_qpf.QuadPart);
      v.tex_upload_bytes += bytes;
      ++v.tex_uploads;
    }
    t.checked = v.frame;
  }
  t.mat_key = t.hash ^ pal_hash;
  t.fmt = fmt;
  v.map_tex[m] = &t;
  uint64_t skey = uint64_t(mode0 & 0xFFFFFF) | uint64_t(mode1 & 0xFFFFFF) << 24;
  auto d = t.desc.find(skey);
  if (d != t.desc.end()) return d->second;
  const uint32_t idx = alloc_desc();
  if (idx >= kMaxTextures) {
    log_once(0x7E200000ull, LogLevel::Error, "renderer: out of texture descriptors (%u)", v.desc_limit);
    return 0xFFFF;
  }
  VkDescriptorImageInfo ii{sampler(mode0, mode1), t.im.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkWriteDescriptorSet w2{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  w2.dstSet = v.set;
  w2.dstBinding = 2;
  w2.dstArrayElement = idx;
  w2.descriptorCount = 1;
  w2.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  w2.pImageInfo = &ii;
  vkUpdateDescriptorSets(v.dev, 1, &w2, 0, nullptr);
  t.desc[skey] = idx;
  return idx;
}

// ---- button pictures (gpu/prompts.h) ----------------------------------------------------------
// The descriptor of a prompt icon: its colours, or its coverage as the game's mask textures hold it (green).
// Uploaded once with its mip chain; the size scale (kIconScale) goes in bits 16+, which the shader divides
// by for guest texels (TEXS). 0xFFFF: none left.
uint32_t prompt_desc(int kind, int dev, bool play, bool mask, uint32_t mode0) {
  Texture& t = v.prompt_tex[((kind * prompts::kDevices + dev) * 2 + play) * 2 + mask];
  if (!t.im.img) {
    const prompts::Icon& ic = prompts::icon(kind, dev, play);
    t.w = ic.w;
    t.h = ic.h;
    t.levels = 1;
    for (uint32_t s = std::max(ic.w, ic.h); s > 1; s >>= 1) ++t.levels;
    t.im = make_image(t.w, t.h, t.levels, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                      VK_IMAGE_ASPECT_COLOR_BIT);
    std::vector<std::vector<uint32_t>> lv(t.levels);  // 2 x 2 boxes, colours weighted by coverage
    lv[0] = ic.px;
    for (uint32_t l = 1; l < t.levels; ++l) {
      const uint32_t pw = std::max(1u, t.w >> (l - 1)), ph = std::max(1u, t.h >> (l - 1));
      const uint32_t lw = std::max(1u, t.w >> l), lh = std::max(1u, t.h >> l);
      lv[l].resize(size_t(lw) * lh);
      for (uint32_t y = 0; y < lh; ++y)
        for (uint32_t x = 0; x < lw; ++x) {
          uint32_t sum[4] = {};
          for (uint32_t n = 0; n < 4; ++n) {
            const uint32_t c = lv[l - 1][size_t(std::min(ph - 1, 2 * y + n / 2)) * pw + std::min(pw - 1, 2 * x + n % 2)];
            const uint32_t a = c >> 24;
            for (int k = 0; k < 3; ++k) sum[k] += ((c >> (8 * k)) & 0xFF) * a;
            sum[3] += a;
          }
          uint32_t o = (sum[3] + 2) / 4 << 24;
          if (sum[3])
            for (int k = 0; k < 3; ++k) o |= std::min(255u, (sum[k] + sum[3] / 2) / sum[3]) << (8 * k);
          lv[l][size_t(y) * lw + x] = o;
        }
    }
    for (auto& l : lv)
      for (uint32_t& c : l)  // opaque colours, the icons' edge colour where there is no coverage
        c = mask ? (c >> 24) << 8 | 0xFF000000u : (c >> 24 ? c | 0xFF000000u : 0xFF6B5954u);
    const bool in_render = v.rendering;
    end_rendering();
    begin_cmd();
    VkDeviceSize total = 0;
    for (auto& l : lv) total += l.size() * 4;
    VkDeviceSize off = ring(v.upload, total, 16);
    begin_cmd();  // ring() may have flushed
    std::vector<VkBufferImageCopy> regions;
    for (uint32_t l = 0; l < t.levels; ++l) {
      std::memcpy(v.upload.map + off, lv[l].data(), lv[l].size() * 4);
      VkBufferImageCopy r{};
      r.bufferOffset = off;
      r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1};
      r.imageExtent = {std::max(1u, t.w >> l), std::max(1u, t.h >> l), 1};
      regions.push_back(r);
      off += lv[l].size() * 4;
    }
    barrier(t.im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            t.levels);
    vkCmdCopyBufferToImage(v.cmd, v.upload.buf, t.im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(regions.size()),
                           regions.data());
    barrier(t.im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, t.levels);
    ++v.stats.texture_uploads;
    if (in_render) begin_rendering();
    if (!mask)
      log_write(LogLevel::Info, "prompts: %s drawn for the %s (%s)", prompts::kind_name(kind), prompts::device_name(dev),
                play ? "gameplay" : "menus");
  }
  // the game's wrap modes; trilinear filtering over the icon's levels
  const uint32_t m0 = (mode0 & 0xF) | 1u << 4 | 6u << 5, m1 = (t.levels - 1) * 16u << 8;
  const uint64_t skey = uint64_t(m0) | uint64_t(m1) << 24;
  auto d = t.desc.find(skey);
  if (d == t.desc.end()) {
    const uint32_t idx = alloc_desc();
    if (idx >= kMaxTextures) return 0xFFFF;
    VkDescriptorImageInfo ii{sampler(m0, m1), t.im.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = v.set;
    w.dstBinding = 2;
    w.dstArrayElement = idx;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &ii;
    vkUpdateDescriptorSets(v.dev, 1, &w, 0, nullptr);
    d = t.desc.emplace(skey, idx).first;
  }
  return d->second | prompts::kIconScale << 16;
}

// A draw with a button picture and its mask bound gets the icon's pair instead (tex: Push::tex). The masks are
// shared between pictures (A and 1, + and -), so only the pair tells which one is drawn.
void swap_prompt(uint32_t (&tex)[8]) {
  int col = -1, mask = -1;
  for (int m = 0; m < 8; ++m)
    if (tex[m] != 0xFFFF && v.map_tex[m] && v.map_tex[m]->prompt >= 0) col = m;
  if (col < 0) return;
  const Texture& c = *v.map_tex[col];
  for (int m = 0; m < 8; ++m)
    if (m != col && tex[m] != 0xFFFF && v.map_tex[m] && v.map_tex[m]->fmt == c.fmt && v.map_tex[m]->w == c.w && v.map_tex[m]->h == c.h) mask = m;
  if (mask < 0) {
    log_once(0x7E430000ull | uint32_t(c.prompt), LogLevel::Warn, "prompts: %s drawn without its mask: left as it is", prompts::kind_name(c.prompt));
    return;
  }
  const gx::GxState& g = gx::state();
  const int dev = prompts::device();
  const bool play = prompts::gameplay();
  const uint32_t a = prompt_desc(c.prompt, dev, play, false, g.bp[tex_reg(col, 0x80)]);
  const uint32_t b = prompt_desc(c.prompt, dev, play, true, g.bp[tex_reg(mask, 0x80)]);
  if (a == 0xFFFF || b == 0xFFFF) return;
  tex[col] = a;
  tex[mask] = b;
}

// ---- pipelines --------------------------------------------------------------------------------
VkBlendFactor src_factor(uint32_t f) {
  static const VkBlendFactor t[8] = {VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_DST_COLOR,
                                     VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_SRC_ALPHA,
                                     VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA,
                                     VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA};
  return t[f & 7];
}
VkBlendFactor dst_factor(uint32_t f) {
  static const VkBlendFactor t[8] = {VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR,
                                     VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA,
                                     VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA,
                                     VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA};
  return t[f & 7];
}

// key: topology (2 bits), blend register bits that matter, EFB has alpha (RGBA6); ray tracing:
// the normals target is bound (gbuf), and this draw writes it (normals)
// WRC_SHADER_SPEC: the fragment shader's code-selecting state as specialisation constants
// (gx_uber.frag SB()). 72 words: BP 0x00, 0x10-0x1F, 0x25-0x2F, 0xC0-0xDF, 0x43, 0xF1, 0xF3, 0xF5,
// 0xF6-0xFD, with every bit the shader does not read for this draw cleared, so that draws that
// need the same code share a pipeline.
using SpecState = std::array<uint32_t, 72>;
struct SpecHash {
  size_t operator()(const SpecState& s) const {
    uint64_t w[36], h[4] = {1, 2, 3, 4};  // four lanes: the multiplications overlap
    std::memcpy(w, s.data(), sizeof w);
    for (int i = 0; i < 36; i += 4)
      for (int k = 0; k < 4; ++k) h[k] = (h[k] ^ w[i + k]) * 0x9E3779B97F4A7C15ull, h[k] ^= h[k] >> 32;
    return size_t(((h[0] * 31 + h[1]) * 31 + h[2]) * 31 + h[3]);
  }
};
inline void spec_state(const uint32_t* bp, uint32_t* s) {  // once per draw: plain pointers, no calls
  std::memset(s, 0, sizeof(SpecState));
  const uint32_t stages = ((bp[0x00] >> 10) & 15) + 1, nind = (bp[0x00] >> 16) & 7;
  s[0] = bp[0x00] & 0x00073C00;
  for (uint32_t i = 0; i < stages; ++i) {
    s[1 + i] = bp[0x10 + i] & 0x1FFFFF;
    s[28 + 2 * i] = bp[0xC0 + 2 * i] & 0xFFFFFF;
    s[29 + 2 * i] = bp[0xC1 + 2 * i] & 0xFFFFFF;
    s[17 + 3 + i / 2] |= bp[0x28 + i / 2] & ((i & 1) ? 0x3FF000u : 0x3FFu);
    s[64 + i / 2] |= bp[0xF6 + i / 2] & ((i & 1) ? 0xFFC000u : 0x3FF0u);
  }
  if (nind) s[17] = bp[0x25] & 0xFFFF, s[18] = bp[0x26] & 0xFFFF, s[19] = bp[0x27] & 0xFFFFFF;
  for (uint32_t i = 0; i < 8; ++i) s[64 + i] |= bp[0xF6 + i] & 15;  // swap tables
  s[60] = bp[0x43] & 7;
  if (((bp[0xF1] >> 21) & 7) >= 2) s[61] = bp[0xF1] & 0xF00000;
  s[62] = bp[0xF3] & 0xFF0000;  // functions and logic; the references stay in the snapshot
  s[63] = s[61] ? bp[0xF5] & 15 : 0;  // Z textures: only fog reads the result
}

VkPipeline create_pipeline(uint32_t topo, uint32_t blend, bool efb_alpha, bool gbuf, bool normals, const SpecState* spec);

// Specialised pipelines are made on threads of their own; a draw uses the uber pipeline until its
// own is there. WRC_SHADER_SPEC=sync waits instead (checks, measurements).
struct SpecPipes {
  enum Mode { kOff, kAsync, kSync } mode = kOff;
  struct Entry {
    std::atomic<VkPipeline> p{VK_NULL_HANDLE};
    SpecState state;
    uint32_t topo, blend;
    bool efb_alpha, gbuf, normals;
  };
  std::unordered_map<SpecState, uint32_t, SpecHash> ids;
  std::unordered_map<uint64_t, std::unique_ptr<Entry>> entries;  // render thread only; entries stay
  std::mutex m;
  std::condition_variable cv;
  std::deque<Entry*> queue;
  Entry* last = nullptr;
  uint64_t last_key = 0;
  uint64_t draws = 0, uber = 0;  // since the last log line
  std::atomic<uint32_t> made{0};
} g_spec;

void spec_thread() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
  for (;;) {
    SpecPipes::Entry* e;
    {
      std::unique_lock<std::mutex> lk(g_spec.m);
      g_spec.cv.wait(lk, [] { return !g_spec.queue.empty(); });
      e = g_spec.queue.front();
      g_spec.queue.pop_front();
    }
    e->p.store(create_pipeline(e->topo, e->blend, e->efb_alpha, e->gbuf, e->normals, &e->state), std::memory_order_release);
    ++g_spec.made;
  }
}

VkPipeline spec_pipeline(const uint32_t* bp, uint64_t key, uint32_t topo, uint32_t blend, bool efb_alpha, bool gbuf, bool normals) {
  SpecState st;
  spec_state(bp, st.data());
  ++g_spec.draws;
  // the same material as the draw before
  if (g_spec.last && key == g_spec.last_key && !std::memcmp(&st, &g_spec.last->state, sizeof st))
    if (const VkPipeline p = g_spec.last->p.load(std::memory_order_acquire)) return p;
  auto idit = g_spec.ids.find(st);
  if (idit == g_spec.ids.end()) idit = g_spec.ids.emplace(st, uint32_t(g_spec.ids.size())).first;
  auto& e = g_spec.entries[key | uint64_t(idit->second) << 24];
  if (!e) {
    e = std::make_unique<SpecPipes::Entry>();
    e->state = st;
    e->topo = topo, e->blend = blend, e->efb_alpha = efb_alpha, e->gbuf = gbuf, e->normals = normals;
    if (g_spec.mode == SpecPipes::kSync) {
      e->p = create_pipeline(topo, blend, efb_alpha, gbuf, normals, &st);
      ++g_spec.made;
    } else {
      std::lock_guard<std::mutex> lk(g_spec.m);
      g_spec.queue.push_back(e.get());
      g_spec.cv.notify_one();
    }
  }
  g_spec.last = e.get();
  g_spec.last_key = key;
  const VkPipeline p = e->p.load(std::memory_order_acquire);
  if (!p) ++g_spec.uber;
  return p;
}

VkPipeline pipeline(const uint32_t* bp, uint32_t topo, bool gbuf, bool normals) {
  // The bits the pipeline uses: logic op and dither only matter for a log line.
  const uint32_t blend = bp[0x41];
  const bool efb_alpha = (bp[0x43] & 7) == 1;
  uint64_t key = uint64_t(topo) | uint64_t(blend & 0xFFFF) << 2 | uint64_t(efb_alpha) << 18 | uint64_t(gbuf) << 19 |
                 uint64_t(gbuf && normals) << 20;
  if (g_spec.mode != SpecPipes::kOff)
    if (VkPipeline p = spec_pipeline(bp, key, topo, blend, efb_alpha, gbuf, normals)) return p;
  auto it = v.pipelines.find(key);
  if (it != v.pipelines.end()) return it->second;
  VkPipeline p = create_pipeline(topo, blend, efb_alpha, gbuf, normals, nullptr);
  v.pipelines[key] = p;
  ++v.stats.pipelines;
  return p;
}

// Any thread.
VkPipeline create_pipeline(uint32_t topo, uint32_t blend, bool efb_alpha, bool gbuf, bool normals, const SpecState* spec) {
  VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                           {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
  st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  st[0].module = gbuf ? v.vs_g : v.vs;
  st[0].pName = "main";
  st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  st[1].module = gbuf ? v.fs_g : v.fs;
  st[1].pName = "main";
  uint32_t sdata[73] = {1};
  VkSpecializationMapEntry sme[73];
  VkSpecializationInfo sinfo{73, sme, sizeof sdata, sdata};
  if (spec) {
    std::memcpy(sdata + 1, spec->data(), sizeof *spec);
    for (uint32_t i = 0; i < 73; ++i) sme[i] = {i, i * 4, 4};
    st[1].pSpecializationInfo = &sinfo;
  }

  VkVertexInputBindingDescription bind{0, sizeof(HostVertex), VK_VERTEX_INPUT_RATE_VERTEX};
  VkVertexInputAttributeDescription at[11] = {
      {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(HostVertex, pos)},
      {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(HostVertex, nrm)},
      {2, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(HostVertex, bin)},
      {3, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(HostVertex, tan)},
      {4, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(HostVertex, col0)},
      {5, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(HostVertex, col1)},
      {6, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(HostVertex, tc) + 0},
      {7, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(HostVertex, tc) + 16},
      {8, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(HostVertex, tc) + 32},
      {9, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(HostVertex, tc) + 48},
      {10, 0, VK_FORMAT_R32G32B32_UINT, offsetof(HostVertex, mtx)},
  };
  VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  vi.vertexBindingDescriptionCount = 1;
  vi.pVertexBindingDescriptions = &bind;
  vi.vertexAttributeDescriptionCount = 11;
  vi.pVertexAttributeDescriptions = at;
  VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
  ia.topology = topo == 0 ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : topo == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                                                                             : VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
  VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
  vp.viewportCount = 1;
  vp.scissorCount = 1;
  VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
  rs.polygonMode = VK_POLYGON_MODE_FILL;
  rs.lineWidth = 1.0f;
  rs.depthClampEnable = VK_FALSE;
  VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
  ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
  VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
  VkPipelineColorBlendAttachmentState cb{};
  bool blend_on = blend & 1, logic_on = (blend >> 1) & 1;
  cb.colorWriteMask = ((blend >> 3) & 1 ? (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT) : 0) |
                      ((blend >> 4) & 1 && efb_alpha ? VK_COLOR_COMPONENT_A_BIT : 0);
  if (blend_on) {
    bool sub = (blend >> 11) & 1;
    // Without EFB alpha (RGB8, RGB565) destination alpha reads as 1.
    auto no_dst_a = [&](VkBlendFactor f) {
      if (efb_alpha) return f;
      return f == VK_BLEND_FACTOR_DST_ALPHA ? VK_BLEND_FACTOR_ONE
             : f == VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA ? VK_BLEND_FACTOR_ZERO : f;
    };
    cb.blendEnable = VK_TRUE;
    cb.srcColorBlendFactor = cb.srcAlphaBlendFactor = sub ? VK_BLEND_FACTOR_ONE : no_dst_a(src_factor((blend >> 8) & 7));
    cb.dstColorBlendFactor = cb.dstAlphaBlendFactor = sub ? VK_BLEND_FACTOR_ONE : no_dst_a(dst_factor((blend >> 5) & 7));
    cb.colorBlendOp = cb.alphaBlendOp = sub ? VK_BLEND_OP_REVERSE_SUBTRACT : VK_BLEND_OP_ADD;
  } else if (logic_on && ((blend >> 12) & 15) != 3) {
    log_once(0x7E300000ull | ((blend >> 12) & 15), LogLevel::Warn, "renderer: logic op %u drawn as copy",
             (blend >> 12) & 15);
  }
  VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
  // normals (and the shadows' share target): never blended, written by opaque draws only
  VkPipelineColorBlendAttachmentState cbn[4] = {cb, {}, {}, {}};
  if (normals)
    cbn[1].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
  if (normals && v.rt_share) cbn[2].colorWriteMask = cbn[1].colorWriteMask;
  if (normals && v.rt_mat) cbn[3].colorWriteMask = cbn[1].colorWriteMask;
  cbs.attachmentCount = gbuf ? (v.rt_mat ? 4 : 3) : 1;
  cbs.pAttachments = cbn;
  VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE,
                          VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
                          VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP};
  VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
  dy.dynamicStateCount = uint32_t(std::size(dyn));
  dy.pDynamicStates = dyn;
  VkFormat cf[4] = {VK_FORMAT_R8G8B8A8_UNORM, rt::kNormalsFormat, rt::kShareFormat, rt::kMatFormat};
  VkPipelineRenderingCreateInfo pr{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
  pr.colorAttachmentCount = gbuf ? (v.rt_mat ? 4 : 3) : 1;
  pr.pColorAttachmentFormats = cf;
  pr.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT;
  VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
  ci.pNext = &pr;
  ci.stageCount = 2;
  ci.pStages = st;
  ci.pVertexInputState = &vi;
  ci.pInputAssemblyState = &ia;
  ci.pViewportState = &vp;
  ci.pRasterizationState = &rs;
  ci.pMultisampleState = &ms;
  ci.pDepthStencilState = &ds;
  ci.pColorBlendState = &cbs;
  ci.pDynamicState = &dy;
  ci.layout = v.layout;
  VkPipeline p;
  VKCHECK(vkCreateGraphicsPipelines(v.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &p));
  return p;
}

// ---- draws -------------------------------------------------------------------------------------
void build_indices(uint8_t prim, uint32_t base, uint32_t n, uint32_t& topo) {
  auto& I = v.indices;
  auto room = [&](size_t count) {  // sized once per draw, then written in place
    I.resize(count);
    return I.data();
  };
  topo = prim < 0xA8 ? 0 : prim == 0xA8 || prim == 0xB0 ? 1 : 2;
  switch (prim) {
    case 0x80: case 0x88: {  // quads
      uint32_t* o = room(size_t(n / 4) * 6);
      for (uint32_t i = 0; i + 3 < n; i += 4, o += 6) {
        const uint32_t a = base + i;
        o[0] = a; o[1] = a + 1; o[2] = a + 2; o[3] = a; o[4] = a + 2; o[5] = a + 3;
      }
      break;
    }
    case 0x90: {
      const uint32_t m = n / 3 * 3;
      uint32_t* o = room(m);
      for (uint32_t i = 0; i < m; ++i) o[i] = base + i;
      break;
    }
    case 0x98: {  // strip: keep the winding of the first triangle
      uint32_t* o = room(n > 2 ? size_t(n - 2) * 3 : 0);
      for (uint32_t i = 0; i + 2 < n; ++i, o += 3) {
        o[0] = base + i + (i & 1);
        o[1] = base + i + 1 - (i & 1);
        o[2] = base + i + 2;
      }
      break;
    }
    case 0xA0: {
      uint32_t* o = room(n > 2 ? size_t(n - 2) * 3 : 0);
      for (uint32_t i = 1; i + 1 < n; ++i, o += 3) {
        o[0] = base; o[1] = base + i; o[2] = base + i + 1;
      }
      break;
    }
    case 0xA8: {
      const uint32_t m = n / 2 * 2;
      uint32_t* o = room(m);
      for (uint32_t i = 0; i < m; ++i) o[i] = base + i;
      break;
    }
    case 0xB0: {
      uint32_t* o = room(n > 1 ? size_t(n - 1) * 2 : 0);
      for (uint32_t i = 0; i + 1 < n; ++i, o += 2) {
        o[0] = base + i; o[1] = base + i + 1;
      }
      break;
    }
    default: {
      uint32_t* o = room(n);
      for (uint32_t i = 0; i < n; ++i) o[i] = base + i;
      break;
    }
  }
}

struct Push {
  uint32_t xf_base, bp_base, flags, efb_w, efb_h;
  uint32_t tex[8];
  uint32_t rt_light;  // gx_common.glsl
  uint32_t rt_mat;    // gx_common.glsl
};

// ---- ray tracing: the world pass (gpu/rt.h) -----------------------------------------------------
// The world pass is over, or has reached its first blended draw: the scene is complete and every
// opaque pixel has its normal. The AO goes in here, before anything blended is drawn.
void world_end() {
  v.world = 2;
  if (!v.gbuf) return;
  end_rendering();
  v.gbuf = false;
  if (!v.world_opaque) return;
  // A frame in flight (Vk::defer) still reads the scene buffers its passes were recorded with:
  // it has to leave the GPU before this frame's first pass is copied into them.
  if (v.inflight) settle_frame();
  // More passes in a frame than ray tracing has scene buffers for (two): wait for the GPU.
  if (rt::pass_pending()) flush();
  begin_cmd();
  if (rt::record_ao(v.cmd, v.world_view)) v.native_ok = v.depth_ok = false;
}

// Follows the frame's structure, draw by draw. Returns what the draw is to ray tracing: 0 nothing,
// 1 it writes the normals target, 2 it also is an occluder (its triangles go into the scene).
//   - The world pass starts at the frame's first draw with a perspective projection and a viewport
//     of at least half the EFB (the 32-pixel environment cube faces and the orthographic passes
//     before it do not count), and lasts while projection and viewport stay the same. The
//     first-person weapon is its own pass (another projection, after a depth clear): not part of it.
//     A copy that clears the EFB may be followed by another world pass with the same camera
//     (level 01_01 draws 46 distant draws first, copies them to a half-size texture, clears, and
//     then draws the scene): each such pass gets its own scene and trace.
//   - Opaque = triangles, depth write on, blending off. Those with an alpha test that can fail
//     (cut-outs) get normals and AO but do not occlude: the scene has no texture alpha.
//   - The AO point is the first blended draw without depth write after the opaque ones (the sorted
//     transparent draws and particles follow them), or the end of the pass. "After the opaque
//     ones": at least 90 % of the opaque draws the pass had in the previous frame have been drawn.
//     Level 02_01 draws a blended layer after its first four draws (sky), then 340 opaque ones.
int world_draw(const gx::GxState& g, bool tri) {
  const bool opaque_tri = tri && (g.bp[0x40] & 0x11) == 0x11 && !(g.bp[0x41] & 1);
  const uint32_t pass = std::min(v.world_pass_i, 4u) - 1;  // of the pass running or just done (unused before the first)
  if (v.world >= 2 && v.world_pass_i && opaque_tri && !std::memcmp(v.world_xf, &g.xf[0x101A], sizeof v.world_xf))
    ++v.world_n[pass];  // opaque draws after the AO point (cut-outs between the transparent ones) count too
  if (v.world == 2 || (v.world == 0 && !rt::enabled())) return 0;
  auto xf = [&](uint32_t a) {
    float x;
    std::memcpy(&x, &g.xf[a], 4);
    return x;
  };
  const bool persp = g.xf[0x1026] == 0;
  if (v.world == 0 || v.world == 3) {
    if (!persp || std::fabs(xf(0x101A)) * 4 < kEfbW || std::fabs(xf(0x101B)) * 4 < kEfbH) return 0;
    // again after a copy that cleared the EFB: only with the same camera (the weapon pass has its own)
    if (v.world == 3 && (std::memcmp(v.world_xf, &g.xf[0x101A], sizeof v.world_xf) || !rt::enabled())) return 0;
    v.world = 1;
    v.world_opaque = false;
    ++v.world_pass_i;
    std::memcpy(v.world_xf, &g.xf[0x101A], sizeof v.world_xf);
    rt::View& w = v.world_view;
    for (int i = 0; i < 6; ++i) w.proj[i] = xf(0x1020 + i);
    const uint32_t so = g.bp[0x59], xoff = (so & 0x3FF) * 2, yoff = ((so >> 10) & 0x3FF) * 2;
    w.wd = xf(0x101A), w.ht = xf(0x101B), w.zr = xf(0x101C), w.fz = xf(0x101F);
    w.xo = xf(0x101D) - float(xoff), w.yo = xf(0x101E) - float(yoff);
    // scissor (as on_draw sets it) within the viewport
    const int32_t sx0 = int32_t((g.bp[0x20] >> 12) & 0x7FF) - int32_t(xoff), sy0 = int32_t(g.bp[0x20] & 0x7FF) - int32_t(yoff);
    const int32_t sx1 = int32_t((g.bp[0x21] >> 12) & 0x7FF) - int32_t(xoff) + 1, sy1 = int32_t(g.bp[0x21] & 0x7FF) - int32_t(yoff) + 1;
    w.rect[0] = std::max(sx0, int32_t(std::floor(w.xo - std::fabs(w.wd))));
    w.rect[1] = std::max(sy0, int32_t(std::floor(w.yo - std::fabs(w.ht))));
    w.rect[2] = std::min(sx1, int32_t(std::ceil(w.xo + std::fabs(w.wd))));
    w.rect[3] = std::min(sy1, int32_t(std::ceil(w.yo + std::fabs(w.ht))));
    rt::scene_begin();
    end_rendering();
    v.gbuf = true;
  } else if (std::memcmp(v.world_xf, &g.xf[0x101A], sizeof v.world_xf) || !persp) {
    world_end();
    return 0;
  }
  const uint32_t z = g.bp[0x40], at = g.bp[0xF3];
  const bool zwrite = (z & 0x11) == 0x11, blended = g.bp[0x41] & 1;
  const uint32_t cur = std::min(v.world_pass_i, 4u) - 1;
  if (!tri || !zwrite || blended) {
    if (v.world_opaque && blended && !zwrite && v.world_n[cur] * 10 >= v.world_prev_n[cur] * 9) world_end();
    return 0;
  }
  v.world_opaque = true;
  ++v.world_n[cur];
  const uint32_t c0 = (at >> 16) & 7, c1 = (at >> 19) & 7, logic = (at >> 22) & 3;
  const bool always = logic == 0 ? (c0 == 7 && c1 == 7) : logic == 1 ? (c0 == 7 || c1 == 7) : false;
  return always ? 2 : 1;
}

// The draw's TEV stages on the CPU, in floats (gx_uber.frag is the reference; swap tables and the
// compare modes are left out), with one texel value per texture map and one channel colour: what
// the draw makes of its inputs. Reflections use it to shade what a ray hits (rt::Material gain).
void tev_eval(const gx::GxState& g, const float tx[8][4], float ras, float out[3]) {
  auto pair = [](uint32_t lo, uint32_t hi, float* o) {  // gx_uber.frag reg_pair: signed 11 bit
    auto s11 = [](uint32_t x) { return float(int32_t(x << 21) >> 21) * (1.0f / 255.0f); };
    o[0] = s11(lo & 0x7FF), o[3] = s11((lo >> 12) & 0x7FF), o[2] = s11(hi & 0x7FF), o[1] = s11((hi >> 12) & 0x7FF);
  };
  float r[4][4], k[4][4];
  for (uint32_t i = 0; i < 4; ++i) {
    pair(g.bp[0xE0 + 2 * i], g.bp[0xE1 + 2 * i], r[i]);
    pair(g.konst[2 * i], g.konst[2 * i + 1], k[i]);
    for (float& x : k[i]) x = std::clamp(x, 0.0f, 1.0f);
  }
  static const float kFrac[8] = {1.0f, 223 / 255.0f, 191 / 255.0f, 159 / 255.0f, 128 / 255.0f, 96 / 255.0f, 64 / 255.0f, 32 / 255.0f};
  auto op = [](float a, float b, float c, float d, uint32_t bias, bool sub, uint32_t scale, bool clamp) {
    if (bias == 3) return d;  // compare modes
    a = std::clamp(a, 0.0f, 1.0f), b = std::clamp(b, 0.0f, 1.0f), c = std::clamp(c, 0.0f, 1.0f);
    const float lerp = a * (1.0f - c) + b * c;
    float x = d + (sub ? -lerp : lerp) + (bias == 1 ? 0.5f : bias == 2 ? -0.5f : 0.0f);
    x *= scale == 1 ? 2.0f : scale == 2 ? 4.0f : scale == 3 ? 0.5f : 1.0f;
    return clamp ? std::clamp(x, 0.0f, 1.0f) : std::clamp(x, -4.0f, 4.0f);
  };
  const uint32_t stages = ((g.bp[0x00] >> 10) & 15) + 1;
  for (uint32_t s = 0; s < stages; ++s) {
    const uint32_t ord = g.bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0), map = ord & 7, chan = (ord >> 7) & 7;
    const uint32_t cc = g.bp[0xC0 + 2 * s] & 0xFFFFFF, ac = g.bp[0xC1 + 2 * s] & 0xFFFFFF;
    float tex[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    if (ord & 0x40) std::memcpy(tex, tx[map], sizeof tex);
    const float rasc = chan <= 1 ? ras : 0.0f, rasa = chan <= 1 ? 1.0f : 0.0f;
    const uint32_t ks = g.bp[0xF6 + s / 2];
    const uint32_t kcsel = (s & 1) ? (ks >> 14) & 31 : (ks >> 4) & 31, kasel = (s & 1) ? (ks >> 19) & 31 : (ks >> 9) & 31;
    auto kcomp = [&](uint32_t sel) { return k[(sel - 0x10) & 3][(sel - 0x10) >> 2]; };
    float kc[3] = {0.0f, 0.0f, 0.0f};
    for (int j = 0; j < 3; ++j) kc[j] = kcsel < 8 ? kFrac[kcsel] : kcsel >= 0x10 ? kcomp(kcsel) : kcsel >= 0x0C ? k[kcsel - 0x0C][j] : 0.0f;
    const float ka = kasel < 8 ? kFrac[kasel] : kasel >= 0x10 ? kcomp(kasel) : 0.0f;
    auto cin = [&](uint32_t sel, int j) {  // CPREV APREV C0 A0 C1 A1 C2 A2 TEXC TEXA RASC RASA ONE HALF KONST ZERO
      switch (sel) {
        case 0: case 2: case 4: case 6: return r[sel / 2][j];
        case 1: case 3: case 5: case 7: return r[sel / 2][3];
        case 8: return tex[j];
        case 9: return tex[3];
        case 10: return rasc;
        case 11: return rasa;
        case 12: return 1.0f;
        case 13: return 128.0f / 255.0f;
        case 14: return kc[j];
        default: return 0.0f;
      }
    };
    const float ai[8] = {r[0][3], r[1][3], r[2][3], r[3][3], tex[3], rasa, ka, 0.0f};  // APREV A0 A1 A2 TEXA RASA KONST ZERO
    float cres[3];
    for (int j = 0; j < 3; ++j)
      cres[j] = op(cin((cc >> 12) & 15, j), cin((cc >> 8) & 15, j), cin((cc >> 4) & 15, j), cin(cc & 15, j), (cc >> 16) & 3, (cc >> 18) & 1,
                   (cc >> 20) & 3, (cc >> 19) & 1);
    const float ares = op(ai[(ac >> 13) & 7], ai[(ac >> 10) & 7], ai[(ac >> 7) & 7], ai[(ac >> 4) & 7], (ac >> 16) & 3, (ac >> 18) & 1,
                          (ac >> 20) & 3, (ac >> 19) & 1);
    for (int j = 0; j < 3; ++j) r[(cc >> 22) & 3][j] = cres[j];
    r[(ac >> 22) & 3][3] = ares;
  }
  for (int j = 0; j < 3; ++j) out[j] = std::clamp(r[0][j], 0.0f, 1.0f);
}

// Reflections: what a ray that hits this draw sees (rt::Material): the light texture among the
// stages' maps and the gain of the stages over base x light.
void hit_material(const gx::GxState& g, const Push& pc, uint32_t stages, rt::Material& mat) {
  const uint32_t ord0 = g.bp[0x28], m0 = ord0 & 7;
  const bool have_base = mat.tex != 0xFFFF;
  float tx[8][4];
  for (auto& t : tx) t[0] = t[1] = t[2] = t[3] = 1.0f;
  int light_map = -1;
  for (uint32_t s = 0; s < stages; ++s) {
    const uint32_t ord = g.bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0), m = ord & 7;
    if (!(ord & 0x40)) continue;
    const Texture* t = v.map_tex[m];
    if (!t) {  // an EFB copy: the lit-sphere lookup, a dim blob
      if (pc.tex[m] != 0xFFFF) tx[m][0] = tx[m][1] = tx[m][2] = 0.03f;
      continue;
    }
    for (int j = 0; j < 3; ++j) tx[m][j] = t->st.mean[j];
    tx[m][3] = t->st.alpha_mean;
    if (s == 0 || m == m0 || light_map >= 0) continue;
    // A light texture: addressed by a texture coordinate that stays inside 0-1 on every vertex (an atlas).
    const uint32_t tg = (ord >> 3) & 7, gen = g.xf[0x1040 + tg], src = (gen >> 7) & 31;
    if (((gen >> 4) & 7) != 0 || src < 5 || src > 12) continue;
    bool inside = !v.verts.empty();
    for (const HostVertex& x : v.verts) {
      const float a = x.tc[2 * (src - 5)], b = x.tc[2 * (src - 5) + 1];
      if (!(a >= -0.02f && a <= 1.02f && b >= -0.02f && b <= 1.02f)) {
        inside = false;
        break;
      }
    }
    if (inside) {
      light_map = int(m);
      mat.tex2 = pc.tex[m];
      mat.texgen2 = int32_t(tg);
    }
  }
  float div = 1.0f;
  if (have_base) tx[m0][0] = tx[m0][1] = tx[m0][2] = 0.5f, div *= 0.5f;
  if (light_map >= 0) tx[light_map][0] = tx[light_map][1] = tx[light_map][2] = 0.5f, tx[light_map][3] = 1.0f, div *= 0.5f;
  tev_eval(g, tx, 0.0f, mat.gain0);
  tev_eval(g, tx, 1.0f, mat.gain1);
  for (int j = 0; j < 3; ++j) mat.gain0[j] /= div, mat.gain1[j] /= div;
  // The sky: a shell around the viewer (its matrix puts it at the camera: the translation is small
  // against the distance of its vertices; 02_01's dome has a radius of about 115 units). The game
  // always draws all of it, but only the part of the level in view, so a ray towards a wall that
  // was not drawn this frame ends on the sky instead (live run visrefl3: the metal detector
  // mirrored the sky). Off screen the sky therefore gives nothing; a sky hit that is on screen
  // still shows the frame's own colour there (rt_refl_trace.comp).
  if (!v.verts.empty()) {
    float m[12];
    std::memcpy(m, &g.xf[(g.xf[0x1018] & 63) * 4], sizeof m);
    const size_t step = std::max<size_t>(1, v.verts.size() / 16);
    float dist = 0.0f;
    uint32_t n = 0;
    for (size_t i = 0; i < v.verts.size(); i += step, ++n) {
      const float* p = v.verts[i].pos;
      dist += std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
    }
    dist /= float(n);
    const float shift = std::sqrt(m[3] * m[3] + m[7] * m[7] + m[11] * m[11]);
    if (dist > 20.0f && shift < 0.2f * dist && (v.verts[0].mtx[0] & 0xFF) == 0xFF)
      for (int j = 0; j < 3; ++j) mat.gain0[j] = mat.gain1[j] = 0.0f;
  }
}

// Development (WRC_MAT_SURVEY=1): what this opaque world draw tells about its base texture.
void survey_draw(const gx::GxState& g, const Push& pc, bool cutout, uint32_t nind, uint32_t stages, const mat::Material& material) {
  const uint32_t ord = g.bp[0x28], m0 = ord & 7;
  Texture* base = (ord & 0x40) ? v.map_tex[m0] : nullptr;
  if (!base || base->px0.empty()) return;
  mat::Use u;
  u.mat = material;
  u.cutout = cutout;
  u.bump = nind != 0;
  u.stages = stages;
  u.chan_ctrl = g.xf[0x100E];
  u.tev_sig = hash64(reinterpret_cast<const uint8_t*>(&g.bp[0xC0]), 0x20 * 4) ^ hash64(reinterpret_cast<const uint8_t*>(&g.bp[0x28]), 8 * 4);
  for (uint32_t s = 0; s < stages; ++s) {
    const uint32_t r = g.bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0), m = r & 7;
    if (!(r & 0x40) || m == m0) continue;
    if (!v.map_tex[m]) u.litsphere |= pc.tex[m] != 0xFFFF;  // an EFB copy
    else if (!u.tex1) u.tex1 = v.map_tex[m]->mat_key;
  }
  if (nind) {
    const uint32_t m = g.bp[0x27] & 7;
    if (Texture* b = v.map_tex[m]) {
      u.bump_tex = b->mat_key;
      if (!b->px0.empty()) mat::survey_texture(b->mat_key, b->w, b->h, b->fmt, b->px0.data(), b->st, true);
    }
  }
  // view-space triangles: area, and how much of it faces up / down (the camera is level in survey runs)
  const uint32_t def = g.xf[0x1018] & 63;
  u.mtx = hash64(reinterpret_cast<const uint8_t*>(&g.xf[def * 4]), 48);
  for (const HostVertex& x : v.verts) u.skinned |= (x.mtx[0] & 0xFF) != 0xFF;
  auto vpos = [&](uint32_t i, float* o) {
    const HostVertex& x = v.verts[i];
    uint32_t pm = x.mtx[0] & 0xFF;
    pm = pm == 0xFF ? def : pm & 63;
    float mm[12];
    std::memcpy(mm, &g.xf[pm * 4], sizeof mm);
    for (int k = 0; k < 3; ++k) o[k] = mm[4 * k] * x.pos[0] + mm[4 * k + 1] * x.pos[1] + mm[4 * k + 2] * x.pos[2] + mm[4 * k + 3];
  };
  for (size_t i = 0; i + 2 < v.indices.size(); i += 3) {
    float a[3], b[3], c[3];
    vpos(v.indices[i], a), vpos(v.indices[i + 1], b), vpos(v.indices[i + 2], c);
    const float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
    float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
    const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (!(len > 1e-12f)) continue;
    const float facing = n[0] * a[0] + n[1] * a[1] + n[2] * a[2];  // visible faces look at the camera (the origin)
    const float ny = (facing > 0 ? -n[1] : n[1]) / len;
    u.area += 0.5f * len;
    if (ny > 0.7f) u.area_up += 0.5f * len;
    if (ny < -0.7f) u.area_down += 0.5f * len;
    ++u.tris;
  }
  mat::survey_texture(base->mat_key, base->w, base->h, base->fmt, base->px0.data(), base->st, false);
  mat::survey_draw(base->mat_key, u);
}

void on_draw(const gx::Draw& d) {
  const gx::GxState& g = gx::state();
  uint32_t gen = g.bp[0x00], cull = (gen >> 14) & 3;
  bool tri = d.primitive < 0xA8;
  if (tri && cull == 3) {
    ++v.stats.skipped_draws;
    return;
  }
  const int rt_kind = v.rt_on ? world_draw(g, tri) : 0;
  uint32_t nind = (gen >> 16) & 7;
  for (uint32_t s = 0; s <= ((gen >> 10) & 0xF); ++s) {
    uint32_t cmd = g.bp[0x10 + s];
    if ((cmd >> 7) & 3) log_once(0x7E400000ull, LogLevel::Warn, "renderer: indirect bump alpha in use (not drawn yet)");
  }
  if (g.bp[0xF1] >> 21 & 7)
    log_once(0x7E410000ull, LogLevel::Info, "renderer: fog in use");
  if ((g.bp[0xF5] >> 2) & 3)
    log_once(0x7E420000ull, LogLevel::Info, "renderer: Z textures in use (fog only, no depth write yet)");

  // textures first: an upload may end rendering / flush
  Push pc{};
  for (uint32_t m = 0; m < 8; ++m) pc.tex[m] = 0xFFFF;
  uint32_t stages = ((gen >> 10) & 0xF) + 1;
  for (uint32_t s = 0; s < stages; ++s) {
    uint32_t r = g.bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0);
    uint32_t m = r & 7;
    if ((r & 0x40) && pc.tex[m] == 0xFFFF) pc.tex[m] = texture_for_map(m);
  }
  for (uint32_t i = 0; i < nind && i < 4; ++i) {  // indirect texture maps (BP 0x27)
    uint32_t m = (g.bp[0x27] >> (6 * i)) & 7;
    if (pc.tex[m] == 0xFFFF) pc.tex[m] = texture_for_map(m);
  }
  if (v.prompts_on) swap_prompt(pc.tex);

  v.verts.clear();
  {
    Scoped timer(kVertex);
    pc.flags = load_vertices(d, v.verts);
  }
  Scoped rec(kRecord);
  uint32_t topo;
  VkDeviceSize vbytes = v.verts.size() * sizeof(HostVertex);
  build_indices(d.primitive, 0, d.count, topo);
  if (v.indices.empty()) return;
  if (rt_kind) pc.rt_light = rt::light_slot(g.xf);
  uint32_t mtx_slot = 255;  // reflections: the draw's position matrix slot (rt::scene_add)
  if (rt_kind == 2) {
    // The draw's base texture for rays that hit it: TEV stage 0's map, when it is a texture from
    // memory (not an EFB copy such as the environment map) at the native size.
    rt::Material mat;
    mat.vertex_flags = pc.flags;
    const uint32_t ord = g.bp[0x28];
    if ((ord & 0x40) && pc.tex[ord & 7] < 0xFFFF) {  // bits 16+ set: an EFB copy at the internal resolution
      const uint32_t m = ord & 7, img0 = g.bp[tex_reg(m, 0x88)], addr = (g.bp[tex_reg(m, 0x94)] & 0xFFFFFF) << 5;
      if (!v.copytex.count(copy_key(addr, (img0 & 0x3FF) + 1, ((img0 >> 10) & 0x3FF) + 1))) {
        mat.tex = pc.tex[m];
        mat.texgen = int32_t((ord >> 3) & 7);
      }
    }
    if (v.rt_mat) hit_material(g, pc, stages, mat);
    mtx_slot = rt::scene_add(v.verts.data(), uint32_t(v.verts.size()), v.indices.data(), uint32_t(v.indices.size()), g.xf, mat);
  }
  // Reflections: the draw's material, from its base texture and whether the game gives it its
  // bump + specular stages (indirect stages, or a stage sampling an EFB copy: the lit-sphere lookup).
  mat::Material material;
  if (rt_kind && v.mat_on) {
    const uint32_t ord = g.bp[0x28];
    const Texture* base = (ord & 0x40) ? v.map_tex[ord & 7] : nullptr;
    bool shaded = nind != 0;
    for (uint32_t s = 0; s < stages && !shaded; ++s) {
      const uint32_t r = g.bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0);
      shaded = (r & 0x40) && !v.map_tex[r & 7] && pc.tex[r & 7] != 0xFFFF;
    }
    const Texture* bump = nind ? v.map_tex[g.bp[0x27] & 7] : nullptr;
    if (base && rt_kind == 2) material = mat::classify(base->mat_key, base->st, shaded, bump ? bump->st.detail : 0.0f);  // cut-outs stay plain
    if (material.refl > 0.0f) rt::note_roughness(material.rough);
    pc.rt_mat = mat::pack(material) | mtx_slot << 24;
  }
  if (rt_kind && mat::survey_on()) survey_draw(g, pc, rt_kind == 1, nind, stages, material);
  // Reserve all ring space of this draw together: a flush inside a later reservation would reset
  // the rings under the earlier ones.
  if (!fits(v.vtx, vbytes, sizeof(HostVertex)) || !fits(v.idx, v.indices.size() * 4, 4) ||
      !fits(v.xf, kXfWords * 4, 16) || !fits(v.bp, kBpWords * 4, 16))
    flush();
  VkDeviceSize voff = ring(v.vtx, vbytes, sizeof(HostVertex));
  VkDeviceSize ioff = ring(v.idx, v.indices.size() * 4, 4);
  if (v.xf_dirty) {
    VkDeviceSize o = ring(v.xf, kXfWords * 4, 16);
    std::memcpy(v.xf.map + o, g.xf, kXfWords * 4);
    v.xf_base = uint32_t(o / 4);
    v.xf_dirty = false;
  }
  uint32_t bpw[kBpWords];
  std::memcpy(bpw, g.bp, 0x100 * 4);
  std::memcpy(bpw + 0x100, g.konst, 8 * 4);
  if (!v.have_bp || std::memcmp(bpw, v.last_bp, sizeof bpw)) {
    VkDeviceSize o = ring(v.bp, sizeof bpw, 16);
    std::memcpy(v.bp.map + o, bpw, sizeof bpw);
    std::memcpy(v.last_bp, bpw, sizeof bpw);
    v.bp_base = uint32_t(o / 4);
    v.have_bp = true;
  }
  std::memcpy(v.vtx.map + voff, v.verts.data(), vbytes);
  std::memcpy(v.idx.map + ioff, v.indices.data(), v.indices.size() * 4);

  begin_rendering();
  vkCmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                    pipeline(g.bp, topo, v.gbuf, rt_kind != 0));
  // The shader maps EFB pixels to clip space with the native size (pc.efb_w / h); the viewport is
  // the scaled EFB, so every EFB pixel covers scale x scale pixels.
  const int32_t S = int32_t(v.scale);
  VkViewport vpt{0, 0, float(kEfbW * v.scale), float(kEfbH * v.scale), 0.0f, 1.0f};
  vkCmdSetViewport(v.cmd, 0, 1, &vpt);
  uint32_t so = g.bp[0x59], xoff = (so & 0x3FF) * 2, yoff = ((so >> 10) & 0x3FF) * 2;
  int32_t x0 = int32_t((g.bp[0x20] >> 12) & 0x7FF) - int32_t(xoff), y0 = int32_t(g.bp[0x20] & 0x7FF) - int32_t(yoff);
  int32_t x1 = int32_t((g.bp[0x21] >> 12) & 0x7FF) - int32_t(xoff) + 1, y1 = int32_t(g.bp[0x21] & 0x7FF) - int32_t(yoff) + 1;
  x0 = std::clamp(x0, 0, int32_t(kEfbW));
  y0 = std::clamp(y0, 0, int32_t(kEfbH));
  x1 = std::clamp(x1, x0, int32_t(kEfbW));
  y1 = std::clamp(y1, y0, int32_t(kEfbH));
  VkRect2D sc{{x0 * S, y0 * S}, {uint32_t(x1 - x0) * v.scale, uint32_t(y1 - y0) * v.scale}};
  vkCmdSetScissor(v.cmd, 0, 1, &sc);
  vkCmdSetCullMode(v.cmd, !tri || cull == 0 ? VK_CULL_MODE_NONE : cull == 1 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_FRONT_BIT);
  vkCmdSetFrontFace(v.cmd, VK_FRONT_FACE_CLOCKWISE);
  uint32_t z = g.bp[0x40];
  static const VkCompareOp zf[8] = {VK_COMPARE_OP_NEVER, VK_COMPARE_OP_LESS, VK_COMPARE_OP_EQUAL,
                                    VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_GREATER, VK_COMPARE_OP_NOT_EQUAL,
                                    VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_ALWAYS};
  vkCmdSetDepthTestEnable(v.cmd, z & 1);
  vkCmdSetDepthWriteEnable(v.cmd, (z & 1) && ((z >> 4) & 1));
  vkCmdSetDepthCompareOp(v.cmd, zf[(z >> 1) & 7]);
  pc.xf_base = v.xf_base;
  pc.bp_base = v.bp_base;
  pc.efb_w = kEfbW;
  pc.efb_h = kEfbH;
  vkCmdPushConstants(v.cmd, v.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
  VkDeviceSize vo = voff;
  vkCmdBindVertexBuffers(v.cmd, 0, 1, &v.vtx.buf, &vo);
  vkCmdBindIndexBuffer(v.cmd, v.idx.buf, ioff, VK_INDEX_TYPE_UINT32);
  vkCmdDrawIndexed(v.cmd, uint32_t(v.indices.size()), 1, 0, 0, 0);
  ++v.stats.draws;
  v.stats.vertices += d.count;
  v.native_ok = v.depth_ok = false;
  if (++v.draws_in_cmd >= Vk::kEarlyDraws) submit_early();
}

// ---- EFB copies --------------------------------------------------------------------------------
inline uint8_t clamp8(int x) { return uint8_t(std::clamp(x, 0, 255)); }

void write_xfb(const uint32_t* px, uint32_t w, uint32_t h, uint32_t dest, uint32_t stride, uint32_t yscale) {
  uint32_t lines = yscale ? std::max(1u, h * 256 / yscale) : h;
  for (uint32_t y = 0; y < lines; ++y) {
    uint32_t sy = std::min(h - 1, y * yscale / 256);
    const uint32_t* row = px + size_t(sy) * w;
    uint8_t* o = gx::hooks().mem(dest + y * stride);
    for (uint32_t x = 0; x < w; x += 2) {
      uint32_t a = row[x], b = row[std::min(x + 1, w - 1)];
      int r0 = a & 255, g0 = (a >> 8) & 255, b0 = (a >> 16) & 255;
      int r1 = b & 255, g1 = (b >> 8) & 255, b1 = (b >> 16) & 255;
      int y0 = ((66 * r0 + 129 * g0 + 25 * b0 + 128) >> 8) + 16;
      int y1 = ((66 * r1 + 129 * g1 + 25 * b1 + 128) >> 8) + 16;
      int r = (r0 + r1) / 2, gg = (g0 + g1) / 2, bb = (b0 + b1) / 2;
      int u = ((-38 * r - 74 * gg + 112 * bb + 128) >> 8) + 128;
      int vv = ((112 * r - 94 * gg - 18 * bb + 128) >> 8) + 128;
      o[2 * x] = clamp8(y0);
      o[2 * x + 1] = clamp8(u);
      o[2 * x + 2] = clamp8(y1);
      o[2 * x + 3] = clamp8(vv);
    }
  }
}

// EFB copy to a texture in guest memory, GX tiled layout (same block shapes as texture_decode).
// Depth copies (EFB pixel format Z24): px holds R = depth bits 23-16, G = 15-8, B = 7-0, A = 255,
// so Z4 / Z8 (high byte), Z8M (G), Z8L (B) and Z24X8 (as RGBA8) encode through the colour cases;
// Z16 (copy format 3) is high + middle byte and Z16L (0xC) middle + low byte, big-endian.
void write_texture_copy(const uint32_t* px, uint32_t w, uint32_t h, uint32_t fmt, bool intensity, uint32_t dest,
                        uint32_t stride, bool depth = false) {
  uint32_t bw = 4, bh = 4, bytes = 32;
  switch (fmt) {
    case 0x0: bw = 8; bh = 8; break;                      // I4 / R4
    case 0x1: case 0x2: case 0x7: case 0x8: case 0x9: case 0xA: bw = 8; bh = 4; break;  // 8-bit
    case 0x6: bytes = 64; break;                          // RGBA8
    case 0x3: case 0x4: case 0x5: case 0xB: case 0xC: break;  // 16-bit
    default:
      log_once(0x7E500000ull | fmt, LogLevel::Warn, "renderer: EFB copy to texture format 0x%X not encoded", fmt);
      return;
  }
  auto pix = [&](uint32_t x, uint32_t y, int& r, int& g, int& b, int& a) {
    uint32_t c = px[size_t(std::min(y, h - 1)) * w + std::min(x, w - 1)];
    r = c & 255; g = (c >> 8) & 255; b = (c >> 16) & 255; a = c >> 24;
    if (intensity) {
      int yy = std::clamp(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16, 0, 255);
      r = g = b = yy;
    }
  };
  uint32_t bx_n = (w + bw - 1) / bw, by_n = (h + bh - 1) / bh;
  for (uint32_t by = 0; by < by_n; ++by) {
    uint8_t* row = gx::hooks().mem(dest + by * stride);
    for (uint32_t bx = 0; bx < bx_n; ++bx) {
      uint8_t* o = row + bx * bytes;
      for (uint32_t y = 0; y < bh; ++y) {
        for (uint32_t x = 0; x < bw; ++x) {
          int r, g, b, a;
          pix(bx * bw + x, by * bh + y, r, g, b, a);
          uint32_t i = y * bw + x;
          switch (fmt) {
            case 0x0: {
              uint8_t n = uint8_t(r >> 4);
              o[i / 2] = (i & 1) ? uint8_t((o[i / 2] & 0xF0) | n) : uint8_t((o[i / 2] & 0x0F) | (n << 4));
              break;
            }
            case 0x1: case 0x8: o[i] = uint8_t(r); break;
            case 0x7: o[i] = uint8_t(a); break;
            case 0x9: o[i] = uint8_t(g); break;
            case 0xA: o[i] = uint8_t(b); break;
            case 0x2: o[i] = uint8_t((a >> 4) << 4 | (r >> 4)); break;
            case 0x3:
              if (depth) { o[2 * i] = uint8_t(r); o[2 * i + 1] = uint8_t(g); }
              else { o[2 * i] = uint8_t(a); o[2 * i + 1] = uint8_t(r); }
              break;
            case 0xB: o[2 * i] = uint8_t(g); o[2 * i + 1] = uint8_t(r); break;
            case 0xC:
              if (depth) { o[2 * i] = uint8_t(g); o[2 * i + 1] = uint8_t(b); }
              else { o[2 * i] = uint8_t(b); o[2 * i + 1] = uint8_t(g); }
              break;
            case 0x4: {
              uint16_t c = uint16_t((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3));
              o[2 * i] = uint8_t(c >> 8); o[2 * i + 1] = uint8_t(c);
              break;
            }
            case 0x5: {
              uint16_t c = a >= 224 ? uint16_t(0x8000 | (r >> 3) << 10 | (g >> 3) << 5 | (b >> 3))
                                    : uint16_t((a >> 5) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | (b >> 4));
              o[2 * i] = uint8_t(c >> 8); o[2 * i + 1] = uint8_t(c);
              break;
            }
            case 0x6:
              o[2 * i] = uint8_t(a); o[2 * i + 1] = uint8_t(r);
              o[32 + 2 * i] = uint8_t(g); o[32 + 2 * i + 1] = uint8_t(b);
              break;
          }
        }
      }
    }
  }
}

// ---- EFB copies kept on the GPU (see CopyTex) ---------------------------------------------------
uint64_t g_last_xfb = 0, g_last_submits = 0;

uint32_t copy_bits(uint32_t cfmt) {
  switch (cfmt) {
    case 0x0: return 4;
    case 0x1: case 0x2: case 0x7: case 0x8: case 0x9: case 0xA: return 8;
    case 0x3: case 0x4: case 0x5: case 0xB: case 0xC: return 16;
    case 0x6: return 32;
    default: return 0;
  }
}
uint32_t tex_bits(uint32_t tfmt) {
  static const uint32_t b[7] = {4, 8, 8, 16, 16, 16, 32};  // I4 I8 IA4 IA8 RGB565 RGB5A3 RGBA8
  return tfmt < 7 ? b[tfmt] : 0;
}
// Bytes per row of blocks of a w-texel-wide texture with `bits` per texel.
uint32_t block_row_bytes(uint32_t bits, uint32_t w) {
  uint32_t bw = bits <= 8 ? 8 : 4;
  return (w + bw - 1) / bw * (bits == 32 ? 64 : 32);
}
uint32_t block_rows(uint32_t bits, uint32_t h) {
  uint32_t bh = bits == 4 ? 8 : 4;
  return (h + bh - 1) / bh;
}
uint64_t copy_key(uint32_t addr, uint32_t w, uint32_t h) { return uint64_t(addr) | uint64_t(w) << 32 | uint64_t(h) << 44; }

void set_storage_pair(VkDescriptorSet set, VkImageView a, VkImageView b) {
  VkDescriptorImageInfo ii[2] = {{VK_NULL_HANDLE, a, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, b, VK_IMAGE_LAYOUT_GENERAL}};
  VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
  for (int i = 0; i < 2; ++i) {
    w[i].dstSet = set;
    w[i].dstBinding = uint32_t(i);
    w[i].descriptorCount = 1;
    w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    w[i].pImageInfo = &ii[i];
  }
  vkUpdateDescriptorSets(v.dev, 2, w, 0, nullptr);
}

VkDescriptorSet take_set(std::vector<VkDescriptorSet>& list) {
  if (list.empty()) return VK_NULL_HANDLE;
  VkDescriptorSet s = list.back();
  list.pop_back();
  return s;
}

VkDescriptorSet alloc_compute_set() {
  if (VkDescriptorSet s = take_set(v.free_csets)) return s;
  VkDescriptorSetAllocateInfo a{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  a.descriptorPool = v.cpool;
  a.descriptorSetCount = 1;
  a.pSetLayouts = &v.cdsl;
  VkDescriptorSet set = VK_NULL_HANDLE;
  if (vkAllocateDescriptorSets(v.dev, &a, &set) != VK_SUCCESS) fatal("renderer: out of EFB copy descriptor sets");
  return set;
}

// A new image in GENERAL layout (the transition is recorded; call outside rendering).
Image make_general_image(uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags usage) {
  Image im = make_image(w, h, 1, f, usage, VK_IMAGE_ASPECT_COLOR_BIT);
  barrier(im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_NONE, 0,
          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  return im;
}

uint64_t copy_tex_bytes(const CopyTex& t) {
  const uint64_t px = uint64_t(t.tw) * t.th * 4, hi = px * v.scale * v.scale;
  uint64_t n = (t.enc.img ? px : 0) + (t.enc_hi.img ? hi : 0);
  for (auto& d : t.dec)
    if (d.second.im.img) n += (d.first & kHiKey) ? hi : px;
  return n;
}

// Copy textures are kept per address AND size. An effect that copies an object's rectangle on the
// screen (04's corridor after a checkpoint: a new size nearly every frame, all to one address) made
// ~35 of them per second, ~10 MB each at 5x, until video memory was full and the driver paged:
// 1 fps. Above the budget the least recently used go, if no draw or copy used them in the last
// kCopyKeep frames (at most one frame is in flight) and no copy of theirs is still to be written.
// Guest memory holds what they held, so a late lookup reads that (at the native size).
void evict_copies() {
  constexpr uint64_t kCopyKeep = 8;
  static const uint64_t budget = [] {  // eight full-screen copies with their scaled images
    const char* e = std::getenv("WRC_COPY_BUDGET_MB");
    if (e && *e) return uint64_t(std::strtoull(e, nullptr, 10)) << 20;
    return std::max<uint64_t>(256ull << 20, 8ull * kEfbW * kEfbH * 4 * 2 * v.scale * v.scale);
  }();
  uint64_t total = 0;
  for (auto& kv : v.copytex) total += copy_tex_bytes(kv.second);
  while (total > budget) {
    auto old = v.copytex.end();
    for (auto it = v.copytex.begin(); it != v.copytex.end(); ++it) {
      const CopyTex& t = it->second;
      if (t.pending || t.used + kCopyKeep > v.xfb_copies || (old != v.copytex.end() && t.used >= old->second.used)) continue;
      bool ref = false;
      for (const PendingCopy& p : v.pending) ref |= p.ct == &t;
      for (const Batch* b : v.batches)
        for (const PendingCopy& p : b->copies) ref |= p.ct == &t;
      if (!ref) old = it;
    }
    if (old == v.copytex.end()) return;
    CopyTex& t = old->second;
    total -= copy_tex_bytes(t);
    auto give = [](std::vector<VkDescriptorSet>& list, VkDescriptorSet s) {
      if (s) list.push_back(s);
    };
    for (auto& kv : t.dec) {
      DecodedTex& d = kv.second;
      for (auto& i : d.desc) v.free_desc.push_back(i.second);
      give(v.free_csets, d.set);
      give(v.free_csets, d.fused_set);
      destroy_image(d.im);
    }
    give(v.free_csets, t.enc_set);
    give(v.free_csets, t.enc_hi_set);
    give(v.free_tsets, t.tile_set);
    give(v.free_zsets, t.encz_set);
    destroy_image(t.enc);
    destroy_image(t.enc_hi);
    v.copytex.erase(old);
    ++v.copies_evicted;
  }
}

// The copy texture a texture lookup can use instead of guest memory (nullptr: use guest memory;
// pending copies the lookup overlaps are resolved first).
CopyTex* copy_for_texture(uint32_t addr, uint32_t w, uint32_t h, uint32_t fmt, uint32_t levels, bool pal, uint32_t bytes) {
  if (v.inflight && v.inflight->done.load(std::memory_order_acquire)) reap_done();  // no wait: it is served
  auto it = v.copytex.find(copy_key(addr, w, h));
  CopyTex* ct = it == v.copytex.end() ? nullptr : &it->second;
  bool compat = ct && levels == 1 && !pal && tex_bits(fmt) && tex_bits(fmt) == copy_bits(ct->cfmt) &&
                ct->stride == block_row_bytes(tex_bits(fmt), w) && ct->bytes == bytes;
  if (compat && ct->pending) return ct;
  for (const PendingCopy& p : v.pending)
    if (addr < p.dest + p.bytes && p.dest < addr + bytes) {
      resolve_all(kWaitSample);
      break;
    }
  for (size_t bi = 0; bi < v.batches.size(); ++bi) {  // copies on their way to guest memory
    bool hit = false;
    for (const PendingCopy& p : v.batches[bi]->copies) hit |= addr < p.dest + p.bytes && p.dest < addr + bytes;
    if (hit) {
      ++v.waits[kWaitSample];
      drain_completions();
      break;
    }
  }
  if (!compat || !ct->valid) return nullptr;
  if (ct->mem_checked != v.frame) {  // the CPU may have written something else there since
    ct->valid = hash64(gx::hooks().mem(addr), bytes) == ct->mem_hash;
    ct->mem_checked = v.frame;
  }
  return ct->valid ? ct : nullptr;
}

// WRC_EFB_GPU_TEX=check: the decoded copy against what the CPU path uploads from guest memory.
void check_decoded(CopyTex& ct, DecodedTex& d, uint32_t tfmt, uint32_t addr) {
  resolve_all(kWaitSample);  // guest memory now holds the copy
  begin_cmd();
  end_rendering();
  mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
              VK_ACCESS_2_TRANSFER_READ_BIT);
  VkBufferImageCopy r{};
  r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  r.imageExtent = {ct.tw, ct.th, 1};
  vkCmdCopyImageToBuffer(v.cmd, d.im.img, VK_IMAGE_LAYOUT_GENERAL, v.check.buf, 1, &r);
  flush();
  std::vector<uint32_t> cpu(size_t(ct.tw) * ct.th, 0);
  decode_texture(tfmt, ct.tw, ct.th, gx::hooks().mem(addr), nullptr, 0, cpu.data());
  const uint32_t* gpu = reinterpret_cast<const uint32_t*>(v.check.map);
  size_t bad = 0, first = 0;
  for (size_t i = 0; i < cpu.size(); ++i)
    if (cpu[i] != gpu[i] && !bad++) first = i;
  if (bad) {
    ++v.check_bad;
    if (v.check_bad <= 20)
      log_write(LogLevel::Warn,
                "renderer check: EFB copy 0x%08X %ux%u format 0x%X read as 0x%X: %zu texels differ, first (%zu,%zu) GPU %08X CPU %08X",
                addr, ct.tw, ct.th, ct.cfmt, tfmt, bad, first % ct.tw, first / ct.tw, gpu[first], cpu[first]);
  } else {
    ++v.check_ok;
  }
}

uint32_t copy_texture_desc(CopyTex& ct, uint32_t tfmt, uint32_t mode0, uint32_t mode1, uint32_t addr) {
  // Above 1x the draws sample the copy at the internal resolution when this generation has it
  // (already written by the one-pass copy, or encoded in enc_hi); else at native size.
  ct.sampled_gen = ct.gen;
  ct.used = v.xfb_copies;
  bool hi = false;
  if (v.scale > 1) {
    auto h = ct.dec.find(tfmt | kHiKey);
    hi = ct.enc_hi_gen == ct.gen || (h != ct.dec.end() && h->second.gen == ct.gen);
    if (!hi)  // the one-pass copy wrote another format's image for this generation
      for (auto& kv : ct.dec)
        if ((kv.first & kHiKey) && kv.second.gen == ct.gen) ct.force_enc = true;
  }
  DecodedTex& d = ct.dec[tfmt | (hi ? kHiKey : 0)];
  if (d.gen != ct.gen) {
    bool in_render = v.rendering;
    begin_cmd();
    end_rendering();
    const uint32_t dw = ct.tw * (hi ? v.scale : 1), dh = ct.th * (hi ? v.scale : 1);
    if (v.scale > 1) {
      ++(hi ? v.n_hi_dec : v.n_native_fallback);
      ++(hi ? ct.dbg_hidec : ct.dbg_native);
    }
    if (!d.im.img) {
      d.im = make_general_image(dw, dh, VK_FORMAT_R8G8B8A8_UNORM,
                                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
      d.set = alloc_compute_set();
      set_storage_pair(d.set, hi ? ct.enc_hi.view : ct.enc.view, d.im.view);
    }
    // earlier draws of this command buffer may still sample the previous picture
    mem_barrier(VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    vkCmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.dec_pipe);
    vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.clayout, 0, 1, &d.set, 0, nullptr);
    int32_t pc[8] = {int32_t(dw), int32_t(dh), int32_t(tfmt), 0, 0, 0, 0, 0};
    vkCmdPushConstants(v.cmd, v.clayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    vkCmdDispatch(v.cmd, (dw + 7) / 8, (dh + 7) / 8, 1);
    mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
    d.gen = ct.gen;
    ++v.stats.texture_uploads;
    if (v.gpu_tex == 2) {
      if (hi) log_once(0x7E800000ull, LogLevel::Warn, "renderer: WRC_EFB_GPU_TEX=check compares decodes at 1x only");
      else check_decoded(ct, d, tfmt, addr);
    }
    if (in_render) begin_rendering();
  }
  // bits 16+: the scale of the image against the texture's guest size (indirect texturing
  // computes texel offsets in guest texels, gx_uber.frag)
  const uint32_t scale_bits = hi ? v.scale << 16 : 0;
  uint64_t skey = uint64_t(mode0 & 0xFFFFFF) | uint64_t(mode1 & 0xFFFFFF) << 24;
  auto it = d.desc.find(skey);
  if (it != d.desc.end()) return it->second | scale_bits;
  const uint32_t idx = alloc_desc();
  if (idx >= kMaxTextures) {
    log_once(0x7E200000ull, LogLevel::Error, "renderer: out of texture descriptors (%u)", v.desc_limit);
    return 0xFFFF;
  }
  VkDescriptorImageInfo ii{sampler(mode0, mode1), d.im.view, VK_IMAGE_LAYOUT_GENERAL};
  VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  w.dstSet = v.set;
  w.dstBinding = 2;
  w.dstArrayElement = idx;
  w.descriptorCount = 1;
  w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  w.pImageInfo = &ii;
  vkUpdateDescriptorSets(v.dev, 1, &w, 0, nullptr);
  d.desc[skey] = idx;
  return idx | scale_bits;
}

// CPU half of a texture copy: box filter (half size), then the GX tiled encode into guest memory.
void write_copy(const uint32_t* px, uint32_t w, uint32_t h, uint32_t fmt, bool half, bool intensity, uint32_t dest,
                uint32_t stride, bool depth = false) {
  std::vector<uint32_t> tmp;
  uint32_t tw = w, th = h;
  const uint32_t* src = px;
  if (half) {
    tw = std::max(1u, w / 2);
    th = std::max(1u, h / 2);
    tmp.resize(size_t(tw) * th);
    for (uint32_t y = 0; y < th; ++y)
      for (uint32_t x = 0; x < tw; ++x) {
        uint32_t s[4] = {px[(2 * y) * w + 2 * x], px[(2 * y) * w + std::min(2 * x + 1, w - 1)],
                         px[std::min(2 * y + 1, h - 1) * w + 2 * x], px[std::min(2 * y + 1, h - 1) * w + std::min(2 * x + 1, w - 1)]};
        uint32_t o = 0;
        for (int k = 0; k < 4; ++k) {
          uint32_t sum = 0;
          for (int q = 0; q < 4; ++q) sum += (s[q] >> (8 * k)) & 255;
          o |= ((sum + 2) / 4) << (8 * k);
        }
        tmp[y * tw + x] = o;
      }
    src = tmp.data();
  }
  write_texture_copy(src, tw, th, fmt, intensity && !depth, dest, stride, depth);
}

// Waits for the GPU and writes every pending texture copy into guest memory, in order.
void flush_probed(int reason) {
  if (!g_probe_on || !gx::hooks().fifo_written) {
    flush();
    return;
  }
  const int kind = reason == kWaitXfb ? kPkXfb : reason == kWaitSample ? kPkSample : reason == kWaitFull ? kPkFull
                   : g_sync_token ? kPkToken : kPkDone;
  LARGE_INTEGER t0, t1;
  const uint64_t w0 = gx::hooks().fifo_written(), parsed = gx::stats().fifo_bytes;
  QueryPerformanceCounter(&t0);
  flush();
  QueryPerformanceCounter(&t1);
  const uint64_t w1 = gx::hooks().fifo_written();
  WaitProbe& p = g_probe[kind];
  const double ms = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(g_qpf.QuadPart);
  // the command that waits is not counted as parsed yet and bursts are 32 bytes: allow 64
  const uint64_t backlog = w0 > parsed + 64 ? w0 - parsed - 64 : 0;
  ++p.n;
  p.ms += ms;
  p.max_ms = std::max(p.max_ms, ms);
  if (backlog) ++p.with_backlog, p.backlog_bytes += backlog;
  if (w1 > w0) ++p.grew, p.grown_bytes += w1 - w0;
}

// Writes copies the GPU has finished from the readback buffer into guest memory, in order. Any
// thread: touches only the readback bytes of these copies, guest memory and the out values.
void copy_out_data(const std::vector<PendingCopy>& list, std::vector<uint64_t>& hashes, uint32_t& ok, uint32_t& bad) {
  static std::atomic<uint32_t> bad_logged{0};
  std::vector<uint8_t> gpu_bytes;
  hashes.clear();
  for (const PendingCopy& p : list) {
    if (p.depth && p.efb) {  // float depth (z / 2^24, as the vertex shader writes it) -> 24-bit Z as RGBA
      uint32_t* q = reinterpret_cast<uint32_t*>(v.readback.map + p.off);
      static const bool dbg = std::getenv("WRC_DEPTH_DEBUG") != nullptr;  // dev: depth range per copy
      if (dbg) {
        float lo = 1e9f, hi = -1e9f;
        for (size_t i = 0, n = size_t(p.w) * p.h; i < n; ++i) {
          float d;
          std::memcpy(&d, &q[i], 4);
          lo = std::min(lo, d);
          hi = std::max(hi, d);
        }
        log_write(LogLevel::Info, "depth copy %ux%u fmt 0x%X -> 0x%08X: depth %.6f .. %.6f", p.w, p.h, p.fmt, p.dest, lo, hi);
      }
      for (size_t i = 0, n = size_t(p.w) * p.h; i < n; ++i) {
        float d;
        std::memcpy(&d, &q[i], 4);
        uint32_t z = uint32_t(std::clamp(std::lround(double(d) * 16777216.0), 0L, 0xFFFFFFL));
        q[i] = (z >> 16) | ((z >> 8) & 255) << 8 | (z & 255) << 16 | 0xFF000000u;
      }
    }
    if (p.tiled) {
      const uint8_t* src = v.readback.map + p.tiled_off;
      if (p.row_bytes == p.stride) {
        std::memcpy(gx::hooks().mem(p.dest), src, size_t(p.row_bytes) * p.rows);
      } else {
        for (uint32_t r = 0; r < p.rows; ++r)
          std::memcpy(gx::hooks().mem(p.dest + r * p.stride), src + size_t(r) * p.row_bytes, p.row_bytes);
      }
    }
    if (p.efb && p.tiled) {  // check mode: the CPU encode must give the same bytes
      gpu_bytes.assign(gx::hooks().mem(p.dest), gx::hooks().mem(p.dest) + p.bytes);
      write_copy(reinterpret_cast<const uint32_t*>(v.readback.map + p.off), p.w, p.h, p.fmt, p.half, p.intensity, p.dest,
                 p.stride, p.depth);
      if (std::memcmp(gpu_bytes.data(), gx::hooks().mem(p.dest), p.bytes)) {
        ++bad;
        if (bad_logged.fetch_add(1) < 20) {
          size_t i = 0;
          const uint8_t* m = gx::hooks().mem(p.dest);
          while (i < p.bytes && gpu_bytes[i] == m[i]) ++i;
          log_write(LogLevel::Warn, "renderer check: tiled EFB copy 0x%08X %ux%u format 0x%X: byte %zu GPU %02X CPU %02X",
                    p.dest, p.w, p.h, p.fmt, i, gpu_bytes[i], m[i]);
        }
      } else {
        ++ok;
      }
    } else if (p.efb) {
      write_copy(reinterpret_cast<const uint32_t*>(v.readback.map + p.off), p.w, p.h, p.fmt, p.half, p.intensity, p.dest,
                 p.stride, p.depth);
    }
    hashes.push_back(p.ct ? hash64(gx::hooks().mem(p.dest), p.bytes) : 0);
  }
}

// CP thread: the copy textures learn that guest memory holds their copies. `fresh`: nothing
// could have written there since the hashes were taken.
void copy_out_book(const std::vector<PendingCopy>& list, const std::vector<uint64_t>& hashes, bool fresh) {
  for (size_t i = 0; i < list.size(); ++i) {
    const PendingCopy& p = list[i];
    if (p.ct && p.ct->gen == p.gen) {
      p.ct->pending = false;
      p.ct->valid = true;
      p.ct->mem_hash = hashes[i];
      p.ct->mem_checked = fresh ? v.frame + 1 : ~0ull;
    }
  }
}

// ---- completion thread -------------------------------------------------------------------------
std::mutex g_cq_mu;
std::condition_variable g_cq_cv, g_cq_idle;
std::deque<Batch*> g_cq;
uint32_t g_cq_open = 0;  // queued or being served
void (*g_prev_tok)(uint16_t, bool) = nullptr;
std::atomic<uint64_t> g_frames_handed{0}, g_frames_written{0};  // Vk::defer: frames given to / written by the thread

// Reflections: the finished picture's average colour, for rays that see nothing. Called where the
// XFB pixels are at hand: the command processor's thread, or the completion thread for a frame
// handed over (WRC_FRAME_DEFER; rt::set_ambient may be called from either).
void refl_ambient(const uint32_t* px, uint32_t w, uint32_t h) {
  if (!v.rt_mat || w <= 64 || h <= 64) return;
  uint64_t sum[3] = {}, n = 0;
  for (uint32_t y = h / 4; y < h * 3 / 4; y += 4)
    for (uint32_t x = w / 6; x < w * 5 / 6; x += 4, ++n) {
      const uint32_t c = px[size_t(y) * w + x];
      sum[0] += c & 255, sum[1] += (c >> 8) & 255, sum[2] += (c >> 16) & 255;
    }
  const float avg[3] = {float(double(sum[0]) / double(n) / 255.0), float(double(sum[1]) / double(n) / 255.0),
                        float(double(sum[2]) / double(n) / 255.0)};
  rt::set_ambient(avg);
}

// The end of a frame for the world-pass bookkeeping (command processor's thread, also for a frame
// handed over): this frame's opaque draw counts become the previous frame's.
void world_frame_end() {
  std::memcpy(v.world_prev_n, v.world_n, sizeof v.world_n);
  std::memset(v.world_n, 0, sizeof v.world_n);
  v.world_pass_i = 0;
  // Development, single-frame replays (no previous frame): WRC_RT_WORLD_PREV=<n> stands in for the
  // previous frame's opaque draw count of every pass, so that an early blended draw does not end it.
  static const char* const prev_env = std::getenv("WRC_RT_WORLD_PREV");
  if (prev_env)
    for (uint32_t& n : v.world_prev_n) n = uint32_t(std::atoi(prev_env));
  if (mat::survey_on()) mat::survey_frame(v.frame);
  if (v.rt_mat) rt::note_frame();
}

void log_xfb_hash(uint64_t n, const uint32_t* px, uint32_t w, uint32_t h) {
  log_write(LogLevel::Info, "renderer: XFB copy %llu, %ux%u, pixel hash %016llX", (unsigned long long)n, w, h,
            (unsigned long long)hash64(reinterpret_cast<const uint8_t*>(px), size_t(w) * h * 4));
}

void completion_thread() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  for (;;) {
    Batch* b;
    {
      std::unique_lock<std::mutex> lk(g_cq_mu);
      g_cq_cv.wait(lk, [] { return !g_cq.empty(); });
      b = g_cq.front();
      g_cq.pop_front();
    }
    if (b->fence) VKCHECK(vkWaitForFences(v.dev, 1, &b->fence, VK_TRUE, UINT64_MAX));
    copy_out_data(b->copies, b->hashes, b->tile_ok, b->tile_bad);
    if (b->frame) {  // a frame handed over at its XFB copy: the picture goes to guest memory
      const uint32_t* px = reinterpret_cast<const uint32_t*>(v.readback.map + b->xfb_off);
      if (v.xfb_hook) v.xfb_hook(px, b->xfb_w, b->xfb_h);
      refl_ambient(px, b->xfb_w, b->xfb_h);
      if (v.xfb_hash) log_xfb_hash(b->xfb_n, px, b->xfb_w, b->xfb_h);
      write_xfb(px, b->xfb_w, b->xfb_h, b->xfb_dest, b->xfb_stride, b->xfb_yscale);
    } else if (g_prev_tok) {
      g_prev_tok(b->token, b->irq);
    }
    LARGE_INTEGER t1;
    QueryPerformanceCounter(&t1);
    b->latency_ms = double(t1.QuadPart - b->t0.QuadPart) * 1000.0 / double(g_qpf.QuadPart);
    {
      std::lock_guard<std::mutex> lk(g_cq_mu);
      --g_cq_open;
      if (b->frame) g_frames_written.fetch_add(1, std::memory_order_release);
      b->done.store(true, std::memory_order_release);
    }
    g_cq_idle.notify_all();
  }
}

// CP thread: takes over a batch the completion thread has served.
void reap(Batch* b) {
  copy_out_book(b->copies, b->hashes, false);
  v.tile_ok += b->tile_ok;
  v.tile_bad += b->tile_bad;
  if (b->frame) {
    add_gpu_time(b->set * Vk::kCmds, b->ncmds);
    if (v.rt_on) rt::collect();  // its passes are done: the scene buffers are free again
    if (v.inflight == b) v.inflight = nullptr;
  } else {
    v.tok_ms += b->latency_ms;
    v.tok_ms_max = std::max(v.tok_ms_max, b->latency_ms);
  }
  if (b->fence) v.free_fences.push_back(b->fence);
  delete b;
}

// Waits until every deferred token has been delivered (and a frame in flight written to guest
// memory) and takes over the results.
void drain_completions() {
  if (v.batches.empty()) return;
  {
    std::unique_lock<std::mutex> lk(g_cq_mu);
    g_cq_idle.wait(lk, [] { return g_cq_open == 0; });
  }
  for (Batch* b : v.batches) reap(b);
  v.batches.clear();
  ++v.frame;  // guest memory changed: texture contents are checked again
}

// Takes over the batches already served, oldest first, without waiting. (No ++v.frame: a texture
// lookup over one of these copies before this point has drained them, and one after it has not
// been checked in this frame yet.)
void reap_done() {
  size_t n = 0;
  while (n < v.batches.size() && v.batches[n]->done.load(std::memory_order_acquire)) reap(v.batches[n++]);
  v.batches.erase(v.batches.begin(), v.batches.begin() + n);
}

// The frame in flight has left the GPU and is in guest memory (waits if not), and is taken over.
void settle_frame() {
  Batch* b = v.inflight;
  if (!b) return;
  if (!b->done.load(std::memory_order_acquire)) {
    Scoped timer(kFlush);
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    {
      std::unique_lock<std::mutex> lk(g_cq_mu);
      g_cq_idle.wait(lk, [b] { return b->done.load(std::memory_order_acquire); });
    }
    QueryPerformanceCounter(&t1);
    ++v.n_settle_waits;
    v.settle_ms += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(g_qpf.QuadPart);
  }
  reap_done();
}

// Vk::defer, at the frame's XFB copy (its commands are recorded): everything recorded goes to the
// GPU with a fence and to the completion thread, and the next frame records into the other half
// of the rings. False: no fence left, the caller waits as usual.
bool frame_handover(VkDeviceSize off, uint32_t w, uint32_t h, uint32_t dest, uint32_t stride, uint32_t yscale) {
  settle_frame();  // the other half is the frame before's
  if (v.free_fences.empty()) return false;
  VkFence fence = v.free_fences.back();
  v.free_fences.pop_back();
  VKCHECK(vkResetFences(v.dev, 1, &fence));
  begin_cmd();
  end_rendering();
  gpu_mark("");
  vkCmdWriteTimestamp2(v.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, v.ts_pool, 2 * (v.cmd_base + v.cmd_i) + 1);
  VKCHECK(vkEndCommandBuffer(v.cmd));
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &v.cmd;
  {
    Scoped ts(kSubmit);
    std::lock_guard<std::mutex> lk(queue_mutex());
    VKCHECK(vkQueueSubmit(v.queue, 1, &si, fence));
  }
  Batch* b = new Batch;
  b->frame = true;
  b->fence = fence;
  b->copies.swap(v.pending);
  b->xfb_off = off;
  b->xfb_w = w, b->xfb_h = h, b->xfb_dest = dest, b->xfb_stride = stride, b->xfb_yscale = yscale;
  b->xfb_n = v.xfb_copies;
  b->set = v.fset;
  b->ncmds = v.cmd_i + 1;
  QueryPerformanceCounter(&b->t0);
  v.batches.push_back(b);
  v.inflight = b;
  g_frames_handed.fetch_add(1, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lk(g_cq_mu);
    g_cq.push_back(b);
    ++g_cq_open;
  }
  g_cq_cv.notify_one();
  // the next frame: the other half
  v.fset ^= 1;
  v.cmd_base = v.fset * Vk::kCmds;
  v.cmd_i = 0;
  v.recording = false;
  for (Buffer* r : {&v.vtx, &v.idx, &v.xf, &v.bp, &v.upload, &v.readback}) {
    r->lo = v.fset ? r->size / 2 : 0;
    r->hi = r->lo + r->size / 2;
    r->used = r->lo;
  }
  v.rb_used = v.readback.lo;
  v.xf_dirty = true;
  v.have_bp = false;
  ++v.n_handed;
  return true;
}

// A token: its pending copies and the token itself go to the completion thread. False: the caller
// takes the waiting path.
bool defer_token(uint16_t token, bool irq) {
  if (!v.completion || !g_prev_tok) return false;
  if (v.inflight) {
    reap_done();  // a frame already written does not hold the token back
    // Only the frame handed over is in flight and the token has no copies of its own: answered
    // now, like the frame-end draw done before it (the game's first token of a frame must not
    // arrive late, see the draw-done hook).
    if (v.pending.empty() && v.batches.size() == 1 && v.batches[0] == v.inflight) {
      g_prev_tok(token, irq);
      return true;
    }
  }
  if (v.pending.empty() && v.batches.empty()) return false;  // nothing to wait for: deliver now
  VkFence fence = VK_NULL_HANDLE;
  if (!v.pending.empty()) {
    if (v.free_fences.empty() || v.cmd_i + 2 >= Vk::kCmds) return false;
    fence = v.free_fences.back();
    v.free_fences.pop_back();
    VKCHECK(vkResetFences(v.dev, 1, &fence));
    begin_cmd();  // nothing open: an empty buffer carries the fence
    end_rendering();
    vkCmdWriteTimestamp2(v.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, v.ts_pool, 2 * (v.cmd_base + v.cmd_i) + 1);
    VKCHECK(vkEndCommandBuffer(v.cmd));
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &v.cmd;
    {
      Scoped ts(kSubmit);
      std::lock_guard<std::mutex> lk(queue_mutex());
      VKCHECK(vkQueueSubmit(v.queue, 1, &si, fence));
    }
    v.recording = false;
    ++v.cmd_i;
  }
  Batch* b = new Batch;
  b->fence = fence;
  b->copies.swap(v.pending);
  b->token = token;
  b->irq = irq;
  QueryPerformanceCounter(&b->t0);
  v.batches.push_back(b);
  {
    std::lock_guard<std::mutex> lk(g_cq_mu);
    g_cq.push_back(b);
    ++g_cq_open;
  }
  g_cq_cv.notify_one();
  ++v.n_tok_deferred;
  return true;
}

void resolve_all(int reason) {
  if (v.pending.empty()) return;
  ++v.waits[reason];
  flush_probed(reason);
  Scoped out(kCopyOut);
  std::vector<uint64_t> hashes;
  uint32_t ok = 0, bad = 0;
  copy_out_data(v.pending, hashes, ok, bad);
  v.tile_ok += ok;
  v.tile_bad += bad;
  copy_out_book(v.pending, hashes, true);
  v.pending.clear();
  v.rb_used = v.readback.lo;
  ++v.frame;  // guest memory changed: texture contents are checked again
}

VkDeviceSize rb_reserve(VkDeviceSize n) {
  VkDeviceSize off = (v.rb_used + 255) & ~VkDeviceSize(255);
  if (off + n > v.readback.hi) {
    if (!v.batches.empty()) ++v.waits[kWaitFull];
    drain_completions();  // batches in flight still read the ring
    resolve_all(kWaitFull);
    off = v.readback.lo;
  }
  v.rb_used = off + n;
  return off;
}

void on_efb_copy(uint32_t c) {
  if (v.prev_efb_copy) v.prev_efb_copy(c);
  const gx::GxState& g = gx::state();
  ++v.stats.efb_copies;
  if (v.world == 1) world_end();  // a copy ends the world pass: the AO belongs in what it copies
  uint32_t sx = g.bp[0x49] & 0x3FF, sy = (g.bp[0x49] >> 10) & 0x3FF;
  uint32_t w = (g.bp[0x4A] & 0x3FF) + 1, h = ((g.bp[0x4A] >> 10) & 0x3FF) + 1;
  sx = std::min(sx, kEfbW - 1);
  sy = std::min(sy, kEfbH - 1);
  w = std::min(w, kEfbW - sx);
  h = std::min(h, kEfbH - sy);
  uint32_t dest = (g.bp[0x4B] & 0xFFFFFF) << 5, stride = (g.bp[0x4D] & 0x3FF) * 32;
  bool to_xfb = (c >> 14) & 1, clear = (c >> 11) & 1;
  if (clear && !to_xfb && v.world == 2) v.world = 3;  // the scene may be drawn (again) after this: see world_draw
  uint32_t tpf = (c >> 3) & 15, fmt = tpf / 2 + (tpf & 1) * 8;
  bool half = (c >> 9) & 1, intensity = (c >> 15) & 1;
  uint32_t tw = half ? std::max(1u, w / 2) : w, th = half ? std::max(1u, h / 2) : h;
  bool depth = (g.bp[0x43] & 7) == 3 && !to_xfb;  // EFB in Z24 mode: the copy reads the depth buffer
  if (depth)
    log_once(0x7E600000ull, LogLevel::Info, "renderer: depth (Z24) EFB copies in use (%s)",
             v.depth_gpu && v.gpu_tex ? "on the GPU" : "through guest memory");

  uint32_t cbits = copy_bits(fmt);
  bool gpu_path = !to_xfb && v.gpu_tex && cbits && (!depth || v.depth_gpu);
  bool need_efb = !gpu_path || v.gpu_tex == 2;  // pixels for the CPU path (XFB, other formats, check)
  uint32_t row_bytes = gpu_path ? block_row_bytes(cbits, tw) : 0, rows = gpu_path ? block_rows(cbits, th) : 0;
  VkDeviceSize esz = need_efb ? VkDeviceSize(w) * h * 4 : 0, tsz = VkDeviceSize(row_bytes) * rows;
  VkDeviceSize off = rb_reserve(((esz + 255) & ~VkDeviceSize(255)) + tsz);  // one reservation: may resolve first
  VkDeviceSize toff = off + ((esz + 255) & ~VkDeviceSize(255));
  begin_cmd();
  end_rendering();
  char mk[64] = "";
  if (g_marks.on) std::snprintf(mk, sizeof mk, " %ux%u", w, h);
  ++g_marks.copies;
  gpu_mark(std::string("copy: EFB to readable") + mk);
  barrier(v.efb_color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
          VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
          VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
  const uint32_t S = v.scale;
  if (S > 1)  // the previous copy's encode / readback may still read efb_native / depth_native
    mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  auto inside = [&](const uint32_t* r) { return sx >= r[0] && sy >= r[1] && sx + w <= r[2] && sy + h <= r[3]; };
  const bool have_native = v.hi_opt && (depth ? v.depth_ok && inside(v.depth_rect) : v.native_ok && inside(v.native_rect));
  if (S > 1 && (!depth || need_efb)) {
    ++(have_native ? v.n_down_skip : v.n_down);
    if (!have_native) {
      uint32_t* r = depth ? v.depth_rect : v.native_rect;
      r[0] = sx, r[1] = sy, r[2] = sx + w, r[3] = sy + h;
      (depth ? v.depth_ok : v.native_ok) = true;
    }
  }
  if (S > 1 && !depth && !have_native) {  // the native-size pixels every CPU-visible result is made from
    gpu_mark(std::string("copy: downsample") + mk);
    const VkPipelineLayout dl = v.down_lin ? v.zlayout : v.clayout;
    vkCmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.down_lin ? v.down_lin_pipe : v.down_pipe);
    vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dl, 0, 1, v.down_lin ? &v.down_lin_set : &v.down_set, 0,
                            nullptr);
    int32_t dp[8] = {int32_t(sx), int32_t(sy), int32_t(w), int32_t(h), int32_t(S), 0, 0, 0};
    vkCmdPushConstants(v.cmd, dl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof dp, dp);
    vkCmdDispatch(v.cmd, (w + 7) / 8, (h + 7) / 8, 1);
    mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
  }
  VkBufferImageCopy r{};
  r.bufferOffset = off;
  r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  r.imageOffset = {int32_t(sx), int32_t(sy), 0};
  r.imageExtent = {w, h, 1};
  if (need_efb && !depth) vkCmdCopyImageToBuffer(v.cmd, v.efb_src->img, VK_IMAGE_LAYOUT_GENERAL, v.readback.buf, 1, &r);
  if (depth && need_efb && S > 1 && have_native) {
    vkCmdCopyImageToBuffer(v.cmd, v.depth_native.img, VK_IMAGE_LAYOUT_GENERAL, v.readback.buf, 1, &r);
    mem_barrier(VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                VK_ACCESS_2_HOST_READ_BIT);
  } else if (depth && need_efb && S > 1) {  // centre sample of each scaled block -> native float depth -> readback
    barrier(v.efb_depth.img, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    vkCmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.downz_pipe);
    vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.zlayout, 0, 1, &v.downz_set, 0, nullptr);
    int32_t dp[8] = {int32_t(sx), int32_t(sy), int32_t(w), int32_t(h), int32_t(S), 0, 0, 0};
    vkCmdPushConstants(v.cmd, v.zlayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof dp, dp);
    vkCmdDispatch(v.cmd, (w + 7) / 8, (h + 7) / 8, 1);
    barrier(v.efb_depth.img, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL,
            VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT);
    vkCmdCopyImageToBuffer(v.cmd, v.depth_native.img, VK_IMAGE_LAYOUT_GENERAL, v.readback.buf, 1, &r);
    mem_barrier(VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                VK_ACCESS_2_HOST_READ_BIT);
  } else if (depth && need_efb) {
    barrier(v.efb_depth.img, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    VkBufferImageCopy rd = r;
    rd.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    vkCmdCopyImageToBuffer(v.cmd, v.efb_depth.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, v.readback.buf, 1, &rd);
    barrier(v.efb_depth.img, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    mem_barrier(VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                VK_ACCESS_2_HOST_READ_BIT);
  }
  CopyTex* ct = nullptr;
  gpu_mark(std::string("copy: native encode") + mk);
  if (gpu_path) {
    if (!v.copytex.count(copy_key(dest, tw, th))) evict_copies();
    CopyTex& t = v.copytex[copy_key(dest, tw, th)];
    t.used = v.xfb_copies;
    if (!t.enc.img) {
      t.tw = tw;
      t.th = th;
      t.enc = make_general_image(tw, th, VK_FORMAT_R32_UINT, VK_IMAGE_USAGE_STORAGE_BIT);
      t.enc_set = alloc_compute_set();
      set_storage_pair(t.enc_set, v.efb_src->view, t.enc.view);
      if (S > 1) {
        t.enc_hi = make_general_image(tw * S, th * S, VK_FORMAT_R32_UINT, VK_IMAGE_USAGE_STORAGE_BIT);
        t.enc_hi_set = alloc_compute_set();
        set_storage_pair(t.enc_hi_set, v.efb_color.view, t.enc_hi.view);
      }
      VkDescriptorSetAllocateInfo a{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      a.descriptorPool = v.cpool;
      a.descriptorSetCount = 1;
      a.pSetLayouts = &v.tdsl;
      t.tile_set = take_set(v.free_tsets);
      if (!t.tile_set && vkAllocateDescriptorSets(v.dev, &a, &t.tile_set) != VK_SUCCESS) fatal("renderer: out of EFB copy descriptor sets");
      VkDescriptorImageInfo ii{VK_NULL_HANDLE, t.enc.view, VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorBufferInfo bi{v.readback.buf, 0, VK_WHOLE_SIZE};
      VkWriteDescriptorSet wd[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
      wd[0].dstSet = wd[1].dstSet = t.tile_set;
      wd[0].dstBinding = 0;
      wd[1].dstBinding = 1;
      wd[0].descriptorCount = wd[1].descriptorCount = 1;
      wd[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      wd[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      wd[0].pImageInfo = &ii;
      wd[1].pBufferInfo = &bi;
      vkUpdateDescriptorSets(v.dev, 2, wd, 0, nullptr);
    }
    // Will a draw sample this copy? Most copies are not drawn from (one scratch address gets ~7
    // full-screen copies a frame and one of them is sampled), and frames repeat: a copy is
    // identified by its format, flags, source rectangle and its position among this frame's copies
    // to the address, and does what the copy with that signature did the last two times. A new
    // signature: yes.
    if (t.gen) {
      uint8_t& hh = t.sampled_by_sig[t.sig];
      hh = uint8_t(hh << 1 | (t.sampled_gen == t.gen ? 1 : 0));
      t.sampled_hist = uint8_t(t.sampled_hist << 1 | (t.sampled_gen == t.gen ? 1 : 0));
    }
    if (t.frame != v.xfb_copies) {
      t.frame = v.xfb_copies;
      t.ordinal = 0;
    }
    t.sig = hash64(reinterpret_cast<const uint8_t*>(std::array<uint32_t, 8>{fmt, uint32_t(half), uint32_t(intensity), sx, sy, w, h,
                                                                           t.ordinal++}.data()), 32);
    bool prev_sampled = true;
    if (auto it = t.sampled_by_sig.find(t.sig); it != t.sampled_by_sig.end()) prev_sampled = (it->second & 3) != 0;
    if (!v.hi_opt) prev_sampled = true;
    if (depth) prev_sampled = false;  // depth copies are sampled at native size (Z textures)
    t.cfmt = fmt;
    t.stride = stride;
    t.bytes = block_rows(cbits, th) * stride;
    ++t.gen;
    t.pending = true;
    t.valid = false;
    // decodes of the previous copy may still be reading the encoded image
    mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    int32_t pc[8] = {int32_t(sx), int32_t(sy), int32_t(w), int32_t(h), int32_t(tw), int32_t(th), int32_t(fmt),
                     (half ? 1 : 0) | (intensity ? 2 : 0)};
    if (depth) {  // from the depth buffer (efb_encode_z.comp)
      if (!t.encz_set) {
        VkDescriptorSetAllocateInfo za{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        za.descriptorPool = v.ezpool;
        za.descriptorSetCount = 1;
        za.pSetLayouts = &v.ezdsl;
        t.encz_set = take_set(v.free_zsets);
        if (!t.encz_set && vkAllocateDescriptorSets(v.dev, &za, &t.encz_set) != VK_SUCCESS) fatal("renderer: out of depth copy descriptor sets");
        VkDescriptorImageInfo zi[2] = {{v.ezsampler, v.efb_depth.view, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL},
                                       {VK_NULL_HANDLE, t.enc.view, VK_IMAGE_LAYOUT_GENERAL}};
        VkWriteDescriptorSet zw[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
        for (int i = 0; i < 2; ++i) {
          zw[i].dstSet = t.encz_set;
          zw[i].dstBinding = uint32_t(i);
          zw[i].descriptorCount = 1;
          zw[i].descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
          zw[i].pImageInfo = &zi[i];
        }
        vkUpdateDescriptorSets(v.dev, 2, zw, 0, nullptr);
      }
      barrier(v.efb_depth.img, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
              VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL,
              VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
              VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
              VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
      pc[7] = (half ? 1 : 0) | int32_t(S << 8);
      vkCmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.encz_pipe);
      vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.ezlayout, 0, 1, &t.encz_set, 0, nullptr);
      vkCmdPushConstants(v.cmd, v.ezlayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
      vkCmdDispatch(v.cmd, (tw + 7) / 8, (th + 7) / 8, 1);
      barrier(v.efb_depth.img, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL,
              VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
              VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
              VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
              VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
      ++v.n_depth_gpu;
    } else {
      vkCmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.enc_pipe);
      vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.clayout, 0, 1, &t.enc_set, 0, nullptr);
      vkCmdPushConstants(v.cmd, v.clayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
      vkCmdDispatch(v.cmd, (tw + 7) / 8, (th + 7) / 8, 1);
    }
    if (S > 1 && !prev_sampled && !depth) ++v.n_hi_skip;
    t.dbg_route <<= 2;
    if (S > 1 && prev_sampled) gpu_mark(std::string("copy: scaled") + mk);
    if (S > 1 && prev_sampled) {  // from the scaled EFB: what draws sample (copy_texture_desc)
      DecodedTex* only = nullptr;
      uint32_t only_fmt = 0, nhi = 0;
      for (auto& kv : t.dec)
        if ((kv.first & kHiKey) && kv.second.im.img) {
          ++nhi;
          only = &kv.second;
          only_fmt = kv.first & 0xFF;
        }
      int32_t ph[8] = {int32_t(sx * S), int32_t(sy * S), int32_t(w * S), int32_t(h * S), int32_t(tw * S), int32_t(th * S),
                       int32_t(fmt), (half ? 1 : 0) | (intensity ? 2 : 0)};
      if (v.hi_opt && nhi == 1 && !t.force_enc) {  // one texture format reads it: straight into its decoded image
        if (!only->fused_set) {
          only->fused_set = alloc_compute_set();
          set_storage_pair(only->fused_set, v.efb_color.view, only->im.view);
        }
        // earlier draws of this command buffer may still sample the previous picture
        mem_barrier(VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        ph[7] |= int32_t(only_fmt << 8);
        vkCmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.copy_hi_pipe);
        vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.clayout, 0, 1, &only->fused_set, 0, nullptr);
        vkCmdPushConstants(v.cmd, v.clayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof ph, ph);
        vkCmdDispatch(v.cmd, (tw * S + 7) / 8, (th * S + 7) / 8, 1);
        mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
        only->gen = t.gen;
        t.dbg_route |= 1;
        ++v.n_hi_fused;
        ++v.stats.texture_uploads;
      } else {  // format not known yet, or several: the encoded image, decoded when sampled
        vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.clayout, 0, 1, &t.enc_hi_set, 0, nullptr);
        vkCmdPushConstants(v.cmd, v.clayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof ph, ph);
        vkCmdDispatch(v.cmd, (tw * S + 7) / 8, (th * S + 7) / 8, 1);
        t.enc_hi_gen = t.gen;
        t.dbg_route |= 2;
        ++v.n_hi_enc;
      }
    }
    mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    // the guest bytes, tiled, into the readback ring
    gpu_mark(std::string("copy: tile for guest memory") + mk);
    vkCmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.tile_pipe);
    vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.tlayout, 0, 1, &t.tile_set, 0, nullptr);
    uint32_t words = row_bytes / 4 * rows;
    int32_t tp[8] = {int32_t(tw), int32_t(th), int32_t(cbits), int32_t(row_bytes / 4), int32_t(rows), int32_t(toff / 4), 0, 0};
    vkCmdPushConstants(v.cmd, v.tlayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof tp, tp);
    vkCmdDispatch(v.cmd, (words + 63) / 64, 1, 1);
    mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                VK_ACCESS_2_HOST_READ_BIT);
    ct = &t;
  }
  // The picture at the internal resolution: to the presenter's next slot (swapchain window) and,
  // for WRC_SHOT_HIRES, to a PNG. Guest memory still gets the native XFB below.
  int slot = -1;
  bool hires_shot = false;
  if (to_xfb) {
    VkImageCopy ic{};
    ic.srcSubresource = ic.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    ic.srcOffset = {int32_t(sx * S), int32_t(sy * S), 0};
    ic.extent = {w * S, h * S, 1};
    if (VkImage si = presenter_slot_acquire(&slot)) {
      mem_barrier(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                  VK_ACCESS_2_TRANSFER_WRITE_BIT);
      vkCmdCopyImage(v.cmd, v.efb_color.img, VK_IMAGE_LAYOUT_GENERAL, si, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
    }
    hires_shot = v.shot_every && (v.xfb_copies + 1) % v.shot_every == 0;
    if (hires_shot) {
      VkDeviceSize need = VkDeviceSize(w) * h * S * S * 4;
      if (v.shot.size < need) {
        if (v.shot.buf) {
          vkDestroyBuffer(v.dev, v.shot.buf, nullptr);
          vkFreeMemory(v.dev, v.shot.mem, nullptr);
        }
        v.shot = make_buffer(need, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
      }
      VkBufferImageCopy rs{};
      rs.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      rs.imageOffset = ic.srcOffset;
      rs.imageExtent = ic.extent;
      vkCmdCopyImageToBuffer(v.cmd, v.efb_color.img, VK_IMAGE_LAYOUT_GENERAL, v.shot.buf, 1, &rs);
    }
  }
  gpu_mark(std::string("copy: EFB back to drawable") + mk);
  if (to_xfb) g_marks.copies = 0;
  barrier(v.efb_color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
          VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
          VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
          VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
  if (clear) {
    begin_rendering();
    uint32_t blend = g.bp[0x41], z = g.bp[0x40];
    VkClearAttachment ca[2]{};
    uint32_t n = 0;
    if ((blend >> 3) & 1 || (blend >> 4) & 1) {
      uint32_t ar = g.bp[0x4F], gb = g.bp[0x50];
      ca[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      ca[n].colorAttachment = 0;
      ca[n].clearValue.color = {{(ar & 255) / 255.0f, ((gb >> 8) & 255) / 255.0f, (gb & 255) / 255.0f, ((ar >> 8) & 255) / 255.0f}};
      ++n;
    }
    if ((z >> 4) & 1) {
      ca[n].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
      ca[n].clearValue.depthStencil.depth = float(g.bp[0x51] & 0xFFFFFF) / 16777216.0f;
      ++n;
    }
    VkClearRect cr{{{int32_t(sx * S), int32_t(sy * S)}, {w * S, h * S}}, 0, 1};
    if (n) vkCmdClearAttachments(v.cmd, n, ca, 1, &cr);
    v.native_ok = v.depth_ok = false;
    if ((blend >> 3 & 1) != (blend >> 4 & 1))
      log_once(0x7E700000ull, LogLevel::Info, "renderer: EFB clear with only colour or only alpha update: both cleared");
  }

  if (!to_xfb) {
    v.pending.push_back({off, toff, w, h, fmt, dest, stride, block_rows(cbits ? cbits : 16, th) * stride, row_bytes, rows,
                         half, intensity, ct != nullptr, need_efb, depth, ct, ct ? ct->gen : 0});
    if (!v.gpu_tex) resolve_all(kWaitSample);  // the old path: one wait per copy
    else submit_early();  // the copy's passes start on the GPU now
    return;
  }
  ++v.xfb_copies;
  if (v.next_desc - v.free_desc.size() > v.tex_budget) evict_textures(16);
  // Vk::defer: no wait here. (A frame with a full-resolution screenshot or the brightness hook
  // takes the waiting path: both read the picture on this thread.)
  const bool handed = v.defer && !hires_shot && !v.bright_hook && frame_handover(off, w, h, dest, stride, g.bp[0x4E] & 0x1FF);
  if (handed) {
  } else if (v.pending.empty()) {
    ++v.waits[kWaitXfb];
    flush_probed(kWaitXfb);
  } else {
    resolve_all(kWaitXfb);
  }
  log_once(0x7E900000ull | (dest >> 8), LogLevel::Info, "renderer: XFB copy %ux%u at (%u,%u) to 0x%08X", w, h, sx, sy, dest);
  if (slot >= 0) presenter_slot_publish(slot, w * S, h * S, dest);
  if (hires_shot) {
    std::filesystem::path dir = std::filesystem::path(run_dir()) / "shots";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    char name[64];
    std::snprintf(name, sizeof name, "hires_%06llu.png", (unsigned long long)v.xfb_copies);
    std::string path = (dir / name).string();
    if (write_png_rgba(path.c_str(), w * S, h * S, reinterpret_cast<const uint32_t*>(v.shot.map)))
      log_write(LogLevel::Info, "screenshot %s (%ux%u, internal resolution %ux)", path.c_str(), w * S, h * S, S);
  }
  Scoped out(kCopyOut);
  const uint32_t* px = reinterpret_cast<const uint32_t*>(v.readback.map + off);
  static LARGE_INTEGER last{};
  static uint64_t last_frames = 0;
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  if (!last.QuadPart) last = now;
  double el = double(now.QuadPart - last.QuadPart) / double(g_qpf.QuadPart);
  if (el >= 5.0) {
    uint64_t n = v.stats.efb_copies - last_frames;
    char buf[2100];
    int k = std::snprintf(buf, sizeof buf, "renderer: %.1f frames/s (XFB copies), %.1f EFB copies/s (XFB + texture), per copy:",
                          double(v.xfb_copies - g_last_xfb) / el, n / el);
    for (int i = 0; i < kTimers; ++i) {
      k += std::snprintf(buf + k, sizeof buf - k, " %s %.2f ms", kTimerName[i], n ? g_time[i] * 1000.0 / n : 0.0);
      g_time[i] = 0;
    }
    k += std::snprintf(buf + k, sizeof buf - k, " | GPU %.2f ms, %.0f draws per copy (%llu submits, %llu early)",
                       n ? v.gpu_ms / n : 0.0, n ? double(v.stats.draws - v.draws_logged) / n : 0.0,
                       (unsigned long long)v.stats.submits, (unsigned long long)v.early_submits);
    uint64_t frames = v.xfb_copies - g_last_xfb;
    k += std::snprintf(buf + k, sizeof buf - k, " | GPU waits per XFB copy %.2f (",
                       frames ? double(v.stats.submits - g_last_submits) / frames : 0.0);
    for (int i = 0; i < kWaitReasons; ++i) {
      k += std::snprintf(buf + k, sizeof buf - k, "%s%s %llu", i ? ", " : "", kWaitName[i], (unsigned long long)v.waits[i]);
      v.waits[i] = 0;
    }
    k += std::snprintf(buf + k, sizeof buf - k, ")");
    k += std::snprintf(buf + k, sizeof buf - k,
                       " | textures per frame: %.0f hashed (%.2f MB, %.2f ms), %.2f uploaded (%.3f MB, %.2f ms)",
                       frames ? double(v.tex_hashes) / frames : 0.0, frames ? v.tex_hash_bytes / 1048576.0 / frames : 0.0,
                       frames ? v.tex_hash_s * 1000.0 / frames : 0.0, frames ? double(v.tex_uploads) / frames : 0.0,
                       frames ? v.tex_upload_bytes / 1048576.0 / frames : 0.0, frames ? v.tex_upload_s * 1000.0 / frames : 0.0);
    v.tex_hash_s = v.tex_upload_s = 0;
    v.tex_hash_bytes = v.tex_hashes = v.tex_uploads = v.tex_upload_bytes = 0;
    if (v.scale > 1) {
      k += std::snprintf(buf + k, sizeof buf - k,
                         " | scaled copies: downsampled %llu (reused %llu), one pass %llu, encoded %llu (decoded %llu), none %llu, sampled native %llu",
                         (unsigned long long)v.n_down, (unsigned long long)v.n_down_skip, (unsigned long long)v.n_hi_fused,
                         (unsigned long long)v.n_hi_enc, (unsigned long long)v.n_hi_dec, (unsigned long long)v.n_hi_skip,
                         (unsigned long long)v.n_native_fallback);
      v.n_down = v.n_down_skip = v.n_hi_fused = v.n_hi_enc = v.n_hi_dec = v.n_hi_skip = v.n_native_fallback = 0;
    }
    uint64_t copy_bytes = 0;
    for (auto& kv : v.copytex) copy_bytes += copy_tex_bytes(kv.second);
    k += std::snprintf(buf + k, sizeof buf - k, " | kept: %zu copy textures (%.0f MB, %llu released), %zu textures (%llu released), %zu descriptors",
                       v.copytex.size(), copy_bytes / 1048576.0, (unsigned long long)v.copies_evicted, v.textures.size(),
                       (unsigned long long)v.textures_evicted, v.next_desc - v.free_desc.size());
    if (g_spec.mode != SpecPipes::kOff) {
      k += std::snprintf(buf + k, sizeof buf - k, " | specialised shaders: %u materials, %u pipelines, %llu of %llu draws still on the uber shader",
                         uint32_t(g_spec.ids.size()), g_spec.made.load(), (unsigned long long)g_spec.uber, (unsigned long long)g_spec.draws);
      g_spec.uber = g_spec.draws = 0;
    }
    if (v.n_depth_gpu) {
      k += std::snprintf(buf + k, sizeof buf - k, " | depth copies on the GPU %llu", (unsigned long long)v.n_depth_gpu);
      v.n_depth_gpu = 0;
    }
    if (v.rt_on) k += rt::stats_line(buf + k, sizeof buf - k);
    if (gx::hooks().cp_times && frames) {  // who waits for whom: the CP for commands, the game for FIFO space
      static double last_idle = 0, last_stall = 0;
      double idle = 0, stall = 0;
      gx::hooks().cp_times(&idle, &stall);
      k += std::snprintf(buf + k, sizeof buf - k, " | per frame: CP thread without commands %.2f ms, game waiting for FIFO space %.2f ms",
                         (idle - last_idle) / frames, (stall - last_stall) / frames);
      last_idle = idle;
      last_stall = stall;
    }
    if (v.defer) {
      k += std::snprintf(buf + k, sizeof buf - k,
                         " | frames in flight: %llu handed over, %llu frame-end draw dones answered early (after %.2f ms per frame for the frame's tokens), waited for the frame before %llu times (%.2f ms per frame)",
                         (unsigned long long)v.n_handed, (unsigned long long)v.n_early_done, frames ? v.token_wait_ms / frames : 0.0,
                         (unsigned long long)v.n_settle_waits, frames ? v.settle_ms / frames : 0.0);
      v.n_handed = v.n_early_done = v.n_settle_waits = 0;
      v.settle_ms = v.token_wait_ms = 0;
    }
    if (v.n_tok_deferred) {
      k += std::snprintf(buf + k, sizeof buf - k, " | tokens without a CP wait %llu (interrupt after %.2f ms, max %.1f)",
                         (unsigned long long)v.n_tok_deferred, v.tok_ms / double(v.n_tok_deferred), v.tok_ms_max);
      v.n_tok_deferred = 0;
      v.tok_ms = v.tok_ms_max = 0;
    }
    if (g_probe_on) {
      char pb[900];
      int j = std::snprintf(pb, sizeof pb, "renderer waits per frame (%llu frames):", (unsigned long long)frames);
      for (int i = 0; i < kPkKinds; ++i) {
        WaitProbe& p = g_probe[i];
        if (p.n && frames)
          j += std::snprintf(pb + j, sizeof pb - j,
                             " | %s %.2f x, %.2f ms (max %.1f), CP backlog at %llu of %llu (avg %llu bytes), game wrote during %llu (avg %llu bytes)",
                             kPkName[i], double(p.n) / frames, p.ms / frames, p.max_ms, (unsigned long long)p.with_backlog,
                             (unsigned long long)p.n, (unsigned long long)(p.with_backlog ? p.backlog_bytes / p.with_backlog : 0),
                             (unsigned long long)p.grew, (unsigned long long)(p.grew ? p.grown_bytes / p.grew : 0));
        p = WaitProbe{};
      }
      log_write(LogLevel::Info, "%s", pb);
    }
    static const bool copy_dbg = std::getenv("WRC_RES_COPY_DEBUG") != nullptr;  // dev: per copy address
    if (copy_dbg && v.scale > 1)
      for (auto& kv : v.copytex) {
        CopyTex& t = kv.second;
        std::string var;
        for (auto& d : t.dec) {
          char b[40];
          std::snprintf(b, sizeof b, " %s%X%s", (d.first & kHiKey) ? "hi" : "nat", d.first & 0xFF, d.second.gen == t.gen ? "*" : "");
          var += b;
        }
        log_write(LogLevel::Info, "  copy 0x%08X %ux%u cfmt %X gen %llu sampled-hist %02X routes %04X force_enc %d native %u hidec %u |%s",
                  uint32_t(kv.first), t.tw, t.th, t.cfmt, (unsigned long long)t.gen, t.sampled_hist, t.dbg_route & 0xFFFF,
                  t.force_enc, t.dbg_native, t.dbg_hidec, var.c_str());
        t.dbg_native = t.dbg_hidec = 0;
      }
    if (v.gpu_tex == 2)
      k += std::snprintf(buf + k, sizeof buf - k, " check ok %llu bad %llu, tiled ok %llu bad %llu",
                         (unsigned long long)v.check_ok, (unsigned long long)v.check_bad,
                         (unsigned long long)v.tile_ok, (unsigned long long)v.tile_bad);
    g_last_xfb = v.xfb_copies;
    g_last_submits = v.stats.submits;
    v.gpu_ms = 0;
    v.draws_logged = v.stats.draws;
    log_write(LogLevel::Info, "%s", buf);
    last = now;
    last_frames = v.stats.efb_copies;
  }
  if (handed) {  // the completion thread does the rest once the GPU has the picture
    v.world = 0;
    world_frame_end();
    ++v.frame;
    return;
  }
  if (v.xfb_hook) v.xfb_hook(px, w, h);
  refl_ambient(px, w, h);
  if (v.xfb_hash) log_xfb_hash(v.xfb_copies, px, w, h);
  if (v.bright_hook && w > 64 && h > 64) {  // middle of the picture, away from the HUD
    uint64_t sum = 0, n = 0;
    for (uint32_t y = h / 4; y < h * 3 / 4; y += 4)
      for (uint32_t x = w / 6; x < w * 5 / 6; x += 4) {
        uint32_t c = px[size_t(y) * w + x];
        sum += (c & 255) + ((c >> 8) & 255) + ((c >> 16) & 255);
        n += 3;
      }
    v.bright_hook(uint32_t(sum / n));
  }
  write_xfb(px, w, h, dest, stride, g.bp[0x4E] & 0x1FF);
  v.world = 0;  // the next frame's world pass is looked for again
  world_frame_end();
  v.rb_used = v.readback.lo;
  ++v.frame;  // texture content is checked again once per frame
}

VkShaderModule shader(const uint32_t* code, size_t bytes) {
  VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  ci.codeSize = bytes;
  ci.pCode = code;
  VkShaderModule m;
  VKCHECK(vkCreateShaderModule(v.dev, &ci, nullptr, &m));
  return m;
}
}  // namespace

void set_xfb_rgba_hook(void (*fn)(const uint32_t*, uint32_t, uint32_t)) { v.xfb_hook = fn; }
void set_xfb_brightness_hook(void (*fn)(uint32_t)) { v.bright_hook = fn; }
const RendererStats& renderer_stats() { return v.stats; }
uint32_t renderer_scale() { return v.scale; }
void rt_ao_toggle() { rt::toggle(); }
void rt_gi_toggle() { rt::toggle_gi(); }
void rt_shadows_toggle() { rt::toggle_shadows(); }
void rt_refl_toggle() { rt::toggle_refl(); }
void rt_refl_debug() { rt::cycle_refl_debug(); }

bool renderer_init(std::string* err) {
  QueryPerformanceFrequency(&g_qpf);
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "wrc";
  app.apiVersion = VK_API_VERSION_1_3;
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ici.pApplicationInfo = &app;
  // Surface extensions for the swapchain presenter (swapchain.cpp), when the loader has them.
  std::vector<const char*> iexts;
  {
    uint32_t ne = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &ne, nullptr);
    std::vector<VkExtensionProperties> ep(ne);
    vkEnumerateInstanceExtensionProperties(nullptr, &ne, ep.data());
    bool surf = false, win = false;
    for (auto& e : ep) {
      surf |= std::strcmp(e.extensionName, VK_KHR_SURFACE_EXTENSION_NAME) == 0;
      win |= std::strcmp(e.extensionName, "VK_KHR_win32_surface") == 0;
    }
    if (surf && win) iexts = {VK_KHR_SURFACE_EXTENSION_NAME, "VK_KHR_win32_surface"};
  }
  ici.enabledExtensionCount = uint32_t(iexts.size());
  ici.ppEnabledExtensionNames = iexts.data();
  const char* layers[] = {"VK_LAYER_KHRONOS_validation"};
  const char* val = std::getenv("WRC_VK_VALIDATION");
  if (val && *val == '1') {
    ici.enabledLayerCount = 1;
    ici.ppEnabledLayerNames = layers;
  }
  if (vkCreateInstance(&ici, nullptr, &v.inst) != VK_SUCCESS) {
    *err = "vkCreateInstance failed (Vulkan 1.3 driver?)";
    return false;
  }
  uint32_t n = 0;
  vkEnumeratePhysicalDevices(v.inst, &n, nullptr);
  std::vector<VkPhysicalDevice> devs(n);
  vkEnumeratePhysicalDevices(v.inst, &n, devs.data());
  for (auto d : devs) {
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(d, &p);
    if (p.apiVersion < VK_API_VERSION_1_3) continue;
    if (!v.phys || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) v.phys = d;
  }
  if (!v.phys) {
    *err = "no Vulkan 1.3 GPU";
    return false;
  }
  VkPhysicalDeviceProperties props;
  vkGetPhysicalDeviceProperties(v.phys, &props);
  vkGetPhysicalDeviceMemoryProperties(v.phys, &v.memprops);
  vkGetPhysicalDeviceQueueFamilyProperties(v.phys, &n, nullptr);
  std::vector<VkQueueFamilyProperties> qf(n);
  vkGetPhysicalDeviceQueueFamilyProperties(v.phys, &n, qf.data());
  for (uint32_t i = 0; i < n; ++i)
    if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
      v.qfam = i;
      break;
    }
  float prio = 1.0f;
  VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qci.queueFamilyIndex = v.qfam;
  qci.queueCount = 1;
  qci.pQueuePriorities = &prio;
  VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
  f13.dynamicRendering = VK_TRUE;
  f13.synchronization2 = VK_TRUE;
  f13.shaderDemoteToHelperInvocation = VK_TRUE;  // `discard` (alpha test) in SPIR-V 1.6
  VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  f12.pNext = &f13;
  f12.descriptorIndexing = VK_TRUE;
  f12.runtimeDescriptorArray = VK_TRUE;
  f12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
  f12.descriptorBindingPartiallyBound = VK_TRUE;
  f12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
  f12.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
  f12.scalarBlockLayout = VK_TRUE;
  VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  f2.pNext = &f12;
  v.prompts_on = prompts::on();
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.pNext = &f2;
  dci.queueCreateInfoCount = 1;
  dci.pQueueCreateInfos = &qci;
  std::vector<const char*> dexts;
  bool have_swapchain = false;
  if (!iexts.empty()) {
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(v.phys, nullptr, &ne, nullptr);
    std::vector<VkExtensionProperties> ep(ne);
    vkEnumerateDeviceExtensionProperties(v.phys, nullptr, &ne, ep.data());
    for (auto& e : ep) have_swapchain |= std::strcmp(e.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0;
  }
  if (have_swapchain) dexts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
  // Ray tracing (WRC_RT_AO=1): ray queries + acceleration structures, only when asked for.
  if (rt::requested() && rt::device_support(v.phys)) {
    v.rt_on = true;
    v.rt_share = rt::shadows_requested();
    v.rt_mat = rt::refl_requested();
    v.mat_on = v.rt_mat || mat::survey_on();
    if (v.mat_on) mat::load_tables();
    if (const char* e = std::getenv("WRC_RT_WORLD_PREV"))  // see the XFB copy: the first frame has no previous one
      for (uint32_t& n : v.world_prev_n) n = uint32_t(std::atoi(e));
    f12.bufferDeviceAddress = VK_TRUE;
    f2.features.independentBlend = VK_TRUE;  // the normals target is never blended
    rt::device_enable(dexts, &f13.pNext);
  }
  dci.enabledExtensionCount = uint32_t(dexts.size());
  dci.ppEnabledExtensionNames = dexts.data();
  if (vkCreateDevice(v.phys, &dci, nullptr, &v.dev) != VK_SUCCESS) {
    *err = "vkCreateDevice failed (needs dynamic rendering, descriptor indexing, scalar layout)";
    return false;
  }
  vkGetDeviceQueue(v.dev, v.qfam, 0, &v.queue);
  g_core = {v.inst, v.phys, v.dev, v.queue, v.qfam, v.memprops, have_swapchain};
  // WRC_RES_SCALE: internal resolution, n x the 640 x 528 EFB (1-8), or a display height the
  // picture (448 lines) should cover: 720p 2x, 1080p 3x, 1440p 4x, 4k / 2160p 5x.
  if (const char* e = std::getenv("WRC_RES_SCALE")) {
    std::string sv = e;
    for (auto& ch : sv) ch = char(std::tolower(uint8_t(ch)));
    uint32_t sc = 1;
    if (sv == "auto") {  // the primary monitor's height in real pixels (2160 -> 5x, 1440 -> 4x, 1080 -> 3x)
      DEVMODEW dm{};
      dm.dmSize = sizeof(dm);
      uint32_t h = EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) ? dm.dmPelsHeight : 1080;
      sc = (h + 447) / 448;
      log_write(LogLevel::Info, "renderer: WRC_RES_SCALE=auto: display %u lines -> %ux", h, std::clamp(sc, 1u, 8u));
    } else if (sv == "4k" || sv == "2160p" || sv == "2160") sc = 5;
    else if (sv.size() > 1 && sv.back() == 'p') sc = (uint32_t(std::atoi(sv.c_str())) + 447) / 448;
    else sc = uint32_t(std::atoi(sv.c_str()));
    v.scale = std::clamp(sc, 1u, 8u);
  }

  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pci.queueFamilyIndex = v.qfam;
  VKCHECK(vkCreateCommandPool(v.dev, &pci, nullptr, &v.pool));
  // WRC_SHADER_SPEC=1: pixel shaders specialised per material, made in the background (sync: at once).
  if (const char* e = std::getenv("WRC_SHADER_SPEC"); e && *e && *e != '0') {
    g_spec.mode = *e == 's' ? SpecPipes::kSync : SpecPipes::kAsync;
    if (g_spec.mode == SpecPipes::kAsync)
      for (int i = 0; i < 2; ++i) std::thread(spec_thread).detach();
  }
  // WRC_FRAME_DEFER=1 (Vk::defer): needs the completion thread and the plain GPU copy path.
  if (const char* e = std::getenv("WRC_FRAME_DEFER"); e && *e == '1') {
    const char* c = std::getenv("WRC_COMPLETION");
    const char* t = std::getenv("WRC_EFB_GPU_TEX");
    v.defer = !(c && *c == '0') && !(t && (*t == '0' || !std::strcmp(t, "check")));
    if (!v.defer) log_write(LogLevel::Warn, "renderer: WRC_FRAME_DEFER=1 ignored (it needs WRC_COMPLETION and WRC_EFB_GPU_TEX at their defaults)");
  }
  if (const char* e = std::getenv("WRC_XFB_HASH")) v.xfb_hash = *e == '1';
  const uint32_t halves = v.defer ? 2 : 1;  // rings and command buffers: one half per frame in flight
  VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = v.pool;
  cai.commandBufferCount = halves * Vk::kCmds;
  VKCHECK(vkAllocateCommandBuffers(v.dev, &cai, v.cmds));
  v.cmd = v.cmds[0];
  if (const char* e = std::getenv("WRC_EARLY_SUBMIT")) v.early = *e != '0';
  VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VKCHECK(vkCreateFence(v.dev, &fci, nullptr, &v.fence));
  {
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = 2 * halves * Vk::kCmds;
    VKCHECK(vkCreateQueryPool(v.dev, &qi, nullptr, &v.ts_pool));
    if (const char* e = std::getenv("WRC_GPU_PROFILE"); e && *e == '1') {
      qi.queryCount = GpuMarks::kMax;
      VKCHECK(vkCreateQueryPool(v.dev, &qi, nullptr, &g_marks.pool));
      g_marks.on = true;
    }
    VkPhysicalDeviceProperties pp;
    vkGetPhysicalDeviceProperties(v.phys, &pp);
    v.ts_period_ns = pp.limits.timestampPeriod;
  }

  if (const char* e = std::getenv("WRC_TEX_BUDGET"); e && *e) v.tex_budget = uint32_t(std::strtoul(e, nullptr, 10));
  if (const char* e = std::getenv("WRC_TEX_TABLE"); e && *e)
    v.desc_limit = std::clamp<uint32_t>(uint32_t(std::strtoul(e, nullptr, 10)), 1, kMaxTextures);

  // descriptors: XF ring, BP ring, bindless textures
  VkDescriptorSetLayoutBinding b[3]{};
  b[0] = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
  b[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
  // compute: ray-traced effects shade what rays hit from the same table (gpu/rt.cpp)
  b[2] = {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kMaxTextures, VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT,
          nullptr};
  VkDescriptorBindingFlags bf[3] = {0, 0,
                                    VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
                                        VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT};
  VkDescriptorSetLayoutBindingFlagsCreateInfo bfi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
  bfi.bindingCount = 3;
  bfi.pBindingFlags = bf;
  VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dli.pNext = &bfi;
  dli.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
  dli.bindingCount = 3;
  dli.pBindings = b;
  VKCHECK(vkCreateDescriptorSetLayout(v.dev, &dli, nullptr, &v.dsl));
  VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kMaxTextures}};
  VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dpi.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
  dpi.maxSets = 1;
  dpi.poolSizeCount = 2;
  dpi.pPoolSizes = ps;
  VKCHECK(vkCreateDescriptorPool(v.dev, &dpi, nullptr, &v.dpool));
  VkDescriptorSetAllocateInfo dsa{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  dsa.descriptorPool = v.dpool;
  dsa.descriptorSetCount = 1;
  dsa.pSetLayouts = &v.dsl;
  VKCHECK(vkAllocateDescriptorSets(v.dev, &dsa, &v.set));
  VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
  VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  pli.setLayoutCount = 1;
  pli.pSetLayouts = &v.dsl;
  pli.pushConstantRangeCount = 1;
  pli.pPushConstantRanges = &pcr;
  VKCHECK(vkCreatePipelineLayout(v.dev, &pli, nullptr, &v.layout));
  v.vs = shader(gx_uber_vert, sizeof gx_uber_vert);
  v.fs = shader(gx_uber_frag, sizeof gx_uber_frag);

  v.vtx = make_buffer(halves * kVertexRing, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, false, true);
  v.idx = make_buffer(halves * kIndexRing, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, false, true);
  v.xf = make_buffer(halves * kXfRing, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, true);
  v.bp = make_buffer(halves * kBpRing, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, true);
  v.upload = make_buffer(halves * kUploadRing, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
  // readback ring: every texture copy of a frame until the next resolve (16 MB = 11 full-EFB copies)
  v.readback = make_buffer(halves * (16u << 20), VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
  if (v.defer)  // each frame gets one half, of the usual size
    for (Buffer* r : {&v.vtx, &v.idx, &v.xf, &v.bp, &v.upload, &v.readback}) r->hi = r->size / 2;
  v.check = make_buffer(VkDeviceSize(kEfbW) * kEfbH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
  if (const char* e = std::getenv("WRC_EFB_GPU_TEX")) v.gpu_tex = std::strcmp(e, "check") == 0 ? 2 : (*e == '0' ? 0 : 1);
  {
    VkDescriptorSetLayoutBinding cb[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo cli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    cli.bindingCount = 2;
    cli.pBindings = cb;
    VKCHECK(vkCreateDescriptorSetLayout(v.dev, &cli, nullptr, &v.cdsl));
    VkDescriptorPoolSize cps[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3 * 4096}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4096}};
    VkDescriptorPoolCreateInfo cpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    cpi.maxSets = 3 * 4096;
    cpi.poolSizeCount = 2;
    cpi.pPoolSizes = cps;
    VKCHECK(vkCreateDescriptorPool(v.dev, &cpi, nullptr, &v.cpool));
    VkPushConstantRange cpr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
    VkPipelineLayoutCreateInfo cpl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    cpl.setLayoutCount = 1;
    cpl.pSetLayouts = &v.cdsl;
    cpl.pushConstantRangeCount = 1;
    cpl.pPushConstantRanges = &cpr;
    VKCHECK(vkCreatePipelineLayout(v.dev, &cpl, nullptr, &v.clayout));
    auto comp = [](const uint32_t* code, size_t bytes) {
      VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      ci.stage.module = shader(code, bytes);
      ci.stage.pName = "main";
      ci.layout = v.clayout;
      VkPipeline pl;
      VKCHECK(vkCreateComputePipelines(v.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &pl));
      return pl;
    };
    v.enc_pipe = comp(efb_encode_comp, sizeof efb_encode_comp);
    v.copy_hi_pipe = comp(efb_copy_hi_comp, sizeof efb_copy_hi_comp);
    {  // depth copies: sampled depth buffer -> encoded image
      VkDescriptorSetLayoutBinding zb[2] = {
          {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
          {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
      VkDescriptorSetLayoutCreateInfo zli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      zli.bindingCount = 2;
      zli.pBindings = zb;
      VKCHECK(vkCreateDescriptorSetLayout(v.dev, &zli, nullptr, &v.ezdsl));
      VkPipelineLayoutCreateInfo zpl = cpl;
      zpl.pSetLayouts = &v.ezdsl;
      VKCHECK(vkCreatePipelineLayout(v.dev, &zpl, nullptr, &v.ezlayout));
      VkDescriptorPoolSize zps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 256}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 256}};
      VkDescriptorPoolCreateInfo zpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
      zpi.maxSets = 256;
      zpi.poolSizeCount = 2;
      zpi.pPoolSizes = zps;
      VKCHECK(vkCreateDescriptorPool(v.dev, &zpi, nullptr, &v.ezpool));
      VkSamplerCreateInfo zs{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
      zs.magFilter = zs.minFilter = VK_FILTER_NEAREST;
      zs.addressModeU = zs.addressModeV = zs.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      VKCHECK(vkCreateSampler(v.dev, &zs, nullptr, &v.ezsampler));
      VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      ci.stage.module = shader(efb_encode_z_comp, sizeof efb_encode_z_comp);
      ci.stage.pName = "main";
      ci.layout = v.ezlayout;
      VKCHECK(vkCreateComputePipelines(v.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &v.encz_pipe));
      if (const char* e = std::getenv("WRC_DEPTH_GPU")) v.depth_gpu = *e != '0';
    }
    if (const char* e = std::getenv("WRC_RES_COPY_OPT")) v.hi_opt = *e != '0';
    VkDescriptorSetLayoutBinding tb[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo tli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    tli.bindingCount = 2;
    tli.pBindings = tb;
    VKCHECK(vkCreateDescriptorSetLayout(v.dev, &tli, nullptr, &v.tdsl));
    VkPipelineLayoutCreateInfo tpl = cpl;
    tpl.pSetLayouts = &v.tdsl;
    VKCHECK(vkCreatePipelineLayout(v.dev, &tpl, nullptr, &v.tlayout));
    {
      VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      ci.stage.module = shader(efb_tile_comp, sizeof efb_tile_comp);
      ci.stage.pName = "main";
      ci.layout = v.tlayout;
      VKCHECK(vkCreateComputePipelines(v.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &v.tile_pipe));
    }
    v.dec_pipe = comp(efb_decode_comp, sizeof efb_decode_comp);
  }
  VkDescriptorBufferInfo xi{v.xf.buf, 0, VK_WHOLE_SIZE}, bi{v.bp.buf, 0, VK_WHOLE_SIZE};
  VkWriteDescriptorSet wd[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
  wd[0].dstSet = wd[1].dstSet = v.set;
  wd[0].dstBinding = 0;
  wd[1].dstBinding = 1;
  wd[0].descriptorCount = wd[1].descriptorCount = 1;
  wd[0].descriptorType = wd[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  wd[0].pBufferInfo = &xi;
  wd[1].pBufferInfo = &bi;
  vkUpdateDescriptorSets(v.dev, 2, wd, 0, nullptr);

  v.efb_color = make_image(kEfbW * v.scale, kEfbH * v.scale, 1, VK_FORMAT_R8G8B8A8_UNORM,
                           VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                               VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                           VK_IMAGE_ASPECT_COLOR_BIT);
  v.efb_depth = make_image(kEfbW * v.scale, kEfbH * v.scale, 1, VK_FORMAT_D32_SFLOAT,
                           VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                               VK_IMAGE_USAGE_SAMPLED_BIT,
                           VK_IMAGE_ASPECT_DEPTH_BIT);
  v.efb_src = &v.efb_color;
  begin_cmd();
  if (v.scale > 1) {
    v.efb_native = make_general_image(kEfbW, kEfbH, VK_FORMAT_R8G8B8A8_UNORM,
                                      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    v.depth_native = make_general_image(kEfbW, kEfbH, VK_FORMAT_R32_SFLOAT,
                                        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    v.efb_src = &v.efb_native;
    v.down_set = alloc_compute_set();
    set_storage_pair(v.down_set, v.efb_color.view, v.efb_native.view);
    VkSamplerCreateInfo zs{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    zs.magFilter = zs.minFilter = VK_FILTER_NEAREST;
    zs.addressModeU = zs.addressModeV = zs.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VKCHECK(vkCreateSampler(v.dev, &zs, nullptr, &v.zsampler));
    VkDescriptorSetLayoutBinding zb[2] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo zli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    zli.bindingCount = 2;
    zli.pBindings = zb;
    VKCHECK(vkCreateDescriptorSetLayout(v.dev, &zli, nullptr, &v.zdsl));
    VkPushConstantRange zpr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
    VkPipelineLayoutCreateInfo zpl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    zpl.setLayoutCount = 1;
    zpl.pSetLayouts = &v.zdsl;
    zpl.pushConstantRangeCount = 1;
    zpl.pPushConstantRanges = &zpr;
    VKCHECK(vkCreatePipelineLayout(v.dev, &zpl, nullptr, &v.zlayout));
    VkDescriptorPoolSize zps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2}};
    VkDescriptorPoolCreateInfo zpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    zpi.maxSets = 2;
    zpi.poolSizeCount = 2;
    zpi.pPoolSizes = zps;
    VkDescriptorPool zpool;
    VKCHECK(vkCreateDescriptorPool(v.dev, &zpi, nullptr, &zpool));
    VkDescriptorSetAllocateInfo za{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    za.descriptorPool = zpool;
    za.descriptorSetCount = 1;
    za.pSetLayouts = &v.zdsl;
    VKCHECK(vkAllocateDescriptorSets(v.dev, &za, &v.downz_set));
    VkDescriptorImageInfo zi[2] = {{v.zsampler, v.efb_depth.view, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL},
                                   {VK_NULL_HANDLE, v.depth_native.view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet zw[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
    for (int i = 0; i < 2; ++i) {
      zw[i].dstSet = v.downz_set;
      zw[i].dstBinding = uint32_t(i);
      zw[i].descriptorCount = 1;
      zw[i].descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      zw[i].pImageInfo = &zi[i];
    }
    vkUpdateDescriptorSets(v.dev, 2, zw, 0, nullptr);
    // the same layout for the linear colour downsample: scaled EFB colour (GENERAL) -> efb_native
    VkSamplerCreateInfo ls = zs;
    ls.magFilter = ls.minFilter = VK_FILTER_LINEAR;
    VKCHECK(vkCreateSampler(v.dev, &ls, nullptr, &v.lin_sampler));
    VKCHECK(vkAllocateDescriptorSets(v.dev, &za, &v.down_lin_set));
    zi[0] = {v.lin_sampler, v.efb_color.view, VK_IMAGE_LAYOUT_GENERAL};
    zi[1] = {VK_NULL_HANDLE, v.efb_native.view, VK_IMAGE_LAYOUT_GENERAL};
    zw[0].dstSet = zw[1].dstSet = v.down_lin_set;
    vkUpdateDescriptorSets(v.dev, 2, zw, 0, nullptr);
    if (const char* e = std::getenv("WRC_RES_DOWN")) v.down_lin = std::strcmp(e, "exact") != 0;
    auto compz = [](const uint32_t* code, size_t bytes, VkPipelineLayout layout) {
      VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      ci.stage.module = shader(code, bytes);
      ci.stage.pName = "main";
      ci.layout = layout;
      VkPipeline pl;
      VKCHECK(vkCreateComputePipelines(v.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &pl));
      return pl;
    };
    v.down_pipe = compz(efb_down_comp, sizeof efb_down_comp, v.clayout);
    v.downz_pipe = compz(efb_down_z_comp, sizeof efb_down_z_comp, v.zlayout);
    v.down_lin_pipe = compz(efb_down_lin_comp, sizeof efb_down_lin_comp, v.zlayout);
  }
  if (const char* e = std::getenv("WRC_SHOT_HIRES")) v.shot_every = std::strtoull(e, nullptr, 10);
  if (v.rt_on) {
    v.vs_g = shader(gx_uber_g_vert, sizeof gx_uber_g_vert);
    v.fs_g = v.rt_mat ? shader(gx_uber_m_frag, sizeof gx_uber_m_frag) : shader(gx_uber_g_frag, sizeof gx_uber_g_frag);
    rt::init({v.phys, v.dev, v.scale, kEfbW, kEfbH, v.efb_color.img, v.efb_depth.img, v.efb_color.view, v.efb_depth.view, v.dsl,
              v.set},
             v.cmd);
  }
  barrier(v.efb_color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
          VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
          VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
  barrier(v.efb_depth.img, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
          VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT,
          VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
  flush();

  gx::Hooks& h = gx::hooks();
  v.prev_efb_copy = h.efb_copy;
  h.efb_copy = &on_efb_copy;
  h.draw = &on_draw;
  // The CPU may read copies after a draw-done or token interrupt: write pending copies first.
  static void (*prev_dd)() = nullptr;
  prev_dd = h.draw_done;
  g_prev_tok = h.token;
  if (const char* e = std::getenv("WRC_COMPLETION")) v.completion = *e != '0';
  if (!v.gpu_tex) v.completion = false;  // the old copy path waits per copy anyway
  if (v.defer)
    log_write(LogLevel::Info, "renderer: frames in flight (WRC_FRAME_DEFER=1): no GPU wait at the XFB copy, the frame-end draw done is answered at once");
  if (v.completion) {
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    for (int i = 0; i < (v.defer ? 64 : 32); ++i) {
      VkFence f;
      VKCHECK(vkCreateFence(v.dev, &fi, nullptr, &f));
      v.free_fences.push_back(f);
    }
    std::thread(completion_thread).detach();
  }
  h.draw_done = [] {
    // Vk::defer: the draw done that ends the frame (the game sends it right after the XFB copy and
    // sleeps until it is answered; nothing was recorded since the hand-over and no token is
    // queued behind the frame) is answered now, while the GPU still works on the frame's last
    // part. Its trailing texture copies and the XFB reach guest memory a few ms later; a later
    // draw done, and a later token with copies of its own, still wait for them.
    // The frame's own tokens are answered first, in order: the engine numbers its tokens from 0 in
    // every frame and compares them by value (its dynamic-geometry allocator, 0x800F191C /
    // 0x80112D6C), so a token of this frame arriving after the game has started the next one
    // releases memory still in use and then hangs the allocator (run defer-on1).
    if (v.inflight && !v.recording && v.cmd_i == 0 && v.pending.empty() && v.batches.back() == v.inflight) {
      if (v.batches.size() > 1) {
        Batch* last_token = v.batches[v.batches.size() - 2];
        if (!last_token->done.load(std::memory_order_acquire)) {
          Scoped timer(kFlush);
          LARGE_INTEGER t0, t1;
          QueryPerformanceCounter(&t0);
          {
            std::unique_lock<std::mutex> lk(g_cq_mu);
            g_cq_idle.wait(lk, [last_token] { return last_token->done.load(std::memory_order_acquire); });
          }
          QueryPerformanceCounter(&t1);
          v.token_wait_ms += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(g_qpf.QuadPart);
        }
      }
      ++v.n_early_done;
      if (prev_dd) prev_dd();
      return;
    }
    drain_completions();  // earlier tokens are delivered first
    resolve_all(kWaitSync);
    if (prev_dd) prev_dd();
  };
  g_probe_on = std::getenv("WRC_WAIT_PROBE") != nullptr;
  h.token = [](uint16_t t, bool irq) {
    if (defer_token(t, irq)) return;
    drain_completions();
    g_sync_token = true;
    resolve_all(kWaitSync);
    g_sync_token = false;
    if (g_prev_tok) g_prev_tok(t, irq);
  };
  h.xf_changed = [] { v.xf_dirty = true; };
  if (v.gpu_tex != 1)
    log_write(LogLevel::Info, "renderer: EFB copies to textures %s (WRC_EFB_GPU_TEX)",
              v.gpu_tex ? "on the GPU, checked against the CPU path" : "through guest memory, one GPU wait each");
  log_write(LogLevel::Info, "renderer: Vulkan on %s (API %u.%u.%u), EFB %ux%u, internal resolution %ux (%ux%u)%s",
            props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
            VK_API_VERSION_PATCH(props.apiVersion), kEfbW, kEfbH, v.scale, kEfbW * v.scale, kEfbH * v.scale,
            have_swapchain ? "" : ", no swapchain support");
  return true;
}

void renderer_shutdown() {
  if (!v.dev) return;
  mat::survey_write();
  resolve_all(kWaitSync);
  flush();
  if (v.defer) drain_completions();  // a frame in flight with nothing recorded after it
  gpu_marks_print();
  vkDeviceWaitIdle(v.dev);
}

// Any thread: returns once every frame handed over so far (WRC_FRAME_DEFER) is in guest memory.
// For readers of the guest-memory XFB (VI scanout to screenshots / the GDI window).
void renderer_xfb_settle() {
  const uint64_t want = g_frames_handed.load(std::memory_order_acquire);
  if (g_frames_written.load(std::memory_order_acquire) >= want) return;
  std::unique_lock<std::mutex> lk(g_cq_mu);
  g_cq_idle.wait(lk, [want] { return g_frames_written.load(std::memory_order_acquire) >= want; });
}

}  // namespace wrc::gpu
