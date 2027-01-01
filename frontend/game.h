// Where things are, starting the game, and why it ended (docs/LAUNCHER.md).
#pragma once
#include <windows.h>

#include <string>

namespace fe {
constexpr int kExitNotBuilt = 3;     // the set-up has not run yet (recomplauncher.json "exit_codes")
constexpr int kExitCannotStart = 4;   // Windows could not start the game program
constexpr int kExitQuit = 10;         // "Quit to Desktop" in the game started from our menu (WRC_QUIT_CODE): close as well

std::wstring wide(const std::string& s);
std::string utf8(const std::wstring& s);
std::wstring quote(const std::string& arg);  // one argument for a command line
bool exists(const std::string& path);

struct Paths {
  std::string root;  // the program's folder
  std::string game;  // the built game program
  std::string disc;  // gamedata\extracted; the game itself is in disc_folder()
  std::string user;  // settings, saves
  std::string logs;  // game.log of the last five runs
};
Paths find_paths(const std::string& user);
// The folder with sys and files, looked for where setup.ps1 (Find-GameRoot) accepts it; empty: no game files yet.
std::string disc_folder(const Paths& p);
std::string not_ready_reason(const Paths& p);  // what is missing to play, a sentence for the player; empty: ready
std::string place_problem(const Paths& p);     // why this folder is a bad place for the game, for the player; empty: it is fine
inline bool game_ready(const Paths& p) { return not_ready_reason(p).empty(); }

struct Launch {
  HANDLE process = nullptr;
  DWORD pid = 0;
  std::string log;
};
// Starts the game, which reads settings.ini itself; `extra` is appended to its command line and wins over ours.
bool launch_game(const Paths& p, const std::string& extra, Launch* out, std::string* err);
std::string exit_reason(const Launch& l, DWORD code);  // one sentence for the player
bool pick_folder(HWND owner, const char* title, std::string* out);
// `patterns`: "*.iso;*.wbfs", called `kind` in the dialog
bool pick_file(HWND owner, const char* title, const char* kind, const char* patterns, std::string* out);
}  // namespace fe
