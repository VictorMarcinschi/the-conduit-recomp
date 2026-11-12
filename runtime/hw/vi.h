// Video interface (runtime/hw/vi.cpp).
#pragma once
#include <cstdint>

namespace wrc::hw {
void vi_init();

// What VI scans out (YAGCD "VI": DCR 0x02, VTR 0x00 ACV, TFBL 0x1C / BFBL 0x24 with bit 28 =
// address >> 5, HSW 0x48 WPL / STD in 16-pixel (32-byte) units). Addresses are physical.
struct Scanout {
  bool enabled = false, interlaced = false;
  uint32_t top = 0, bottom = 0;      // field base addresses (YUYV 4:2:2)
  uint32_t width = 0;                // pixels per line
  uint32_t field_lines = 0;          // active lines per field
  uint32_t stride = 0;               // bytes from one line of a field to the next
  bool operator==(const Scanout&) const = default;
};
Scanout vi_scanout();
// Called on the guest thread at every retrace (frame count since boot).
void vi_set_retrace_hook(void (*fn)(uint64_t frame));
uint64_t vi_frames();  // retraces since boot
void ai_init();        // runtime/hw/ai.cpp
uint32_t ai_dsp_rate(); // AI DMA (DSP output) sample rate from AICR
void dsp_init();       // runtime/hw/dsp.cpp
}  // namespace wrc::hw
