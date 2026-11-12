// Frame rate (docs/PERFORMANCE.md "60 fps"). The engine has its own frame-rate setting
// (sym::EngineFrameRate, an .sdata word: 30 on the disc, 20 / 30 / 60 accepted by its settings
// code, case 0x61 of FUN_8008BD5C). Its init derives everything from it before the main loop:
// the limiter target (main loop 0x8005E548 spins on OSGetTime / OSYieldThread until 1 / fps s),
// the int fps, the retraces per frame (3 / 2 / 1) and the first time step. Game time does not
// assume a rate: every frame FUN_800DD6E8 sets dt = measured frame time (us * 1e-6, at most
// 1 / 15 s) and adds it to the game clock (sym::GameClock).
//
// WRC_FPS=60 sets the setting to 60 before __start, so the engine runs its own 60 fps mode; the
// value and the init's code bytes are checked first (ground rule 3). Default (unset / 30): the
// disc's 30. WRC_FPS_PROBE=1 (on whenever WRC_FPS is set) logs every 5 s the game clock against
// wall time (x1.0000 = correct game speed), the last dt and the setting (scripts may change it).
#include "os/frame_rate.h"

#include <windows.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <thread>

#include "core/log.h"
#include "cpu/guest.h"
#include "os/title_symbols.h"

namespace wrc::os {
namespace {
uint32_t be32(uint32_t ea) {
  uint32_t v;
  std::memcpy(&v, host(ea), 4);
  return bswap32(v);
}
float bef(uint32_t ea) {
  uint32_t v = be32(ea);
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}

// FUN_8005F398 + 0x48 .. + 0xA4: the switch on the setting (lwz r0, EngineFrameRate(r13);
// cmpwi 30 / 20 / 60; stores of the int fps and the float limiter target).
const uint32_t kInitWords[] = {0x800D8180, 0x2C00001E, 0x41820034, 0x40800010, 0x2C000014, 0x41820014,
                               0x48000048, 0x2C00003C, 0x41820030, 0x4800003C, 0xC0028558, 0x38000014,
                               0x900DBB78, 0xD00DBB7C, 0x48000028, 0xC002855C, 0x3800001E, 0x900DBB78,
                               0xD00DBB7C, 0x48000014, 0xC0028560, 0x3800003C, 0x900DBB78, 0xD00DBB7C};
// FUN_800DD6E8 + 0x48 .. + 0x9C: dt = frame us * 1e-6, clamp 1/15 s, store dt * time scale.
const uint32_t kUpdateWords[] = {0xC0228C8C, 0xC8410018, 0xC0028C90, 0xEC421828, 0xEC2100B2, 0xFC010040,
                                 0xD03D317C, 0x40810008, 0xD01D317C, 0xC0228C94, 0x3C608062, 0xC01D317C,
                                 0x3863F800, 0xEC010032, 0xFC00001E, 0xD8010018, 0x8001001C, 0x90035248,
                                 0xC03D3008, 0xC01D317C, 0xEC010032, 0xD0035244};

bool words_match(uint32_t at, const uint32_t* w, size_t n, const char* what) {
  for (size_t i = 0; i < n; ++i)
    if (be32(at + 4 * uint32_t(i)) != w[i]) {
      log_write(LogLevel::Error, "frame rate: %s bytes differ at 0x%08X (0x%08X, expected 0x%08X): not this build",
                what, at + 4 * uint32_t(i), be32(at + 4 * uint32_t(i)), w[i]);
      return false;
    }
  return true;
}

void start_probe() {
  std::thread([] {
    using clock = std::chrono::steady_clock;
    auto last = clock::now();
    float last_game = bef(sym::GameClock);
    uint32_t last_setting = be32(sym::EngineFrameRate);
    for (;;) {
      std::this_thread::sleep_for(std::chrono::seconds(5));
      auto now = clock::now();
      double wall = std::chrono::duration<double>(now - last).count();
      float game = bef(sym::GameClock), dt = bef(sym::GameFrameDt);
      uint32_t setting = be32(sym::EngineFrameRate);
      if (setting != last_setting)
        log_write(LogLevel::Warn, "frame rate: the game changed its setting %u -> %u", last_setting, setting);
      log_write(LogLevel::Info, "frame rate: setting %u, game clock x%.4f of wall time (+%.3f s in %.3f s), dt %.2f ms",
                setting, wall > 0 ? (game - last_game) / wall : 0.0, game - last_game, wall, dt * 1000.0);
      last = now;
      last_game = game;
      last_setting = setting;
    }
  }).detach();
}
}  // namespace

void frame_rate_init() {
  const char* e = std::getenv("WRC_FPS");
  int fps = e && *e ? std::atoi(e) : 30;
  const char* pe = std::getenv("WRC_FPS_PROBE");
  bool probe = (e && *e) || (pe && *pe == '1');
  if (fps != 30) {
    if (fps != 60) {
      log_write(LogLevel::Warn, "frame rate: WRC_FPS=%d not supported (30 or 60): staying at 30", fps);
    } else if (be32(sym::EngineFrameRate) != 30) {
      log_write(LogLevel::Error, "frame rate: setting at 0x%08X is %u, expected 30: not this build, staying at 30",
                sym::EngineFrameRate, be32(sym::EngineFrameRate));
    } else if (words_match(sym::EngineFrameRateInit + 0x48, kInitWords, std::size(kInitWords), "frame-rate init") &&
               words_match(sym::EngineFrameUpdate + 0x48, kUpdateWords, std::size(kUpdateWords), "frame update")) {
      uint32_t v = bswap32(60u);
      std::memcpy(host(sym::EngineFrameRate), &v, 4);
      log_write(LogLevel::Info, "frame rate: engine set to its 60 fps mode (WRC_FPS=60)");
    }
  }
  if (probe) start_probe();
}

}  // namespace wrc::os
