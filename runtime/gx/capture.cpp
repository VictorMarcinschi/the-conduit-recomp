// GX frame capture writer (format in capture.h).
#include "gx/capture.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <set>
#include <string>
#include <unordered_set>

#include "core/log.h"
#include "gx/gx.h"
#include "hw/vi.h"

namespace wrc::gx {
namespace {
std::set<uint64_t> g_want;  // XFB copy numbers to capture
FILE* g_file = nullptr;
uint64_t g_frame = 0;       // XFB copy number being captured
uint64_t g_cmds = 0, g_mems = 0, g_mem_bytes = 0, g_start_draws = 0, g_start_verts = 0, g_start_dls = 0;
std::unordered_set<uint64_t> g_seen;  // hash ^ size of memory blocks already stored
uint64_t g_last_xfb = 0;
std::atomic<int> g_request{0};  // frames requested from other threads

void put(const void* p, size_t n) { std::fwrite(p, 1, n, g_file); }
template <class T> void put(T v) { put(&v, sizeof v); }

void begin(uint64_t n) {
  std::filesystem::path dir = std::filesystem::path(run_dir()) / "captures";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  char name[64];
  std::snprintf(name, sizeof name, "frame_%06llu.gxcap", (unsigned long long)n);
  std::string path = (dir / name).string();
  g_file = std::fopen(path.c_str(), "wb");
  if (!g_file) {
    log_write(LogLevel::Error, "capture: cannot write %s", path.c_str());
    return;
  }
  g_frame = n;
  g_cmds = g_mems = g_mem_bytes = 0;
  g_seen.clear();
  put("WGXC", 4);
  put<uint32_t>(kCaptureVersion);
  put<uint64_t>(n);
  put<uint64_t>(hw::vi_frames());
  put<uint8_t>(kRecState);
  put(&state(), sizeof(GxState));
  put(tmem(), kTmemSize);
  const GxStats& st = stats();
  g_start_draws = st.draws;
  g_start_verts = st.vertices;
  g_start_dls = st.display_lists;
}

void end() {
  const GxStats& st = stats();
  put<uint8_t>(kRecEnd);
  put(&state(), sizeof(GxState));
  put<uint64_t>(st.draws - g_start_draws);
  put<uint64_t>(st.vertices - g_start_verts);
  put<uint64_t>(st.display_lists - g_start_dls);
  long size = std::ftell(g_file);
  std::fclose(g_file);
  g_file = nullptr;
  log_write(LogLevel::Info,
            "capture: frame %llu written (%llu commands, %llu draws, %llu memory blocks / %.1f KB, file %.1f KB)",
            (unsigned long long)g_frame, (unsigned long long)g_cmds, (unsigned long long)(st.draws - g_start_draws),
            (unsigned long long)g_mems, g_mem_bytes / 1024.0, size / 1024.0);
}

void on_mem(uint32_t phys, uint32_t size) {
  if (!g_file) return;
  if (phys + uint64_t(size) > 0x14000000 || (phys >= 0x01800000 && phys < 0x10000000)) {
    log_once(0x6F700000ull ^ phys, LogLevel::Warn, "capture: read outside MEM1 / MEM2 (0x%08X + 0x%X) not stored",
             phys, size);
    return;
  }
  const uint8_t* p = hooks().mem(phys);
  uint64_t h = capture_hash(p, size);
  bool fresh = g_seen.insert(h ^ (uint64_t(size) << 40)).second;
  put<uint8_t>(kRecMem);
  put<uint32_t>(phys);
  put<uint32_t>(size);
  put<uint64_t>(h);
  put<uint8_t>(fresh ? 1 : 0);
  if (fresh) {
    put(p, size);
    g_mem_bytes += size;
  }
  ++g_mems;
}

void on_command(const uint8_t* a, uint32_t na, const uint8_t* b, uint32_t nb) {
  uint64_t xfb = stats().xfb_copies;
  if (g_file) {
    put<uint8_t>(kRecCmd);
    put<uint32_t>(na + nb);
    put(a, na);
    if (nb) put(b, nb);
    ++g_cmds;
    if (xfb >= g_frame) end();
  }
  if (int r = g_request.exchange(0)) {
    // A capture starts at the first command after copy N-1, so the first frame still reachable
    // from here (copy xfb is in progress) is xfb + 2. (xfb + 1 was never started: F12 captures
    // were requested but not written, live run livebodies1.)
    for (int k = 1; k <= r; ++k) g_want.insert(xfb + 1 + uint64_t(k));
    log_write(LogLevel::Info, "capture: %d frame(s) requested at XFB copy %llu", r, (unsigned long long)xfb);
  }
  // Start right after copy N-1 (the state now is the state before the next command).
  if (!g_file && (xfb != g_last_xfb || xfb == 0) && g_want.count(xfb + 1)) {
    g_want.erase(xfb + 1);
    begin(xfb + 1);
  }
  g_last_xfb = xfb;
}
}  // namespace

uint64_t capture_hash(const uint8_t* p, uint32_t n) {
  uint64_t h = 0xCBF29CE484222325ull;
  for (uint32_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
  return h;
}

void capture_request_next(int count) { g_request += count; }

void capture_init() {
  // Hooks always installed: on-demand captures (F12, dark-frame trigger); idle cost is one check per command.
  hooks().command = &on_command;
  hooks().mem_read = &on_mem;
  const char* e = std::getenv("WRC_CAPTURE");
  if (!e) return;
  uint64_t count = 1;
  if (const char* c = std::getenv("WRC_CAPTURE_COUNT")) count = std::strtoull(c, nullptr, 10);
  for (const char* p = e; *p;) {
    char* endp;
    uint64_t v = std::strtoull(p, &endp, 10);
    if (endp == p) break;
    for (uint64_t k = 0; k < count; ++k) g_want.insert(v + k);
    p = *endp ? endp + 1 : endp;
  }
  if (g_want.empty()) return;
  log_write(LogLevel::Info, "capture: %zu frame(s) requested, first at XFB copy %llu", g_want.size(),
            (unsigned long long)*g_want.begin());
}

}  // namespace wrc::gx
