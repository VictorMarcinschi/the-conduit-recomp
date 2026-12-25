// Write-gather pipe, PI / CP FIFO, PE registers and the native GX command processor.
//
// Facts (YAGCD "PI", "CP", "PE", "GX FIFO", "Display lists"; WiiBrew "Hardware/..."), plus what
// this game's GX library does (decompiled GXInitFifoBase / GXSetCPUFifo / GXSetGPFifo /
// GXDrawDone / __GXPEInit, docs/BOOT_RCJP8P.md):
//   * The CPU writes commands to 0xCC008000; the gather pipe sends them to memory in 32-byte
//     bursts at the PI FIFO write pointer (PI 0x14: address & 0x1FFFFFE0, bit 29 = wrapped),
//     wrapping from PI end (0x10) to PI base (0x0C).
//   * The GP reads its own FIFO (CP 0x20 base, 0x24 end, 0x28 / 0x2C watermarks, 0x30 distance,
//     0x34 write, 0x38 read, 0x3C breakpoint; each a lo / hi 16-bit pair). CP control 0x02:
//     bit 0 GP read enable, 1 CP interrupt enable, 2 / 3 overflow / underflow interrupt enable,
//     4 GP link enable (GP write pointer follows the CPU's), 5 breakpoint enable.
//   * Commands: 0x00 NOP, 0x08 CP load (reg, value), 0x10 XF load (count-1, address, data),
//     0x20 / 0x28 / 0x30 / 0x38 indexed XF loads, 0x40 call display list (address, size),
//     0x44 metrics, 0x48 invalidate vertex cache, 0x61 BP load, 0x80-0xBF draw (primitive in
//     bits 3-6, VAT in bits 0-2, u16 vertex count, vertices sized by VCD / VAT).
//   * BP 0x45 (value 2) = draw done -> PE finish; BP 0x47 = PE token, BP 0x48 = PE token with
//     interrupt; BP 0xFE masks the next BP write; BP 0x52 = EFB copy (bit 14: to XFB).
//   * PE 0x0A: bit 0 token interrupt enable, 1 finish interrupt enable, 2 token status,
//     3 finish status (status bits write-1-to-clear); PE 0x0E = token.
// Command parsing lives in gx_core.cpp. The GP runs on its own thread (the "CP thread", like the
// real GPU's command processor next to the CPU): the CPU's bursts land in the FIFO in memory and
// move the GP write pointer; the CP thread reads up to it, draws and copies, and raises the PE
// token / finish interrupts. The game thread blocks only when the FIFO is nearly full (the real
// high-watermark stall). WRC_CP_THREAD=0 runs the GP synchronously in each burst instead.
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include "core/log.h"
#include "core/profiler.h"
#include "cpu/guest.h"
#include "gx/capture.h"
#include "gx/gx.h"
#include "hw/mmio.h"
#include "os/interrupts.h"

