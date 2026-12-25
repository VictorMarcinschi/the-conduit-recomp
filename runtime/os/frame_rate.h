// Frame rate: the engine's own 60 fps mode behind WRC_FPS=60 (runtime/os/frame_rate.cpp).
#pragma once

namespace wrc::os {
// After the DOL is loaded, before __start: applies WRC_FPS and starts the game-speed probe.
void frame_rate_init();
// Guest thread, every input poll (100 Hz): with WRC_IDLE_FPS=20|30 the engine runs at that rate while
// the pause menu is up and nothing was pressed or moved for 30 s; any input or unpausing ends it.
void frame_rate_idle(bool paused, bool active);
}  // namespace wrc::os
