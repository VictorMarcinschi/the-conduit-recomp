// The set-up: runs tools/installer/setup.ps1 -Launcher, which makes the game from the player's extracted disc (docs/LAUNCHER.md).
#pragma once
#include <windows.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

#include "game.h"

namespace fe {
// Without a window, its lines passed on (RecompLauncher's protocol); returns the exit code. No folder: the files
// already in gamedata\extracted (a rebuild after an update). `game`: a disc image, the extracted folder or an archive;
// `tool`: DolphinTool.exe for images, empty to let the set-up find it.
int run_prepare(const Paths& p, const std::string& game, const std::string& tool, const std::string& jobs);

struct Setup {  // the same in the background for the launcher's own page
  enum State { kIdle, kRunning, kDone, kFailed };
  State state = kIdle;
  std::string text;
  float progress = 0;
  bool needs_tool = false;  // it failed because DolphinTool.exe was not found
  std::string game;         // what start() was given

  void start(const Paths& p, const std::string& game, const std::string& tool = "");
  bool poll();  // main thread, every frame; true when it has just ended
  void stop();  // ends the set-up and everything it started
  ~Setup() { stop(); }

 private:
  void read(HANDLE pipe, HANDLE process);
  std::thread reader_;
  HANDLE job_ = nullptr;
  std::mutex mu_;
  std::string line_, last_;
  float at_ = 0;
  bool tool_ = false;
  std::atomic<int> code_{-1};
};
}  // namespace fe
