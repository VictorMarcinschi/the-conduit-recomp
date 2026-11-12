// DSP interface (0xCC005000) with the DSP itself replaced by native code (CLAUDE.md rule 5).
//
// Registers (YAGCD "DSP", 16 bit each):
//   0x00/0x02 CPU->DSP mailbox hi/lo (hi bit 15: mail not yet taken by the DSP)
//   0x04/0x06 DSP->CPU mailbox hi/lo (hi bit 15: mail valid; reading lo takes it)
//   0x0A CSR: 0 RES, 1 PIINT (CPU interrupts DSP), 2 HALT, 3 AIDINT, 4 AIDINTMSK, 5 ARINT,
//        6 ARINTMSK, 7 DSPINT, 8 DSPINTMSK, 9 DMA busy; 3/5/7 are write-1-to-clear
//   0x12-0x2A ARAM controller and ARAM DMA (no ARAM on Wii; kept as plain registers)
//   0x30/0x32 AI DMA start address hi/lo, 0x36 AI DMA control (15 enable, 14-0 length in
//        32-byte blocks), 0x3A blocks left
// The PI DSP line (PI cause 0x40) is high while any CSR interrupt bit is set with its mask; the
// OS interrupt handler reads CSR to split it into DSP_AI (5), DSP_ARAM (6) and DSP_DSP (7).
//
// DSP side, from the SDK's DSP library in this game (decompiled, docs/BOOT_RCJP8P.md):
//   * after reset the DSP ROM sends 0x8071FEED; the CPU then sends the task as mail pairs
//     80F3A001 iram_mmaddr, 80F3C002 iram_dspaddr, 80F3A002 iram_len, 80F3B002 dram_len,
//     80F3D001 start_vector, and the microcode starts;
//   * microcode -> CPU (with DSPINT): DCD10000 init, DCD10001 resume, DCD10002 yield,
//     DCD10003 done, DCD10004 request; CPU -> microcode after a yield: CDD10001 switch task,
//     CDD10002 ?, CDD10003 continue.
//   * AX (this SDK build): per 3 ms AI DMA block the CPU sends BABE0080 + command list address;
//     the microcode runs the list and yields (DCD10002); the CPU answers CDD10003 and calls the
//     task's resume callback, which marks the DSP free for the next frame.
// The command lists are mixed by runtime/audio/ax_hle.cpp; each AI DMA block goes to the host
// output (runtime/audio/audio_out.cpp).
#include <cstring>
#include <deque>

#include "core/log.h"
#include "hw/mmio.h"
#include "hw/timebase.h"
#include "hw/vi.h"
#include "audio/audio_out.h"
#include "audio/ax_hle.h"
#include "os/interrupts.h"

