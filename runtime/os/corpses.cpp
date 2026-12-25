// Dead enemies stay in the level (WRC_KEEP_BODIES=1; docs/STRATS_RCJP8P.md).
//
// The game's AI script (Hybrid_Soldier, Hybrid_Suit, ...: one shared death path, found with
// WRC_NATIVE_TRACE in runs aimbring / aimbring2) plays the death animation, clears the strat's
// AI class bits (+ 0x264: 0x10, the bit ass_FirstStratRangeF / the "no AIs left" regions search
// for, and 0x400), ~3 s later turns its collision off, ~1 s later starts decomposing:
//   ass_MaterialChange(skin -> "death_decompose" / "death_decomposeB", "MIBDessicator"), glow alpha 0,
//   ass_RestartTextureAnimation, ass_SpawnAfter(Basic_Death_Dust_* particles),
//   ass_SoundPlayTrigger("decay"), a shadow fade (ass_SetShadowColor every frame),
// and ~3 s after that ass_Remove (strat flags + 0x260 |= 5; the strat is freed ~2 s later). If
// the strat is still there, the script runs the decompose step again every ~4.2 s.
// With the switch on, the decompose call marks the strat as a kept body and is skipped, and so
// are those five natives for a kept body; the glow change stays (the eyes go dark). A kept body
// is a dead strat: no AI class bit, no collision, it keeps its last animation pose.
//
// Strats come from a fixed pool (free list at manager + 0x3194, popped by FUN_800DD0C0 without
// an empty check: running out crashes). Kept bodies hold pool slots, so whenever the free list
// gets short (below a quarter of the pool, at least 64) the oldest kept body is released with
// what ass_Remove does. Level loads free every strat, kept bodies included.
// The strat heaps get short much sooner: keep_heap_reserve below does the same for them.
//
#include "os/corpses.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <initializer_list>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <map>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core/log.h"
#include "cpu/guest.h"
#include "input/input.h"
#include "os/guest_call.h"

