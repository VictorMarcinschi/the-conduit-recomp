// Time base (60.75 MHz) and decrementer, with a host clock thread that wakes the guest thread
// when a deadline passes (docs/RUNTIME.md).
#pragma once
#include <cstdint>

namespace wrc::hw {

constexpr uint64_t kTimebaseHz = 60750000;  // Wii bus 243 MHz / 4 (WiiBrew "Hardware")

uint64_t tb_now();
void tb_write(bool upper, uint32_t v);  // mtspr TBL / TBU: moves the offset

void dec_write(uint32_t v);
uint32_t dec_read();
// True once the decrementer has passed zero since the last acknowledgement; ack re-arms it.
bool dec_expired();
void dec_ack();

// Clock thread: sets wrc::g_irq_pending and signals the guest event at deadlines.
void clock_start();
// Wait on the guest event (idle loop) at most until the next deadline or `max_ms`.
void guest_wait(uint32_t max_ms);
// Wake the guest thread (devices call this after raising an interrupt).
void guest_wake();
// Arm an absolute time-base deadline for a device (e.g. VI retrace); returns at once.
void clock_arm(uint64_t tb_deadline);

}  // namespace wrc::hw
