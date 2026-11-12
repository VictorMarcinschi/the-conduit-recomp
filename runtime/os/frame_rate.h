// Frame rate: the engine's own 60 fps mode behind WRC_FPS=60 (runtime/os/frame_rate.cpp).
#pragma once

namespace wrc::os {
// After the DOL is loaded, before __start: applies WRC_FPS and starts the game-speed probe.
void frame_rate_init();
}  // namespace wrc::os