namespace wrc::os {
namespace {
constexpr uint32_t kStratManager = 0x8074F6B4, kListHead = 0x318C, kNext = 0x268, kFlags = 0x260, kPos = 0x230,
                   kType = 0x27C;
bool mem1(uint32_t ea) { return ea >= 0x80000000u && ea < 0x81800000u - 0x400u; }
bool guest_ptr(uint32_t ea) { return mem1(ea) || (ea >= 0x90000000u && ea < 0x94000000u - 0x400u); }
uint32_t be32(uint32_t ea) {
  uint32_t v;
  std::memcpy(&v, host(ea), 4);
  return bswap32(v);
}
float bef(uint32_t ea) {
  uint32_t v = be32(ea);
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}
std::string type_name(uint32_t strat) {
  const uint32_t t = be32(strat + kType);
  if (!guest_ptr(t)) return "?";
  const uint32_t n = be32(t + 4);
  if (!guest_ptr(n)) return "?";
  const char* s = reinterpret_cast<const char*>(host(n));
  size_t k = 0;
  while (k < 48 && s[k] >= 0x20 && s[k] < 0x7F) ++k;
  return std::string(s, k);
}

std::string g_tp_type;
std::string g_goto_type;  // WRC_DEV_GOTO
int g_goto_index = 0;
double g_goto_at = 1e30, g_goto_step = 0;
std::vector<std::array<float, 3>> g_path;  // WRC_DEV_PATH
size_t g_path_next = 0;
double g_path_at = 0;
constexpr uint32_t kVars = 0x28C, kTypeRec = 0x27C;  // script variables, type record (0x800D8D80)
bool g_diff_vars = false;  // WRC_STRAT_DIFF=vars:<type>: its script variables instead of the strat
double g_tp_at = 0;
int g_tp_left = 0, g_tp_done = 0;
uint8_t g_tp_saved[12];
double g_tp_back = 0, g_tp_bring = 0;
int g_aim_conv = -1;
std::string g_aim_type = "Hybrid_";
double g_aim_log = 0;
// Dev: WRC_STRAT_DIFF=<type> (with the census): for dead strats of that type (class without 0x10),
// logs every word of the first 0x800 bytes that changes between census ticks (what the death
// script writes without natives).
std::string g_diff_type;
std::unordered_map<uint32_t, std::vector<uint32_t>> g_diff_snap;

struct Seen {
  std::string type;
  double born;
  uint32_t flags, cls;  // + 0x260, + 0x264 (class flags ass_FirstStratF / RangeF filter on)
};

void census_thread() {
  using clock = std::chrono::steady_clock;
  const auto t0 = clock::now();
  std::unordered_map<uint32_t, Seen> live;
  std::map<std::string, int> last_counts;
  double last_summary = 0;
  for (;;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(g_aim_conv >= 0 ? 100 : 500));
    const double now = std::chrono::duration<double>(clock::now() - t0).count();
    const uint32_t mgr = be32(kStratManager);
    if (!guest_ptr(mgr)) continue;
    std::unordered_map<uint32_t, Seen> cur;
    std::map<std::string, int> counts;
    uint32_t s = be32(mgr + kListHead);
    float px = 0, py = 0, pz = 0;
    uint32_t player = 0, target = 0;
    for (int n = 0; guest_ptr(s) && n < 4000; ++n, s = be32(s + kNext)) {
      Seen e{type_name(s), now, be32(s + kFlags), be32(s + kFlags + 4)};
      if (e.type == "Player") px = bef(s + kPos), py = bef(s + kPos + 4), pz = bef(s + kPos + 8), player = s;
      if (!target && !g_tp_type.empty() && e.type == g_tp_type) target = s;
      ++counts[e.type];
      cur[s] = e;
    }
    // Dev: WRC_DEV_GOTO=<type>:<index>:<seconds>[:<step>]: puts the player once at the index-th strat of that
    // type and leaves him there (starts a fight further on in a level); with a step, at the next one every
    // <step> seconds.
    if (player && now >= g_goto_at) {
      int k = g_goto_index;
      for (uint32_t u = be32(mgr + kListHead); guest_ptr(u); u = be32(u + kNext)) {
        if (type_name(u) != g_goto_type || k--) continue;
        std::memcpy(host(player + kPos), host(u + kPos), 12);
        const uint32_t up = bswap32(std::bit_cast<uint32_t>(bef(u + kPos + 4) + 1.0f));  // not into the floor
        std::memcpy(host(player + kPos + 4), &up, 4);
        log_write(LogLevel::Info, "census: player put at %s %d (%.0f %.0f %.0f)", g_goto_type.c_str(), g_goto_index,
                  bef(u + kPos), bef(u + kPos + 4), bef(u + kPos + 8));
        break;
      }
      ++g_goto_index;
      g_goto_at = g_goto_step > 0 ? now + g_goto_step : 1e30;
    }
    // Dev: WRC_DEV_PATH=<seconds>:x,y,z;x,y,z;...: from that time on, moves the player along these
    // points at 10 units per second, so that the regions on the way trigger as for a walking player.
    if (player && g_path_next < g_path.size() && now >= g_path_at) {
      const auto& t = g_path[g_path_next];
      const float dx = t[0] - px, dy = t[1] - py, dz = t[2] - pz, d = std::sqrt(dx * dx + dy * dy + dz * dz);
      const float k = d > 1 ? 1 / d : 1;  // 1 unit per 0.1 s tick
      const float to[3] = {px + dx * k, py + dy * k, pz + dz * k};
      for (int i = 0; i < 3; ++i) {
        const uint32_t v = bswap32(std::bit_cast<uint32_t>(to[i]));
        std::memcpy(host(player + kPos + 4 * uint32_t(i)), &v, 4);
      }
      if (d <= 1.5f) {
        ++g_path_next;
        log_write(LogLevel::Info, "census: path point %zu reached (%.0f %.0f %.0f)", g_path_next, t[0], t[1], t[2]);
      }
    }
    // Dev: WRC_DEV_TELEPORT=<type>:<seconds>[:<count>]: from that time on, every 20 s, puts the
    // player at the next strat of that type (to trigger enemy spawns in headless runs).
    if (player && g_tp_back > 0 && now >= g_tp_back) {
      std::memcpy(host(player + kPos), g_tp_saved, 12);
      g_tp_back = 0;
      g_tp_bring = now + 1.0;
      log_write(LogLevel::Info, "census: teleport player back");
    }
    // ... and 1 s later the enemies it spawned (aim type) are put 10 units in front of the player.
    if (player && g_tp_bring > 0 && now >= g_tp_bring) {
      g_tp_bring = 0;
      const double yaw = bef(player + 0x244) * 6.283185307179586 / 4096.0;
      const float fx = float(std::sin(yaw)), fz = float(std::cos(yaw));
      int k = 0;
      for (auto& [a, e] : cur) {
        if (e.type.find(g_aim_type) == std::string::npos || e.type.find("Spawner") != std::string::npos ||
            (e.flags & 4) || !(e.cls & 0x10))  // live AI only
          continue;
        const float side = float((k % 2 ? 1 : -1) * ((k + 1) / 2) * 3);
        const float p[3] = {px + fx * 10 - fz * side, py + 1, pz + fz * 10 + fx * side};
        for (int i = 0; i < 3; ++i) {
          uint32_t v;
          std::memcpy(&v, &p[i], 4);
          v = bswap32(v);
          std::memcpy(host(a + kPos + 4 * uint32_t(i)), &v, 4);
        }
        log_write(LogLevel::Info, "census: brought %s 0x%08X to %.1f %.1f %.1f", e.type.c_str(), a, p[0], p[1], p[2]);
        ++k;
      }
    }
    if (player && target && now >= g_tp_at && g_tp_left > 0) {
      uint32_t t = target;
      for (int k = 0; k < g_tp_done; ++k) {  // the k-th strat of the type
        uint32_t u = be32(t + kNext);
        while (guest_ptr(u) && type_name(u) != g_tp_type) u = be32(u + kNext);
        if (!guest_ptr(u)) break;
        t = u;
      }
      std::memcpy(g_tp_saved, host(player + kPos), 12);
      g_tp_back = now + 0.3;  // spawners float or sit under the floor: back to where the player stood
      std::memcpy(host(player + kPos), host(t + kPos), 12);
      log_write(LogLevel::Info, "census: teleport player 0x%08X to %s 0x%08X (%.0f %.0f %.0f)", player, g_tp_type.c_str(),
                t, bef(t + kPos), bef(t + kPos + 4), bef(t + kPos + 8));
      ++g_tp_done;
      --g_tp_left;
      g_tp_at = now + 20;
    }
    for (auto& [a, e] : cur) {
      auto it = live.find(a);
      if (it != live.end() && it->second.type == e.type) {
        e.born = it->second.born;
        // (bit 31 of + 0x260 blinks every frame on characters: ignored)
        if (((it->second.flags ^ e.flags) & 0x7FFFFFFFu) && counts[e.type] < 60)
          log_write(LogLevel::Info, "census: %s 0x%08X flags %08X -> %08X (age %.1f s)", e.type.c_str(), a,
                    it->second.flags, e.flags, now - e.born);
        if (it->second.cls != e.cls && counts[e.type] < 60)
          log_write(LogLevel::Info, "census: %s 0x%08X class %08X -> %08X (age %.1f s)", e.type.c_str(), a,
                    it->second.cls, e.cls, now - e.born);
      } else if (counts[e.type] < 60 && now > 1) {
        const float dx = bef(a + kPos) - px, dy = bef(a + kPos + 4) - py, dz = bef(a + kPos + 8) - pz;
        log_write(LogLevel::Info, "census: + %s 0x%08X flags %08X class %08X dist %.0f at %.0f %.0f %.0f", e.type.c_str(), a,
                  e.flags, e.cls, std::sqrt(dx * dx + dy * dy + dz * dz), px + dx, py + dy, pz + dz);
      }
    }
    for (auto& [a, e] : live)
      if (!cur.count(a) && now - e.born > 3.0)
        log_write(LogLevel::Info, "census: - %s 0x%08X after %.1f s (last flags %08X)", e.type.c_str(), a,
                  now - e.born, e.flags);
    // Dev: WRC_DEV_AIM=<0..3>: the player's body yaw is turned to the nearest live strat whose
    // type contains WRC_DEV_AIM_TYPE (default "Hybrid_", spawners skipped); the digit picks the
    // angle convention while it is being calibrated. Also logs the player's yaw and position.
    if (player && g_aim_conv >= 0) {
      float best = 1e30f;
      uint32_t tgt = 0;
      for (auto& [a, e] : cur) {
        if (e.type.find(g_aim_type) == std::string::npos || e.type.find("Spawner") != std::string::npos ||
            (e.flags & 4) || !(e.cls & 0x10))  // live AI only
          continue;
        const float dx = bef(a + kPos) - px, dz = bef(a + kPos + 8) - pz, d = dx * dx + dz * dz;
        if (d < best) best = d, tgt = a;
      }
      const double kTurn = 4096.0 / 6.283185307179586;
      if (tgt) {
        const float dx = bef(tgt + kPos) - px, dz = bef(tgt + kPos + 8) - pz;
        double ang = 0;
        const int conv = g_aim_conv == 9 ? int(now / 10) % 4 : g_aim_conv;  // 9: cycle every 10 s (calibration)
        switch (conv) {
          case 0: ang = std::atan2(dx, dz); break;
          case 1: ang = std::atan2(-dx, dz); break;
          case 2: ang = std::atan2(dx, -dz); break;
          default: ang = std::atan2(-dx, -dz); break;
        }
        double y = std::fmod(ang * kTurn + 8192.0, 4096.0);
        input::input_set_yaw_override(float(y));
      } else {
        input::input_set_yaw_override(std::nanf(""));
      }
      if (now - g_aim_log > 1.0) {
        g_aim_log = now;
        log_write(LogLevel::Info, "census: aim conv %d player yaw %.0f pos %.1f %.1f %.1f target %s 0x%08X dist %.0f",
                  g_aim_conv == 9 ? int(now / 10) % 4 : g_aim_conv, bef(player + 0x244), px, py, pz, tgt ? type_name(tgt).c_str() : "-", tgt, std::sqrt(best));
      }
    }
    if (!g_diff_type.empty())
      for (auto& [a, e] : cur) {
        if (e.type != g_diff_type || ((e.cls & 0x10) && e.type != "Player")) continue;
        const uint32_t base = g_diff_vars ? be32(a + kVars) : a, words = g_diff_vars ? be32(a + kTypeRec) : 0;
        if (g_diff_vars && (!guest_ptr(base) || !guest_ptr(words))) continue;
        const uint32_t nw = g_diff_vars ? be32(words + 0x14) >> 16 : 0x200;  // the script's variable count
        std::vector<uint32_t> now_w(nw);
        for (uint32_t i = 0; i < nw; ++i) now_w[i] = be32(base + 4 * i);
        auto it = g_diff_snap.find(a);
        if (it != g_diff_snap.end() && it->second.size() == nw) {
          std::string line;
          int n = 0;
          for (uint32_t i = 0; i < nw; ++i)
            if (now_w[i] != it->second[i] && (g_diff_vars || i * 4 != 0x260) && ++n <= (g_diff_vars ? 200 : 24)) {
              char b[48];
              std::snprintf(b, sizeof b, " +%03X %08X->%08X", i * 4, it->second[i], now_w[i]);
              line += b;
            }
          if (n) log_write(LogLevel::Info, "census: diff %s 0x%08X (%d words):%s", e.type.c_str(), a, n, line.c_str());
        }
        g_diff_snap[a] = std::move(now_w);
      }
    live.swap(cur);
    if (now - last_summary > 15 && counts != last_counts) {
      std::string line;
      for (auto& [t, k] : counts) line += t + " x" + std::to_string(k) + ", ";
      log_write(LogLevel::Info, "census: %zu strats: %s", live.size(), line.c_str());
      last_counts = counts;
      last_summary = now;
    }
  }
}

// ---- Kept bodies (guest thread: natives run on the game's fibers, one host thread) ----------
constexpr uint32_t kHandle = 0x274, kFreeList = 0x3194;
// Native table entries (name, function) and the first code words of each hooked native (ground
// rule 3: not this build of the game -> the feature stays off).
struct Hook {
  uint32_t entry, fn;
  const char* name;
  std::initializer_list<uint32_t> code;
  GuestFn orig = nullptr;
};
Hook g_hooks[] = {
    {0x8055F860, 0x8000CE14, "ass_MaterialChange", {0x9421FFA0, 0x7C0802A6, 0x90010064, 0x39610060, 0x48163BA5, 0x7C7F1B78, 0x7C9E2378}},
    {0x8055E3D0, 0x80070C0C, "ass_Remove", {0x80030260, 0x60000005, 0x90030260, 0x4E800020}},
    {0x8055DC70, 0x80070EBC, "ass_SpawnAfter", {0x9421FFE0, 0x7C0802A6, 0x7C6A1B78, 0x38C40008}},
    {0x8055E9E8, 0x8007A4D4, "ass_RestartTextureAnimation", {0x3C808062, 0x3884F800, 0xC0045260, 0xFC000050, 0xD0030660, 0x4E800020}},
    {0x8055FD98, 0x8009D47C, "ass_SoundPlayTrigger", {}},
    {0x8055F4A0, 0x800FA9E8, "ass_SetShadowColor", {}},
};
enum { kMaterialChange, kRemove, kSpawnAfter, kRestartTex, kSoundTrigger, kShadowColor };

// The death script also fades the strat's alpha (+ 0x1BC / + 0x1C0, floats, what ass_EnableAutoFade
// sets) from 1 to ~0 in the half second before its ass_Remove, written by the VM itself (no native;
// found by a memory diff, run suitdiff). A kept body gets the alpha it had when it was kept back
// whenever its death loop calls a hooked native (ass_SetShadowColor runs every frame of the fade),
// or it blinks out for ~2 s of every ~4 s retry (live run livebodies2).
constexpr uint32_t kAlpha = 0x1BC, kAlpha2 = 0x1C0;
// The script writes it through the VM's set-property function FUN_8009E0AC (property 33, its jump
// table case at 0x8009E268 stores the clamped value to both fields), called directly from the
// interpreter; the recompiler wraps it (hle.txt "wrap") so kept bodies can refuse the write.
constexpr uint32_t kSetProperty = 0x8009E0AC, kSetPropertyTable = 0x8055AEE8, kPropAlpha = 33, kAlphaCase = 0x8009E268;
bool g_alpha_guard = false;
struct Body {
  uint32_t strat, handle, alpha, alpha2;
};
std::deque<Body> g_bodies;  // oldest first
uint64_t g_kept = 0, g_released = 0;
uint32_t g_pool = 0;  // strats in the pool (live + free), measured at the first kept body

int chain_length(CPU& c, uint32_t first) {
  int n = 0;
  for (uint32_t s = first; guest_ptr(s) && n < 8192; s = rd32(c, s + kNext)) ++n;
  return n;
}
// A body still kept: same strat (handle unchanged since it died), not removed by anyone else.
bool still_kept(CPU& c, const Body& b) {
  return rd32(c, b.strat + kHandle) == b.handle && !(rd32(c, b.strat + kFlags) & 4);
}
bool is_kept(CPU& c, uint32_t strat) {
  for (auto it = g_bodies.begin(); it != g_bodies.end(); ++it)
    if (it->strat == strat) {
      if (still_kept(c, *it)) {
        wr32(c, strat + kAlpha, it->alpha);  // undo the death script's fade
        wr32(c, strat + kAlpha2, it->alpha2);
        return true;
      }
      g_bodies.erase(it);  // the slot was freed (level load) and reused
      return false;
    }
  return false;
}
// Keeps the strat pool's free list at a quarter of the pool (at least 64) by releasing the
// oldest kept bodies the way ass_Remove would.
void keep_pool_reserve(CPU& c) {
  const uint32_t mgr = rd32(c, kStratManager);
  if (!guest_ptr(mgr) || g_bodies.empty()) return;
  const int free_n = chain_length(c, rd32(c, mgr + kFreeList));
  if (!g_pool) {
    g_pool = uint32_t(free_n + chain_length(c, rd32(c, mgr + kListHead)));
    log_write(LogLevel::Info, "bodies: strat pool %u (%d free)", g_pool, free_n);
  }
  const int reserve = std::max<int>(64, int(g_pool / 4));
  for (int k = free_n; k < reserve && !g_bodies.empty(); ++k) {
    const Body b = g_bodies.front();
    g_bodies.pop_front();
    if (!still_kept(c, b)) continue;
    wr32(c, b.strat + kFlags, rd32(c, b.strat + kFlags) | 5);  // = ass_Remove
    ++g_released;
    log_once(0xB0D1E5000ull, LogLevel::Info, "bodies: strat pool short (%d free of %u): releasing the oldest bodies",
             free_n, g_pool);
  }
}

// Every strat's script variables come from its package's own strat heap (type record + 0 -> package, + 0 -> heap;
// 0x800D8D80 allocates them with 0x800C2930). It is small and fixed, and when it is full the allocator returns 0,
// which the game clears without a check: a crash (live run of 2026-12-25). Kept bodies hold their variables, so
// the oldest bodies of a heap are released while it is short. Measured in 02_01 (run bodymeas): 1.82 MB in all,
// 1.6 MB free, ~45 KB per dead Hybrid_Suit (its variables, weapon and parts): ~35 bodies fill it. Heap: + 0x0C first free block, + 0x10 end of that
// list, + 0x14 bytes free, + 0x18 least free so far, + 0x1C bytes in all, + 0x20 name. Block: + 4 the next one in
// memory, + 0x0C the next free one.
constexpr uint32_t kHeapAlloc = 0x800C2930;
bool g_heap_guard = false;
struct Heap {
  uint32_t at = 0, total = 0, free = 0, largest = 0, low = 0;
  std::string name;
};
uint32_t heap_of(CPU& c, uint32_t strat) {
  uint32_t p = rd32(c, strat + kType);
  for (int i = 0; i < 2; ++i) {
    if (!guest_ptr(p)) return 0;
    p = rd32(c, p);
  }
  return guest_ptr(p) && rd32(c, p + 0x14) <= rd32(c, p + 0x1C) ? p : 0;
}
Heap read_heap(CPU& c, uint32_t at) {
  Heap h{at, rd32(c, at + 0x1C), rd32(c, at + 0x14), 0, rd32(c, at + 0x18), ""};
  uint32_t b = rd32(c, at + 0x0C);
  const uint32_t end = rd32(c, at + 0x10);
  for (int n = 0; b != end && guest_ptr(b) && n < 8192; ++n, b = rd32(c, b + 0x0C)) h.largest = std::max(h.largest, rd32(c, b + 4) - b);
  const char* s = reinterpret_cast<const char*>(host(at + 0x20));
  h.name.assign(s, strnlen(s, 31));
  return h;
}
struct Leaving {  // released: the game frees it within a few seconds
  uint32_t strat, handle, heap;
  std::chrono::steady_clock::time_point at;
};
std::vector<Leaving> g_leaving;
int leaving_now(uint32_t heap) {
  return int(std::count_if(g_leaving.begin(), g_leaving.end(), [&](const Leaving& l) { return l.heap == heap; }));
}

void keep_heap_reserve(CPU& c) {
  const auto now = std::chrono::steady_clock::now();
  std::erase_if(g_leaving, [&](const Leaving& l) {
    return rd32(c, l.strat + kHandle) != l.handle || now - l.at > std::chrono::seconds(10);
  });
  std::map<uint32_t, int> heaps;
  for (const Body& b : g_bodies)
    if (still_kept(c, b))
      if (const uint32_t h = heap_of(c, b.strat)) ++heaps[h];
  static const bool trace = std::getenv("WRC_BODY_TRACE") != nullptr;
  static auto traced = now;
  const bool log_now = trace && now - traced > std::chrono::seconds(5);
  if (log_now) traced = now;
  for (const auto& [at, n] : heaps) {
    Heap h = read_heap(c, at);
    if (log_now)
      log_write(LogLevel::Info, "bodies: strat heap \"%s\": %u of %u bytes free (largest block %u, least so far %u), %d bodies, %d leaving",
                h.name.c_str(), h.free, h.total, h.largest, h.low, n, leaving_now(at));
    // Short: under a quarter free, or no large block. One body at a time, as the next is only needed if the memory of
    // the last one was not enough; four at a time when it is nearly full.
    const uint32_t reserve = h.total / 4, have = std::min(h.free, 2 * h.largest);
    const int at_once = have >= reserve ? 0 : have >= reserve / 2 ? 1 : 4;
    for (auto it = g_bodies.begin(); it != g_bodies.end() && leaving_now(at) < at_once;) {
      if (!still_kept(c, *it) || heap_of(c, it->strat) != at) {
        ++it;
        continue;
      }
      g_leaving.push_back({it->strat, it->handle, at, now});
      wr32(c, it->strat + kFlags, rd32(c, it->strat + kFlags) | 5);  // = ass_Remove
      it = g_bodies.erase(it);
      if (++g_released <= 5 || g_released % 50 == 0)
        log_write(LogLevel::Info, "bodies: strat heap \"%s\" short (%u of %u bytes free, largest block %u): released the oldest body (%llu released)",
                  h.name.c_str(), h.free, h.total, h.largest, (unsigned long long)g_released);
    }
  }
}

// Dev: WRC_DEV_HEAP_EAT=<bytes to leave>:<seconds after the first kept body>: takes memory from that body's strat heap
// until so much is free, once (a full heap without an hour of play).
void dev_heap_eat(CPU& c) {
  static const char* e = std::getenv("WRC_DEV_HEAP_EAT");
  if (!e || g_bodies.empty()) return;
  static const auto t0 = std::chrono::steady_clock::now();
  const char* k = std::strchr(e, ':');
  if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < (k ? std::atof(k + 1) : 0)) return;
  const uint32_t leave = uint32_t(std::atoi(e)), at = heap_of(c, g_bodies.front().strat);
  e = nullptr;
  if (!at) return;
  const CPU save = c;  // the caller's registers
  for (Heap h = read_heap(c, at); h.free > leave + 0x100 && h.largest > 0x100; h = read_heap(c, at))
    if (!call_guest(c, kHeapAlloc, {at, std::min(h.largest - 0x40, h.free - leave), 0})) break;
  c = save;
  const Heap h = read_heap(c, at);
  log_write(LogLevel::Info, "bodies: dev: strat heap \"%s\" now %u of %u bytes free", h.name.c_str(), h.free, h.total);
}

