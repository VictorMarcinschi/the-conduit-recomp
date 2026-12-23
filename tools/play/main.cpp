// TheConduit.exe: the one program a release ships next to recomplauncher.json (docs/PACKAGING.md "RecompLauncher").
// The game itself (build\release\conduit.exe) is built on the player's PC from their own extracted disc, so this
// program does two things and nothing else; our own code only, nothing from the game disc:
//
//   TheConduit.exe --prepare [--game=<folder>] [--jobs=<n>]
//       the setup step: runs tools\installer\setup.ps1 -Launcher without a window and passes its output on
//       (progress lines, the reason last when it stops). --game is the extracted DATA partition; without it the
//       files already in gamedata\extracted are used (a rebuild after an update).
//   TheConduit.exe [--set=WRC_NAME=value ...] [game options ...]
//       starts the built game with the remaining options and waits for it. --set=WRC_* sets one of the game's
//       switches for this run (the settings RecompLauncher shows). With RECOMPLAUNCHER_DATA set (the game was
//       started by a launcher), saves go to <data>\user and the log to <data>\logs\game.log (the last five kept)
//       unless --user / --log are given.
//
// Without a launcher nothing changes: setup.cmd and play.cmd work as before and never use this program.
#include <windows.h>
#include <shellapi.h>

#include <string>
#include <vector>

namespace {

std::wstring g_dir;  // the folder of this program (the release folder)

std::wstring quote(const std::wstring& a) {  // one argument for CommandLineToArgvW / the C runtime
  if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
  std::wstring r = L"\"";
  size_t bs = 0;
  for (wchar_t c : a) {
    if (c == L'\\') { bs++; continue; }
    if (c == L'"') { r.append(bs * 2 + 1, L'\\'); r += L'"'; bs = 0; continue; }
    r.append(bs, L'\\');
    bs = 0;
    r += c;
  }
  r.append(bs * 2, L'\\');
  return r + L"\"";
}

bool starts_with(const std::wstring& s, const wchar_t* p) { return s.rfind(p, 0) == 0; }

std::wstring env(const wchar_t* name) {
  wchar_t buf[32768];
  DWORD n = GetEnvironmentVariableW(name, buf, 32768);
  return (n && n < 32768) ? std::wstring(buf, n) : std::wstring();
}

bool exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

// runs a command line, waits, returns its exit code; with_std passes our own stdin / stdout / stderr on
int run(std::wstring cmd, bool with_std, DWORD flags) {
  STARTUPINFOW si{};
  si.cb = sizeof si;
  BOOL inherit = FALSE;
  if (with_std) {
    HANDLE h[3] = {GetStdHandle(STD_INPUT_HANDLE), GetStdHandle(STD_OUTPUT_HANDLE), GetStdHandle(STD_ERROR_HANDLE)};
    for (HANDLE x : h)
      if (x && x != INVALID_HANDLE_VALUE) SetHandleInformation(x, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = h[0];
    si.hStdOutput = h[1];
    si.hStdError = h[2];
    inherit = TRUE;
  }
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, inherit, flags, nullptr, g_dir.c_str(), &si, &pi))
    return -1;
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return int(code);
}

void say(const std::string& line) {  // to the launcher (stdout), when there is one
  HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
  if (!out || out == INVALID_HANDLE_VALUE) return;
  std::string l = line + "\n";
  DWORD n;
  WriteFile(out, l.data(), DWORD(l.size()), &n, nullptr);
}

int prepare(const std::vector<std::wstring>& args) {
  std::wstring ps = g_dir + L"\\tools\\installer\\setup.ps1";
  if (!exists(ps)) {
    say("This folder is incomplete: tools\\installer\\setup.ps1 is missing. Install the game again.");
    return 2;
  }
  std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File " + quote(ps) + L" -Launcher";
  for (const auto& a : args) {
    if (starts_with(a, L"--game=")) cmd += L" -GameFolder " + quote(a.substr(7));
    else if (starts_with(a, L"--jobs=")) cmd += L" -Jobs " + quote(a.substr(7));
    else { say("unknown setup option (ignored)"); }
  }
  int rc = run(cmd, true, CREATE_NO_WINDOW);
  if (rc == -1) {
    say("Windows PowerShell could not be started; it is part of Windows 10 and 11.");
    return 2;
  }
  return rc;
}

int play(const std::vector<std::wstring>& args) {
  std::wstring exe = g_dir + L"\\build\\release\\conduit.exe";
  if (!exists(exe)) {
    say("The game is not built on this PC yet: run setup.cmd in this folder, or set it up in RecompLauncher.");
    MessageBoxW(nullptr,
                L"The Conduit is not built on this PC yet.\n\nRun setup.cmd in this folder (it builds the game from your "
                L"own extracted disc), or set the game up in RecompLauncher.",
                L"The Conduit", MB_OK | MB_ICONINFORMATION);
    return 3;
  }
  std::wstring cmd = quote(exe);
  bool user = false, log = false;
  for (const auto& a : args) {
    if (starts_with(a, L"--set=WRC_")) {  // one of the game's switches, for this run only
      size_t eq = a.find(L'=', 6);
      if (eq != std::wstring::npos) SetEnvironmentVariableW(a.substr(6, eq - 6).c_str(), a.substr(eq + 1).c_str());
      continue;
    }
    if (a == L"--user") user = true;
    if (a == L"--log") log = true;
    cmd += L" " + quote(a);
  }
  std::wstring data = env(L"RECOMPLAUNCHER_DATA");
  if (!data.empty()) {
    if (!user) {
      CreateDirectoryW(data.c_str(), nullptr);
      cmd += L" --user " + quote(data + L"\\user");
    }
    if (!log) {
      std::wstring dir = data + L"\\logs";
      CreateDirectoryW(data.c_str(), nullptr);
      CreateDirectoryW(dir.c_str(), nullptr);
      for (int i = 4; i >= 1; i--) {  // game.log -> game.1.log ... game.4.log: the last five runs
        std::wstring from = dir + (i == 1 ? std::wstring(L"\\game.log") : L"\\game." + std::to_wstring(i - 1) + L".log");
        std::wstring to = dir + L"\\game." + std::to_wstring(i) + L".log";
        if (exists(from)) MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING);
      }
      cmd += L" --log " + quote(dir + L"\\game.log");
    }
  }
  int rc = run(cmd, false, 0);
  return rc == -1 ? 4 : rc;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
  wchar_t path[32768];
  DWORD n = GetModuleFileNameW(nullptr, path, 32768);
  g_dir.assign(path, n);
  g_dir.resize(g_dir.find_last_of(L"\\/"));
  int argc = 0;
  wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  std::vector<std::wstring> args;
  for (int i = 1; i < argc; i++) args.emplace_back(argv[i]);
  LocalFree(argv);
  if (!args.empty() && args[0] == L"--prepare") return prepare({args.begin() + 1, args.end()});
  return play(args);
}
