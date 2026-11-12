// Host audio output: what the AI DMA plays (16-bit big-endian stereo frames) goes to the default
// Windows device through WASAPI shared mode. WRC_MUTE=1 (headless runs) keeps the device closed.
#pragma once
#include <cstdint>

namespace wrc::audio {

void audio_out_init(uint32_t rate);
// One AI DMA block: `bytes` of big-endian interleaved s16 frames.
void audio_out_push(const uint8_t* be_frames, uint32_t bytes, uint32_t rate);
uint64_t audio_underruns();  // times the output ran dry (logged with the AX line)

}  // namespace wrc::audio