namespace wrc::gx {
namespace {

uint8_t* mem(uint32_t phys) { return host(0x80000000u | (phys & 0x1FFFFFFF)); }
uint32_t wrap_end(uint32_t end) { return (end + 31) & ~31u; }

// ---- threading -------------------------------------------------------------------------------
bool g_async = true;          // WRC_CP_THREAD
std::mutex g_cp_mu;           // CP registers (FIFO pointers)
std::mutex g_pe_mu;           // PE registers
HANDLE g_cp_event = nullptr;  // wakes the CP thread (auto-reset)
HANDLE g_cpu_event = nullptr; // wakes a game thread waiting for FIFO space (auto-reset)
// Cache lines: the game thread stores the write pointer and looks at g_cp_sleeping in every burst,
// the CP thread stores the read pointer, busy flag and progress in every pass. Each group has a line
// of its own: shared ones made the two cores pass them back and forth (gather_write was 11 % of the
// game thread in the memorial fight of 03_16, run profjit).
alignas(64) std::atomic<uint32_t> g_cp_sleeping{0};
alignas(64) std::atomic<uint32_t> g_cpu_waiting{0};
std::atomic<bool> g_cp_busy{false};
uint32_t g_fifo_gen = 0;      // bumped when the CPU writes a FIFO pointer register (under g_cp_mu)
// Lock-free copies of the hot FIFO state: the write pointer moves on every 32-byte burst and the
// read pointer on every CP pass (taking g_cp_mu there cost ~7 % of the game thread, profile cpt2).
alignas(64) std::atomic<uint32_t> g_wp_a{0};                             // written by the game thread, per burst
alignas(64) std::atomic<uint32_t> g_rp_a{0};                             // written by the CP thread, per pass
alignas(64) std::atomic<uint32_t> g_base_a{0}, g_end_a{0}, g_ctrl_a{0};  // written with the registers only
uint32_t g_space = 0;  // game thread: bytes known to be free in the FIFO (wait_for_space)
uint64_t g_fifo_stalls = 0;
std::atomic<uint64_t> g_fifo_written{0};  // bytes burst into the linked FIFO (wait probe)
alignas(64) std::atomic<uint64_t> g_cp_progress_ms{0};  // last time the CP consumed commands (steady clock)
uint64_t now_ms() { return GetTickCount64(); }
// Who waits for whom (WRC_WAIT_PROBE=1, the renderer's 5-second line): performance-counter ticks
// the CP thread had nothing to parse, and ticks a game thread waited for FIFO space. Off by
// default: the CP thread goes idle after almost every burst, and two clock reads each time were
// ~4 % of its samples (profile defer-base-phases).
bool g_time_waits = false;
std::atomic<uint64_t> g_cp_idle_ticks{0}, g_cpu_stall_ticks{0};
uint64_t ticks() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return uint64_t(t.QuadPart);
}

void kick_cp() {
  if (g_cp_sleeping.load(std::memory_order_seq_cst)) SetEvent(g_cp_event);
}

// ---- PE -------------------------------------------------------------------------------------
uint16_t g_pe[0x80];
uint16_t& pe_ctrl() { return g_pe[0x0A / 2]; }

void pe_lines() {
  uint16_t c = pe_ctrl();
  if ((c & 4) && (c & 1)) os::raise_irq(os::kPiPeToken);
  else os::clear_irq(os::kPiPeToken);
  if ((c & 8) && (c & 2)) os::raise_irq(os::kPiPeFinish);
  else os::clear_irq(os::kPiPeFinish);
}

// The token / finish status bits of PE 0x0A are write-only (write 1 to acknowledge) and read as
// 0; the pending state shows in the PI interrupt cause. Reading them back as 1 lost draw-done
// interrupts: the game's token handler acknowledges with `ctrl |= 4` (FUN_8016B5D8), which also
// wrote back a pending finish bit and cleared it before the finish handler ran, so GXDrawDone
// slept forever (runs livesel, livesel2, hang1: picture froze, music looped). Fact from Dolphin's
// PixelEngine notes ("this flag is write only"); no code taken.
uint16_t pe_reg(uint32_t idx) { return idx == 0x0A / 2 ? uint16_t(g_pe[idx] & ~0x0Cu) : g_pe[idx]; }

uint32_t pe_read(CPU&, uint32_t off, uint32_t size) {
  std::lock_guard lk(g_pe_mu);
  if (size == 4) return (uint32_t(pe_reg((off & 0xFF) / 2)) << 16) | pe_reg(((off & 0xFF) + 2) / 2);
  return pe_reg((off & 0xFE) / 2);
}

void pe_write(CPU&, uint32_t off, uint32_t, uint32_t v) {
  std::lock_guard lk(g_pe_mu);
  off &= 0xFE;
  if (off == 0x0A) {
    uint16_t c = pe_ctrl();
    c = uint16_t((c & 0x0C & ~(v & 0x0C)) | (v & ~0x0Cu & 0xFFFF));
    pe_ctrl() = c;
    pe_lines();
    return;
  }
  g_pe[off / 2] = uint16_t(v);
}

// ---- core hooks (CP thread) ------------------------------------------------------------------
void on_draw_done() {
  std::lock_guard lk(g_pe_mu);
  pe_ctrl() |= 8;
  pe_lines();
}

void on_token(uint16_t token, bool irq) {
  std::lock_guard lk(g_pe_mu);
  g_pe[0x0E / 2] = token;
  if (irq) {
    pe_ctrl() |= 4;
    pe_lines();
  }
}

void on_efb_copy(uint32_t v) {
  if (!((v >> 14) & 1)) return;
  const GxStats& st = stats();
  uint64_t xfb = st.xfb_copies;
  if (xfb <= 3 || xfb % 300 == 0)
    log_write(LogLevel::Info, "GX: EFB->XFB copy %llu (dest 0x%06X): %llu draws, %llu vertices, %llu display lists so far",
              (unsigned long long)xfb, (state().bp[0x4B] & 0xFFFFFF) << 5, (unsigned long long)st.draws,
              (unsigned long long)st.vertices, (unsigned long long)st.display_lists);
}

// ---- CP FIFO -------------------------------------------------------------------------------
uint16_t g_cpr[0x40];  // CP registers by 16-bit index
uint32_t cp32(uint32_t off) { return (g_cpr[off / 2] | (uint32_t(g_cpr[off / 2 + 1]) << 16)) & 0x3FFFFFFF; }
void set_cp32(uint32_t off, uint32_t v) {
  g_cpr[off / 2] = uint16_t(v);
  g_cpr[off / 2 + 1] = uint16_t(v >> 16);
}
bool g_in_run = false;

// One pass over what the FIFO holds. Returns true when commands were consumed.
bool gp_step() {
  uint32_t base, end, rp, wp, gen;
  {
    std::unique_lock<std::mutex> lk(g_cp_mu, std::defer_lock);
    if (g_async) lk.lock();
    if (g_in_run || !(g_cpr[0x02 / 2] & 1)) return false;  // GP read disabled
    base = cp32(0x20), end = wrap_end(cp32(0x24)), rp = cp32(0x38), wp = g_async ? g_wp_a.load() : cp32(0x34);
    gen = g_fifo_gen;
    if (!(end > base && rp >= base && rp < end && wp >= base && wp <= end)) {
      if (rp != wp)
        log_once(0x6F400000ull, LogLevel::Error, "GX: GP FIFO pointers out of range (base 0x%08X end 0x%08X read 0x%08X write 0x%08X)",
                 base, end, rp, wp);
      return false;
    }
    if (wp == end) wp = base;
    if (rp == wp) return false;
    g_in_run = true;
    g_cp_busy.store(true);
  }
  uint32_t used = wp >= rp ? run_commands(mem(rp), wp - rp, nullptr, 0, rp)
                           : run_commands(mem(rp), end - rp, mem(base), wp - base, rp);
  {
    std::unique_lock<std::mutex> lk(g_cp_mu, std::defer_lock);
    if (g_async) lk.lock();
    g_in_run = false;
    g_cp_busy.store(false);
    if (gen == g_fifo_gen) {  // the CPU did not move the FIFO meanwhile
      rp += used;
      if (rp >= end) rp = base + (rp - end);
      uint32_t wpn = g_async ? g_wp_a.load() : cp32(0x34);
      if (wpn == end) wpn = base;
      set_cp32(0x38, rp);
      g_rp_a.store(rp);
      set_cp32(0x30, wpn >= rp ? wpn - rp : (end - rp) + (wpn - base));  // read / write distance
    }
  }
  if (used) g_cp_progress_ms.store(now_ms());
  if (g_cpu_waiting.load(std::memory_order_seq_cst)) SetEvent(g_cpu_event);
  return used != 0;
}

void gp_run() {
  if (g_async) kick_cp();
  else gp_step();
}

void cp_thread() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  profiler_start_thread("cp");  // WRC_PROFILE_THREAD=cp
  for (;;) {
    if (gp_step()) continue;
    // Nothing to do (or a command waits for more bytes): spin a moment, then sleep until kicked.
    const uint64_t idle0 = g_time_waits ? ticks() : 0;
    bool more = false;
    for (int i = 0; i < 4000 && !more; ++i) {  // ~20-50 us
      YieldProcessor();
      uint32_t wp = g_wp_a.load(std::memory_order_acquire);
      if (wp == g_end_a.load()) wp = g_base_a.load();
      more = (g_ctrl_a.load() & 1) && g_rp_a.load() != wp;
    }
    if (!more) {
      g_cp_sleeping.store(1, std::memory_order_seq_cst);
      // A burst between the last look and the store above saw nobody asleep: look once more.
      uint32_t wp = g_wp_a.load(std::memory_order_seq_cst);
      if (wp == g_end_a.load()) wp = g_base_a.load();
      if (!((g_ctrl_a.load() & 1) && g_rp_a.load() != wp))
        WaitForSingleObject(g_cp_event, 2);  // the 2 ms bound only guards against a missed kick
      g_cp_sleeping.store(0, std::memory_order_seq_cst);
    }
    if (g_time_waits) g_cp_idle_ticks.fetch_add(ticks() - idle0, std::memory_order_relaxed);
  }
}