namespace wrc::hw {
namespace {

constexpr uint32_t kRomReady = 0x8071FEED;
constexpr uint32_t kDspInit = 0xDCD10000, kDspYield = 0xDCD10002;
constexpr uint32_t kCpuContinue = 0xCDD10003;

struct Mail {
  uint32_t value;
  bool irq;
};

enum class DspState { Rom, Ax };

uint16_t g_r[0x100];  // by 16-bit register index (offset / 2)
uint16_t g_csr = 0;
std::deque<Mail> g_out;  // DSP -> CPU
uint16_t g_in_hi = 0;    // CPU -> DSP high half as written (taken at once: never reads as pending)
DspState g_state = DspState::Rom;

// ROM boot parameters
uint32_t g_boot_cmd = 0;
uint32_t g_iram_mm = 0, g_iram_dsp = 0, g_iram_len = 0, g_dram_len = 0;

// AX microcode
uint32_t g_ax_cmd = 0;  // first mail of a pair waiting for its argument
uint64_t g_ax_lists = 0;

// AI DMA
bool g_aid_on = false;
uint32_t g_aid_addr = 0, g_aid_blocks = 0;  // block currently playing
bool g_aid_queued = false;     // the CPU wrote the DMA length (AIInitDMA) since the last block start
uint64_t g_aid_wait_tb = 0;    // when a due block started waiting for that (0: not waiting)
uint64_t g_aid_unqueued = 0;   // block starts that went ahead without it
uint64_t g_aid_start_tb = 0, g_aid_next_tb = 0;

void update_line() {
  bool on = ((g_csr & 0x08) && (g_csr & 0x10)) || ((g_csr & 0x20) && (g_csr & 0x40)) ||
            ((g_csr & 0x80) && (g_csr & 0x100));
  if (on)
    os::raise_irq(os::kPiDsp);
  else
    os::clear_irq(os::kPiDsp);
}

void head_changed() {
  if (!g_out.empty() && g_out.front().irq) {
    g_out.front().irq = false;  // one DSPINT per mail
    g_csr |= 0x80;
  }
  update_line();
}

void push_mail(uint32_t v, bool irq) {
  g_out.push_back({v, irq});
  if (g_out.size() == 1) head_changed();
}

void reset_dsp() {
  g_out.clear();
  g_state = DspState::Rom;
  g_boot_cmd = 0;
  g_ax_cmd = 0;
  push_mail(kRomReady, false);
}

uint64_t fnv1a(const uint8_t* p, uint32_t n) {
  uint64_t h = 0xCBF29CE484222325ull;
  for (uint32_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
  return h;
}

void start_microcode(uint32_t vector) {
  uint32_t mm = g_iram_mm & 0x1FFFFFFF;
  uint64_t hash = (g_iram_len && g_iram_len < 0x10000) ? fnv1a(host(0x80000000u | mm), g_iram_len) : 0;
  log_write(LogLevel::Info,
            "DSP: task boot, IRAM 0x%08X len 0x%X -> DSP 0x%04X, DRAM len 0x%X, start 0x%04X, image FNV-1a %016llX",
            g_iram_mm, g_iram_len, g_iram_dsp, g_dram_len, vector, (unsigned long long)hash);
  // Only AX is known so far; every task boots into the AX HLE, and an unknown image is said loudly.
  log_once(0xD5900000ull ^ hash, LogLevel::Warn,
           "DSP: running the task as AX microcode (native HLE); command lists are not mixed yet (Phase 7)");
  g_state = DspState::Ax;
  push_mail(kDspInit, true);
}

void rom_mail(uint32_t v) {
  if (!g_boot_cmd) {
    g_boot_cmd = v;
    return;
  }
  uint32_t cmd = g_boot_cmd;
  g_boot_cmd = 0;
  switch (cmd) {
    case 0x80F3A001: g_iram_mm = v; break;
    case 0x80F3C002: g_iram_dsp = v; break;
    case 0x80F3A002: g_iram_len = v; break;
    case 0x80F3B002: g_dram_len = v; break;
    case 0x80F3D001: start_microcode(v & 0xFFFF); break;
    default:
      log_write(LogLevel::Error, "DSP ROM: unknown boot mail 0x%08X 0x%08X", cmd, v);
  }
}

void ax_mail(uint32_t v) {
  if (g_ax_cmd) {
    uint32_t cmd = g_ax_cmd;
    g_ax_cmd = 0;
    if ((cmd & 0xFFFF0000) == 0xBABE0000) {
      ++g_ax_lists;
      if (g_ax_lists == 1) log_write(LogLevel::Info, "DSP AX: first command list at 0x%08X (0x%X)", v, cmd);
      audio::ax_run_list(v);  // the mixed 3 ms block lands in the output buffer the list names
      push_mail(kDspYield, true);
    }
    return;
  }
  if ((v & 0xFFFF0000) == 0xBABE0000) {
    g_ax_cmd = v;
    return;
  }
  if (v == kCpuContinue) return;  // after a yield: wait for the next list
  log_once(0xD5A00000ull ^ v, LogLevel::Warn, "DSP AX: unhandled mail 0x%08X from the CPU", v);
}

void cpu_mail(uint32_t v) {
  if (g_state == DspState::Rom)
    rom_mail(v);
  else
    ax_mail(v);
}

uint16_t read16(uint32_t off) {
  switch (off) {
    case 0x00: return uint16_t(g_in_hi & 0x7FFF);
    case 0x02: return g_r[1];
    case 0x04: return g_out.empty() ? 0 : uint16_t(0x8000 | (g_out.front().value >> 16));
    case 0x06: {
      if (g_out.empty()) return 0;
      uint16_t lo = uint16_t(g_out.front().value);
      g_out.pop_front();
      head_changed();
      return lo;
    }
    case 0x0A: return g_csr;
    case 0x3A: {
      if (!g_aid_on || !g_aid_blocks) return 0;
      uint64_t period = g_aid_next_tb - g_aid_start_tb;
      uint64_t now = tb_now();
      uint64_t done = now >= g_aid_next_tb ? g_aid_blocks : (now - g_aid_start_tb) * g_aid_blocks / period;
      return uint16_t(g_aid_blocks - done);
    }
    default: return g_r[off / 2];
  }
}

uint32_t rate_hz() { return ai_dsp_rate(); }

void aid_load_next(uint64_t at) {
  g_aid_addr = (uint32_t(g_r[0x30 / 2] & 0x1FFF) << 16) | (g_r[0x32 / 2] & 0xFFE0);
  g_aid_blocks = g_r[0x36 / 2] & 0x7FFF;
  if (g_aid_blocks) audio::ax_output_played(g_aid_addr);
  g_aid_queued = false;
  g_aid_wait_tb = 0;
  if (g_aid_blocks) audio::audio_out_push(host(0x80000000u | g_aid_addr), g_aid_blocks * 32, rate_hz());
  uint64_t samples = uint64_t(g_aid_blocks) * 32 / 4;  // 16-bit stereo
  g_aid_start_tb = at;
  g_aid_next_tb = at + (samples ? samples * kTimebaseHz / rate_hz() : kTimebaseHz / 1000);
  g_csr |= 0x08;  // AIDINT: the block has been taken, the CPU may queue the next one
  update_line();
}

void write16(uint32_t off, uint16_t v) {
  switch (off) {
    case 0x00: g_in_hi = v; return;
    case 0x02:
      g_r[1] = v;
      cpu_mail(uint32_t(g_in_hi) << 16 | v);  // the DSP takes the mail at once
      return;
    case 0x04:
    case 0x06: return;  // read-only
    case 0x0A: {
      // status bits 3/5/7 stay until written as 1; RES (0) self-clears; DMA busy (9) is read-only
      g_csr = uint16_t((g_csr & 0xA8 & ~(v & 0xA8)) | (v & ~0x2A9u));
      if (v & 0x01) reset_dsp();
      if (v & 0x02) log_once(0xD5B00000ull, LogLevel::Info, "DSP: CPU interrupted the DSP (PIINT), ignored");
      update_line();
      return;
    }
    case 0x36: {
      bool was = g_aid_on;
      g_r[0x36 / 2] = v;
      g_aid_queued = true;
      g_aid_on = (v & 0x8000) != 0;
      if (g_aid_on && !was) aid_load_next(tb_now());
      return;
    }
    default:
      g_r[off / 2] = v;
      if (off == 0x2A && v)
        log_once(0xD5C00000ull, LogLevel::Warn, "DSP: ARAM DMA requested (len 0x%X); Wii has no ARAM, ignored", v);
  }
}

uint32_t dsp_read(CPU&, uint32_t off, uint32_t size) {
  if (size == 4) {
    uint32_t hi = read16(off);
    return hi << 16 | read16(off + 2);
  }
  uint16_t v = read16(off & ~1u);
  return size == 1 ? ((off & 1) ? v & 0xFF : v >> 8) : v;
}

void dsp_write(CPU& c, uint32_t off, uint32_t size, uint32_t v) {
  if (size == 4) {
    write16(off, uint16_t(v >> 16));
    write16(off + 2, uint16_t(v));
  } else if (size == 2) {
    write16(off, uint16_t(v));
  } else {
    log_once(0xD5D00000ull | off, LogLevel::Warn, "DSP register 0x%02X: byte write 0x%X (function 0x%08X)", off, v,
             c.pc);
  }
}

// AI DMA: at the end of each block the engine takes the next start address / length the CPU has
// set and raises AIDINT. Phase 7 hands the finished block to the audio output here.
// A block starts only once the CPU has acknowledged the previous block's AIDINT (when AIDINT is
// unmasked). Each AIDINT runs the AX callback that mixes the next block; when the guest thread
// was busy for a few ms, two block starts merged into one pending interrupt and a block went out
// without a fresh mix (live run: ~290 mixes per second for 333 blocks, slow and noisy
// sound). Time owed is caught up block by block afterwards, up to 200 ms; beyond that the clock
// resyncs (a stall that long is a dropout on any console).
uint64_t g_aid_resyncs = 0;
void dsp_tick(CPU&) {
  if (!g_aid_on) return;
  uint64_t now = tb_now();
  if (now < g_aid_next_tb) return;
  if ((g_csr & 0x10) && (g_csr & 0x08)) return;  // previous block not acknowledged yet
  // ... the DSP's last mail (the AX yield after a mix) taken by the CPU, and the next block queued.
  // The AIDINT handler acknowledges first; its callback mixes and calls AIInitDMA after. When the
  // clock catches up (guest thread was late) a block started inside that window replays the
  // previous buffer and the new mix is never heard (liveaudio3 replay: 394 of 31,673 blocks, each
  // a click at the block boundary). Real hardware has 3 ms there. The game may also leave the
  // registers alone (stopping), so wait at most 2 ms of host time for AIInitDMA.
  if ((g_csr & 0x80) || !g_out.empty()) return;
  if (!g_aid_queued) {
    if (!g_aid_wait_tb) g_aid_wait_tb = now;
    if (now - g_aid_wait_tb < kTimebaseHz / 500) return;
    ++g_aid_unqueued;
    log_once(0xD5E10000ull, LogLevel::Info, "DSP: AI block started without a new AIInitDMA after 2 ms (counted)");
  }
  if (now - g_aid_next_tb > kTimebaseHz / 5) {
    ++g_aid_resyncs;
    log_once(0xD5E00000ull, LogLevel::Warn, "DSP: AI DMA fell more than 200 ms behind; resyncing (counted per run)");
    aid_load_next(now);
    return;
  }
  aid_load_next(g_aid_next_tb);
}
}  // namespace

void dsp_init() {
  std::memset(g_r, 0, sizeof g_r);
  g_csr = 0;
  reset_dsp();
  register_block({"DSP", 0xCC005000, 0x200, &dsp_read, &dsp_write});
  os::register_tick(kTimebaseHz / 4000, &dsp_tick);  // 0.25 ms: AI DMA blocks are 3 ms
}

}  // namespace wrc::hw