void hook_material_change(CPU& c) {
  const uint32_t a = c.r[4];  // args: from, to, material set
  if (static const bool trace = std::getenv("WRC_BODY_TRACE") != nullptr; trace && guest_ptr(c.r[3])) {
    static int n = 0;
    auto str = [&](uint32_t p) { return guest_ptr(p) ? std::string(reinterpret_cast<const char*>(host(p)), 0, 40) : std::string("?"); };
    if (!(rd32(c, c.r[3] + 0x264) & 0x10) && ++n <= 200)
      log_write(LogLevel::Info, "bodies: MaterialChange %s 0x%08X \"%s\" -> \"%s\" (\"%s\")", type_name(c.r[3]).c_str(), c.r[3],
                str(rd32(c, a)).c_str(), str(rd32(c, a + 4)).c_str(), str(rd32(c, a + 8)).c_str());
  }
  // A kept body changes no material any more (the death script retries the decompose every ~4 s).
  if (!g_bodies.empty() && is_kept(c, c.r[3])) {
    native_return(c);
    return;
  }
  // Any "death_decompose*" target: Hybrid_Suit changes puppethead_A / puppetsuits_mask to
  // death_decompose and puppetsuits_A to death_decomposeB in the same step (run suitmat; only
  // matching the first name left the suit dissolving again on every retry, live run livebodies1).
  const uint32_t to = rd32(c, a + 4);
  if (guest_ptr(to) && std::strncmp(reinterpret_cast<const char*>(host(to)), "death_decompose", 15) == 0 &&
      guest_ptr(c.r[3])) {
    for (auto it = g_bodies.begin(); it != g_bodies.end();)  // drop entries whose strat was freed
      it = still_kept(c, *it) ? std::next(it) : g_bodies.erase(it);
    g_bodies.push_back({c.r[3], rd32(c, c.r[3] + kHandle), rd32(c, c.r[3] + kAlpha), rd32(c, c.r[3] + kAlpha2)});
    if (++g_kept <= 3 || g_kept % 50 == 0)
      log_write(LogLevel::Info, "bodies: kept %s 0x%08X (%llu kept so far, %zu in the level, %llu released)",
                type_name(c.r[3]).c_str(), c.r[3], (unsigned long long)g_kept, g_bodies.size(),
                (unsigned long long)g_released);
    keep_pool_reserve(c);
    native_return(c);
    return;
  }
  g_hooks[kMaterialChange].orig(c);
}
template <int I>
void hook_skip_for_bodies(CPU& c) {
  if (!g_bodies.empty() && is_kept(c, c.r[3])) {
    native_return(c);
    return;
  }
  if constexpr (I == kSpawnAfter) keep_pool_reserve(c);  // spawns take pool slots
  g_hooks[I].orig(c);
}