uint32_t cp_read(CPU&, uint32_t off, uint32_t size) {
  off &= 0x7E;
  std::unique_lock<std::mutex> lk(g_cp_mu, std::defer_lock);
  if (g_async) lk.lock();
  if (off == 0x00) {  // GP read idle + command idle once the CP has caught up
    if (!g_async) return 0x0C;
    uint32_t wp = g_wp_a.load();
    if (wp == wrap_end(cp32(0x24))) wp = cp32(0x20);
    return (!g_cp_busy.load() && cp32(0x38) == wp) ? 0x0C : 0x00;
  }
  if (g_async && (off == 0x34 || off == 0x36)) {
    uint32_t wp = g_wp_a.load();
    if (size == 4) return off == 0x34 ? ((wp & 0xFFFF) << 16 | wp >> 16) : 0;
    return off == 0x34 ? (wp & 0xFFFF) : (wp >> 16);
  }
  if (size == 4) return (uint32_t(g_cpr[off / 2]) << 16) | g_cpr[off / 2 + 1];
  return g_cpr[off / 2];
}

void cp_write(CPU&, uint32_t off, uint32_t size, uint32_t v) {
  off &= 0x7E;
  {
    std::unique_lock<std::mutex> lk(g_cp_mu, std::defer_lock);
    if (g_async) lk.lock();
    if (size == 4) {
      g_cpr[off / 2] = uint16_t(v >> 16);
      g_cpr[off / 2 + 1] = uint16_t(v);
    } else {
      g_cpr[off / 2] = uint16_t(v);
    }
    if (off >= 0x20 && off < 0x40 && off != 0x34 && off != 0x36) ++g_fifo_gen;  // base / end / read moved
    g_ctrl_a.store(g_cpr[0x02 / 2]);
    g_base_a.store(cp32(0x20));
    g_end_a.store(wrap_end(cp32(0x24)));
    if (off == 0x34 || off == 0x36) g_wp_a.store(cp32(0x34));
    if (off == 0x38 || off == 0x3A) g_rp_a.store(cp32(0x38));
    g_space = 0;
  }
  if (off == 0x02 && (v & 0x22)) log_once(0x6F500000ull, LogLevel::Info, "GX: CP interrupts / breakpoint enabled (0x%X), not raised yet", v);
  if (off == 0x02 || off == 0x34 || off == 0x36) gp_run();
}

