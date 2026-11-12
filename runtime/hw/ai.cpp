// Audio interface (0xCD006C00), Phase 4 minimum: the streaming sample counter advances with
// host time while AI plays, so the SDK's sample-rate calibration and timing work. Audio output
// comes with the AX microcode HLE (Phase 7).
// Facts: YAGCD "AI": AICR 0x00 (bit 0 PSTAT playing, bit 1 AFR 0 = 32 kHz / 1 = 48 kHz,
// bit 2 AIINTMSK, bit 3 AIINT status (write 1 to clear), bit 4 AIINTVLD, bit 5 SCRESET),
// AIVR 0x04 volume, AISCNT 0x08 sample counter, AIIT 0x0C interrupt timing.
#include <atomic>

#include "core/log.h"
#include "hw/mmio.h"
#include "hw/timebase.h"
#include "os/interrupts.h"

namespace wrc::hw {
namespace {
uint32_t g_cr = 0, g_vr = 0, g_it = 0;
uint32_t g_scnt_base = 0;   // counter value at g_tb_base
uint64_t g_tb_base = 0;
bool g_irq_done = false;

uint32_t rate() { return (g_cr & 2) ? 48000 : 32000; }
uint32_t scnt() {
  if (!(g_cr & 1)) return g_scnt_base;
  return g_scnt_base + uint32_t((tb_now() - g_tb_base) * rate() / kTimebaseHz);
}
void rebase() {
  g_scnt_base = scnt();
  g_tb_base = tb_now();
}

uint32_t ai_read(CPU&, uint32_t off, uint32_t) {
  switch (off & ~3u) {
    case 0x00: return g_cr;
    case 0x04: return g_vr;
    case 0x08: return scnt();
    case 0x0C: return g_it;
    default: return 0;
  }
}

void ai_write(CPU& c, uint32_t off, uint32_t, uint32_t v) {
  switch (off & ~3u) {
    case 0x00: {
      rebase();  // counter keeps its value across PSTAT / rate changes
      if (v & 0x20) {  // SCRESET
        g_scnt_base = 0;
        g_irq_done = false;
      }
      if (v & 0x08) {  // AIINT: write 1 to clear
        g_cr &= ~0x08u;
        os::clear_irq(os::kPiAi);
      }
      g_cr = (g_cr & 0x08) | (v & ~0x28u);
      return;
    }
    case 0x04: g_vr = v; return;
    case 0x08: rebase(); g_scnt_base = v; return;
    case 0x0C: g_it = v; g_irq_done = false; return;
    default:
      log_once(0xA1000000ull | off, LogLevel::Warn, "AI register 0x%02X write 0x%X not handled (function 0x%08X)", off,
               v, c.pc);
  }
}

// AIIT: when the counter reaches it and AIINTVLD is set, raise AIINT (and the PI line if unmasked).
void ai_tick(CPU&) {
  if (!(g_cr & 1) || !(g_cr & 0x10) || g_irq_done) return;
  if (scnt() >= g_it) {
    g_irq_done = true;
    g_cr |= 0x08;
    if (g_cr & 0x04) os::raise_irq(os::kPiAi);
  }
}
}  // namespace

// AICR bit 6 (DSR): AI DMA rate, 1 = 32 kHz, 0 = 48 kHz (YAGCD "AI"; AIInit sets it).
// The rates are 54 MHz / 1686 and / 1124 (the game's own AX ratio for 44.1 kHz sources,
// 0x1607B, implies 32029 Hz output).
uint32_t ai_dsp_rate() { return (g_cr & 0x40) ? 32029 : 48043; }

void ai_init() {
  register_block({"AI", 0xCD006C00, 0x20, &ai_read, &ai_write});
  register_block({"AI (0xCC)", 0xCC006C00, 0x20, &ai_read, &ai_write});
  os::register_tick(kTimebaseHz / 1000, &ai_tick);
}

}  // namespace wrc::hw
