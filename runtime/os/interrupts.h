// Processor-interface interrupts and their delivery at safe points (docs/RUNTIME.md).
#pragma once
#include <cstdint>
#include <string>

#include "cpu/guest.h"

namespace wrc::os {

// PI interrupt cause bits (INTSR 0xCC003000), YAGCD / WiiBrew "Processor Interface".
enum PiIrq : uint32_t {
  kPiError = 0x0001, kPiRsw = 0x0002, kPiDi = 0x0004, kPiSi = 0x0008, kPiExi = 0x0010, kPiAi = 0x0020,
  kPiDsp = 0x0040, kPiMem = 0x0080, kPiVi = 0x0100, kPiPeToken = 0x0200, kPiPeFinish = 0x0400, kPiCp = 0x0800,
  kPiDebug = 0x1000, kPiHsp = 0x2000, kPiAcr = 0x4000, kPiRswState = 0x10000,
};

void interrupts_init();
// Periodic device work on the guest host thread (run at safe points when due, regardless of
// MSR[EE]: it is the device side). Period in time-base ticks.
// Device tick on the guest thread every period_tb, run at safe points; period 0: only when
// asked with tick_at (guest thread only).
// steady: the next tick is due one period after the last one was due, not after it ran, so the
// rate does not fall behind by each tick's lateness (the VI retrace ran at 59.0 Hz instead of
// 59.94). Ticks missed in a stall are dropped, not made up in a burst.
void register_tick(uint64_t period_tb, void (*fn)(CPU& c), bool steady = false);
void tick_at(void (*fn)(CPU& c), uint64_t tb);
// Devices (any host thread): assert / deassert cause bits; asserting wakes the guest thread.
void raise_irq(uint32_t bits);
void clear_irq(uint32_t bits);
uint32_t pending_irqs();
std::string tick_debug_state();  // heartbeat line

}  // namespace wrc::os
