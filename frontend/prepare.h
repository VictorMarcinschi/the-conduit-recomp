// The set-up: runs tools/installer/setup.ps1 -Launcher, which makes the game from the player's extracted disc (docs/LAUNCHER.md).
#pragma once
#include <windows.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

#include "game.h"

namespace fe {
// The set-up's choices. `game`: a disc image, the extracted folder or an archive; empty: the files already in
// gamedata\extracted (a rebuild after an update). `tool`: DolphinTool.exe for images, empty to let the set-up find it.
// `install`, `accept`: the build tools it may install (vs, vulkan, dolphin), and whose licence terms the player accepted.
struct SetupArgs {
  std::string game, tool, jobs, install, accept;
};
// Without a window, its lines passed on (RecompLauncher's protocol); returns the exit code.
int run_prepare(const Paths& p, const SetupArgs& args);

struct Setup {  // the same in the background for the launcher's own page
  enum State { kIdle, kRunning, kDone, kFailed };
  State state = kIdle;
  std::string text;
  float progress = 0;
  bool needs_tool = false;  // it failed because DolphinTool.exe was not found
  std::string missing;      // it failed because these build tools are missing ("vs,vulkan")
  SetupArgs args;           // what start() was given

  void start(const Paths& p, const SetupArgs& args);
  bool poll();  // main thread, every frame; true when it has just ended
  void stop();  // ends the set-up and everything it started
  ~Setup() { stop(); }

 private:
  void read(HANDLE pipe, HANDLE process);
  std::thread reader_;
  HANDLE job_ = nullptr;
  std::mutex mu_;
  std::string line_, last_, missing_;
  float at_ = 0;
  bool tool_ = false;
  std::atomic<int> code_{-1};
};
}  // namespace fe