bool install_body_hooks() {
  CPU& c = *new CPU{};  // reads only
  bool ok = true;
  for (Hook& h : g_hooks) {
    const uint32_t np = rd32(c, h.entry);
    bool good = rd32(c, h.entry + 4) == h.fn && guest_ptr(np) &&
                std::strcmp(reinterpret_cast<const char*>(host(np)), h.name) == 0;
    uint32_t i = 0;
    for (uint32_t w : h.code) good &= rd32(c, h.fn + 4 * i++) == w;
    h.orig = generated_function(h.fn);
    if (!good || !h.orig) {
      log_write(LogLevel::Error, "bodies: %s (table 0x%08X, code 0x%08X) differs: not this build, bodies are not kept",
                h.name, h.entry, h.fn);
      ok = false;
    }
  }
  // The VM's set-property function (wrapped by the recompiler, hle.txt) and its alpha case.
  static const uint32_t setter[] = {0x2805009E, 0x4D810020, 0x3C808056, 0x54A0103A,
                                    0x3884AEE8, 0x7C84002E, 0x7C8903A6, 0x4E800420};
  static const uint32_t alpha_case[] = {0xC0260000, 0xC00287F0, 0xFC010040, 0x40810010, 0xD00301C0, 0xD00301BC};
  bool alpha_ok = rd32(c, kSetPropertyTable + 4 * kPropAlpha) == kAlphaCase;
  for (uint32_t i = 0; i < std::size(setter); ++i) alpha_ok &= rd32(c, kSetProperty + 4 * i) == setter[i];
  for (uint32_t i = 0; i < std::size(alpha_case); ++i) alpha_ok &= rd32(c, kAlphaCase + 4 * i) == alpha_case[i];
  static const uint32_t heap_alloc[] = {0x9421FFE0, 0x7C0802A6, 0x90010024, 0x3804001F, 0x54060036, 0x93E1001C,
                                        0x93C10018, 0x7CBE2B78, 0x93A10014, 0x7C7D1B78, 0x83E3000C, 0x80830010};
  bool heap_ok = true;
  for (uint32_t i = 0; i < std::size(heap_alloc); ++i) heap_ok &= rd32(c, kHeapAlloc + 4 * i) == heap_alloc[i];
  delete &c;
  if (!ok) return false;
  if (!alpha_ok)
    log_write(LogLevel::Error, "bodies: strat set-property code differs: kept bodies may still fade out");
  g_alpha_guard = alpha_ok;
  g_heap_guard = heap_ok;
  if (!heap_ok) log_write(LogLevel::Error, "bodies: strat heap code differs: kept bodies may fill it");
  register_native(g_hooks[kMaterialChange].fn, hook_material_change);
  register_native(g_hooks[kRemove].fn, hook_skip_for_bodies<kRemove>);
  register_native(g_hooks[kSpawnAfter].fn, hook_skip_for_bodies<kSpawnAfter>);
  register_native(g_hooks[kRestartTex].fn, hook_skip_for_bodies<kRestartTex>);
  register_native(g_hooks[kSoundTrigger].fn, hook_skip_for_bodies<kSoundTrigger>);
  register_native(g_hooks[kShadowColor].fn, hook_skip_for_bodies<kShadowColor>);
  return true;
}
}  // namespace

}  // namespace wrc::os

