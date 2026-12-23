// Video interface (0xCC002000), Phase 4 minimum: registers kept as written, retrace interrupts
// at 59.94 Hz (EuRGB60 / NTSC timing), current line from time. Phase 5 adds the frame buffer.
// Register facts: YAGCD "VI" (display interrupt registers DI0-DI3 at 0x30-0x3C: bit 31 interrupt
// status, bit 28 enable; VCOUNT at 0x2C).
#include <atomic>
#include <cstdlib>
#include <cstring>

#include "core/log.h"
#include "hw/mmio.h"
#include "hw/timebase.h"
#include "hw/vi.h"
#include "os/interrupts.h"

namespace wrc::hw {
namespace {
uint8_t g_regs[0x100];
uint64_t g_frames = 0;
void (*g_retrace_hook)(uint64_t) = nullptr;
constexpr uint64_t kFrameTb = kTimebaseHz * 1001 / 60000;  // 59.94 Hz
constexpr uint32_t kLines = 525;

uint32_t get(uint32_t off, uint32_t size) {
  uint32_t v = 0;
  for (uint32_t i = 0; i < size; ++i) v = (v << 8) | g_regs[off + i];
  return v;
}
void set(uint32_t off, uint32_t size, uint32_t v) {
  for (uint32_t i = 0; i < size; ++i) g_regs[off + size - 1 - i] = uint8_t(v >> (8 * i));
}
bool any_di_pending() {
  for (uint32_t r = 0x30; r <= 0x3C; r += 4)
    if (g_regs[r] & 0x80) return true;
  return false;
}

uint32_t vi_read(CPU&, uint32_t off, uint32_t size) {
  if ((off & ~3u) == 0x2C) {  // VCOUNT / HCOUNT: position inside the current frame
    uint64_t in = hw::tb_now() % kFrameTb;
    uint32_t line = uint32_t(in * kLines / kFrameTb) + 1;
    set(0x2C, 2, line);
    set(0x2E, 2, 1);
  }
  return get(off, size);
}

void vi_write(CPU&, uint32_t off, uint32_t size, uint32_t v) {
  set(off, size, v);
  if (off >= 0x30 && off < 0x40 && !any_di_pending()) os::clear_irq(os::kPiVi);
}

void retrace(CPU&) {
  ++g_frames;
  bool fire = false;
  for (uint32_t r = 0x30; r <= 0x3C; r += 4)
    if (g_regs[r] & 0x10) {  // ENB (bit 28)
      g_regs[r] |= 0x80;     // IR (bit 31)
      fire = true;
    }
  if (fire) os::raise_irq(os::kPiVi);
  if (g_retrace_hook) g_retrace_hook(g_frames);
}

uint32_t fb_addr(uint32_t v) {
  uint32_t a = v & 0x00FFFFFF;
  return (v & 0x10000000) ? a << 5 : a;
}
}  // namespace

void vi_init() {
  std::memset(g_regs, 0, sizeof g_regs);
  register_block({"VI", 0xCC002000, 0x100, &vi_read, &vi_write});
  // The retrace keeps its rate (WRC_VI_STEADY=0: each one a period after the one before ran, as
  // it was: 58.8-59.0 Hz measured, so a 60 fps game lost a frame a second on the way to the
  // screen, docs/PERFORMANCE.md "Frames that never reach the screen").
  const char* e = std::getenv("WRC_VI_STEADY");
  const bool steady = !(e && *e == '0');
  if (!steady) log_write(LogLevel::Info, "VI: retraces re-armed from when they ran (WRC_VI_STEADY=0)");
  os::register_tick(kFrameTb, &retrace, steady);
}

uint64_t vi_frames() { return g_frames; }

void vi_set_retrace_hook(void (*fn)(uint64_t)) { g_retrace_hook = fn; }

Scanout vi_scanout() {
  Scanout s;
  uint32_t dcr = get(0x02, 2), vtr = get(0x00, 2), hsw = get(0x48, 2);
  s.enabled = dcr & 1;
  s.interlaced = !(dcr & 4);
  // POFF (bit 28, "address >> 5") is set in TFBL only and applies to both fields: the game's
  // BFBL 0x00080DD6 is 0x0101BAC0, one line after TFBL 0x0101B5C0 (boot shot1).
  uint32_t tfbl = get(0x1C, 4), bfbl = get(0x24, 4);
  s.top = fb_addr(tfbl);
  s.bottom = (tfbl & 0x10000000) ? (bfbl & 0x00FFFFFF) << 5 : (bfbl & 0x00FFFFFF);
  s.width = ((hsw >> 8) & 0x7F) * 16;
  s.stride = (hsw & 0xFF) * 32;
  s.field_lines = (vtr >> 4) & 0x3FF;
  return s;
}

}  // namespace wrc::hw
