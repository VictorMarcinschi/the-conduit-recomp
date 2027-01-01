#include "game.h"

#include <shobjidl.h>

#include <cstdio>
#include <filesystem>
#include <vector>

namespace fs = std::filesystem;

namespace fe {
std::wstring wide(const std::string& s) {
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
  std::wstring w(size_t(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
  return w;
}
std::string utf8(const std::wstring& s) {
  const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0, nullptr, nullptr);
  std::string r(size_t(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), r.data(), n, nullptr, nullptr);
  return r;
}

namespace {
std::string env(const wchar_t* name) {
  wchar_t b[32768];
  const DWORD n = GetEnvironmentVariableW(name, b, 32768);
  return n && n < 32768 ? utf8(std::wstring(b, n)) : std::string();
}
}  // namespace

bool exists(const std::string& p) { return GetFileAttributesW(wide(p).c_str()) != INVALID_FILE_ATTRIBUTES; }
std::wstring quote(const std::string& arg) {
  const std::wstring a = wide(arg);
  if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
  std::wstring r = L"\"";
  size_t bs = 0;
  for (wchar_t c : a) {
    if (c == L'\\') { ++bs; continue; }
    r.append(c == L'"' ? bs * 2 + 1 : bs, L'\\');
    bs = 0;
    r += c;
  }
  r.append(bs * 2, L'\\');
  return r + L"\"";
}

Paths find_paths(const std::string& user) {
  wchar_t b[32768];
  const DWORD n = GetModuleFileNameW(nullptr, b, 32768);
  fs::path dir = fs::path(std::wstring(b, n)).parent_path();
  // beside the scripts in a release; in build\release while developing
  for (fs::path d = dir; ; d = d.parent_path()) {
    if (exists(utf8((d / L"tools/installer/setup.ps1").wstring()))) {
      dir = d;
      break;
    }
    if (d == d.parent_path()) break;
  }
  Paths p;
  p.root = utf8(dir.wstring());
  p.game = p.root + "\\build\\release\\conduit.exe";
  p.disc = p.root + "\\gamedata\\extracted";
  const std::string data = env(L"RECOMPLAUNCHER_DATA");
  p.user = !user.empty() ? user : !data.empty() ? data + "\\user" : p.root + "\\userdata";
  p.logs = !data.empty() ? data + "\\logs" : p.user + "\\logs";
  return p;
}

namespace {
// like setup.ps1's Find-GameRoot: the folder itself, DATA below it, or any one folder below it
std::string game_root(const std::string& dir) {
  for (const std::string& d : {dir, dir + "\\DATA"})
    if (exists(d + "\\sys\\main.dol")) return d;
  std::error_code ec;
  for (fs::directory_iterator it(fs::path(wide(dir)), ec), end; !ec && it != end; it.increment(ec)) {
    const std::string d = utf8(it->path().wstring());
    if (exists(d + "\\sys\\main.dol")) return d;
  }
  return {};
}
}  // namespace

std::string disc_folder(const Paths& p) {
  const std::string d = game_root(p.disc);
  if (!d.empty()) return d;
  wchar_t b[32768];  // setup.cmd -InPlace: elsewhere
  const DWORD m = GetPrivateProfileStringW(L"items", L"game_external", L"", b, 32768, wide(p.root + "\\gamedata\\install_manifest.ini").c_str());
  return m && b[1] == L':' ? game_root(utf8(std::wstring(b, m))) : std::string();
}

std::string place_problem(const Paths& p) {
  if (!exists(p.root + "\\tools\\installer\\setup.ps1"))
    return "TheConduit.exe is here without the files it needs. Unpack the whole ZIP file into a folder of its own, for example "
           "D:\\Games\\The Conduit, and start it from there.";
  // started from inside an archive: the archive program unpacks to the temporary folder and deletes that when it closes
  const auto full = [](const std::wstring& s) {
    wchar_t b[32768];
    const DWORD n = GetLongPathNameW(s.c_str(), b, 32768);  // (TEMP is often a short name, C:\Users\LONGNA~1)
    return n && n < 32768 ? std::wstring(b, n) : s;
  };
  wchar_t t[MAX_PATH + 2];
  const DWORD n = GetTempPathW(MAX_PATH + 2, t);
  const std::wstring temp = n && n < MAX_PATH + 2 ? full(t) : std::wstring(), root = full(wide(p.root)) + L"\\";
  if (temp.size() > 3 && _wcsnicmp(root.c_str(), temp.c_str(), temp.size()) == 0)
    return "This is a temporary folder, which can be deleted at any time, with the game and your saves in it. Close this program, "
           "unpack the ZIP file into a folder of its own, for example D:\\Games\\The Conduit, and start it from there.";
  return {};
}

std::string not_ready_reason(const Paths& p) {
  if (!exists(p.game)) return "The game program is missing: " + p.game + ". If your antivirus removed it, restore it there, then set up again.";
  if (disc_folder(p).empty()) return "The game files are missing: there is no sys\\main.dol in " + p.disc + ". Choose your copy of the game again.";
  return {};
}

bool launch_game(const Paths& p, const std::string& extra, Launch* out, std::string* err) {
  std::error_code ec;
  const fs::path logs = fs::path(wide(p.logs));
  fs::create_directories(logs, ec);
  for (int i = 4; i >= 1; --i) {  // the last five runs: game.log, game.1.log ... game.4.log
    const fs::path from = logs / (i == 1 ? L"game.log" : L"game." + std::to_wstring(i - 1) + L".log");
    if (fs::exists(from, ec)) fs::rename(from, logs / (L"game." + std::to_wstring(i) + L".log"), ec);
  }
  out->log = utf8((logs / L"game.log").wstring());
  std::wstring cmd = quote(p.game) + L" --gamedata " + quote(disc_folder(p)) + L" --user " + quote(p.user) + L" --log " + quote(out->log) + wide(extra);
  STARTUPINFOW si{sizeof si};
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(wide(p.game).c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, wide(p.root).c_str(), &si, &pi)) {
    *err = "Windows could not start " + p.game + " (error " + std::to_string(GetLastError()) + ").";
    return false;
  }
  CloseHandle(pi.hThread);
  out->process = pi.hProcess;
  out->pid = pi.dwProcessId;
  return true;
}

std::string exit_reason(const Launch& l, DWORD code) {
  std::string last;
  if (FILE* f = _wfopen(wide(l.log).c_str(), L"rb")) {  // the last line that says what went wrong
    char b[1024];
    while (std::fgets(b, sizeof b, f)) {
      const std::string s = b;
      size_t i = s.find("] ERR ");
      if (i != std::string::npos) i += 6;
      if (i == std::string::npos) continue;
      const std::string m = s.substr(i, s.find_last_not_of("\r\n") + 1 - i);
      if (m.rfind("CRASH", 0) == 0) { last = m; break; }
      if (m.empty() || m[0] == ' ' || m.rfind("---", 0) == 0 || m.rfind("exiting", 0) == 0) continue;  // state dumps
      last = m;
    }
    std::fclose(f);
  }
  char c[32];
  std::snprintf(c, sizeof c, code > 0xFFFF ? "0x%08lX" : "%lu", (unsigned long)code);
  return (last.empty() ? std::string("exit code ") + c : last) + ". Details: " + l.log;
}

namespace {
bool pick(HWND owner, const char* title, const char* kind, const char* patterns, std::string* out) {
  bool ok = false;
  const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  IFileOpenDialog* d = nullptr;
  if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) {
    DWORD o = 0;
    d->GetOptions(&o);
    d->SetOptions(o | FOS_FORCEFILESYSTEM | (patterns ? FOS_FILEMUSTEXIST : FOS_PICKFOLDERS));
    if (patterns) {
      const std::wstring k = wide(kind), p = wide(patterns);
      const COMDLG_FILTERSPEC f[] = {{k.c_str(), p.c_str()}, {L"All files", L"*.*"}};
      d->SetFileTypes(2, f);
    }
    d->SetTitle(wide(title).c_str());
    IShellItem* it = nullptr;
    if (SUCCEEDED(d->Show(owner)) && SUCCEEDED(d->GetResult(&it))) {
      PWSTR w = nullptr;
      if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &w))) {
        *out = utf8(w);
        CoTaskMemFree(w);
        ok = true;
      }
      it->Release();
    }
    d->Release();
  }
  if (SUCCEEDED(co)) CoUninitialize();
  return ok;
}
}  // namespace

bool pick_folder(HWND owner, const char* title, std::string* out) { return pick(owner, title, nullptr, nullptr, out); }
bool pick_file(HWND owner, const char* title, const char* kind, const char* patterns, std::string* out) {
  return pick(owner, title, kind, patterns, out);
}
}  // namespace fe