// ---- PI FIFO + gather pipe ---------------------------------------------------------------------
uint32_t g_pi_base = 0, g_pi_end = 0, g_pi_wp = 0;  // wp: address | bit 29 wrapped
uint8_t g_gather[32 + 4];  // a write that crosses the end of a burst spills into the last 4
uint32_t g_gather_n = 0;

// Linked mode: wait while the next burst would overwrite FIFO data the CP has not read yet. The CP only
// ever frees more, so what is free now (g_space) can be filled without looking at its pointer again,
// until a register write moves the FIFO.
void wait_for_space() {
  for (;;) {
    if (!(g_ctrl_a.load() & 1)) return;  // GP not reading: nothing to protect
    uint32_t base = g_base_a.load(), end = g_end_a.load(), rp = g_rp_a.load(), wp = g_wp_a.load();
    if (!(end > base && rp >= base && rp < end && wp >= base && wp <= end)) return;
    if (wp == end) wp = base;
    uint32_t size = end - base, used = wp >= rp ? wp - rp : size - (rp - wp);
    if (used + 32 + 4096 < size) {  // keep a margin: the CP may be mid-command at rp
      g_space = size - used - 4096 - 1;
      return;
    }
    if (!g_fifo_stalls++) log_write(LogLevel::Info, "GX: FIFO full, the game thread waits for the CP thread (counted)");
    const uint64_t stall0 = ticks();
    g_cpu_waiting.store(1, std::memory_order_seq_cst);
    kick_cp();
    WaitForSingleObject(g_cpu_event, 1);
    g_cpu_waiting.store(0, std::memory_order_seq_cst);
    g_cpu_stall_ticks.fetch_add(ticks() - stall0, std::memory_order_relaxed);
  }
}

void burst() {
  uint32_t a = g_pi_wp & 0x1FFFFFE0;
  bool linked = (g_ctrl_a.load(std::memory_order_relaxed) & 0x10) != 0;  // not g_cpr: the CP thread writes there
  if (g_async && linked) {
    if (g_space < 32) wait_for_space();
    g_space = g_space >= 32 ? g_space - 32 : 0;
  }
  std::memcpy(mem(a), g_gather, 32);
  g_gather_n = 0;
  a += 32;
  uint32_t wrapped = g_pi_wp & 0x20000000;
  if (a >= wrap_end(g_pi_end) && g_pi_end > g_pi_base) {
    a = g_pi_base & 0x1FFFFFE0;
    wrapped = 0x20000000;
  }
  g_pi_wp = a | wrapped;
  if (linked) {  // GP linked to the CPU FIFO: its write pointer follows
    g_fifo_written.store(g_fifo_written.load(std::memory_order_relaxed) + 32, std::memory_order_relaxed);  // one writer
    if (g_async) {
      g_wp_a.store(a, std::memory_order_release);  // after the burst's bytes are in memory
    } else {
      set_cp32(0x34, a);
    }
    gp_run();
  }
}

