// GX frame capture (Phase 5). A capture holds one frame of the GP command stream, from right
// after EFB->XFB copy N-1 to copy N, with the register state at its start, every memory range
// the commands read (content at the moment of use, de-duplicated by hash) and the end state.
// tools/gxreplay loads it and runs the same commands through gx_core.
//
// File (little-endian, own format): "WGXC", u32 version, u64 xfb copy N, u64 VI frame, then
// records: u8 type
//   1 STATE  GxState (start), then TMEM (kTmemSize bytes)
//   2 MEM    u32 phys, u32 size, u64 hash, u8 has_data, [size bytes if has_data]
//   3 CMD    u32 length, bytes (one top-level command)
//   4 END    GxState (end), u64 draws, u64 vertices, u64 display lists
// Trigger: WRC_CAPTURE=N[,N...] (XFB copy numbers), WRC_CAPTURE_COUNT=k (k frames from each N).
// Files: <run folder>/captures/frame_N.gxcap.
#pragma once
#include <cstdint>

namespace wrc::gx {

constexpr uint32_t kCaptureVersion = 2;  // 2: GxState.konst, TMEM after the start state
enum CaptureRecord : uint8_t { kRecState = 1, kRecMem = 2, kRecCmd = 3, kRecEnd = 4 };

void capture_init();  // runtime: reads the trigger, installs the command / memory hooks
// Capture the next `count` frames (F12 in the window, the renderer's dark-frame trigger). Any thread.
void capture_request_next(int count);

uint64_t capture_hash(const uint8_t* p, uint32_t n);  // FNV-1a 64

}  // namespace wrc::gx
