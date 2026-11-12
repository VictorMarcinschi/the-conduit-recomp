// Native AX microcode (DSP) for the Wii AX library of RCJP8P (SDK 2008): runs the command lists
// the CPU sends every 3 ms (96 samples at 32 kHz). runtime/hw/dsp.cpp hands it the lists.
#pragma once
#include <cstdint>

namespace wrc::audio {

// Runs one command list (guest address). Returns false on an unknown command (logged).
bool ax_run_list(uint32_t list_addr);

struct AxStats {
  uint64_t lists = 0, voices = 0, samples = 0;
};
const AxStats& ax_stats();
// The AI DMA started playing the buffer at `phys` (dev counters for repeated / skipped mixes).
void ax_output_played(uint32_t phys);

}  // namespace wrc::audio