void gather_write(CPU&, uint32_t, uint32_t size, uint32_t v) {
  const uint32_t be = _byteswap_ulong(v << (8 * (4 - size)));
  std::memcpy(g_gather + g_gather_n, &be, 4);
  g_gather_n += size;
  if (g_gather_n < 32) return;
  const uint32_t rest = g_gather_n - 32;
  burst();  // sends 32 bytes, empties the buffer
  if (rest) {
    std::memcpy(g_gather, g_gather + 32, 4);
    g_gather_n = rest;
  }
}

uint32_t gather_read(CPU& c, uint32_t, uint32_t) {
  log_once(0x6F600000ull, LogLevel::Warn, "GX: read from the write-gather pipe (function 0x%08X)", c.pc);
  return 0;
}

uint32_t pi_fifo_read(CPU&, uint32_t off, uint32_t) {
  switch (off & ~3u) {
    case 0x0: return g_pi_base;
    case 0x4: return g_pi_end;
    default: return g_pi_wp;
  }
}

void pi_fifo_write(CPU&, uint32_t off, uint32_t, uint32_t v) {
  switch (off & ~3u) {
    case 0x0: g_pi_base = v & 0x3FFFFFFF; break;
    case 0x4: g_pi_end = v & 0x3FFFFFFF; break;
    default: g_pi_wp = v & 0x3FFFFFE0; g_gather_n = 0; break;
  }
}

}  // namespace

std::string cp_debug_state() {
  char b[400];
  uint32_t base, end, rp, wp, ctrl, dist;
  {
    std::lock_guard lk(g_cp_mu);
    base = cp32(0x20), end = wrap_end(cp32(0x24)), rp = cp32(0x38), ctrl = g_cpr[0x02 / 2], dist = cp32(0x30);
    wp = g_async ? g_wp_a.load() : cp32(0x34);
  }
  uint16_t pc, tok;
  {
    std::lock_guard lk(g_pe_mu);
    pc = g_pe[0x0A / 2];
    tok = g_pe[0x0E / 2];
  }
  uint64_t last = g_cp_progress_ms.load();
  std::snprintf(b, sizeof b,
                "CP: %s, ctrl 0x%X, FIFO 0x%08X-0x%08X read 0x%08X write 0x%08X distance 0x%X, busy %d sleeping %d, "
                "last progress %lld ms ago, FIFO-full waits %llu; PE ctrl 0x%X token 0x%04X; PI write 0x%08X",
                g_async ? "thread" : "synchronous", ctrl, base, end, rp, wp, dist, int(g_cp_busy.load()),
                int(g_cp_sleeping.load()), last ? (long long)(now_ms() - last) : -1LL,
                (unsigned long long)g_fifo_stalls, pc, tok, g_pi_wp);
  return b;
}

void gx_init() {
  core_reset();
  Hooks& h = hooks();
  h.mem = [](uint32_t phys) { return host(0x80000000u | phys); };
  h.draw_done = &on_draw_done;
  h.token = &on_token;
  h.efb_copy = &on_efb_copy;
  h.fifo_written = [] { return g_fifo_written.load(std::memory_order_relaxed); };
  g_time_waits = std::getenv("WRC_WAIT_PROBE") != nullptr;
  if (g_time_waits) h.cp_times = [](double* idle_ms, double* stall_ms) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    *idle_ms = double(g_cp_idle_ticks.load(std::memory_order_relaxed)) * 1000.0 / double(f.QuadPart);
    *stall_ms = double(g_cpu_stall_ticks.load(std::memory_order_relaxed)) * 1000.0 / double(f.QuadPart);
  };
  capture_init();
  std::memset(g_cpr, 0, sizeof g_cpr);
  std::memset(g_pe, 0, sizeof g_pe);
  if (const char* e = std::getenv("WRC_CP_THREAD")) g_async = *e != '0';
  if (g_async) {
    g_cp_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_cpu_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::thread(cp_thread).detach();
    log_write(LogLevel::Info, "GX: command processor on its own thread (WRC_CP_THREAD=0: synchronous)");
  }
  hw::register_block({"CP", 0xCC000000, 0x80, &cp_read, &cp_write});
  hw::register_block({"PE", 0xCC001000, 0x100, &pe_read, &pe_write});
  hw::register_block({"PI FIFO", 0xCC00300C, 0x0C, &pi_fifo_read, &pi_fifo_write});
  hw::register_block({"GX gather pipe", 0xCC008000, 0x08, &gather_read, &gather_write});
  hw::g_gather_write = &gather_write;
}

}  // namespace wrc::gx