namespace wrc::hle {
// Wrapped FUN_8009E0AC, the strat VM's set-property (r3 strat, r5 property id, r6 -> value): a
// kept body ignores alpha writes, which is how the death script fades it out before its removal.
// true = handled (the original does not run).
bool strat_set_property(CPU& c) {
  using namespace wrc::os;
  return g_alpha_guard && c.r[5] == kPropAlpha && !g_bodies.empty() && is_kept(c, c.r[3]);
}
}  // namespace wrc::hle

namespace wrc::os {

void corpses_frame(CPU& c) {
  if (g_bodies.empty() || !g_heap_guard) return;
  dev_heap_eat(c);
  static const bool off = [] { const char* e = std::getenv("WRC_BODY_HEAP_GUARD"); return e && *e == '0'; }();  // A/B
  if (!off) keep_heap_reserve(c);
}

void corpses_init() {
  if (const char* k = std::getenv("WRC_KEEP_BODIES"); k && *k == '1' && install_body_hooks())
    log_write(LogLevel::Info, "bodies: dead enemies stay until the next level loads (WRC_KEEP_BODIES=1)");
  if (const char* t = std::getenv("WRC_DEV_TELEPORT"); t && *t) {
    std::string v = t;
    size_t a = v.find(':'), b = a == std::string::npos ? a : v.find(':', a + 1);
    g_tp_type = v.substr(0, a);
    g_tp_at = a == std::string::npos ? 90 : std::atof(v.c_str() + a + 1);
    g_tp_left = b == std::string::npos ? 1 : std::atoi(v.c_str() + b + 1);
  }
  if (const char* g = std::getenv("WRC_DEV_GOTO"); g && *g) {
    char type[64] = {};
    float at = 45, step = 0;
    if (std::sscanf(g, "%63[^:]:%d:%f:%f", type, &g_goto_index, &at, &step) >= 2)
      g_goto_type = type, g_goto_at = at, g_goto_step = step;
  }
  if (const char* w = std::getenv("WRC_DEV_PATH"); w && *w) {
    g_path_at = std::atof(w);
    for (const char* q = std::strchr(w, ':'); q; q = std::strchr(q + 1, ';')) {
      std::array<float, 3> v{};
      if (std::sscanf(q + 1, "%f,%f,%f", &v[0], &v[1], &v[2]) == 3) g_path.push_back(v);
    }
  }
  if (const char* a = std::getenv("WRC_DEV_AIM"); a && *a) g_aim_conv = std::atoi(a);
  if (const char* d = std::getenv("WRC_STRAT_DIFF"); d && *d) g_diff_type = d;
  if (g_diff_type.rfind("vars:", 0) == 0) g_diff_type.erase(0, 5), g_diff_vars = true;
  if (const char* a = std::getenv("WRC_DEV_AIM_TYPE"); a && *a) g_aim_type = a;
  if (const char* e = std::getenv("WRC_STRAT_CENSUS"); e && *e == '1') std::thread(census_thread).detach();
}

}  // namespace wrc::os
