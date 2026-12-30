// Installation wizard (setup.exe) of The Conduit for Windows (Wii, PAL, RCJP8P; static recompilation).
//
// A Win32 Aero wizard (PropertySheet, PSH_AEROWIZARD) that collects every input on its own
// pages, checks the prerequisites live, runs tools\installer\setup.ps1 as a non-interactive engine (-Wizard) and
// shows its output in a terminal view. The engine's marker lines (##STEP, ##PROGRESS, ##STOP, ##RESULT, ##DONE)
// drive the step list, the progress bar and the page flow. Our own code only: nothing from the game disc.
// Built by tools\installer\make_package.ps1 into the package (Visual Studio may not exist on the user's PC yet;
// it is one of the prerequisites). docs/PACKAGING.md.
//
//   setup.exe                       the wizard
//   setup.exe --preview <dir>       every page to PNG (sample data), no interaction; --preview-dpi 96 for 100 %
//   setup.exe --auto ...            tests: answers from the command line, Next pressed by itself (see usage())
//   setup.exe --uninstall           the uninstall wizard (tools\installer\uninstall.ps1 as its engine; it first
//                                   copies itself to %TEMP% and runs from there); --uninstall --preview <dir>
//
// What it does not have: no disc key and no decrypt page (a disc image is extracted by the user's own
// DolphinTool; this project never decrypts); the game files page offers the files already in gamedata\extracted, a
// disc image / archive / folder brought in, or a folder read in place; the
// prerequisites check Vulkan (a 1.3 device, ray queries) and the Vulkan SDK instead of Direct3D 12, plus Python;
// the options page offers the PC additions (all ticked = the game's own PC defaults, launcher/main.cpp
// apply_pc_defaults); 6 engine steps; the uninstall keeps saves and game files unless the user unticks them.
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <tlhelp32.h>
#include <wincodec.h>
#include <bcrypt.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <tuple>
#include <cstdio>
#include <share.h>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "resource.h"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comdlg32.lib")

// the title (one game)
#define T_NAME L"The Conduit"
#define T_ID L"RCJP8P"
#define T_SHORTCUT_NAME L"The Conduit"
#define T_UNINSTALL_NAME L"The Conduit for Windows"
#define T_TIME_BUILD L"2-10 minutes"
#define T_TIME_TOTAL L"5 to 15 minutes"
static const double kGameGB = 2.5, kBuildGB = 1.5, kBaseGB = 0.5;

using std::wstring;
using std::string;
using std::vector;

// ------------------------------------------------------------------------------------------------------
// state
enum class Src { Extracted = 0, Copy = 1, InPlace = 2 };
enum class St { Pass, Warn, Fail, Info, Running, Pending };

struct Choices {
    Src src = Src::Copy;
    wstring folder, userdir = L"userdata";
    int jobs = 0;
    // the PC additions (60 fps + fullscreen on, ray tracing off = the game's own PC defaults); res: 0 auto, 1 720p, 2 1080p, 3 1440p, 4 4k, 5 the Wii's
    bool fps60 = true, fullscreen = true, ao = false, gi = false, shadows = false;
    int res = 0;
};

struct Check {
    St st;
    wstring title, detail;
};

struct StepInfo {
    St st = St::Pending;
    ULONGLONG t0 = 0, dur = 0;
};

static const wchar_t* kStepNames[8] = {L"", L"Check this computer", L"Tools and recompiler", L"Game files",
                                       L"Recompile the game code", L"Build the game", L"Finish", L""};
static const wchar_t* kStepDesc[8] = {
    L"",
    L"Windows, the processor, memory, disk space and the graphics card. A few seconds.",
    L"Checks Visual Studio and the Vulkan SDK, then builds the recompiler. A few minutes the first time.",
    L"Extracts or copies your game files if you chose that, then checks every one of them (size and SHA-1) against "
    L"your disc's version. About a minute.",
    L"Translates the game's Wii code (main.dol, PowerPC) into C++. Seconds.",
    L"Compiles the game. This is the long one: " T_TIME_BUILD L", depending on the processor. The PC stays usable, "
    L"but slower.",
    L"Creates your saves folder, play.cmd and the shortcut icon made from your disc's banner.",
    L""};
// the uninstall engine's steps (tools\installer\uninstall.ps1)
static const wchar_t* kUnStepNames[5] = {L"", L"Check the folder", L"Remove the files", L"Shortcuts, Settings > Apps",
                                         L"Finish"};
static const wchar_t* kUnStepDesc[5] = {
    L"", L"Reads the install record and checks that the game is not running from this folder.",
    L"Removes what the installation made and you did not choose to keep. Links are removed as links; nothing outside "
    L"the folder is touched.",
    L"Removes the shortcuts that point into this folder and the entry in Settings > Apps.",
    L"Writes README-kept.txt next to what you kept, or removes the folder when nothing is left."};
// the step list the progress page shows (install: 6 steps, uninstall: 4)
static const wchar_t* const* g_stepNames = kStepNames;
static const wchar_t* const* g_stepDesc = kStepDesc;
static int g_nSteps = 6;

// uninstall: one thing the user may keep (or that always goes: the program)
struct UnItem {
    const wchar_t* id;      // program, saves, game (the engine's -Keep names)
    wstring label;
    vector<wstring> paths;  // full paths inside the install folder
    vector<wstring> outside;  // recorded, outside the folder or behind a link: never touched
    uint64_t bytes = 0, files = 0;
    bool present = false, keep = false;
};

struct App {
    HINSTANCE hi = nullptr;
    HWND sheet = nullptr;
    wstring root, exeDir, version;
    Choices ch;
    // machine
    int threads = 1;
    double ramGB = 0, freeGB = -1;
    wstring winName, cpuName, gpuNames, vsPath, vsName, sdkVer, vkSdk, vkSdkVer, python;
    bool vsAny = false, vsVc = false, vsClang = false, vsCmake = false, sdk = false, avx2 = false, vulkan = false,
         rayQuery = false, vkSdkOk = false;
    int dispW = 0, dispH = 0;
    vector<Check> checks;
    std::atomic<bool> checking{false};
    // the expected main.dol (tools\recomp\config\RCJP8P\extract_sha1.txt)
    string dolSha;
    uint64_t dolSize = 0;
    size_t expFiles = 0;
    // uninstall
    bool uninstall = false, fromTemp = false, manifestOk = false, sizing = false, registerApp = true;
    wstring unError, unRunning, unRemoved, unReadme, unKeptText, unScript, unLog, tempDir, autoKeep = L"saves,game",
        fwdArgs, resultFile;
    vector<UnItem> un;
    // run
    HANDLE job = nullptr, proc = nullptr, pipeRd = nullptr;
    std::thread reader;
    std::mutex mx;
    std::deque<string> q;
    std::atomic<bool> eof{false};
    bool running = false, cancelled = false, done = false;
    ULONGLONG runT0 = 0, exitSeen = 0;
    DWORD exitCode = 0;
    int curStep = 0;
    StepInfo steps[9];
    double prDone = 0, prTotal = 0;  // current step's progress (total 0 = busy)
    ULONGLONG prT0 = 0;
    double prD0 = 0;
    wstring stopText, transcript, wizLog, termPending;
    std::map<wstring, wstring> result;
    FILE* logf = nullptr;
    // options / tests
    bool preview = false, autoMode = false, offscreen = false, startGame = false;
    UINT previewDpi = 0;
    wstring snapDir, shortcutDir, engineExtra;
    int snapN = 0, exitResult = 2;
    int cancelAfter = 0;  // tests: --cancel-after <s> presses Cancel that long into a run
    int runCount = 0;
    ITaskbarList3* taskbar = nullptr;
    HFONT fBold = nullptr, fMono = nullptr, fSym = nullptr, fTitle = nullptr;
    int fontDpi = 0;
};
static App g;

enum { WM_APP_CHECKS = WM_APP + 1, WM_APP_REFRESH, WM_APP_AUTO, WM_APP_SIZES };
enum { TIMER_RUN = 1, TIMER_GAME = 3, TIMER_AUTO = 4, TIMER_SNAP = 5 };

// ------------------------------------------------------------------------------------------------------
// small helpers
static wstring widen(const string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}
static string narrow(const wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
static wstring fmt(const wchar_t* f, ...) {
    wchar_t buf[4096];
    va_list a;
    va_start(a, f);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, f, a);
    va_end(a);
    return buf;
}
static wstring trim(wstring s) {
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    size_t i = 0;
    while (i < s.size() && iswspace(s[i])) i++;
    s = s.substr(i);
    if (s.size() >= 2 && s.front() == L'"' && s.back() == L'"') s = s.substr(1, s.size() - 2);
    return s;
}
static bool exists(const wstring& p) { return !p.empty() && GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
static bool is_dir(const wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
static uint64_t file_size(const wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d)) return 0;
    return (uint64_t(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
}
static wstring join(const wstring& a, const wstring& b) {
    if (a.empty()) return b;
    return (a.back() == L'\\' || a.back() == L'/') ? a + b : a + L"\\" + b;
}
static wstring full_path(const wstring& p) {
    if (p.empty()) return p;
    wstring q = PathIsRelativeW(p.c_str()) ? join(g.root, p) : p;
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetFullPathNameW(q.c_str(), _countof(buf), buf, nullptr);
    return (n && n < _countof(buf)) ? wstring(buf) : q;
}
static wstring parent(const wstring& p) {
    size_t i = p.find_last_of(L"\\/");
    return i == wstring::npos ? wstring() : p.substr(0, i);
}
static wstring gb(double v) { return fmt(v >= 100 ? L"%.0f GB" : L"%.1f GB", v); }
static wstring thousands(uint64_t v) {
    wstring s = std::to_wstring(v), o;
    int n = 0;
    for (size_t i = s.size(); i-- > 0;) {
        o.insert(o.begin(), s[i]);
        if (++n % 3 == 0 && i) o.insert(o.begin(), L',');
    }
    return o;
}
static wstring minutes(ULONGLONG ms) {
    ULONGLONG s = ms / 1000;
    if (s < 60) return fmt(L"%llu s", s);
    if (s < 3600) return fmt(L"%llu min", s / 60);
    return fmt(L"%llu h %02llu min", s / 3600, (s / 60) % 60);
}
static wstring get_text(HWND h, int id) {
    HWND c = GetDlgItem(h, id);
    int n = GetWindowTextLengthW(c);
    wstring s(size_t(n) + 1, L'\0');
    GetWindowTextW(c, s.data(), n + 1);
    s.resize(size_t(n));
    return s;
}
static void set_text(HWND h, int id, const wstring& s) { SetDlgItemTextW(h, id, s.c_str()); }
static bool checked(HWND h, int id) { return IsDlgButtonChecked(h, id) == BST_CHECKED; }
static void check(HWND h, int id, bool on) { CheckDlgButton(h, id, on ? BST_CHECKED : BST_UNCHECKED); }
static wstring reg_str(HKEY root, const wchar_t* key, const wchar_t* val, DWORD flags = 0) {
    wchar_t buf[1024];
    DWORD n = sizeof(buf);
    if (RegGetValueW(root, key, val, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND | flags, nullptr, buf, &n) != ERROR_SUCCESS) return {};
    return buf;
}
static string read_file(const wstring& p, size_t max = 1 << 20) {
    HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                           nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    string s(max, '\0');
    DWORD n = 0;
    ReadFile(f, s.data(), DWORD(max), &n, nullptr);
    CloseHandle(f);
    s.resize(n);
    return s;
}
// SHA-1 (main.dol) / SHA-256 of a file, upper-case hex
static string file_hash(const wstring& p, const wchar_t* algo) {
    HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN,
                           nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    string out;
    if (BCryptOpenAlgorithmProvider(&alg, algo, nullptr, 0) == 0 && BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0) {
        vector<unsigned char> buf(1 << 20);
        DWORD n;
        while (ReadFile(f, buf.data(), DWORD(buf.size()), &n, nullptr) && n) BCryptHashData(h, buf.data(), n, 0);
        DWORD len = 0, got = 0;
        BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, (PUCHAR)&len, sizeof(len), &got, 0);
        vector<unsigned char> d(len ? len : 32);
        if (BCryptFinishHash(h, d.data(), ULONG(d.size()), 0) == 0) {
            char hx[3];
            for (unsigned char b : d) {
                sprintf_s(hx, "%02X", b);
                out += hx;
            }
        }
    }
    if (h) BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(f);
    return out;
}
// runs a program hidden and returns its standard output (used for vswhere)
static string capture(const wstring& cmd, DWORD timeoutMs = 20000) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return {};
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = nullptr;
    PROCESS_INFORMATION pi{};
    wstring c = cmd;
    string out;
    if (CreateProcessW(nullptr, c.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(wr);
        wr = nullptr;
        char buf[4096];
        DWORD n;
        while (ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n) out.append(buf, n);
        WaitForSingleObject(pi.hProcess, timeoutMs);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    if (wr) CloseHandle(wr);
    CloseHandle(rd);
    return out;
}
static wstring first_line(const string& s) {
    wstring w = widen(s);
    size_t i = w.find_first_of(L"\r\n");
    return trim(i == wstring::npos ? w : w.substr(0, i));
}
// size of a file or folder tree; links (junctions, symbolic links) are counted as entries, never entered
static void tree_size(const wstring& p, uint64_t& bytes, uint64_t& files, int depth = 0) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d)) return;
    if (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) { files++; return; }
    if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        bytes += (uint64_t(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
        files++;
        return;
    }
    if (depth > 64) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((L"\\\\?\\" + p + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) { files++; continue; }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) tree_size(p + L"\\" + n, bytes, files, depth + 1);
        else {
            bytes += (uint64_t(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
            files++;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}
static uint32_t fnv32(const wstring& s) {
    uint32_t h = 2166136261u;
    for (wchar_t c : s) { h ^= uint32_t(towlower(c)); h *= 16777619u; }
    return h;
}

// ------------------------------------------------------------------------------------------------------
// WRC_SETUP_TRACE=<file>: a line per stage (debugging)
static void trace(const wchar_t* what) {
    static wchar_t path[MAX_PATH] = L"?";
    if (path[0] == L'?' && !GetEnvironmentVariableW(L"WRC_SETUP_TRACE", path, MAX_PATH)) path[0] = 0;
    if (!path[0]) return;
    FILE* f = nullptr;
    _wfopen_s(&f, path, L"a");
    if (f) { fwprintf(f, L"%llu %s\n", GetTickCount64(), what); fclose(f); }
}

// ------------------------------------------------------------------------------------------------------
// fonts (derived from the page's dialog font, so they follow the DPI)
static void ensure_fonts(HWND page) {
    UINT dpi = GetDpiForWindow(page);
    if (g.fBold && g.fontDpi == int(dpi)) return;
    HFONT base = HFONT(SendMessageW(page, WM_GETFONT, 0, 0));
    LOGFONTW lf{};
    GetObjectW(base ? base : GetStockObject(DEFAULT_GUI_FONT), sizeof(lf), &lf);
    for (HFONT f : {g.fBold, g.fMono, g.fSym, g.fTitle})
        if (f) DeleteObject(f);
    LOGFONTW b = lf;
    b.lfWeight = FW_SEMIBOLD;
    g.fBold = CreateFontIndirectW(&b);
    LOGFONTW t = b;
    t.lfHeight = lf.lfHeight * 4 / 3;
    g.fTitle = CreateFontIndirectW(&t);
    LOGFONTW m = lf;
    wcscpy_s(m.lfFaceName, L"Consolas");
    m.lfPitchAndFamily = FIXED_PITCH | FF_MODERN;
    g.fMono = CreateFontIndirectW(&m);
    LOGFONTW s = lf;
    s.lfHeight = lf.lfHeight * 5 / 4;
    wcscpy_s(s.lfFaceName, L"Segoe UI Symbol");
    g.fSym = CreateFontIndirectW(&s);
    g.fontDpi = int(dpi);
}
static int scale(HWND h, int v) { return MulDiv(v, int(GetDpiForWindow(h)), 96); }

static COLORREF st_color(St s) {
    switch (s) {
        case St::Pass: return RGB(16, 124, 16);
        case St::Fail: return RGB(196, 43, 28);
        case St::Warn: return RGB(176, 106, 0);
        case St::Running: return RGB(0, 103, 192);
        default: return RGB(110, 110, 110);
    }
}
static const wchar_t* st_glyph(St s) {
    switch (s) {
        case St::Pass: return L"\u2714";
        case St::Fail: return L"\u2716";
        case St::Warn: return L"\u26A0";
        case St::Info: return L"\u2139";
        case St::Running: return L"\u25B6";
        default: return L"\u25CB";
    }
}

// ------------------------------------------------------------------------------------------------------
// the expected game files: tools\recomp\config\RCJP8P\extract_sha1.txt ("<sha1> <size> <path>"); the wizard
// checks main.dol live on the game files page, the engine checks every file
static void load_expected() {
    string s = read_file(join(g.root, L"tools\\recomp\\config\\RCJP8P\\extract_sha1.txt"));
    size_t p = 0;
    g.expFiles = 0;
    while (p < s.size()) {
        size_t e = s.find('\n', p);
        string line = s.substr(p, e == string::npos ? string::npos : e - p);
        p = e == string::npos ? s.size() : e + 1;
        if (line.empty() || line[0] == '#') continue;
        char sha[64], path[512];
        unsigned long long size = 0;
        if (sscanf_s(line.c_str(), "%63s %llu %511s", sha, unsigned(sizeof(sha)), &size, path, unsigned(sizeof(path))) == 3) {
            g.expFiles++;
            if (string(path) == "sys/main.dol") {
                g.dolSha = sha;
                for (auto& c : g.dolSha) c = char(toupper(c));
                g.dolSize = size;
            }
        }
    }
}

// ------------------------------------------------------------------------------------------------------
// prerequisites
// Vulkan without the SDK's headers (the wizard must build and run anywhere): the loader is loaded dynamically and
// only the few structures the check needs are declared, laid out as in vulkan_core.h.
namespace vk {
typedef void* Instance;
typedef void* PhysicalDevice;
typedef void(__stdcall* Void)();
struct AppInfo { int sType; const void* next; const char* name; uint32_t ver; const char* engine; uint32_t engineVer; uint32_t api; };
struct InstanceCI { int sType; const void* next; uint32_t flags; const AppInfo* app; uint32_t nLayers; const char* const* layers; uint32_t nExt; const char* const* ext; };
struct ExtProps { char name[256]; uint32_t spec; };
typedef Void(__stdcall* GetInstanceProcAddr)(Instance, const char*);
typedef int(__stdcall* CreateInstance)(const InstanceCI*, const void*, Instance*);
typedef void(__stdcall* DestroyInstance)(Instance, const void*);
typedef int(__stdcall* EnumPhys)(Instance, uint32_t*, PhysicalDevice*);
typedef void(__stdcall* GetProps)(PhysicalDevice, void*);
typedef int(__stdcall* EnumDevExt)(PhysicalDevice, const char*, uint32_t*, ExtProps*);
constexpr uint32_t kApi13 = (1u << 22) | (3u << 12);
}  // namespace vk
static void check_vulkan(wstring& names, bool& ok13, bool& rayQuery) {
    names.clear();
    ok13 = rayQuery = false;
    HMODULE dll = LoadLibraryW(L"vulkan-1.dll");
    if (!dll) return;
    auto gipa = vk::GetInstanceProcAddr(GetProcAddress(dll, "vkGetInstanceProcAddr"));
    auto create = gipa ? vk::CreateInstance(gipa(nullptr, "vkCreateInstance")) : nullptr;
    vk::Instance inst = nullptr;
    vk::AppInfo app{0, nullptr, "conduit-setup", 1, "wrc", 1, vk::kApi13};
    vk::InstanceCI ci{1, nullptr, 0, &app, 0, nullptr, 0, nullptr};
    if (create && create(&ci, nullptr, &inst) == 0 && inst) {
        auto destroy = vk::DestroyInstance(gipa(inst, "vkDestroyInstance"));
        auto enumPhys = vk::EnumPhys(gipa(inst, "vkEnumeratePhysicalDevices"));
        auto props = vk::GetProps(gipa(inst, "vkGetPhysicalDeviceProperties"));
        auto enumExt = vk::EnumDevExt(gipa(inst, "vkEnumerateDeviceExtensionProperties"));
        uint32_t n = 0;
        if (enumPhys && props && enumPhys(inst, &n, nullptr) == 0 && n) {
            vector<vk::PhysicalDevice> devs(n);
            enumPhys(inst, &n, devs.data());
            for (uint32_t i = 0; i < n; i++) {
                alignas(16) unsigned char pr[4096] = {};  // VkPhysicalDeviceProperties (824 bytes)
                props(devs[i], pr);
                uint32_t api = *(uint32_t*)pr;
                int type = *(int*)(pr + 16);  // 1 integrated, 2 discrete, 3 virtual, 4 CPU
                const char* name = (const char*)(pr + 20);
                if (type == 4) continue;
                bool rq = false;
                uint32_t ne = 0;
                if (enumExt && enumExt(devs[i], nullptr, &ne, nullptr) == 0 && ne) {
                    vector<vk::ExtProps> ex(ne);
                    enumExt(devs[i], nullptr, &ne, ex.data());
                    bool q = false, as = false;
                    for (auto& e : ex) {
                        q |= strcmp(e.name, "VK_KHR_ray_query") == 0;
                        as |= strcmp(e.name, "VK_KHR_acceleration_structure") == 0;
                    }
                    rq = q && as;
                }
                wstring one = fmt(L"%s (Vulkan %u.%u%s)", widen(name).c_str(), api >> 22, (api >> 12) & 0x3FF,
                                  rq ? L", ray queries" : L"");
                if (names.find(one) == wstring::npos) names += (names.empty() ? L"" : L", ") + one;
                if (api >= vk::kApi13) {
                    ok13 = true;
                    rayQuery |= rq;
                }
            }
        }
        if (destroy) destroy(inst, nullptr);
    }
    FreeLibrary(dll);
}
// VULKAN_SDK: this process, the user's or the machine's environment (an SDK installed while the wizard runs)
static void find_vulkan_sdk() {
    wchar_t buf[MAX_PATH];
    vector<wstring> cands;
    if (GetEnvironmentVariableW(L"VULKAN_SDK", buf, MAX_PATH)) cands.push_back(buf);
    cands.push_back(reg_str(HKEY_CURRENT_USER, L"Environment", L"VULKAN_SDK"));
    cands.push_back(reg_str(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment", L"VULKAN_SDK"));
    g.vkSdk.clear();
    g.vkSdkOk = false;
    for (auto& c : cands) {
        if (c.empty() || !exists(join(c, L"Include\\vulkan\\vulkan.h"))) continue;
        g.vkSdk = c;
        g.vkSdkOk = exists(join(c, L"Lib\\vulkan-1.lib")) && exists(join(c, L"Bin\\glslangValidator.exe"));
        g.vkSdkVer = c.substr(c.find_last_of(L"\\/") + 1);
        break;
    }
}
// Python 3.12 or newer (PEP 514 registry entries; the py launcher's own list)
static void find_python() {
    g.python.clear();
    int best = 0;
    for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        HKEY k;
        if (RegOpenKeyExW(root, L"SOFTWARE\\Python\\PythonCore", 0, KEY_READ, &k) != ERROR_SUCCESS) continue;
        wchar_t name[64];
        for (DWORD i = 0;; i++) {
            DWORD n = _countof(name);
            if (RegEnumKeyExW(k, i, name, &n, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
            int maj = 0, min = 0;
            if (swscanf_s(name, L"%d.%d", &maj, &min) != 2 || maj != 3 || min < 12 || min <= best) continue;
            wstring ip = reg_str(k, (wstring(name) + L"\\InstallPath").c_str(), nullptr);
            if (ip.empty() || !exists(join(ip, L"python.exe"))) continue;
            best = min;
            g.python = L"Python " + wstring(name) + L" in " + ip;
        }
        RegCloseKey(k);
    }
}

static void run_checks() {
    vector<Check> c;
    // Windows
    {
        typedef LONG(WINAPI * RtlGetVersion_t)(OSVERSIONINFOW*);
        OSVERSIONINFOW v{sizeof(v)};
        auto rgv = RtlGetVersion_t(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
        if (rgv) rgv(&v);
        wstring ed = reg_str(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"EditionID");
        wstring name = v.dwBuildNumber >= 22000 ? L"Windows 11" : L"Windows 10";
        g.winName = fmt(L"%s %s, 64-bit (build %lu)", name.c_str(), ed.c_str(), v.dwBuildNumber);
        bool ok = v.dwMajorVersion >= 10;
        c.push_back({ok ? St::Pass : St::Fail, L"Windows 10 or 11, 64-bit",
                     ok ? g.winName : L"This Windows is too old: the game needs Windows 10 or 11, 64-bit."});
    }
    // CPU
    {
        g.cpuName = trim(reg_str(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                                 L"ProcessorNameString"));
        g.threads = int(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
        g.avx2 = IsProcessorFeaturePresent(40 /* PF_AVX2_INSTRUCTIONS_AVAILABLE */);
        c.push_back({g.avx2 ? St::Pass : St::Fail, L"A processor with AVX2 and FMA",
                     g.avx2 ? fmt(L"%s, %d threads", g.cpuName.c_str(), g.threads)
                            : fmt(L"%s has no AVX2. The game is built for AVX2 + FMA3 processors (Intel Haswell / AMD "
                                  L"Ryzen, 2013 and newer).",
                                  g.cpuName.c_str())});
    }
    // memory
    {
        MEMORYSTATUSEX m{sizeof(m)};
        GlobalMemoryStatusEx(&m);
        g.ramGB = double(m.ullTotalPhys) / (1024.0 * 1024 * 1024);
        int jobs = std::max(1, std::min(g.threads, int(std::floor((g.ramGB + 0.5) / 4))));
        if (g.ch.jobs <= 0) g.ch.jobs = jobs;
        St s = g.ramGB >= 7.5 ? St::Pass : St::Warn;
        c.push_back({s, L"Memory",
                     s == St::Pass ? fmt(L"%.0f GB: %d compiles at a time", g.ramGB, jobs)
                                   : fmt(L"%.0f GB. Building needs about 4 GB per compile, so the setup compiles %d "
                                         L"at a time: it works, but the build takes longer.",
                                         g.ramGB, jobs)});
    }
    // disk
    {
        ULARGE_INTEGER fr{};
        g.freeGB = GetDiskFreeSpaceExW(g.root.c_str(), &fr, nullptr, nullptr) ? double(fr.QuadPart) / (1024.0 * 1024 * 1024) : -1;
        bool haveGame = exists(join(g.root, L"gamedata\\extracted"));
        bool haveBuild = exists(join(g.root, L"build\\release\\conduit.exe"));
        double need = kBaseGB + (haveGame ? 0 : kGameGB) + (haveBuild ? 0 : kBuildGB);
        wstring drive = g.root.substr(0, 2);
        St s = g.freeGB < 0 ? St::Info : g.freeGB >= need ? St::Pass : St::Warn;
        c.push_back({s, fmt(L"Free disk space on %s", drive.c_str()),
                     s == St::Pass ? fmt(L"%s free; about %.0f GB needed", gb(g.freeGB).c_str(), std::ceil(need))
                                   : fmt(L"%s free, about %.0f GB needed (game files 2.5 GB if copied, the build 1.5 GB). "
                                         L"Free some space, or unpack this folder on a larger drive.",
                                         gb(g.freeGB).c_str(), std::ceil(need))});
    }
    trace(L"checks: gpu");
    // graphics: a Vulkan 1.3 device (ray queries for the ray-traced extras)
    {
        check_vulkan(g.gpuNames, g.vulkan, g.rayQuery);
        c.push_back({g.vulkan ? St::Pass : St::Fail, L"A Vulkan 1.3 graphics card",
                     g.vulkan ? g.gpuNames
                              : (g.gpuNames.empty() ? wstring(L"No Vulkan graphics card was found.") : g.gpuNames + L": below Vulkan 1.3.") +
                                    L" Install the newest driver for your graphics card; the game draws with Vulkan 1.3."});
        if (g.vulkan)
            c.push_back({g.rayQuery ? St::Pass : St::Info, L"Ray queries (the ray-traced extras)",
                         g.rayQuery ? L"supported: ambient occlusion, bounce light and shadows can be on"
                                    : L"Not supported by this card: the game runs without the ray-traced extras (they "
                                      L"switch themselves off)."});
    }
    trace(L"checks: vs");
    // Visual Studio (as the engine: vswhere, the instance with the C++ tools)
    {
        wchar_t pf86[MAX_PATH];
        ExpandEnvironmentStringsW(L"%ProgramFiles(x86)%", pf86, MAX_PATH);
        wstring vswhere = join(pf86, L"Microsoft Visual Studio\\Installer\\vswhere.exe");
        g.vsAny = g.vsVc = g.vsClang = g.vsCmake = false;
        g.vsPath.clear();
        g.vsName.clear();
        if (exists(vswhere)) {
            wstring q = L"\"" + vswhere + L"\" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -utf8 -property ";
            g.vsPath = first_line(capture(q + L"installationPath"));
            g.vsVc = !g.vsPath.empty();
            if (g.vsVc) g.vsName = first_line(capture(q + L"displayName"));
            if (!g.vsVc) {
                wstring q2 = L"\"" + vswhere + L"\" -latest -products * -utf8 -property ";
                g.vsPath = first_line(capture(q2 + L"installationPath"));
                g.vsName = first_line(capture(q2 + L"displayName"));
            }
            g.vsAny = !g.vsPath.empty();
        }
        if (g.vsVc) {
            g.vsClang = exists(join(g.vsPath, L"VC\\Tools\\Llvm\\x64\\bin\\clang-cl.exe"));
            wstring cm = join(g.vsPath, L"Common7\\IDE\\CommonExtensions\\Microsoft\\CMake");
            g.vsCmake = exists(join(cm, L"CMake\\bin\\cmake.exe")) && exists(join(cm, L"Ninja\\ninja.exe"));
        }
        const wchar_t* how = L"Press \"Add the Visual Studio parts...\" below: it opens the Visual Studio Installer "
                             L"with the parts ticked (about 10 GB), then press Re-check.";
        if (!g.vsAny)
            c.push_back({St::Fail, L"Visual Studio 2022 or newer",
                         L"Not installed. Visual Studio Community (free) compiles the game on this PC. Press \"Get "
                         L"Visual Studio...\" below for its download page; in its installer choose \"Desktop "
                         L"development with C++\", and under Individual components \"C++ Clang tools for Windows\" "
                         L"and \"C++ CMake tools for Windows\"."});
        else
            c.push_back({g.vsVc ? St::Pass : St::Fail, L"Visual Studio with \"Desktop development with C++\"",
                         g.vsVc ? fmt(L"%s in %s", g.vsName.c_str(), g.vsPath.c_str())
                                : fmt(L"%s is installed without the C++ tools. %s", g.vsName.c_str(), how)});
        if (g.vsAny) {
            c.push_back({g.vsClang ? St::Pass : St::Fail, L"C++ Clang tools for Windows (clang-cl)",
                         g.vsClang ? L"clang-cl found" : fmt(L"Missing. %s", how)});
            c.push_back({g.vsCmake ? St::Pass : St::Fail, L"C++ CMake tools for Windows (CMake and Ninja)",
                         g.vsCmake ? L"CMake and Ninja found" : fmt(L"Missing. %s", how)});
        }
        // the Windows SDK (comes with the C++ workload)
        wstring kits = reg_str(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots", L"KitsRoot10",
                               RRF_SUBKEY_WOW6432KEY);
        g.sdk = false;
        g.sdkVer.clear();
        if (!kits.empty()) {
            WIN32_FIND_DATAW fd;
            HANDLE h = FindFirstFileW(join(kits, L"Include\\10.*").c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) {
                do {
                    if (exists(join(join(kits, L"Include\\" + wstring(fd.cFileName)), L"um\\windows.h"))) {
                        g.sdk = true;
                        if (wstring(fd.cFileName) > g.sdkVer) g.sdkVer = fd.cFileName;
                    }
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
        }
        c.push_back({g.sdk ? St::Pass : St::Fail, L"Windows SDK (comes with the C++ workload)",
                     g.sdk ? fmt(L"Windows SDK %s", g.sdkVer.c_str())
                           : fmt(L"No Windows 10 / 11 SDK was found. %s", how)});
    }
    // the Vulkan SDK (headers, the loader's library, glslangValidator for the game's shaders)
    {
        find_vulkan_sdk();
        c.push_back({g.vkSdkOk ? St::Pass : St::Fail, L"Vulkan SDK 1.3 or newer",
                     g.vkSdkOk ? fmt(L"%s in %s", g.vkSdkVer.c_str(), g.vkSdk.c_str())
                     : !g.vkSdk.empty()
                         ? fmt(L"%s is incomplete (Lib\\vulkan-1.lib or Bin\\glslangValidator.exe missing): install it "
                               L"again. Press \"Get the Vulkan SDK...\" below.", g.vkSdk.c_str())
                         : wstring(L"Not installed. The game's shaders and renderer are built with it (free, from LunarG). "
                                   L"Press \"Get the Vulkan SDK...\" below, install it with its default components, then "
                                   L"press Re-check.")});
    }
    // Python (the project's developer tools; the setup itself does not need it)
    {
        find_python();
        c.push_back({g.python.empty() ? St::Info : St::Pass, L"Python 3.12 or newer (optional)",
                     g.python.empty() ? L"Not found. Only the project's developer tools use it (for example "
                                        L"tools\\disc\\verify_extract.py); the setup checks your game files itself."
                                      : g.python});
    }
    // PowerShell (runs the setup's steps)
    {
        wchar_t ps[MAX_PATH];
        ExpandEnvironmentStringsW(L"%SystemRoot%\\System32\\WindowsPowerShell\\v1.0\\powershell.exe", ps, MAX_PATH);
        bool ok = exists(ps);
        c.push_back({ok ? St::Pass : St::Fail, L"Windows PowerShell 5.1",
                     ok ? L"present (runs the setup's steps)" : L"powershell.exe is missing: Windows itself is incomplete."});
    }
    // display (the resolution choice)
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm)) {
        g.dispW = int(dm.dmPelsWidth);
        g.dispH = int(dm.dmPelsHeight);
    }
    g.checks = c;
}
static bool checks_blocking() {
    for (auto& c : g.checks)
        if (c.st == St::Fail) return true;
    return false;
}

// ------------------------------------------------------------------------------------------------------
// choices: remembered in gamedata\setup_wizard.ini (the user's own data folder, never shared)
static wstring ini_path() { return join(g.root, L"gamedata\\setup_wizard.ini"); }
static void load_choices() {
    wstring ini = ini_path();
    if (!exists(ini)) return;
    auto get = [&](const wchar_t* k, const wstring& d) {
        wchar_t buf[2048];
        GetPrivateProfileStringW(L"choices", k, d.c_str(), buf, 2048, ini.c_str());
        return wstring(buf);
    };
    auto& c = g.ch;
    c.src = Src(std::clamp(_wtoi(get(L"source", L"1").c_str()), 0, 2));
    c.folder = get(L"folder", c.folder);
    c.userdir = get(L"userdir", c.userdir);
    c.jobs = _wtoi(get(L"jobs", L"0").c_str());
    c.res = std::clamp(_wtoi(get(L"res", L"0").c_str()), 0, 5);
    c.fps60 = get(L"fps60", L"1") == L"1";
    c.fullscreen = get(L"fullscreen", L"1") == L"1";
    c.ao = get(L"rt_ao", L"0") == L"1";
    c.gi = get(L"rt_gi", L"0") == L"1";
    c.shadows = get(L"rt_shadows", L"0") == L"1";
}
static void save_choices() {
    if (g.preview) return;
    wstring ini = ini_path();
    CreateDirectoryW(join(g.root, L"gamedata").c_str(), nullptr);
    auto put = [&](const wchar_t* k, const wstring& v) { WritePrivateProfileStringW(L"choices", k, v.c_str(), ini.c_str()); };
    auto& c = g.ch;
    put(L"source", std::to_wstring(int(c.src)));
    put(L"folder", c.folder);
    put(L"userdir", c.userdir);
    put(L"jobs", std::to_wstring(c.jobs));
    put(L"res", std::to_wstring(c.res));
    put(L"fps60", c.fps60 ? L"1" : L"0");
    put(L"fullscreen", c.fullscreen ? L"1" : L"0");
    put(L"rt_ao", c.ao ? L"1" : L"0");
    put(L"rt_gi", c.gi ? L"1" : L"0");
    put(L"rt_shadows", c.shadows ? L"1" : L"0");
}

static wstring extracted_dir() { return join(g.root, L"gamedata\\extracted"); }
// the folder that holds sys\main.dol: the folder itself, DATA\ below it, or any one folder below it (as the engine)
static wstring game_root(const wstring& dir) {
    if (dir.empty() || !is_dir(dir)) return {};
    if (exists(join(dir, L"sys\\main.dol"))) return dir;
    if (exists(join(dir, L"DATA\\sys\\main.dol"))) return join(dir, L"DATA");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(join(dir, L"*").c_str(), FindExInfoBasic, &fd, FindExSearchLimitToDirectories, nullptr, 0);
    wstring r;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
            wstring d = join(dir, fd.cFileName);
            if (exists(join(d, L"sys\\main.dol"))) { r = d; break; }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return r;
}
static wstring game_dir() {
    if (g.ch.src == Src::InPlace) return game_root(g.ch.folder);
    wstring r = game_root(extracted_dir());
    return r.empty() ? join(extracted_dir(), L"DATA") : r;
}

// ------------------------------------------------------------------------------------------------------
// file picker
static wstring pick(HWND owner, bool folder, const wchar_t* title, const wchar_t* filterName, const wchar_t* filter,
                    const wstring& initial) {
    IFileOpenDialog* d = nullptr;
    wstring out;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return out;
    DWORD o = 0;
    d->GetOptions(&o);
    d->SetOptions(o | FOS_FORCEFILESYSTEM | (folder ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST));
    d->SetTitle(title);
    if (!folder && filter) {
        COMDLG_FILTERSPEC spec[2] = {{filterName, filter}, {L"All files", L"*.*"}};
        d->SetFileTypes(2, spec);
    }
    wstring init = initial.empty() ? wstring() : (is_dir(initial) ? initial : parent(initial));
    IShellItem* si = nullptr;
    if (!init.empty() && SUCCEEDED(SHCreateItemFromParsingName(init.c_str(), nullptr, IID_PPV_ARGS(&si)))) {
        d->SetFolder(si);
        si->Release();
    }
    if (SUCCEEDED(d->Show(owner))) {
        IShellItem* r = nullptr;
        if (SUCCEEDED(d->GetResult(&r))) {
            wchar_t* p = nullptr;
            if (SUCCEEDED(r->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
                out = p;
                CoTaskMemFree(p);
            }
            r->Release();
        }
    }
    d->Release();
    return out;
}

// ------------------------------------------------------------------------------------------------------
// page helpers
static void wiz_buttons(DWORD enable, DWORD show = PSWIZB_BACK | PSWIZB_NEXT | PSWIZB_CANCEL) {
    PropSheet_SetWizButtons(g.sheet, enable);
    PropSheet_ShowWizButtons(g.sheet, show, PSWIZB_BACK | PSWIZB_NEXT | PSWIZB_FINISH | PSWIZB_CANCEL);
}
static void next_text(const wchar_t* t) { PropSheet_SetButtonText(g.sheet, PSWIZB_NEXT, t); }
static INT_PTR result(HWND h, LONG_PTR v) {
    SetWindowLongPtrW(h, DWLP_MSGRESULT, v);
    return TRUE;
}
static HWND page_hwnd(int id) { return PropSheet_IndexToHwnd(g.sheet, PropSheet_IdToIndex(g.sheet, id)); }
static void go(int id) { PropSheet_SetCurSelByID(g.sheet, id); }
static void auto_next(HWND page, UINT ms = 700) {
    if (g.autoMode) SetTimer(page, TIMER_AUTO, ms, nullptr);
}

// screenshots of the whole wizard window (preview, --snap)
static bool save_png(HBITMAP bmp, const wstring& path) {
    IWICImagingFactory* f = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return false;
    bool ok = false;
    IWICBitmap* wb = nullptr;
    IWICStream* s = nullptr;
    IWICBitmapEncoder* e = nullptr;
    IWICBitmapFrameEncode* fr = nullptr;
    if (SUCCEEDED(f->CreateBitmapFromHBITMAP(bmp, nullptr, WICBitmapIgnoreAlpha, &wb)) &&
        SUCCEEDED(f->CreateStream(&s)) && SUCCEEDED(s->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
        SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &e)) &&
        SUCCEEDED(e->Initialize(s, WICBitmapEncoderNoCache)) && SUCCEEDED(e->CreateNewFrame(&fr, nullptr)) &&
        SUCCEEDED(fr->Initialize(nullptr))) {
        UINT w, h;
        wb->GetSize(&w, &h);
        fr->SetSize(w, h);
        WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
        fr->SetPixelFormat(&pf);
        ok = SUCCEEDED(fr->WriteSource(wb, nullptr)) && SUCCEEDED(fr->Commit()) && SUCCEEDED(e->Commit());
    }
    for (IUnknown* u : {(IUnknown*)fr, (IUnknown*)e, (IUnknown*)s, (IUnknown*)wb, (IUnknown*)f})
        if (u) u->Release();
    return ok;
}
static void pump(DWORD ms) {
    ULONGLONG end = GetTickCount64() + ms;
    MSG m;
    do {
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            if (!PropSheet_IsDialogMessage(g.sheet, &m)) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
        }
        Sleep(10);
    } while (GetTickCount64() < end);
}
static bool snapshot(const wstring& path) {
    RECT r;
    GetWindowRect(g.sheet, &r);
    int w = r.right - r.left, h = r.bottom - r.top;
    HDC sdc = GetDC(nullptr), mdc = CreateCompatibleDC(sdc);
    HBITMAP bmp = CreateCompatibleBitmap(sdc, w, h);
    HGDIOBJ old = SelectObject(mdc, bmp);
    RedrawWindow(g.sheet, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN | RDW_FRAME);
    BOOL ok = PrintWindow(g.sheet, mdc, g.preview ? PW_RENDERFULLCONTENT : 0);  // (DWM content of an off-screen window goes stale: --snap draws with WM_PRINT)
    SelectObject(mdc, old);
    bool saved = ok && save_png(bmp, path);
    DeleteObject(bmp);
    DeleteDC(mdc);
    ReleaseDC(nullptr, sdc);
    return saved;
}
// (--snap: taken 1.2 s after the call, once the new page is painted)
static std::deque<wstring> g_snapQueue;
static void snap(const wchar_t* name) {
    if (g.snapDir.empty() || g.preview) return;
    CreateDirectoryW(g.snapDir.c_str(), nullptr);
    g_snapQueue.push_back(join(g.snapDir, fmt(L"%02d_%s.png", ++g.snapN, name)));
    SetTimer(nullptr, 0, 1200, [](HWND, UINT, UINT_PTR id, DWORD) {
        KillTimer(nullptr, id);
        if (g_snapQueue.empty()) return;
        wstring p = g_snapQueue.front();
        g_snapQueue.pop_front();
        snapshot(p);
    });
}
// --auto: press Next on a page once its snapshot is taken
static bool auto_timer(HWND h, WPARAM w) {
    if (w != TIMER_AUTO) return false;
    if (!g_snapQueue.empty()) return true;  // (--snap: the page first)
    KillTimer(h, TIMER_AUTO);
    PropSheet_PressButton(g.sheet, PSBTN_NEXT);
    return true;
}

// ------------------------------------------------------------------------------------------------------
// page 1: welcome
static INT_PTR CALLBACK welcome_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_INITDIALOG:
            set_text(h, IDC_WELCOME_TEXT,
                     L"This wizard builds " T_NAME L" for Windows on this PC from your own copy of the game: the "
                     L"Wii disc, European (PAL) version " T_ID L" or USA version RCJE8P.\n\n"
                     L"This package contains no part of the game - no game files, no keys and nothing made from them. "
                     L"It never decrypts anything: a disc image is extracted by your own copy of Dolphin or "
                     L"DolphinTool. Everything else is made here, nothing is uploaded, and build tools are downloaded only if you ask for it.\n\n"
                     L"What happens:\n"
                     L"    \u2022  the wizard checks this PC and the programs the build needs;\n"
                     L"    \u2022  you choose your disc image, archive or extracted game files; the setup checks every file;\n"
                     L"    \u2022  the setup recompiles the game's Wii code to C++ and builds the game;\n"
                     L"    \u2022  you get shortcuts with the emblem from your disc's banner.\n\n"
                     L"How long: " T_TIME_TOTAL L" in all; building the game takes " T_TIME_BUILD L". The PC stays "
                     L"usable meanwhile.\n\n"
                     L"You can stop at any time: the next run continues where this one stopped.");
            set_text(h, IDC_VERSION, g.version);
            return TRUE;
        case WM_NOTIFY:
            if (((NMHDR*)l)->code == PSN_SETACTIVE) {
                wiz_buttons(PSWIZB_NEXT, PSWIZB_NEXT | PSWIZB_CANCEL);
                next_text(L"&Next");
                snap(L"welcome");
                auto_next(h);
                return result(h, 0);
            }
            return FALSE;
        case WM_TIMER:
            return auto_timer(h, w);
    }
    return FALSE;
}

// ------------------------------------------------------------------------------------------------------
// page 2: prerequisites
static void prereq_fill(HWND h) {
    HWND lb = GetDlgItem(h, IDC_PRE_LIST);
    SendMessageW(lb, WM_SETREDRAW, FALSE, 0);
    SendMessageW(lb, LB_RESETCONTENT, 0, 0);
    if (g.checking) {
        set_text(h, IDC_PRE_SUMMARY, L"Checking this PC ...");
    } else {
        for (size_t i = 0; i < g.checks.size(); i++) SendMessageW(lb, LB_ADDSTRING, 0, LPARAM(i));
        int fails = 0, warns = 0;
        for (auto& c : g.checks) fails += c.st == St::Fail, warns += c.st == St::Warn;
        set_text(h, IDC_PRE_SUMMARY,
                 fails ? fmt(L"%d required item%s missing (\u2716). Install %s, then press Re-check: Next is "
                             L"available when everything required is there.",
                             fails, fails == 1 ? L" is" : L"s are", fails == 1 ? L"it" : L"them")
                 : warns ? L"Everything required is there. The items marked \u26A0 are worth a look, but you can go on."
                         : L"Everything the setup needs is there.");
    }
    SendMessageW(lb, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(lb, nullptr, TRUE);
    bool vsMissing = !g.checking && (!g.vsVc || !g.vsClang || !g.vsCmake || !g.sdk);
    set_text(h, IDC_PRE_VS, g.vsAny ? L"Add the &Visual Studio parts..." : L"Get &Visual Studio...");
    EnableWindow(GetDlgItem(h, IDC_PRE_VS), vsMissing);
    EnableWindow(GetDlgItem(h, IDC_PRE_VULKAN), !g.checking && !g.vkSdkOk);
    EnableWindow(GetDlgItem(h, IDC_PRE_INSTALL), vsMissing || (!g.checking && !g.vkSdkOk));
    EnableWindow(GetDlgItem(h, IDC_PRE_RECHECK), !g.checking);
    if (PropSheet_GetCurrentPageHwnd(g.sheet) == h)
        wiz_buttons(PSWIZB_BACK | (g.checking || checks_blocking() ? 0 : PSWIZB_NEXT));
}
static void prereq_start(HWND h) {
    if (g.checking) return;
    g.checking = true;
    prereq_fill(h);
    if (g.preview) {  // synchronous (no message loop to post to in between)
        run_checks();
        g.checking = false;
        prereq_fill(h);
        return;
    }
    std::thread([h] {
        (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        run_checks();
        CoUninitialize();
        PostMessageW(h, WM_APP_CHECKS, 0, 0);
    }).detach();
}
static int prereq_measure(HWND lb, size_t i) {
    ensure_fonts(GetParent(lb));
    RECT rc;
    GetClientRect(lb, &rc);
    int pad = scale(lb, 6), tx = scale(lb, 32), w = rc.right - tx - pad;
    HDC dc = GetDC(lb);
    RECT r1{0, 0, w, 0}, r2{0, 0, w, 0};
    HGDIOBJ o = SelectObject(dc, g.fBold);
    DrawTextW(dc, g.checks[i].title.c_str(), -1, &r1, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    SelectObject(dc, HFONT(SendMessageW(GetParent(lb), WM_GETFONT, 0, 0)));
    DrawTextW(dc, g.checks[i].detail.c_str(), -1, &r2, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    SelectObject(dc, o);
    ReleaseDC(lb, dc);
    return std::min<int>(255, pad + (r1.bottom - r1.top) + scale(lb, 1) + (r2.bottom - r2.top) + pad);
}
static void prereq_draw(DRAWITEMSTRUCT* d) {
    if (d->itemID == UINT(-1) || d->itemData >= g.checks.size()) return;
    auto& c = g.checks[d->itemData];
    HWND lb = d->hwndItem;
    HDC dc = d->hDC;
    RECT r = d->rcItem;
    FillRect(dc, &r, GetSysColorBrush(COLOR_WINDOW));
    int pad = scale(lb, 6), tx = scale(lb, 32);
    SetBkMode(dc, TRANSPARENT);
    HGDIOBJ o = SelectObject(dc, g.fSym);
    SetTextColor(dc, st_color(c.st));
    RECT gr{r.left + scale(lb, 6), r.top + pad - scale(lb, 2), r.left + tx, r.bottom};
    DrawTextW(dc, st_glyph(c.st), -1, &gr, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, g.fBold);
    SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
    RECT t{r.left + tx, r.top + pad, r.right - pad, r.bottom};
    int th = DrawTextW(dc, c.title.c_str(), -1, &t, DT_WORDBREAK | DT_NOPREFIX);
    SelectObject(dc, HFONT(SendMessageW(GetParent(lb), WM_GETFONT, 0, 0)));
    SetTextColor(dc, c.st == St::Fail ? RGB(150, 30, 20) : RGB(80, 80, 80));
    RECT dt{r.left + tx, r.top + pad + th + scale(lb, 1), r.right - pad, r.bottom};
    DrawTextW(dc, c.detail.c_str(), -1, &dt, DT_WORDBREAK | DT_NOPREFIX);
    SelectObject(dc, o);
    HPEN pen = CreatePen(PS_SOLID, 1, RGB(230, 230, 230));
    o = SelectObject(dc, pen);
    MoveToEx(dc, r.left + tx, r.bottom - 1, nullptr);
    LineTo(dc, r.right - pad, r.bottom - 1);
    SelectObject(dc, o);
    DeleteObject(pen);
}
static void launch_vs_installer(HWND h) {
    wchar_t pf86[MAX_PATH];
    ExpandEnvironmentStringsW(L"%ProgramFiles(x86)%", pf86, MAX_PATH);
    wstring inst = join(pf86, L"Microsoft Visual Studio\\Installer\\setup.exe");
    if (!g.vsAny || !exists(inst)) {
        if (MessageBoxW(h,
                        L"This opens the Visual Studio download page in your web browser.\n\n"
                        L"Download \"Visual Studio Community\" (free) and start it. In the Visual Studio Installer "
                        L"choose:\n"
                        L"  \u2022  the workload \"Desktop development with C++\"\n"
                        L"  \u2022  under Individual components: \"C++ Clang tools for Windows\" and \"C++ CMake tools "
                        L"for Windows\"\n\n"
                        L"After the installation (about 10 GB) come back here and press Re-check.",
                        L"Get Visual Studio", MB_OKCANCEL | MB_ICONINFORMATION) == IDOK)
            ShellExecuteW(h, L"open", L"https://visualstudio.microsoft.com/downloads/", nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
    wstring args = L"modify --installPath \"" + g.vsPath +
                   L"\" --add Microsoft.VisualStudio.Workload.NativeDesktop --includeRecommended"
                   L" --add Microsoft.VisualStudio.Component.VC.Llvm.Clang"
                   L" --add Microsoft.VisualStudio.Component.VC.CMake.Project";
    if (MessageBoxW(h,
                    fmt(L"The Visual Studio Installer opens for %s with these parts ticked:\n\n"
                        L"  \u2022  Desktop development with C++ (with its recommended parts, the Windows SDK among "
                        L"them)\n  \u2022  C++ Clang tools for Windows\n  \u2022  C++ CMake tools for Windows\n\n"
                        L"Windows asks for permission, then the installer shows what it adds (several GB). Press "
                        L"Modify there, wait until it is done, then press Re-check here.",
                        g.vsName.c_str())
                        .c_str(),
                    L"Add the Visual Studio parts", MB_OKCANCEL | MB_ICONINFORMATION) == IDOK)
        ShellExecuteW(h, L"open", inst.c_str(), args.c_str(), nullptr, SW_SHOWNORMAL);
}
// the engine's installer (tools\installer\buildtools.ps1) in a console window that shows what it does; the page checks
// again when that closes
static void install_missing(HWND h) {
    const bool vs = !g.vsVc || !g.vsClang || !g.vsCmake || !g.sdk, vk = !g.vkSdkOk;
    if (!vs && !vk) return;
    wstring list, terms;
    if (vs) list += L"  \u2022  Visual Studio Community with the C++ tools, from Microsoft (about 10 GB), or the parts yours lacks\n",
            terms += L"  \u2022  Microsoft Visual Studio license terms: https://visualstudio.microsoft.com/license-terms/\n";
    if (vk) list += L"  \u2022  the Vulkan SDK, from LunarG (about 300 MB to download)\n",
            terms += L"  \u2022  Vulkan SDK license: https://vulkan.lunarg.com/license/\n";
    if (MessageBoxW(h, (L"This downloads and installs:\n\n" + list + L"\nBy choosing Yes you accept:\n\n" + terms +
                        L"\nWindows asks for permission. It can take half an hour or more. Install now?").c_str(),
                    L"Install what is missing", MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION) != IDYES)
        return;
    const wstring tools = vs && vk ? L"vs,vulkan" : vs ? L"vs" : L"vulkan";
    wstring cmd = L"cmd.exe /d /s /c \"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + join(g.root, L"tools\\installer\\setup.ps1") +
                  L"\" -ToolsOnly -NonInteractive -InstallTools " + tools + L" -AcceptLicenses " + tools + L" || pause\"";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE, nullptr, g.root.c_str(), &si, &pi)) {
        MessageBoxW(h, L"Windows PowerShell could not be started.", L"Install what is missing", MB_ICONERROR);
        return;
    }
    CloseHandle(pi.hThread);
    EnableWindow(GetDlgItem(h, IDC_PRE_INSTALL), FALSE);
    std::thread([h, p = pi.hProcess] {
        WaitForSingleObject(p, INFINITE);
        CloseHandle(p);
        PostMessageW(h, WM_COMMAND, IDC_PRE_RECHECK, 0);
    }).detach();
}
static void get_vulkan_sdk(HWND h) {
    if (MessageBoxW(h,
                    L"This opens the Vulkan SDK download page of LunarG in your web browser.\n\n"
                    L"Download the \"SDK Installer\" for Windows (1.3 or newer, free) and run it; its default "
                    L"components are enough. It sets VULKAN_SDK for you.\n\n"
                    L"When it is installed, come back here and press Re-check.",
                    L"Get the Vulkan SDK", MB_OKCANCEL | MB_ICONINFORMATION) == IDOK)
        ShellExecuteW(h, L"open", L"https://vulkan.lunarg.com/sdk/home#windows", nullptr, nullptr, SW_SHOWNORMAL);
}
static INT_PTR CALLBACK prereq_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_INITDIALOG:
            ensure_fonts(h);
            return TRUE;
        case WM_MEASUREITEM: {
            auto* mi = (MEASUREITEMSTRUCT*)l;
            if (mi->CtlID == IDC_PRE_LIST && mi->itemData < g.checks.size())
                mi->itemHeight = UINT(prereq_measure(GetDlgItem(h, IDC_PRE_LIST), mi->itemData));
            else
                mi->itemHeight = UINT(scale(h, 40));
            return TRUE;
        }
        case WM_DRAWITEM:
            prereq_draw((DRAWITEMSTRUCT*)l);
            return TRUE;
        case WM_DPICHANGED_AFTERPARENT:
            g.fontDpi = 0;
            ensure_fonts(h);
            prereq_fill(h);
            return TRUE;
        case WM_APP_CHECKS:
            g.checking = false;
            prereq_fill(h);
            return TRUE;
        case WM_APP_REFRESH:
            prereq_fill(h);
            return TRUE;
        case WM_COMMAND:
            switch (LOWORD(w)) {
                case IDC_PRE_RECHECK: prereq_start(h); return TRUE;
                case IDC_PRE_INSTALL: install_missing(h); return TRUE;
                case IDC_PRE_VS: launch_vs_installer(h); return TRUE;
                case IDC_PRE_VULKAN: get_vulkan_sdk(h); return TRUE;
            }
            return FALSE;
        case WM_NOTIFY:
            switch (((NMHDR*)l)->code) {
                case PSN_SETACTIVE:
                    next_text(L"&Next");
                    if (g.checks.empty() && !g.checking) prereq_start(h);
                    prereq_fill(h);
                    if (!g.checking) snap(L"prerequisites");
                    if (g.autoMode) SetTimer(h, TIMER_AUTO, 1000, nullptr);
                    return result(h, 0);
                case PSN_WIZNEXT:
                    if (g.checking || checks_blocking()) return result(h, -1);
                    return result(h, 0);
            }
            return FALSE;
        case WM_TIMER:
            static bool snapped = false;
            if (w == TIMER_AUTO && !g.checking && !snapped && !g.snapDir.empty()) { snapped = true; snap(L"prerequisites_checked"); return TRUE; }
            if (w == TIMER_AUTO && !g.checking && g_snapQueue.empty()) {
                KillTimer(h, TIMER_AUTO);
                if (checks_blocking()) {
                    g.exitResult = 4;
                    PropSheet_PressButton(g.sheet, PSBTN_CANCEL);
                } else
                    PropSheet_PressButton(g.sheet, PSBTN_NEXT);
            }
            return TRUE;
    }
    return FALSE;
}

// ------------------------------------------------------------------------------------------------------
// page 3: game files (the user's extracted DATA partition: already here, copied in, or read in place)
static Src game_src(HWND h) {
    return checked(h, IDC_SRC_EXTRACTED) ? Src::Extracted : checked(h, IDC_SRC_INPLACE) ? Src::InPlace : Src::Copy;
}
static void game_enable(HWND h) {
    Src s = game_src(h);
    for (int id : {IDC_FOLDER, IDC_FOLDER_BROWSE}) EnableWindow(GetDlgItem(h, id), s != Src::Extracted);
    EnableWindow(GetDlgItem(h, IDC_FILE_BROWSE), s == Src::Copy);
}
static void game_read(HWND h) {
    auto& c = g.ch;
    c.src = game_src(h);
    c.folder = trim(get_text(h, IDC_FOLDER));
    while (c.folder.size() > 3 && (c.folder.back() == L'\\' || c.folder.back() == L'/')) c.folder.pop_back();
}
// main.dol's SHA-1, kept while its size and time stay the same (the page re-validates as you type)
struct HashMemo {
    uint64_t size = 0;
    FILETIME time{};
    string sha;
};
static std::map<wstring, HashMemo> g_hash;
static string dol_sha1(const wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d);
    uint64_t sz = (uint64_t(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
    auto& m = g_hash[p];
    if (m.sha.empty() || m.size != sz || CompareFileTime(&m.time, &d.ftLastWriteTime) != 0) {
        m.sha = file_hash(p, BCRYPT_SHA1_ALGORITHM);
        m.size = sz;
        m.time = d.ftLastWriteTime;
    }
    return m.sha;
}
// checks a game folder: sys\main.dol (one level down is fine), the game ID in sys\boot.bin, main.dol's size and SHA-1
// (the USA disc has the same main.dol)
static wstring check_game(const wstring& dir, wstring& root) {
    root = game_root(dir);
    if (root.empty()) {
        if (exists(join(dir, L"main.dol")))
            return L"This is the sys folder itself: choose the folder above it, the one that holds sys and files.";
        return L"There is no sys\\main.dol in " + dir + L" or one folder below it: choose the folder of the extracted "
               L"DATA partition (it holds sys and files).";
    }
    string boot = read_file(join(root, L"sys\\boot.bin"), 6);
    if (boot.size() < 6) return L"sys\\boot.bin is missing in " + root + L": extract the whole DATA partition again.";
    if (boot != "RCJP8P" && boot != "RCJE8P")
        return L"These game files are game " + widen(boot) + L", not The Conduit PAL (" T_ID L") or USA (RCJE8P). "
               L"Other versions are not supported.";
    wstring dol = join(root, L"sys\\main.dol");
    if (boot == "RCJE8P" && !g.dolSha.empty()) {
        string usa = dol_sha1(dol);
        if (usa != g.dolSha)
            return L"sys\\main.dol is not the USA disc's (SHA-1 " + widen(usa) +
                   L"): extract the DATA partition of your disc again (a modified game cannot be used).";
        return {};
    }
    if (g.dolSize && file_size(dol) != g.dolSize)
        return fmt(L"sys\\main.dol has %s bytes, the PAL disc's has %s: extract the DATA partition of your disc again "
                   L"(a modified game cannot be used).",
                   thousands(file_size(dol)).c_str(), thousands(g.dolSize).c_str());
    string sha = dol_sha1(dol);
    if (!g.dolSha.empty() && sha != g.dolSha)
        return L"sys\\main.dol has the right size but not the expected content (SHA-1 " + widen(sha.substr(0, 12)) +
               L"...): extract the DATA partition of your disc again.";
    return {};
}
// the game ID of a checked folder (sys\boot.bin)
static wstring disc_id(const wstring& root) { return widen(read_file(join(root, L"sys\\boot.bin"), 6)); }
// a disc image or an archive by its name (the engine, tools\installer\gamefiles.ps1, has the same lists)
static bool is_image_or_archive(const wstring& p) {
    size_t dot = p.find_last_of(L".\\/");
    if (dot == wstring::npos || p[dot] != L'.') return false;
    for (const wchar_t* e : {L".iso", L".wbfs", L".rvz", L".wia", L".gcz", L".ciso", L".zip", L".7z", L".rar"})
        if (_wcsicmp(p.c_str() + dot, e) == 0) return true;
    return false;
}
// returns an error ("" = fine); info gets a description of what was found
static wstring game_validate(wstring& info) {
    auto& c = g.ch;
    info.clear();
    wstring root, err;
    if (c.src == Src::Extracted) {
        if (game_root(extracted_dir()).empty())
            return L"There are no game files in " + extracted_dir() + L" yet. Choose your extracted files below.";
        err = check_game(extracted_dir(), root);
        if (!err.empty()) return err;
        info = L"\u2714  " T_NAME L" (" + disc_id(root) + L") in " + root + L": main.dol verified (SHA-1). The setup checks the "
               L"other files too.";
        return {};
    }
    if (c.folder.empty())
        return c.src == Src::Copy ? L"Choose your disc image, an archive, or the folder of your extracted game files (it holds sys and files)."
                                  : L"Choose the folder of your extracted game files (it holds sys and files).";
    if (exists(c.folder) && !is_dir(c.folder)) {
        if (!is_image_or_archive(c.folder))
            return L"This is not a disc image (.iso .wbfs .rvz .wia .gcz .ciso) or an archive (.zip .7z .rar): " + c.folder;
        if (c.src == Src::InPlace) return L"A disc image or an archive cannot be used where it is: choose Copy above.";
        info = L"\u2714  " + c.folder + L": the setup extracts the game to " + join(extracted_dir(), L"DATA") +
               L" (2.5 GB) and checks every file. A disc image needs Dolphin on this PC (its DolphinTool.exe).";
        return {};
    }
    if (!is_dir(c.folder)) return L"The folder was not found: " + c.folder;
    err = check_game(c.folder, root);
    if (!err.empty()) return err;
    if (c.src == Src::Copy)
        info = L"\u2714  " T_NAME L" (" + disc_id(root) + L") in " + root + L": main.dol verified. The setup copies the files to " +
               join(extracted_dir(), L"DATA") + L" (2.5 GB) and checks every one.";
    else
        info = L"\u2714  " T_NAME L" (" + disc_id(root) + L") in " + root + L": main.dol verified. The game reads them there (the "
               L"folder must stay); the setup checks every file.";
    return {};
}
static wstring g_gameErr;
static void game_status(HWND h, bool final) {
    game_read(h);
    wstring info, err = game_validate(info);
    g_gameErr = err;
    set_text(h, IDC_GAME_STATUS, err.empty() ? info : (final ? L"\u2716  " + err : L"\u2022  " + err));
    InvalidateRect(GetDlgItem(h, IDC_GAME_STATUS), nullptr, TRUE);
}
static INT_PTR CALLBACK game_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_INITDIALOG: {
            set_text(h, IDC_GAME_INTRO,
                     L"Your copy of the game: your own " T_NAME L" disc (Wii, PAL " T_ID
                     L" or USA RCJE8P), as a disc image, extracted, or in an archive. Every file is checked; other versions do not work.");
            set_text(h, IDC_GAME_HOWTO,
                     L"This package never decrypts: a disc image is extracted by your own Dolphin. To extract it yourself:\n"
                     L"    Dolphin: right-click the game > Properties > Filesystem, right-click \"Data Partition\" > "
                     L"Extract Entire Partition.\n"
                     L"    DolphinTool:  DolphinTool.exe extract -g -i \"<your .iso>\" -o <folder>\n"
                     L"The folder then holds sys and files (an extra DATA folder level is fine). INSTALL.txt has more.");
            bool have = !game_root(extracted_dir()).empty();
            EnableWindow(GetDlgItem(h, IDC_SRC_EXTRACTED), have);
            set_text(h, IDC_SRC_EXTRACTED_P, have ? game_root(extracted_dir()) : extracted_dir() + L"  (none yet)");
            if (!have && g.ch.src == Src::Extracted) g.ch.src = Src::Copy;
            if (have && g.ch.src == Src::Copy && g.ch.folder.empty()) g.ch.src = Src::Extracted;
            int ids[3] = {IDC_SRC_EXTRACTED, IDC_SRC_COPY, IDC_SRC_INPLACE};
            check(h, ids[int(g.ch.src)], true);
            set_text(h, IDC_FOLDER, g.ch.folder);
            game_enable(h);
            return TRUE;
        }
        case WM_CTLCOLORSTATIC:
            if (HWND(l) == GetDlgItem(h, IDC_GAME_STATUS)) {
                SetTextColor(HDC(w), g_gameErr.empty() ? RGB(16, 110, 16) : RGB(170, 40, 25));
                SetBkMode(HDC(w), TRANSPARENT);
                return INT_PTR(GetStockObject(NULL_BRUSH));
            }
            if (HWND(l) == GetDlgItem(h, IDC_GAME_HOWTO)) {
                SetTextColor(HDC(w), RGB(90, 90, 90));
                SetBkMode(HDC(w), TRANSPARENT);
                return INT_PTR(GetStockObject(NULL_BRUSH));
            }
            return FALSE;
        case WM_COMMAND:
            switch (LOWORD(w)) {
                case IDC_SRC_EXTRACTED: case IDC_SRC_COPY: case IDC_SRC_INPLACE:
                    game_enable(h);
                    game_status(h, false);
                    return TRUE;
                case IDC_FILE_BROWSE: {
                    wstring p = pick(h, false, L"Your disc image of the game, or an archive with it", L"Disc images and archives",
                                     L"*.iso;*.wbfs;*.rvz;*.wia;*.gcz;*.ciso;*.zip;*.7z;*.rar", trim(get_text(h, IDC_FOLDER)));
                    if (!p.empty()) set_text(h, IDC_FOLDER, p);
                    return TRUE;
                }
                case IDC_FOLDER_BROWSE: {
                    wstring p = pick(h, true, L"The folder of your extracted game files (it holds sys and files)", nullptr,
                                     nullptr, trim(get_text(h, IDC_FOLDER)));
                    if (!p.empty()) set_text(h, IDC_FOLDER, p);
                    return TRUE;
                }
                case IDC_FOLDER:
                    if (HIWORD(w) == EN_CHANGE) SetTimer(h, TIMER_GAME, 400, nullptr);
                    return TRUE;
            }
            return FALSE;
        case WM_TIMER:
            if (w == TIMER_GAME) {
                KillTimer(h, TIMER_GAME);
                game_status(h, false);
                return TRUE;
            }
            return auto_timer(h, w);
        case WM_APP_REFRESH:
            game_status(h, true);
            return TRUE;
        case WM_NOTIFY:
            switch (((NMHDR*)l)->code) {
                case PSN_SETACTIVE:
                    wiz_buttons(PSWIZB_BACK | PSWIZB_NEXT);
                    next_text(L"&Next");
                    game_status(h, false);
                    snap(L"game_files");
                    auto_next(h);
                    return result(h, 0);
                case PSN_WIZNEXT:
                    game_status(h, true);
                    if (!g_gameErr.empty()) {
                        if (g.autoMode) { g.exitResult = 4; PropSheet_PressButton(g.sheet, PSBTN_CANCEL); }
                        return result(h, -1);
                    }
                    return result(h, 0);
            }
            return FALSE;
    }
    return FALSE;
}

// ------------------------------------------------------------------------------------------------------
// page 4: options. The PC additions: everything ticked and "fit my display" is the game's own default, so
// play.cmd / the shortcuts then set nothing; each unticked item is turned off there (WRC_* variables).
static const wchar_t* kResNames[6] = {L"Fit my display (automatic)", L"720p class (2x the Wii's)", L"1080p class (3x)",
                                      L"1440p class (4x)", L"4K class (5x)", L"The Wii's own (1x, no scaling)"};
static const wchar_t* kResValues[6] = {L"auto", L"720p", L"1080p", L"1440p", L"4k", L"1"};
static bool pc_defaults() {
    auto& c = g.ch;
    return c.fps60 && c.fullscreen && !c.ao && !c.gi && !c.shadows && c.res == 0;
}
static wstring pc_off_list() {
    auto& c = g.ch;
    wstring s;
    auto add = [&](bool on, const wchar_t* k) { if (!on) s += (s.empty() ? L"" : L",") + wstring(k); };
    add(c.fps60, L"fps");
    add(c.res != 5, L"res");
    add(c.fullscreen, L"fullscreen");
    return s;
}
static wstring pc_on_list() {  // the ray-traced extras: off unless ticked
    auto& c = g.ch;
    wstring s;
    auto add = [&](bool on, const wchar_t* k) { if (on) s += (s.empty() ? L"" : L",") + wstring(k); };
    add(c.ao, L"ao");
    add(c.gi, L"gi");
    add(c.shadows, L"shadows");
    return s;
}
static void options_read(HWND h) {
    auto& c = g.ch;
    c.fps60 = checked(h, IDC_FPS60);
    c.fullscreen = checked(h, IDC_FULLSCREEN);
    c.ao = checked(h, IDC_RT_AO);
    c.gi = checked(h, IDC_RT_GI);
    c.shadows = checked(h, IDC_RT_SHADOWS);
    c.res = std::clamp(int(SendDlgItemMessageW(h, IDC_RES, CB_GETCURSEL, 0, 0)), 0, 5);
}
static void options_note(HWND h) {
    options_read(h);
    set_text(h, IDC_OPT_NOTE,
             pc_defaults() ? L"As ticked, the shortcuts start the game with its own PC defaults. Each one can be "
                             L"changed later with a WRC_* variable in play.cmd (README.md lists them)."
                           : L"The shortcuts start play.cmd (minimised), which sets these choices. F6 / F7 / F8 "
                             L"switch the ticked ray-traced extras in the game, F11 fullscreen.");
}
static INT_PTR CALLBACK options_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_INITDIALOG:
            for (auto* n : kResNames) SendDlgItemMessageW(h, IDC_RES, CB_ADDSTRING, 0, LPARAM(n));
            return TRUE;
        case WM_APP_REFRESH:
        case WM_USER + 50: {
            set_text(h, IDC_USERDIR, g.ch.userdir);
            SendDlgItemMessageW(h, IDC_JOBS_SPIN, UDM_SETRANGE32, 1, std::max(1, g.threads));
            SendDlgItemMessageW(h, IDC_JOBS_SPIN, UDM_SETPOS32, 0, std::clamp(g.ch.jobs, 1, std::max(1, g.threads)));
            set_text(h, IDC_JOBS_NOTE,
                     fmt(L"of %d processor threads. %.0f GB of memory: about 4 GB per compile. Fewer is slower but "
                         L"safer.",
                         g.threads, g.ramGB));
            check(h, IDC_FPS60, g.ch.fps60);
            check(h, IDC_FULLSCREEN, g.ch.fullscreen);
            check(h, IDC_RT_AO, g.ch.ao);
            check(h, IDC_RT_GI, g.ch.gi);
            check(h, IDC_RT_SHADOWS, g.ch.shadows);
            SendDlgItemMessageW(h, IDC_RES, CB_SETCURSEL, g.ch.res, 0);
            if (!g.rayQuery && !g.checks.empty())  // (no ray queries: the game switches the extras off itself)
                for (int id : {IDC_RT_AO, IDC_RT_GI, IDC_RT_SHADOWS}) EnableWindow(GetDlgItem(h, id), FALSE);
            options_note(h);
            return TRUE;
        }
        case WM_COMMAND:
            if (LOWORD(w) == IDC_USERDIR_BROWSE) {
                wstring p = pick(h, true, L"Folder for your saves and settings", nullptr, nullptr,
                                 full_path(trim(get_text(h, IDC_USERDIR))));
                if (!p.empty()) set_text(h, IDC_USERDIR, p);
                return TRUE;
            }
            if ((LOWORD(w) == IDC_RES && HIWORD(w) == CBN_SELCHANGE) ||
                (HIWORD(w) == BN_CLICKED && (LOWORD(w) == IDC_FPS60 || LOWORD(w) == IDC_FULLSCREEN || LOWORD(w) == IDC_RT_AO ||
                                             LOWORD(w) == IDC_RT_GI || LOWORD(w) == IDC_RT_SHADOWS))) {
                options_note(h);
                return TRUE;
            }
            return FALSE;
        case WM_TIMER:
            return auto_timer(h, w);
        case WM_NOTIFY:
            switch (((NMHDR*)l)->code) {
                case PSN_SETACTIVE:
                    SendMessageW(h, WM_USER + 50, 0, 0);
                    wiz_buttons(PSWIZB_BACK | PSWIZB_NEXT);
                    next_text(L"&Next");
                    snap(L"options");
                    auto_next(h);
                    return result(h, 0);
                case PSN_WIZNEXT: {
                    wstring ud = trim(get_text(h, IDC_USERDIR));
                    if (ud.empty()) ud = L"userdata";
                    g.ch.userdir = ud;
                    BOOL ok = FALSE;
                    int j = int(SendDlgItemMessageW(h, IDC_JOBS_SPIN, UDM_GETPOS32, 0, LPARAM(&ok)));
                    g.ch.jobs = std::clamp(j, 1, std::max(1, g.threads));
                    options_read(h);
                    return result(h, 0);
                }
            }
            return FALSE;
    }
    return FALSE;
}

// ------------------------------------------------------------------------------------------------------
// page 5: summary
static wstring summary_text() {
    auto& c = g.ch;
    wstring s, game, from = game_root(c.folder);
    if (from.empty()) from = c.folder;
    switch (c.src) {
        case Src::Extracted: game = L"the game files in " + game_dir(); break;
        case Src::Copy: game = (is_dir(from) ? L"copied from " : L"extracted from ") + from + L"\r\n\tto " + join(extracted_dir(), L"DATA"); break;
        case Src::InPlace: game = L"read where they are: " + from; break;
    }
    s += L"Game files:\t" + game + L"\r\n";
    s += wstring(L"\tall files checked\r\n");
    s += L"Saves, settings:\t" + full_path(c.userdir) + L"\r\n";
    s += fmt(L"Building:\t%d compiles at a time, in %s\r\n", c.jobs, join(g.root, L"build\\release").c_str());
    if (pc_defaults()) s += L"PC additions:\tthe game's defaults: 60 fps, resolution fit to the display,\r\n\tfullscreen (ray tracing off)\r\n";
    else {
        wstring on, off;
        auto put = [&](bool v, const wchar_t* n) { (v ? on : off) += (v ? (on.empty() ? L"" : L", ") : (off.empty() ? L"" : L", ")) + wstring(n); };
        put(c.fps60, L"60 fps");
        put(c.fullscreen, L"fullscreen");
        put(c.ao, L"ray-traced AO");
        put(c.gi, L"bounce light");
        put(c.shadows, L"ray-traced shadows");
        s += L"PC additions:\ton: " + (on.empty() ? wstring(L"none") : on) + L"\r\n\toff: " + (off.empty() ? wstring(L"none") : off) +
             L"\r\n\tresolution: " + kResNames[c.res] + L"\r\n\t(play.cmd sets these; the shortcuts start it)\r\n";
    }
    s += L"Uninstall:\tsetup.exe --uninstall, or Settings > Apps (the last page adds the entry)\r\n\r\n";
    s += L"Steps and how long they take (finished steps are skipped when the setup runs again):\r\n";
    s += L"   1.  Check this computer: seconds\r\n";
    s += L"   2.  Visual Studio, Vulkan SDK, the recompiler: a few minutes\r\n";
    s += fmt(L"   3.  Game files, %s: about a minute\r\n", c.src == Src::Copy ? L"copy and check" : L"check");
    s += L"   4.  Recompile the game's code: seconds\r\n";
    s += L"   5.  Build the game: " T_TIME_BUILD L"\r\n";
    s += L"   6.  Saves folder, play.cmd and the shortcut icon: seconds\r\n\r\n";
    bool haveGame = c.src != Src::Copy || !game_root(extracted_dir()).empty();
    bool haveBuild = exists(join(g.root, L"build\\release\\conduit.exe"));
    double need = kBaseGB + (haveGame ? 0 : kGameGB) + (haveBuild ? 0 : kBuildGB);
    s += fmt(L"In all about " T_TIME_TOTAL L". The PC stays usable, but slower.\r\nDisk space: about %.0f GB on %s (%s free).",
             std::ceil(need), g.root.substr(0, 2).c_str(), g.freeGB >= 0 ? gb(g.freeGB).c_str() : L"?");
    return s;
}
static INT_PTR CALLBACK summary_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_INITDIALOG: {
            int tabs = 76;
            SendDlgItemMessageW(h, IDC_SUMMARY, EM_SETTABSTOPS, 1, LPARAM(&tabs));
            return TRUE;
        }
        case WM_CTLCOLORSTATIC:
            if (HWND(l) == GetDlgItem(h, IDC_SUMMARY)) {
                SetBkColor(HDC(w), GetSysColor(COLOR_WINDOW));
                return INT_PTR(GetSysColorBrush(COLOR_WINDOW));
            }
            return FALSE;
        case WM_APP_REFRESH:
            set_text(h, IDC_SUMMARY, summary_text());
            return TRUE;
        case WM_TIMER:
            return auto_timer(h, w);
        case WM_NOTIFY:
            switch (((NMHDR*)l)->code) {
                case PSN_SETACTIVE:
                    set_text(h, IDC_SUMMARY, summary_text());
                    PostMessageW(GetDlgItem(h, IDC_SUMMARY), EM_SETSEL, 0, 0);
                    wiz_buttons(PSWIZB_BACK | PSWIZB_NEXT);
                    next_text(L"&Install");
                    snap(L"summary");
                    auto_next(h);
                    return result(h, 0);
                case PSN_WIZNEXT:
                    save_choices();
                    return result(h, 0);
            }
            return FALSE;
    }
    return FALSE;
}

// ------------------------------------------------------------------------------------------------------
// the engine run
static wstring q(wstring p) {  // quoted argument for powershell -File (a trailing backslash would escape the quote)
    if (!p.empty() && p.back() == L'\\') p += L'.';
    return L"\"" + p + L"\"";
}
static wstring engine_cmdline() {
    wchar_t ps[MAX_PATH];
    ExpandEnvironmentStringsW(L"%SystemRoot%\\System32\\WindowsPowerShell\\v1.0\\powershell.exe", ps, MAX_PATH);
    auto& c = g.ch;
    wstring cmd = q(ps) + L" -NoProfile -ExecutionPolicy Bypass -File " + q(join(g.root, L"tools\\installer\\setup.ps1")) +
                  L" -Wizard -NoShortcut" + fmt(L" -Jobs %d", c.jobs) + L" -UserDir " + q(c.userdir);
    switch (c.src) {
        case Src::Extracted: break;
        case Src::Copy: cmd += L" -GameFolder " + q(c.folder); break;
        case Src::InPlace: cmd += L" -GameFolder " + q(c.folder) + L" -InPlace"; break;
    }
    wstring off = pc_off_list();
    if (!off.empty()) cmd += L" -PcOff " + off;
    wstring on = pc_on_list();
    if (!on.empty()) cmd += L" -PcOn " + on;
    if (c.res >= 1 && c.res <= 4) cmd += wstring(L" -ResScale ") + kResValues[c.res];
    if (!g.engineExtra.empty()) cmd += L" " + g.engineExtra;
    return cmd;
}
// the uninstall engine: the script next to this (temporary) copy of setup.exe, else the package's
static wstring uninstall_cmdline() {
    wchar_t ps[MAX_PATH];
    ExpandEnvironmentStringsW(L"%SystemRoot%\\System32\\WindowsPowerShell\\v1.0\\powershell.exe", ps, MAX_PATH);
    wstring keep;
    for (auto& it : g.un)
        if (wcscmp(it.id, L"program") != 0 && it.keep && it.present) keep += (keep.empty() ? L"" : L",") + wstring(it.id);
    if (keep.empty()) keep = L"none";
    return q(ps) + L" -NoProfile -ExecutionPolicy Bypass -File " + q(g.unScript) + L" -Wizard -Root " + q(g.root) +
           L" -Keep " + keep + L" -Log " + q(g.unLog) + (g.engineExtra.empty() ? L"" : L" " + g.engineExtra);
}
static void log_line(const string& s) {
    if (!g.logf) return;
    fwrite(s.data(), 1, s.size(), g.logf);
    fputc('\n', g.logf);
}
static void reader_main(HANDLE rd) {
    string buf;
    char tmp[8192];
    DWORD n;
    while (ReadFile(rd, tmp, sizeof(tmp), &n, nullptr) && n) {
        buf.append(tmp, n);
        size_t p;
        std::lock_guard<std::mutex> lk(g.mx);
        while ((p = buf.find('\n')) != string::npos) {
            string line = buf.substr(0, p);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.size() >= 3 && (unsigned char)line[0] == 0xEF && (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF)
                line = line.substr(3);
            g.q.push_back(line);
            buf.erase(0, p + 1);
        }
    }
    if (!buf.empty()) {
        std::lock_guard<std::mutex> lk(g.mx);
        g.q.push_back(buf);
    }
    g.eof = true;
}
static void progress_ui(HWND h);
static bool start_engine(HWND h, wstring& err) {
    g.q.clear();
    g.eof = false;
    g.done = g.cancelled = false;
    g.stopText.clear();
    g.result.clear();
    g.unKeptText.clear();
    g.curStep = 0;
    for (auto& s : g.steps) s = StepInfo{};
    g.prDone = g.prTotal = 0;
    g.exitSeen = 0;
    if (!g.logf) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        if (g.uninstall) {  // (never inside the folder that is being removed)
            wchar_t tmp[MAX_PATH];
            GetTempPathW(MAX_PATH, tmp);
            g.wizLog = join(tmp, fmt(L"conduit_uninstall_wizard_%04d%02d%02d_%02d%02d%02d.log", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond));
            g.unLog = join(tmp, fmt(L"conduit_uninstall_%04d%02d%02d_%02d%02d%02d.log", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond));
        } else {
            CreateDirectoryW(join(g.root, L"gamedata").c_str(), nullptr);
            g.wizLog = join(g.root, fmt(L"gamedata\\setup_wizard_%04d%02d%02d_%02d%02d%02d.log", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond));
        }
        // (shared for reading: "Open the setup log" and the user's editor can read it while the wizard runs)
        g.logf = _wfsopen(g.wizLog.c_str(), L"wb", _SH_DENYWR);
    }
    wstring cmd = g.uninstall ? uninstall_cmdline() : engine_cmdline();
    g.runCount++;
    log_line("== setup.exe: " + narrow(cmd));
    if (g.logf) fflush(g.logf);
    // the engine and everything it starts run in a job: Cancel ends exactly those (and they end with the
    // wizard), at below-normal priority so that the PC stays usable during the build
    g.job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_PRIORITY_CLASS;
    li.BasicLimitInformation.PriorityClass = BELOW_NORMAL_PRIORITY_CLASS;
    SetInformationJobObject(g.job, JobObjectExtendedLimitInformation, &li, sizeof(li));
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE wr = nullptr;
    if (!CreatePipe(&g.pipeRd, &wr, &sa, 1 << 16)) { err = L"CreatePipe failed"; return false; }
    SetHandleInformation(g.pipeRd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nul;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError = wr;
    HANDLE inherit[2] = {nul, wr};
    SIZE_T asz = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &asz);
    vector<char> attr(asz);
    si.lpAttributeList = LPPROC_THREAD_ATTRIBUTE_LIST(attr.data());
    InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &asz);
    UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr);
    PROCESS_INFORMATION pi{};
    wchar_t tmpDir[MAX_PATH];
    GetTempPathW(MAX_PATH, tmpDir);  // (the uninstall engine must not hold the folder it removes)
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                             CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | BELOW_NORMAL_PRIORITY_CLASS,
                             nullptr, g.uninstall ? tmpDir : g.root.c_str(), &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(si.lpAttributeList);
    CloseHandle(wr);
    CloseHandle(nul);
    if (!ok) {
        err = fmt(L"Windows PowerShell could not be started (error %lu).", GetLastError());
        CloseHandle(g.pipeRd);
        g.pipeRd = nullptr;
        return false;
    }
    AssignProcessToJobObject(g.job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    g.proc = pi.hProcess;
    g.running = true;
    g.runT0 = GetTickCount64();
    g.reader = std::thread(reader_main, g.pipeRd);
    if (g.taskbar) g.taskbar->SetProgressState(g.sheet, TBPF_INDETERMINATE);
    SetTimer(h, TIMER_RUN, 100, nullptr);
    return true;
}
static void stop_engine() {  // Cancel: ends the engine and everything it started (its job), nothing else
    if (g.running && g.job) {
        g.cancelled = true;
        TerminateJobObject(g.job, 2);
    }
}

static void term_append(HWND term, const wstring& text) {
    SCROLLINFO si{sizeof(si), SIF_ALL};
    GetScrollInfo(term, SB_VERT, &si);
    bool atBottom = si.nMax <= int(si.nPage) || si.nPos + int(si.nPage) >= si.nMax - 1;
    int first = int(SendMessageW(term, EM_GETFIRSTVISIBLELINE, 0, 0));
    SendMessageW(term, WM_SETREDRAW, FALSE, 0);
    int len = GetWindowTextLengthW(term);
    if (len > 700000) {  // keep the view light: the full output is in the log
        int line = int(SendMessageW(term, EM_LINEFROMCHAR, 300000, 0));
        int cut = int(SendMessageW(term, EM_LINEINDEX, line + 1, 0));
        SendMessageW(term, EM_SETSEL, 0, cut);
        SendMessageW(term, EM_REPLACESEL, FALSE, LPARAM(L""));
        len = GetWindowTextLengthW(term);
        first = std::max(0, first - line - 1);
    }
    SendMessageW(term, EM_SETSEL, len, len);
    SendMessageW(term, EM_REPLACESEL, FALSE, LPARAM(text.c_str()));
    if (atBottom) {  // follow the output, from the start of the line (no sideways jump to the caret)
        int last = int(SendMessageW(term, EM_GETLINECOUNT, 0, 0)) - 1;
        int at = int(SendMessageW(term, EM_LINEINDEX, last, 0));
        SendMessageW(term, EM_SETSEL, at, at);
        SendMessageW(term, WM_VSCROLL, SB_BOTTOM, 0);
        SendMessageW(term, WM_HSCROLL, SB_LEFT, 0);
    }
    else {
        int now = int(SendMessageW(term, EM_GETFIRSTVISIBLELINE, 0, 0));
        SendMessageW(term, EM_LINESCROLL, 0, first - now);
    }
    SendMessageW(term, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(term, nullptr, TRUE);
}
static void set_step(int n) {
    ULONGLONG now = GetTickCount64();
    for (int i = 1; i <= g_nSteps; i++)
        if (g.steps[i].st == St::Running && i != n) { g.steps[i].st = St::Pass; g.steps[i].dur = now - g.steps[i].t0; }
    for (int i = 1; i < n && i <= g_nSteps; i++)
        if (g.steps[i].st == St::Pending) g.steps[i].st = St::Pass;
    if (n >= 1 && n <= g_nSteps) { g.steps[n].st = St::Running; g.steps[n].t0 = now; }
    g.curStep = n;
    g.prDone = g.prTotal = 0;
}
static void handle_marker(const wstring& m) {
    auto arg = [&](size_t n) { return m.size() > n ? m.substr(n) : wstring(); };
    if (m.rfind(L"##STEP ", 0) == 0) {
        set_step(_wtoi(arg(7).c_str()));
    } else if (m.rfind(L"##PROGRESS ", 0) == 0) {
        wstring a = arg(11);
        if (a == L"-") { g.prTotal = 0; g.prDone = 0; }
        else {
            double d = 0, t = 0;
            if (swscanf_s(a.c_str(), L"%lf/%lf", &d, &t) == 2) {
                if (t != g.prTotal || d < g.prDone) { g.prT0 = GetTickCount64(); g.prD0 = d; }
                g.prDone = d;
                g.prTotal = t;
            }
        }
    } else if (m.rfind(L"##STOP+ ", 0) == 0) {
        g.stopText += L"\r\n" + arg(8);
    } else if (m.rfind(L"##STOP ", 0) == 0) {
        g.stopText = arg(7);
    } else if (m.rfind(L"##RESULT ", 0) == 0) {
        wstring a = arg(9);
        size_t sp = a.find(L' ');
        if (sp != wstring::npos) {
            wstring k = a.substr(0, sp), v = a.substr(sp + 1);
            if (k == L"kept") g.unKeptText += (g.unKeptText.empty() ? L"" : L"\r\n") + v;  // (one line per kept item)
            else g.result[k] = v;
        }
    } else if (m.rfind(L"##LOG ", 0) == 0) {
        g.transcript = arg(6);
    } else if (m == L"##DONE") {
        g.done = true;
    }
}
static void finish_run(HWND h);
static void run_tick(HWND h) {
    std::deque<string> lines;
    {
        std::lock_guard<std::mutex> lk(g.mx);
        lines.swap(g.q);
    }
    wstring text;
    for (auto& l : lines) {
        log_line(l);
        wstring w = widen(l);
        if (w.rfind(L"##", 0) == 0) handle_marker(w);
        else text += w + L"\r\n";
    }
    if (g.logf && !lines.empty()) fflush(g.logf);
    if (!text.empty()) term_append(GetDlgItem(h, IDC_TERM), text);
    static ULONGLONG lastUi = 0;
    ULONGLONG now = GetTickCount64();
    if (!lines.empty() || now - lastUi > 1000) { progress_ui(h); lastUi = now; }
    if (g.cancelAfter > 0 && g.running && !g.cancelled && now - g.runT0 > ULONGLONG(g.cancelAfter) * 1000) {
        log_line("== test: Cancel pressed (--cancel-after)");
        PropSheet_PressButton(g.sheet, PSBTN_CANCEL);
    }
    if (g.running && WaitForSingleObject(g.proc, 0) == WAIT_OBJECT_0) {
        if (!g.exitSeen) g.exitSeen = now;
        if (!g.eof && now - g.exitSeen > 3000) TerminateJobObject(g.job, 1);  // leftovers holding the pipe
        if (g.eof) {
            std::lock_guard<std::mutex> lk(g.mx);
            if (g.q.empty()) {
                GetExitCodeProcess(g.proc, &g.exitCode);
                finish_run(h);
            }
        }
    }
}
static wstring g_failedTitle;
static void finish_run(HWND h) {
    KillTimer(h, TIMER_RUN);
    if (g.reader.joinable()) g.reader.join();
    CloseHandle(g.proc);
    CloseHandle(g.pipeRd);
    CloseHandle(g.job);
    g.proc = g.pipeRd = g.job = nullptr;
    g.running = false;
    ULONGLONG dur = GetTickCount64() - g.runT0;
    log_line(narrow(fmt(L"== engine exit %lu after %s", g.exitCode, minutes(dur).c_str())));
    if (g.logf) fflush(g.logf);
    if (g.exitCode == 0 && g.done) {
        set_step(g_nSteps + 1);
        progress_ui(h);
        if (g.taskbar) g.taskbar->SetProgressState(g.sheet, TBPF_NOPROGRESS);
        go(g.uninstall ? IDD_UN_DONE : IDD_READY);
        return;
    }
    if (g.curStep >= 1 && g.curStep <= g_nSteps) g.steps[g.curStep].st = St::Fail;
    g_failedTitle = (g.curStep >= 1 && g.curStep <= g_nSteps) ? g_stepNames[g.curStep] : L"";
    const wchar_t* what = g.uninstall ? L"uninstall" : L"setup";
    if (g.cancelled) g.stopText = fmt(L"You stopped the %s.", what);
    else if (g.stopText.empty())
        g.stopText = fmt(L"The %s ended unexpectedly (exit code %lu). The last lines of its output show why; the "
                         L"full output is in the log.", what, g.exitCode);
    progress_ui(h);
    if (g.taskbar) g.taskbar->SetProgressState(g.sheet, TBPF_ERROR);
    FlashWindow(g.sheet, TRUE);
    go(IDD_STOP);
}

// page 6: progress
static void progress_ui(HWND h) {
    HWND lb = GetDlgItem(h, IDC_STEPS);
    InvalidateRect(lb, nullptr, FALSE);
    int n = g.curStep;
    if (n >= 1 && n <= g_nSteps) {
        set_text(h, IDC_CUR_TITLE, fmt(L"Step %d of %d:  %s", n, g_nSteps, g_stepNames[n]));
        set_text(h, IDC_CUR_DESC, g_stepDesc[n]);
    } else if (n == g_nSteps + 1) {
        set_text(h, IDC_CUR_TITLE, L"Done");
        set_text(h, IDC_CUR_DESC, L"Every step is finished.");
    } else {
        set_text(h, IDC_CUR_TITLE, L"Starting ...");
        set_text(h, IDC_CUR_DESC, L"");
    }
    HWND bar = GetDlgItem(h, IDC_BAR);
    LONG_PTR style = GetWindowLongPtrW(bar, GWL_STYLE);
    bool busy = g.running && g.prTotal <= 0;
    if (busy != ((style & PBS_MARQUEE) != 0)) {
        SetWindowLongPtrW(bar, GWL_STYLE, busy ? style | PBS_MARQUEE : style & ~PBS_MARQUEE);
        SendMessageW(bar, PBM_SETMARQUEE, busy, 30);
    }
    ULONGLONG now = GetTickCount64();
    wstring status;
    if (!busy) {
        double frac = g.prTotal > 0 ? std::min(1.0, g.prDone / g.prTotal) : (n == g_nSteps + 1 ? 1.0 : 0.0);
        SendMessageW(bar, PBM_SETRANGE32, 0, 1000);
        SendMessageW(bar, PBM_SETPOS, WPARAM(frac * 1000), 0);
        if (g.taskbar && g.running) {
            g.taskbar->SetProgressState(g.sheet, TBPF_NORMAL);
            g.taskbar->SetProgressValue(g.sheet, ULONGLONG(frac * 1000), 1000);
        }
        if (g.prTotal > 0) {
            // step 3 counts bytes (copy / check), the build counts Ninja's steps
            status = (n == 3 && !g.uninstall) ? fmt(L"%.0f of %.0f MB  (%.0f %%)", g.prDone / 1048576.0, g.prTotal / 1048576.0, frac * 100)
                                              : fmt(L"%s of %s  (%.0f %%)", thousands(uint64_t(g.prDone)).c_str(),
                                                    thousands(uint64_t(g.prTotal)).c_str(), frac * 100);
            double rate = (g.prDone - g.prD0) / double(std::max<ULONGLONG>(1, now - g.prT0));
            if (frac > 0.03 && now - g.prT0 > 60000 && rate > 0)
                status += L"  \u00B7  about " + minutes(ULONGLONG((g.prTotal - g.prDone) / rate)) + L" left";
        }
    } else if (g.taskbar) {
        g.taskbar->SetProgressState(g.sheet, TBPF_INDETERMINATE);
    }
    set_text(h, IDC_CUR_STATUS, status);
    if (g.runT0 && n >= 1 && n <= g_nSteps && g.steps[n].t0)
        set_text(h, IDC_ELAPSED, fmt(L"This step: %s     In all: %s", minutes((g.running ? now : g.steps[n].t0 + g.steps[n].dur) - g.steps[n].t0).c_str(),
                                     minutes(now - g.runT0).c_str()));
}
static void progress_draw(DRAWITEMSTRUCT* d) {
    int i = int(d->itemID) + 1;
    if (i < 1 || i > g_nSteps) return;
    HWND lb = d->hwndItem;
    HDC dc = d->hDC;
    RECT r = d->rcItem;
    FillRect(dc, &r, GetSysColorBrush(COLOR_WINDOW));
    SetBkMode(dc, TRANSPARENT);
    auto& s = g.steps[i];
    HGDIOBJ o = SelectObject(dc, g.fSym);
    SetTextColor(dc, st_color(s.st == St::Pending ? St::Info : s.st));
    RECT gr{r.left + scale(lb, 2), r.top, r.left + scale(lb, 22), r.bottom};
    DrawTextW(dc, st_glyph(s.st), -1, &gr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, s.st == St::Running ? g.fBold : HFONT(SendMessageW(GetParent(lb), WM_GETFONT, 0, 0)));
    SetTextColor(dc, s.st == St::Pending ? RGB(120, 120, 120) : GetSysColor(COLOR_WINDOWTEXT));
    RECT t{r.left + scale(lb, 22), r.top, r.right, r.bottom};
    DrawTextW(dc, g_stepNames[i], -1, &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(dc, o);
}
static void progress_sample(HWND h);
static INT_PTR CALLBACK progress_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_INITDIALOG: {
            ensure_fonts(h);
            HWND lb = GetDlgItem(h, IDC_STEPS);
            for (int i = 1; i <= g_nSteps; i++) SendMessageW(lb, LB_ADDSTRING, 0, LPARAM(i));
            RECT rc;
            GetClientRect(lb, &rc);
            SendMessageW(lb, LB_SETITEMHEIGHT, 0, std::max<LONG>(scale(h, 16), rc.bottom / 8));
            SendDlgItemMessageW(h, IDC_TERM, WM_SETFONT, WPARAM(g.fMono), FALSE);
            SendDlgItemMessageW(h, IDC_TERM, EM_SETLIMITTEXT, 0, 0);
            SendDlgItemMessageW(h, IDC_CUR_TITLE, WM_SETFONT, WPARAM(g.fBold), FALSE);
            return TRUE;
        }
        case WM_DPICHANGED_AFTERPARENT: {
            g.fontDpi = 0;
            ensure_fonts(h);
            SendDlgItemMessageW(h, IDC_TERM, WM_SETFONT, WPARAM(g.fMono), TRUE);
            SendDlgItemMessageW(h, IDC_CUR_TITLE, WM_SETFONT, WPARAM(g.fBold), TRUE);
            RECT rc;
            GetClientRect(GetDlgItem(h, IDC_STEPS), &rc);
            SendDlgItemMessageW(h, IDC_STEPS, LB_SETITEMHEIGHT, 0, std::max<LONG>(scale(h, 16), rc.bottom / 8));
            return TRUE;
        }
        case WM_MEASUREITEM:
            ((MEASUREITEMSTRUCT*)l)->itemHeight = 20;
            return TRUE;
        case WM_DRAWITEM:
            progress_draw((DRAWITEMSTRUCT*)l);
            return TRUE;
        case WM_CTLCOLORSTATIC:
            if (HWND(l) == GetDlgItem(h, IDC_TERM)) {
                static HBRUSH b = CreateSolidBrush(RGB(12, 12, 12));
                SetTextColor(HDC(w), RGB(204, 204, 204));
                SetBkColor(HDC(w), RGB(12, 12, 12));
                return INT_PTR(b);
            }
            return FALSE;
        case WM_TIMER:
            if (w == TIMER_RUN) run_tick(h);
            else if (w == TIMER_SNAP) snap(L"progress");
            return TRUE;
        case WM_APP_REFRESH:
            progress_sample(h);
            return TRUE;
        case WM_NOTIFY:
            switch (((NMHDR*)l)->code) {
                case PSN_SETACTIVE: {
                    wiz_buttons(0, PSWIZB_CANCEL);
                    if (g.preview) return result(h, 0);
                    if (!g.running) {
                        SetDlgItemTextW(h, IDC_TERM, L"");
                        wstring err;
                        if (!start_engine(h, err)) {
                            g.stopText = err;
                            g_failedTitle.clear();
                            PostMessageW(g.sheet, PSM_SETCURSELID, 0, IDD_STOP);
                        }
                    }
                    progress_ui(h);
                    if (!g.snapDir.empty()) SetTimer(h, TIMER_SNAP, 5 * 60 * 1000, nullptr);
                    return result(h, 0);
                }
                case PSN_KILLACTIVE:
                    KillTimer(h, TIMER_SNAP);
                    if (!g.snapDir.empty()) snap(L"progress_end");
                    return result(h, FALSE);
                case PSN_QUERYCANCEL:
                    if (g.running) {
                        if (g.autoMode || MessageBoxW(g.sheet,
                                        g.uninstall ? L"Stop the uninstall now?\n\nWhat is removed stays removed; the rest "
                                                      L"stays, with the install record: Retry finishes the job."
                                                    : L"Stop the setup now?\n\nThe steps finished so far are kept: Retry, or running "
                                                      L"setup.exe again later, continues from there.",
                                        g.uninstall ? L"Stop the uninstall" : L"Stop the setup",
                                        MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES)
                            stop_engine();
                        return result(h, TRUE);  // the stop page follows when the engine has ended
                    }
                    return result(h, FALSE);
            }
            return FALSE;
    }
    return FALSE;
}

// ------------------------------------------------------------------------------------------------------
// page 7: ready
static wstring g_exe, g_args, g_target, g_targetArgs, g_workdir, g_icon;
static void ready_values() {
    g_exe = g.result.count(L"exe") ? g.result[L"exe"] : join(g.root, L"build\\release\\conduit.exe");
    g_args = g.result.count(L"args") ? g.result[L"args"]
                                     : L"--gamedata \"" + game_dir() + L"\" --user \"" + full_path(g.ch.userdir) + L"\"";
    g_target = g.result.count(L"target") ? g.result[L"target"] : g_exe;
    g_targetArgs = g.result.count(L"targetargs") ? g.result[L"targetargs"] : g_args;
    g_workdir = g.result.count(L"workdir") ? g.result[L"workdir"] : g.root;
    g_icon = g.result.count(L"icon") ? g.result[L"icon"] : L"";
}
static bool via_cmd() { return _wcsicmp(PathFindFileNameW(g_target.c_str()), L"cmd.exe") == 0; }
static bool make_link(const wstring& lnk, const wstring& exe, const wstring& args, const wstring& workdir,
                      const wstring& icon, const wchar_t* desc, bool minimised = false) {
    IShellLinkW* sl = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl)))) return false;
    sl->SetPath(exe.c_str());
    sl->SetArguments(args.c_str());
    sl->SetWorkingDirectory(workdir.c_str());
    sl->SetDescription(desc);
    if (minimised) sl->SetShowCmd(SW_SHOWMINNOACTIVE);
    if (!icon.empty() && exists(icon)) sl->SetIconLocation(icon.c_str(), 0);
    else if (minimised) sl->SetIconLocation(g_exe.c_str(), 0);  // (cmd.exe's icon otherwise)
    IPersistFile* pf = nullptr;
    bool ok = SUCCEEDED(sl->QueryInterface(IID_PPV_ARGS(&pf))) && SUCCEEDED(pf->Save(lnk.c_str(), TRUE));
    if (pf) pf->Release();
    sl->Release();
    return ok;
}
static bool make_shortcut(const wstring& lnk) {
    return make_link(lnk, g_target, g_targetArgs, g_workdir, g_icon,
                     T_NAME L" (static recompilation, built from your own game files)", via_cmd());
}
// the install record (gamedata\install_manifest.ini, written by the engine as UTF-16): what the uninstaller may remove
static wstring manifest_path() { return join(g.root, L"gamedata\\install_manifest.ini"); }
static void record(const wchar_t* section, const wchar_t* key, const wstring& v) {
    if (g.preview) return;
    WritePrivateProfileStringW(section, key, v.c_str(), manifest_path().c_str());
}
// setup.exe of this installation (the uninstaller): this program when it sits in the folder, else <folder>\setup.exe
static wstring setup_exe_path() {
    wchar_t self[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, self, _countof(self));
    wstring s = self;
    return _wcsnicmp(s.c_str(), (g.root + L"\\").c_str(), g.root.size() + 1) == 0 ? s : join(g.root, L"setup.exe");
}
static wstring uninstall_key() { return fmt(L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\wrc-" T_ID L"-%08x", fnv32(g.root)); }
// Settings > Apps entry (per user, no administrator rights); written only when the user leaves its box ticked
static bool register_app(wstring& err) {
    HKEY k = nullptr;
    wstring key = uninstall_key();
    record(L"registry", L"key", key);  // (recorded first: the uninstaller removes what the record lists)
    LONG r = RegCreateKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr);
    if (r != ERROR_SUCCESS) { err = fmt(L"registry error %ld", r); return false; }
    auto sz = [&](const wchar_t* n, const wstring& v) {
        RegSetValueExW(k, n, 0, REG_SZ, (const BYTE*)v.c_str(), DWORD((v.size() + 1) * sizeof(wchar_t)));
    };
    auto dw = [&](const wchar_t* n, DWORD v) { RegSetValueExW(k, n, 0, REG_DWORD, (const BYTE*)&v, sizeof(v)); };
    wstring setup = setup_exe_path();
    uint64_t bytes = 0, files = 0;
    tree_size(g.root, bytes, files);
    SYSTEMTIME t;
    GetLocalTime(&t);
    wstring ver = L"1.0";  // (VERSION.txt: "... packaged yyyy-mm-dd": the date as the version)
    size_t at = g.version.rfind(L"packaged ");
    if (at != wstring::npos) ver = trim(g.version.substr(at + 9, 10));
    sz(L"DisplayName", T_UNINSTALL_NAME);
    sz(L"DisplayIcon", !g_icon.empty() && exists(g_icon) ? g_icon : setup + L",0");
    sz(L"DisplayVersion", ver);
    sz(L"Publisher", L"private build (static recompilation)");
    sz(L"Comments", L"Built on this PC from your own copy of the game");
    sz(L"InstallLocation", g.root);
    sz(L"UninstallString", L"\"" + setup + L"\" --uninstall");
    sz(L"InstallDate", fmt(L"%04d%02d%02d", t.wYear, t.wMonth, t.wDay));
    dw(L"NoModify", 1);
    dw(L"NoRepair", 1);
    dw(L"EstimatedSize", DWORD(std::min<uint64_t>(bytes / 1024, 0xFFFFFFFFu)));
    RegCloseKey(k);
    return true;
}
static wstring known(REFKNOWNFOLDERID id) {
    wchar_t* p = nullptr;
    wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p))) r = p;
    CoTaskMemFree(p);
    return r;
}
static void open_link(HWND h, const wchar_t* id) {
    wstring what = id;
    if (what == L"log") {
        wstring p = g.uninstall && exists(g.unLog) ? g.unLog : !g.wizLog.empty() && exists(g.wizLog) ? g.wizLog : g.transcript;
        if (g.logf) fflush(g.logf);
        if (!p.empty()) ShellExecuteW(h, L"open", L"notepad.exe", q(p).c_str(), nullptr, SW_SHOWNORMAL);
    } else if (what == L"folder") {
        ShellExecuteW(h, L"open", g.root.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (what == L"install") {
        wstring p = join(g.root, L"INSTALL.txt");
        if (!exists(p)) p = join(g.root, L"tools\\installer\\INSTALL.txt");
        ShellExecuteW(h, L"open", L"notepad.exe", q(p).c_str(), nullptr, SW_SHOWNORMAL);
    }
}
static INT_PTR CALLBACK ready_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_INITDIALOG:
            check(h, IDC_SC_DESKTOP, true);
            check(h, IDC_SC_START, true);
            check(h, IDC_SC_REGISTER, g.registerApp);
            check(h, IDC_START_GAME, g.startGame);
            set_text(h, IDC_READY_LINKS, L"<a id=\"log\">Open the setup log</a>      <a id=\"folder\">Open the game "
                                         L"folder</a>      <a id=\"install\">Read INSTALL.txt</a>");
            return TRUE;
        case WM_APP_REFRESH:
            ready_values();
            set_text(h, IDC_READY_TEXT,
                     T_NAME L" has been built from your game files and is ready to play.\nIt starts with " + g_exe +
                         L" (or play.cmd in the game folder).");
            set_text(h, IDC_READY_TIPS,
                     L"In the game: keyboard and mouse (WASD, the mouse aims) or an Xbox controller.\n"
                     L"      F11, Alt+Enter\twindow / fullscreen          F1\tshow the mouse pointer\n"
                     L"      F6 / F7 / F8\tray-traced AO / bounce light / shadows on or off\n"
                     L"INSTALL.txt lists all keys.\n\n"
                     L"Your saves are in " + full_path(g.ch.userdir) + L", your game files in " + game_dir() +
                         (g.ch.src == Src::InPlace ? L" (read where they are)." : L".") +
                         L" Never share these folders. To uninstall: Settings > Apps, or setup.exe --uninstall (it asks "
                         L"what to keep).");
            return TRUE;
        case WM_NOTIFY: {
            auto* nm = (NMHDR*)l;
            if ((nm->code == NM_CLICK || nm->code == NM_RETURN) && nm->idFrom == IDC_READY_LINKS) {
                open_link(h, ((NMLINK*)l)->item.szID);
                return TRUE;
            }
            switch (nm->code) {
                case PSN_SETACTIVE:
                    SendMessageW(h, WM_APP_REFRESH, 0, 0);
                    wiz_buttons(PSWIZB_FINISH, PSWIZB_FINISH);
                    if (g.autoMode) {
                        check(h, IDC_SC_DESKTOP, !g.shortcutDir.empty());
                        check(h, IDC_SC_START, !g.shortcutDir.empty());
                        check(h, IDC_SC_REGISTER, g.registerApp);
                    }
                    snap(L"ready");
                    if (g.autoMode) SetTimer(h, TIMER_AUTO, 1000, nullptr);
                    return result(h, 0);
                case PSN_WIZFINISH: {
                    if (g.preview) return result(h, FALSE);
                    ready_values();
                    wstring failed;
                    // (each one goes into the install record first: the uninstaller removes what is listed there)
                    for (auto [id, kf, name, key] : {std::tuple{IDC_SC_DESKTOP, FOLDERID_Desktop, L"desktop", L"desktop"},
                                                     std::tuple{IDC_SC_START, FOLDERID_Programs, L"Start menu", L"start"}}) {
                        if (!checked(h, id)) continue;
                        wstring dir = g.shortcutDir.empty() ? known(kf) : g.shortcutDir;
                        wstring lnk = g.shortcutDir.empty() ? join(dir, T_SHORTCUT_NAME L".lnk")
                                                            : join(dir, fmt(T_SHORTCUT_NAME L" (%s).lnk", name));
                        if (!g.shortcutDir.empty()) CreateDirectoryW(dir.c_str(), nullptr);
                        record(L"shortcuts", key, lnk);
                        bool ok = make_shortcut(lnk);
                        log_line(narrow((ok ? L"shortcut: " : L"shortcut FAILED: ") + lnk));
                        if (!ok) failed += L"\n" + lnk;
                        if (id == IDC_SC_START) {  // "Uninstall ..." next to the game's Start-menu shortcut
                            wstring un = g.shortcutDir.empty() ? join(dir, L"Uninstall " T_SHORTCUT_NAME L".lnk")
                                                               : join(dir, L"Uninstall " T_SHORTCUT_NAME L" (Start menu).lnk");
                            record(L"shortcuts", L"uninstall", un);
                            bool ok2 = make_link(un, setup_exe_path(), L"--uninstall", g.root, g_icon,
                                                 L"Uninstall " T_NAME L" (asks what to keep)");
                            log_line(narrow((ok2 ? L"shortcut: " : L"shortcut FAILED: ") + un));
                            if (!ok2) failed += L"\n" + un;
                        }
                    }
                    if (checked(h, IDC_SC_REGISTER)) {
                        wstring err;
                        bool ok = register_app(err);
                        log_line(narrow(ok ? L"Settings > Apps: HKCU\\" + uninstall_key() : L"Settings > Apps entry FAILED: " + err));
                        if (!ok) failed += L"\nthe Settings > Apps entry (" + err + L")";
                    }
                    if (checked(h, IDC_START_GAME))
                        ShellExecuteW(h, L"open", g_target.c_str(), g_targetArgs.c_str(), g_workdir.c_str(),
                                      via_cmd() ? SW_SHOWMINNOACTIVE : SW_SHOWNORMAL);
                    if (!failed.empty() && !g.autoMode)
                        MessageBoxW(h, (L"These shortcuts could not be created:" + failed + L"\n\nplay.cmd in the game folder starts the game as well.").c_str(),
                                    L"Shortcuts", MB_OK | MB_ICONWARNING);
                    g.exitResult = failed.empty() ? 0 : 5;
                    if (g.logf) fflush(g.logf);
                    return result(h, FALSE);
                }
            }
            return FALSE;
        }
        case WM_TIMER:
            if (w != TIMER_AUTO) return FALSE;
            if (!g_snapQueue.empty()) return TRUE;  // (--snap: the page first)
            KillTimer(h, TIMER_AUTO);
            PropSheet_PressButton(g.sheet, PSBTN_FINISH);
            return TRUE;
    }
    return FALSE;
}

// ------------------------------------------------------------------------------------------------------
// page 8: stopped
static INT_PTR CALLBACK stop_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_INITDIALOG:
            set_text(h, IDC_STOP_LINKS, g.uninstall ? L"<a id=\"log\">Open the log</a>      <a id=\"folder\">Open the folder</a>"
                                                    : L"<a id=\"log\">Open the setup log</a>      <a id=\"install\">Read "
                                                      L"INSTALL.txt</a>");
            return TRUE;
        case WM_CTLCOLORSTATIC:
            if (HWND(l) == GetDlgItem(h, IDC_STOP_TEXT)) {
                SetTextColor(HDC(w), RGB(150, 30, 20));
                SetBkColor(HDC(w), GetSysColor(COLOR_WINDOW));
                return INT_PTR(GetSysColorBrush(COLOR_WINDOW));
            }
            return FALSE;
        case WM_APP_REFRESH: {
            const wchar_t* what = g.uninstall ? L"uninstall" : L"setup";
            set_text(h, IDC_STOP_INTRO, g.cancelled ? fmt(L"The %s was stopped.", what) :
                     g_failedTitle.empty() ? fmt(L"The %s stopped. What happened, and what to do:", what) :
                     fmt(L"The %s stopped at step %d, \"%s\". What happened, and what to do:", what, g.curStep, g_failedTitle.c_str()));
            wstring t = g.stopText;
            for (size_t p = 0; (p = t.find(L"\n", p)) != wstring::npos; p += 2)
                if (p == 0 || t[p - 1] != L'\r') t.insert(p, L"\r"); else p--;
            set_text(h, IDC_STOP_TEXT, t);
            set_text(h, IDC_STOP_NOTE,
                     g.uninstall ? L"Fix the problem (close the game, or a window that uses a file of the folder), then "
                                   L"press Retry: the uninstall continues. Back changes what to keep; Cancel closes it "
                                   L"(Settings > Apps starts it again)."
                                 : L"Nothing is lost. Fix the problem, then press Retry: the finished steps are skipped. Back "
                                   L"changes your choices; Cancel closes the setup (run setup.exe again later to continue).");
            return TRUE;
        }
        case WM_NOTIFY: {
            auto* nm = (NMHDR*)l;
            if ((nm->code == NM_CLICK || nm->code == NM_RETURN) && nm->idFrom == IDC_STOP_LINKS) {
                open_link(h, ((NMLINK*)l)->item.szID);
                return TRUE;
            }
            switch (nm->code) {
                case PSN_SETACTIVE:
                    SendMessageW(h, WM_APP_REFRESH, 0, 0);
                    wiz_buttons(PSWIZB_BACK | PSWIZB_NEXT);
                    next_text(L"&Retry");
                    PostMessageW(GetDlgItem(h, IDC_STOP_TEXT), EM_SETSEL, 0, 0);  // (no select-all from the focus)
                    snap(L"stopped");
                    if (g.autoMode) {
                        g.exitResult = 1;
                        SetTimer(h, TIMER_AUTO, 1000, nullptr);
                    }
                    return result(h, 0);
                case PSN_WIZNEXT: return result(h, IDD_PROGRESS);
                case PSN_WIZBACK: return result(h, g.uninstall ? IDD_UN_KEEP : IDD_GAME);
            }
            return FALSE;
        }
        case WM_TIMER:
            if (w != TIMER_AUTO) return FALSE;
            if (!g_snapQueue.empty()) return TRUE;  // (--snap: the page first)
            KillTimer(h, TIMER_AUTO);
            PropSheet_PressButton(g.sheet, PSBTN_CANCEL);
            return TRUE;
    }
    return FALSE;
}

// ======================================================================================================
// the uninstall wizard (setup.exe --uninstall): what the install record lists, what to keep, then
// tools\installer\uninstall.ps1 removes it (the engine decides from the record itself; these sizes only inform)
static bool inside_root(const wstring& p) {
    return p.size() > g.root.size() + 1 && _wcsnicmp(p.c_str(), (g.root + L"\\").c_str(), g.root.size() + 1) == 0;
}
static bool is_link(const wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT);
}
static bool behind_link(const wstring& p) {  // a folder between the install folder and p is a link
    for (wstring cur = parent(p); cur.size() > g.root.size(); cur = parent(cur))
        if (is_link(cur)) return true;
    return false;
}
static wstring resolve(const wstring& v) { return full_path(PathIsRelativeW(v.c_str()) ? join(g.root, v) : v); }
static vector<std::pair<wstring, wstring>> ini_section(const wstring& file, const wchar_t* sec) {
    vector<std::pair<wstring, wstring>> r;
    vector<wchar_t> buf(65536);
    DWORD n = GetPrivateProfileSectionW(sec, buf.data(), DWORD(buf.size()), file.c_str());
    for (const wchar_t* p = buf.data(); p < buf.data() + n && *p; p += wcslen(p) + 1) {
        wstring line = p;
        size_t eq = line.find(L'=');
        if (eq != wstring::npos) r.push_back({trim(line.substr(0, eq)), trim(line.substr(eq + 1))});
    }
    return r;
}
static UnItem* un_item(const wchar_t* id) {
    for (auto& it : g.un)
        if (wcscmp(it.id, id) == 0) return &it;
    return nullptr;
}
static void un_init_items() {
    g.un.clear();
    g.un.push_back({L"program", L"The program: its files, the build, the recompiled code, play.cmd, the logs"});
    g.un.push_back({L"saves", L"Keep my saves and settings (the game's NAND)"});
    g.un.push_back({L"game", L"Keep my extracted game files"});
    for (auto& it : g.un) it.keep = wcscmp(it.id, L"program") != 0;
}
// reads the install record and measures every item (runs on a thread: a few seconds for a large build folder)
static void un_scan() {
    un_init_items();
    g.unError.clear();
    wstring man = manifest_path();
    if (!exists(man)) {
        g.unError = L"This folder has no install record (gamedata\\install_manifest.ini): it was not installed by this "
                    L"setup, or the record was deleted. The uninstaller removes only what such a record lists, so it "
                    L"stops here.\n\nTo remove the game by hand: copy out what you want to keep (userdata holds your "
                    L"saves), then delete the folder " + g.root + L" and the \"" T_SHORTCUT_NAME L"\" shortcuts.";
        g.manifestOk = false;
        return;
    }
    wchar_t title[64] = L"";
    GetPrivateProfileStringW(L"install", L"title", L"", title, 64, man.c_str());
    if (wstring(title) != T_ID || !(exists(join(g.root, L"VERSION.txt")) || exists(join(g.root, L"MANIFEST.txt")))) {
        g.unError = L"The install record in this folder is not one of an installed " T_NAME L" package (title " +
                    wstring(title) + L", VERSION.txt / MANIFEST.txt missing). Nothing is removed.";
        g.manifestOk = false;
        return;
    }
    g.manifestOk = true;
    static const std::map<wstring, const wchar_t*> cat = {
        {L"build", L"program"}, {L"generated", L"program"}, {L"icon", L"program"}, {L"play", L"program"},
        {L"log", L"program"}, {L"choices", L"program"}, {L"verified", L"program"}, {L"user", L"saves"}, {L"game", L"game"}};
    for (auto& [k, v] : ini_section(man, L"items")) {
        if (v.empty()) continue;
        if (k == L"game_external") { un_item(L"game")->outside.push_back(v); continue; }
        const wchar_t* c = cat.count(k) ? cat.at(k) : nullptr;
        if (!c) continue;
        UnItem* it = un_item(c);
        vector<wstring> ps;
        if (v.find_first_of(L"*?") != wstring::npos) {  // a file pattern (the setup logs)
            wstring dir = resolve(parent(v)), pat = v.substr(v.find_last_of(L"\\/") + 1);
            WIN32_FIND_DATAW fd;
            HANDLE h = FindFirstFileW(join(dir, pat).c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) {
                do
                    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) ps.push_back(join(dir, fd.cFileName));
                while (FindNextFileW(h, &fd));
                FindClose(h);
            }
        } else ps.push_back(resolve(v));
        for (auto& p : ps) {
            if (!inside_root(p) || behind_link(p)) { it->outside.push_back(p); continue; }
            if (!exists(p)) continue;
            it->paths.push_back(p);
        }
    }
    // the package's own files (MANIFEST.txt, written by make_package.ps1: "<size>\t<path>")
    UnItem* prog = un_item(L"program");
    string pk = read_file(join(g.root, L"MANIFEST.txt"), 8 << 20);
    for (size_t p = 0; p < pk.size();) {
        size_t e = pk.find('\n', p);
        string line = pk.substr(p, e == string::npos ? string::npos : e - p);
        p = e == string::npos ? pk.size() : e + 1;
        size_t tab = line.find('\t');
        if (line.empty() || line[0] == '#' || tab == string::npos) continue;
        wstring f = resolve(trim(widen(line.substr(tab + 1))));
        if (inside_root(f) && !behind_link(f) && exists(f)) prog->paths.push_back(f);
    }
    for (auto& it : g.un)
        for (auto& p : it.paths) tree_size(p, it.bytes, it.files);
    for (auto& it : g.un) {
        it.present = !it.paths.empty();
        if (!it.present) it.keep = false;
    }
}
static void un_sample() {  // preview: an installation with a copied disc and the default user folder
    un_init_items();
    g.manifestOk = true;
    struct S { const wchar_t* id; double gbs; uint64_t files; const wchar_t* path; };
    const S s[] = {{L"program", 1.4, 2150, L"build"}, {L"saves", 0.0003, 24, L"userdata"},
                   {L"game", 2.4, 357, L"gamedata\\extracted"}};
    for (auto& x : s) {
        UnItem* it = un_item(x.id);
        it->paths.push_back(join(g.root, x.path));
        if (wcscmp(x.id, L"program") == 0)
            for (const wchar_t* more : {L"generated", L"runtime", L"tools"}) it->paths.push_back(join(g.root, more));
        it->bytes = uint64_t(x.gbs * 1024 * 1024 * 1024);
        it->files = x.files;
        it->present = true;
    }
}
static wstring size_text(uint64_t b) {
    double v = double(b);
    if (v >= 1024.0 * 1024 * 1024) return gb(v / (1024.0 * 1024 * 1024));
    if (v >= 1024.0 * 1024) return fmt(L"%.0f MB", v / (1024.0 * 1024));
    return fmt(L"%.0f KB", std::max(1.0, v / 1024.0));
}
// conduit.exe (or anything else) running from the install folder
static wstring running_from_root() {
    wstring r;
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s == INVALID_HANDLE_VALUE) return r;
    PROCESSENTRY32W pe{sizeof(pe)};
    for (BOOL ok = Process32FirstW(s, &pe); ok; ok = Process32NextW(s, &pe)) {
        if (pe.th32ProcessID == GetCurrentProcessId()) continue;
        HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
        if (!p) continue;
        wchar_t path[MAX_PATH * 2];
        DWORD n = _countof(path);
        if (QueryFullProcessImageNameW(p, 0, path, &n) && inside_root(path))
            r += (r.empty() ? L"" : L", ") + fmt(L"%s (process %lu)", pe.szExeFile, pe.th32ProcessID);
        CloseHandle(p);
    }
    CloseHandle(s);
    return r;
}
static void un_start_scan(HWND h) {
    if (g.sizing) return;
    g.sizing = true;
    if (g.preview) {
        un_sample();
        g.sizing = false;
        return;
    }
    std::thread([h] {
        un_scan();
        PostMessageW(h, WM_APP_SIZES, 0, 0);
    }).detach();
}

// page U1: welcome
static void un_welcome_fill(HWND h) {
    wstring t = L"This removes " T_NAME L" for Windows from\n      " + g.root +
                L"\n\nIt removes only what the installation made, as its install record lists it: the program, its "
                L"build, the recompiled code and the shortcuts. On the next page you choose what to keep: your saves "
                L"and settings, and your extracted game files (both are kept unless you untick them).\n\n"
                L"Nothing outside this folder is touched, except the shortcuts that point into it and the entry in "
                L"Settings > Apps. Game files you used in place elsewhere are never touched; links are removed as "
                L"links, never followed.\n\n";
    if (!g.sizing && !g.manifestOk)  // (the explanation takes the main text; the red line says it in short)
        t = L"This would remove " T_NAME L" for Windows from\n      " + g.root + L"\n\n" + g.unError;
    else if (g.sizing) t += L"Measuring the installation ...";
    else if (g.manifestOk) {
        t += L"In this installation:\n";
        for (auto& it : g.un) {
            if (!it.present) continue;
            static const std::map<wstring, const wchar_t*> name = {{L"program", L"the program, build and recompiled code"},
                {L"saves", L"saves and settings"}, {L"game", L"game files"}};
            t += fmt(L"      %s:  %s\n", name.at(it.id), size_text(it.bytes).c_str());
        }
    }
    set_text(h, IDC_UN_TEXT, t);
    wstring st;
    if (!g.sizing && !g.manifestOk) st = L"\u2716  Nothing can be uninstalled here: there is no install record of this setup.";
    else if (!g.unRunning.empty())
        st = L"\u2716  The game is running from this folder: " + g.unRunning + L". Close it, then press Re-check.";
    set_text(h, IDC_UN_STATUS, st);
    ShowWindow(GetDlgItem(h, IDC_UN_RECHECK), !g.unRunning.empty() ? SW_SHOW : SW_HIDE);
    if (PropSheet_GetCurrentPageHwnd(g.sheet) == h) {
        bool ok = !g.sizing && g.manifestOk && g.unRunning.empty();
        wiz_buttons(ok ? PSWIZB_NEXT : 0, PSWIZB_NEXT | PSWIZB_CANCEL);
        if (!g.sizing) {
            snap(L"uninstall_welcome");
            if (g.autoMode) {
                if (ok) auto_next(h);
                else { g.exitResult = 4; PropSheet_PressButton(g.sheet, PSBTN_CANCEL); }
            }
        }
    }
}
static INT_PTR CALLBACK un_welcome_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_INITDIALOG: {
            int tabs = 60;
            SendDlgItemMessageW(h, IDC_UN_TEXT, EM_SETTABSTOPS, 1, LPARAM(&tabs));
            set_text(h, IDC_VERSION, g.version);
            return TRUE;
        }
        case WM_CTLCOLORSTATIC:
            if (HWND(l) == GetDlgItem(h, IDC_UN_STATUS)) {
                SetTextColor(HDC(w), RGB(170, 40, 25));
                SetBkMode(HDC(w), TRANSPARENT);
                return INT_PTR(GetStockObject(NULL_BRUSH));
            }
            return FALSE;
        case WM_APP_SIZES:
            g.sizing = false;
            un_welcome_fill(h);
            return TRUE;
        case WM_APP_REFRESH:
            un_welcome_fill(h);
            return TRUE;
        case WM_TIMER:
            return auto_timer(h, w);
        case WM_COMMAND:
            if (LOWORD(w) == IDC_UN_RECHECK) {
                g.unRunning = g.preview ? g.unRunning : running_from_root();
                un_welcome_fill(h);
                return TRUE;
            }
            return FALSE;
        case WM_NOTIFY:
            switch (((NMHDR*)l)->code) {
                case PSN_SETACTIVE:
                    next_text(L"&Next");
                    if (!g.preview) g.unRunning = running_from_root();
                    if (g.un.empty() && !g.sizing) un_start_scan(h);
                    un_welcome_fill(h);
                    return result(h, 0);
                case PSN_WIZNEXT:
                    if (g.sizing || !g.manifestOk) return result(h, -1);
                    if (!g.preview) g.unRunning = running_from_root();
                    if (!g.unRunning.empty()) { un_welcome_fill(h); return result(h, -1); }
                    return result(h, 0);
            }
            return FALSE;
    }
    return FALSE;
}

// page U2: what to keep (both kept by default: the saves are deleted only when unticked and confirmed, the game files
// only when unticked)
static const int kUnChecks[2] = {IDC_UN_KEEP_SAVES, IDC_UN_KEEP_GAME};
static const int kUnSizes[2] = {IDC_UN_SIZE_SAVES, IDC_UN_SIZE_GAME};
static const int kUnNotes[2] = {IDC_UN_NOTE_SAVES, IDC_UN_NOTE_GAME};
static const wchar_t* kUnIds[2] = {L"saves", L"game"};
static wstring rel_or_full(const wstring& p) { return inside_root(p) ? p.substr(g.root.size() + 1) : p; }
static void un_keep_fill(HWND h) {
    UnItem* prog = un_item(L"program");
    set_text(h, IDC_UN_KEEP_INTRO,
             fmt(L"Untick what you want removed too. The program itself (%s) is always removed. What you keep stays in "
                 L"this folder, with a README-kept.txt that says what it is; with nothing kept the folder goes too.",
                 size_text(prog ? prog->bytes : 0).c_str()));
    for (int i = 0; i < 2; i++) {
        UnItem* it = un_item(kUnIds[i]);
        set_text(h, kUnChecks[i], it->label);
        check(h, kUnChecks[i], it->present && it->keep);
        EnableWindow(GetDlgItem(h, kUnChecks[i]), it->present);
        set_text(h, kUnSizes[i], it->present ? size_text(it->bytes) : L"");
        wstring note;
        for (size_t k = 0; k < it->paths.size() && k < 2; k++) note += (k ? L", " : L"") + rel_or_full(it->paths[k]);
        if (it->paths.size() > 2) note += fmt(L" and %zu more", it->paths.size() - 2);
        if (!it->present) note = L"not in this installation";
        for (auto& o : it->outside) note += (note.empty() ? L"" : L"; ") + o + L" (outside this folder: never touched)";
        if (i == 0 && it->present) note += L".  Unticked, your saves are deleted: this cannot be undone.";
        set_text(h, kUnNotes[i], note);
    }
}
static INT_PTR CALLBACK un_keep_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_INITDIALOG:
            set_text(h, IDC_UN_KEEP_LINKS, L"<a id=\"saves\">Open the saves folder</a>      <a id=\"folder\">Open the "
                                           L"install folder</a>");
            return TRUE;
        case WM_CTLCOLORSTATIC:
            for (int id : kUnNotes)
                if (HWND(l) == GetDlgItem(h, id)) {
                    SetTextColor(HDC(w), RGB(100, 100, 100));
                    SetBkMode(HDC(w), TRANSPARENT);
                    return INT_PTR(GetStockObject(NULL_BRUSH));
                }
            return FALSE;
        case WM_APP_REFRESH:
            un_keep_fill(h);
            return TRUE;
        case WM_TIMER:
            return auto_timer(h, w);
        case WM_NOTIFY: {
            auto* nm = (NMHDR*)l;
            if ((nm->code == NM_CLICK || nm->code == NM_RETURN) && nm->idFrom == IDC_UN_KEEP_LINKS) {
                wstring id = ((NMLINK*)l)->item.szID;
                UnItem* s = un_item(L"saves");
                wstring dir = id == L"saves" && s && !s->paths.empty() ? s->paths[0] : g.root;
                ShellExecuteW(h, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                return TRUE;
            }
            switch (nm->code) {
                case PSN_SETACTIVE:
                    if (g.autoMode)  // (--keep: what the test keeps)
                        for (auto& it : g.un)
                            if (wcscmp(it.id, L"program") != 0)
                                it.keep = it.present && (L"," + g.autoKeep + L",").find(L"," + wstring(it.id) + L",") != wstring::npos;
                    un_keep_fill(h);
                    wiz_buttons(PSWIZB_BACK | PSWIZB_NEXT);
                    next_text(L"&Next");
                    snap(L"uninstall_keep");
                    auto_next(h);
                    return result(h, 0);
                case PSN_WIZNEXT:
                    for (int i = 0; i < 2; i++) {
                        UnItem* it = un_item(kUnIds[i]);
                        it->keep = it->present && checked(h, kUnChecks[i]);
                    }
                    return result(h, 0);
            }
            return FALSE;
        }
    }
    return FALSE;
}

// page U3: summary
static wstring un_summary_text() {
    wstring gone, kept, s;
    uint64_t goneB = 0;
    for (auto& it : g.un) {
        if (!it.present) continue;
        static const std::map<wstring, const wchar_t*> name = {{L"program", L"the program, its build and the recompiled code"},
            {L"saves", L"your saves and settings"}, {L"game", L"your extracted game files"}};
        wstring line = fmt(L"   %s\t%s  (", size_text(it.bytes).c_str(), name.at(it.id));
        for (size_t k = 0; k < it.paths.size() && k < 3; k++) line += (k ? L", " : L"") + rel_or_full(it.paths[k]);
        if (it.paths.size() > 3) line += L" ...";
        line += L")\r\n";
        bool goes = wcscmp(it.id, L"program") == 0 || !it.keep;
        (goes ? gone : kept) += line;
        if (goes) goneB += it.bytes;
    }
    wstring man = manifest_path();
    wstring links;
    for (auto& [k, v] : ini_section(man, L"shortcuts"))
        if (exists(v)) links += L"   " + v + L"\r\n";
    if (g.preview && links.empty())
        links = L"   " + known(FOLDERID_Desktop) + L"\\" T_SHORTCUT_NAME L".lnk\r\n   " + known(FOLDERID_Programs) +
                L"\\" T_SHORTCUT_NAME L".lnk\r\n   " + known(FOLDERID_Programs) + L"\\Uninstall " T_SHORTCUT_NAME L".lnk\r\n";
    s += L"Removed from " + g.root + fmt(L" (%s):\r\n", size_text(goneB).c_str()) + gone;
    if (!links.empty()) s += L"\r\nShortcuts removed (only those that point into this folder):\r\n" + links;
    s += L"\r\nThe entry in Settings > Apps is removed.\r\n";
    for (auto& it : g.un)
        for (auto& o : it.outside) kept += L"   " + o + L"  (outside this folder: never touched)\r\n";
    if (!kept.empty()) s += L"\r\nKept:\r\n" + kept + L"\r\nThe folder stays, with only these and README-kept.txt.\r\n";
    else s += L"\r\nNothing is kept: the folder " + g.root + L" is removed too.\r\n";
    s += L"\r\nIt takes a minute or less. Cancel stops it; what is removed by then stays removed, and Retry finishes the job.";
    return s;
}
static INT_PTR CALLBACK un_summary_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_INITDIALOG: {
            int tabs = 40;
            SendDlgItemMessageW(h, IDC_SUMMARY, EM_SETTABSTOPS, 1, LPARAM(&tabs));
            return TRUE;
        }
        case WM_CTLCOLORSTATIC:
            if (HWND(l) == GetDlgItem(h, IDC_SUMMARY)) {
                SetBkColor(HDC(w), GetSysColor(COLOR_WINDOW));
                return INT_PTR(GetSysColorBrush(COLOR_WINDOW));
            }
            return FALSE;
        case WM_APP_REFRESH:
            set_text(h, IDC_SUMMARY, un_summary_text());
            return TRUE;
        case WM_TIMER:
            return auto_timer(h, w);
        case WM_NOTIFY:
            switch (((NMHDR*)l)->code) {
                case PSN_SETACTIVE:
                    set_text(h, IDC_SUMMARY, un_summary_text());
                    PostMessageW(GetDlgItem(h, IDC_SUMMARY), EM_SETSEL, 0, 0);
                    wiz_buttons(PSWIZB_BACK | PSWIZB_NEXT);
                    next_text(L"&Uninstall");
                    snap(L"uninstall_summary");
                    auto_next(h);
                    return result(h, 0);
                case PSN_WIZNEXT: {
                    UnItem* sv = un_item(L"saves");
                    if (sv && sv->present && !sv->keep && !g.autoMode &&
                        MessageBoxW(h, (L"Your saves and settings will be deleted:\n\n    " + (sv->paths.empty() ? wstring() : sv->paths[0]) +
                                        L"\n\nThis cannot be undone. Delete them?").c_str(),
                                    L"Delete your saves?", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
                        return result(h, -1);
                    for (;;) {  // (refused while the game runs from the folder: name it, offer Retry)
                        wstring r = running_from_root();
                        if (r.empty()) break;
                        if (g.autoMode) { g.exitResult = 4; PropSheet_PressButton(g.sheet, PSBTN_CANCEL); return result(h, -1); }
                        if (MessageBoxW(h, (L"The game is running from this folder:\n\n    " + r +
                                            L"\n\nClose it, then press Retry.").c_str(),
                                        L"Close the game first", MB_RETRYCANCEL | MB_ICONWARNING) != IDRETRY)
                            return result(h, -1);
                    }
                    return result(h, 0);
                }
            }
            return FALSE;
    }
    return FALSE;
}

// page U5: done
static INT_PTR CALLBACK un_done_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_APP_REFRESH: {
            bool gone = g.result.count(L"rootgone") != 0;
            wstring t = gone ? L"" T_NAME L" for Windows is uninstalled. The folder " + g.root + L" is removed."
                             : L"" T_NAME L" for Windows is uninstalled.";
            if (g.result.count(L"removed")) t += L"\n\nRemoved: " + g.result[L"removed"] + L".";
            if (!g.unKeptText.empty()) {
                wstring k = g.unKeptText;
                for (size_t p = 0; (p = k.find(L"\r\n", p)) != wstring::npos; p += 2) k.replace(p, 2, L"\n      ");
                t += L"\n\nKept:\n      " + k;
            }
            if (g.result.count(L"readme")) t += L"\n\nWhat stays in the folder is listed in " + g.result[L"readme"] + L".";
            t += L"\n\nTo install again: unpack the package into a folder and run setup.exe; it reuses what you kept "
                 L"there.";
            set_text(h, IDC_UN_DONE_TEXT, t);
            set_text(h, IDC_UN_DONE_LINKS, gone ? L"<a id=\"log\">Open the log</a>"
                                                : L"<a id=\"log\">Open the log</a>      <a id=\"folder\">Open the folder</a>");
            return TRUE;
        }
        case WM_TIMER:
            if (w != TIMER_AUTO) return FALSE;
            if (!g_snapQueue.empty()) return TRUE;
            KillTimer(h, TIMER_AUTO);
            PropSheet_PressButton(g.sheet, PSBTN_FINISH);
            return TRUE;
        case WM_NOTIFY: {
            auto* nm = (NMHDR*)l;
            if ((nm->code == NM_CLICK || nm->code == NM_RETURN) && nm->idFrom == IDC_UN_DONE_LINKS) {
                wstring id = ((NMLINK*)l)->item.szID;
                if (id == L"log") {
                    if (g.logf) fflush(g.logf);
                    wstring p = exists(g.unLog) ? g.unLog : g.wizLog;
                    ShellExecuteW(h, L"open", L"notepad.exe", q(p).c_str(), nullptr, SW_SHOWNORMAL);
                } else if (exists(g.root))
                    ShellExecuteW(h, L"open", g.root.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                return TRUE;
            }
            switch (nm->code) {
                case PSN_SETACTIVE:
                    SendMessageW(h, WM_APP_REFRESH, 0, 0);
                    wiz_buttons(PSWIZB_FINISH, PSWIZB_FINISH);
                    snap(L"uninstall_done");
                    if (g.autoMode) SetTimer(h, TIMER_AUTO, 1000, nullptr);
                    return result(h, 0);
                case PSN_WIZFINISH:
                    g.exitResult = 0;
                    return result(h, FALSE);
            }
            return FALSE;
        }
    }
    return FALSE;
}
// a copy of setup.exe and uninstall.ps1 in %TEMP%, started with --from-temp: the folder can then be removed.
// Returns the copy's process handle, or nullptr.
static HANDLE relaunch_from_temp() {
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    wstring dir = join(tmp, fmt(L"conduit-uninstall-%lu-%llu", GetCurrentProcessId(), GetTickCount64()));
    wchar_t self[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, self, _countof(self));
    wstring script = join(g.root, L"tools\\installer\\uninstall.ps1");
    if (!CreateDirectoryW(dir.c_str(), nullptr) || !CopyFileW(self, join(dir, L"setup.exe").c_str(), FALSE) ||
        !exists(script) || !CopyFileW(script.c_str(), join(dir, L"uninstall.ps1").c_str(), FALSE)) {
        if (!g.autoMode)
            MessageBoxW(nullptr, (L"The uninstaller could not prepare its copy in " + dir + L" (or " + script +
                                  L" is missing).\n\nNothing was removed.").c_str(),
                        T_NAME L" uninstall", MB_OK | MB_ICONERROR);
        return nullptr;
    }
    wstring cmd = L"\"" + join(dir, L"setup.exe") + L"\" --uninstall --from-temp --root " + q(g.root) + g.fwdArgs;
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi)) return nullptr;
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    return pi.hProcess;
}
// The temporary copies of earlier uninstalls (%TEMP%\conduit-uninstall-*: setup.exe and uninstall.ps1, 0.7 MB) are
// removed when the next uninstall starts, with plain file deletes; a copy that is still running stays. (An earlier
// version removed its copy right after closing through a hidden "cmd /c ping ... & rd /s /q"; Windows
// Defender's ML classified this program as Trojan:Win32/Bearfoos.A!ml after a full uninstall run with that chain,
// 2026-11-12, so the self-deletion trick is gone. docs/PACKAGING.md "Windows Defender".)
static void remove_old_temp_copies() {
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(join(tmp, L"conduit-uninstall-*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        wstring d = join(tmp, fd.cFileName);
        DeleteFileW(join(d, L"setup.exe").c_str());  // (fails while that copy runs: then the folder stays)
        DeleteFileW(join(d, L"uninstall.ps1").c_str());
        RemoveDirectoryW(d.c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// ------------------------------------------------------------------------------------------------------
// preview: sample data for every page
static void progress_sample(HWND h) {
    ULONGLONG now = GetTickCount64();
    if (g.uninstall) {
        g.runT0 = now - 20000;
        for (int i = 1; i <= g_nSteps; i++) g.steps[i] = StepInfo{i < 2 ? St::Pass : i == 2 ? St::Running : St::Pending, 0, 0};
        g.steps[2].t0 = now - 12000;
        g.curStep = 2;
        g.prDone = 1310;
        g.prTotal = 2531;
        g.prD0 = 0;
        g.prT0 = now - 12000;
        g.running = true;
        SetDlgItemTextW(h, IDC_TERM, L"");
        term_append(GetDlgItem(h, IDC_TERM),
                    (L"== Step 1/4: Checking the folder\r\nInstall folder: " + g.root +
                     L"\r\nTo remove: 7 items of the install record and 172 files of the package (2,531 files, 1.4 GB in all)\r\n"
                     L"  program: " + g.root + L"\\build\r\n  program: " + g.root + L"\\generated\r\nKept:\r\n"
                     L"  saves and settings: " + g.root + L"\\userdata\r\n  game files: " + g.root + L"\\gamedata\\extracted\r\n\r\n"
                     L"== Step 2/4: Removing files\r\nremoving " + g.root + L"\\build ...\r\nremoving " + g.root +
                     L"\\generated ...")
                        .c_str());
        progress_ui(h);
        g.running = false;
        return;
    }
    g.runT0 = now - 9 * 60000;
    for (int i = 1; i <= g_nSteps; i++) g.steps[i] = StepInfo{i < 5 ? St::Pass : i == 5 ? St::Running : St::Pending, 0, 0};
    g.steps[5].t0 = now - 6 * 60000;
    g.curStep = 5;
    g.prDone = 88;
    g.prTotal = 152;
    g.prD0 = 10;
    g.prT0 = now - 5 * 60000;
    g.running = true;
    SetDlgItemTextW(h, IDC_TERM, L"");
    term_append(GetDlgItem(h, IDC_TERM),
                L"== Step 4/6: Recompiling the game code\r\n"
                L"generated 17960 functions (152 HLE), 1341498 instructions, 296 tail calls, 0 fall-throughs\r\n"
                L"  done in 41 s (67 files)\r\n\r\n"
                L"== Step 5/6: Building the game\r\n"
                L"The recompiled code and the runtime are compiled into conduit.exe: the longest step (6 at a time).\r\n"
                L"-- Configuring done (1.4s)\r\n-- Generating done (0.2s)\r\n"
                L"[85/152] Building CXX object CMakeFiles/wrc_guest.dir/generated/code_31.cpp.obj\r\n"
                L"[86/152] Building CXX object CMakeFiles/wrc_guest.dir/generated/code_33.cpp.obj\r\n"
                L"[87/152] Building CXX object CMakeFiles/wrc_guest.dir/generated/code_32.cpp.obj\r\n"
                L"[88/152] Building CXX object CMakeFiles/wrc_guest.dir/generated/code_34.cpp.obj");
    progress_ui(h);
    g.running = false;
}
static void sample_state(const wstring& which) {
    g.ch.src = Src::Copy;
    g.ch.folder = L"E:\\Wii\\The Conduit (Europe)";
    if (which == L"prereq_missing") {
        for (auto& c : g.checks) {
            if (c.title.find(L"Clang") != wstring::npos) {
                c.st = St::Fail;
                c.detail = L"Missing. Press \"Add the Visual Studio parts...\" below: it opens the Visual Studio "
                           L"Installer with the parts ticked (about 10 GB), then press Re-check.";
                g.vsClang = false;
            }
            if (c.title.find(L"Vulkan SDK") == 0) {
                c.st = St::Fail;
                c.detail = L"Not installed. The game's shaders and renderer are built with it (free, from LunarG). Press "
                           L"\"Get the Vulkan SDK...\" below, install it with its default components, then press Re-check.";
                g.vkSdkOk = false;
            }
            if (c.title.find(L"Memory") == 0) { c.st = St::Warn; c.detail = L"8 GB. Building needs about 4 GB per compile, so the setup compiles 2 at a time: it works, but the build takes longer."; }
        }
    }
    if (which == L"stop") {
        g.curStep = 3;
        g_failedTitle = kStepNames[3];
        g.cancelled = false;
        g.stopText = L"2 of the 357 game files in E:\\Wii\\The Conduit (Europe)\\DATA do not match the PAL disc (RCJP8P):\n"
                     L"  missing: files/sound/music_01.wav\n  wrong size: files/01_01.gcm (2392000 bytes, expected 2392064)\n"
                     L"Extract the DATA partition of your disc again (INSTALL.txt). A modified or other version of the game "
                     L"cannot be used.";
    }
    if (which == L"stop_vk") {
        g.curStep = 2;
        g_failedTitle = kStepNames[2];
        g.stopText = L"the Vulkan SDK was not found (VULKAN_SDK is not set, or has no Include\\vulkan\\vulkan.h).\n"
                     L"What to do: install the Vulkan SDK (1.3 or newer, free) from https://vulkan.lunarg.com/sdk/home#windows\n"
                     L"(the \"SDK Installer\" for Windows; the default components are enough), then press Retry.";
    }
    if (which == L"ready") g.result[L"exe"] = join(g.root, L"build\\release\\conduit.exe");
    if (which == L"pc_off") { g.ch.ao = g.ch.gi = true; g.ch.res = 3; }
    else { g.ch.ao = g.ch.gi = false; g.ch.res = 0; }
    // uninstall
    if (g.uninstall) {
        un_sample();
        g.unRunning = which == L"running" ? L"conduit.exe (process 21460)" : L"";
        if (which == L"no_record") {
            g.manifestOk = false;
            g.unError = L"This folder has no install record (gamedata\\install_manifest.ini): it was not installed by "
                        L"this setup, or the record was deleted. The uninstaller removes only what such a record lists, "
                        L"so it stops here.\n\nTo remove the game by hand: copy out what you want to keep (userdata holds "
                        L"your saves), then delete the folder " + g.root + L" and the \"" T_SHORTCUT_NAME L"\" shortcuts.";
        }
        g.result.clear();
        g.unKeptText.clear();
        if (which == L"kept") {
            g.result[L"removed"] = L"2,503 files, 1.4 GB";
            g.result[L"readme"] = join(g.root, L"README-kept.txt");
            g.unKeptText = L"saves and settings: " + join(g.root, L"userdata") + L"\r\ngame files: " + join(g.root, L"gamedata\\extracted");
        }
        if (which == L"gone") {
            g.result[L"removed"] = L"2,884 files, 3.8 GB";
            g.result[L"rootgone"] = L"1";
        }
        if (which == L"unstop") {
            g.curStep = 2;
            g_failedTitle = kUnStepNames[2];
            g.cancelled = false;
            g.stopText = L"1 files or folders could not be removed (in use, or no permission). The install record, the "
                         L"shortcuts and the Settings > Apps entry stay, so that Retry can finish the job.\n  " + g.root +
                         L"\\build\\release\\conduit.exe: The process cannot access the file because it is being used by "
                         L"another process.";
        }
    }
}
static void preview_all() {
    struct Shot { int page; const wchar_t* state; const wchar_t* name; };
    const Shot install[] = {
        {IDD_WELCOME, L"", L"1_welcome"},
        {IDD_PREREQ, L"", L"2_prerequisites"},
        {IDD_PREREQ, L"prereq_missing", L"2b_prerequisites_missing"},
        {IDD_GAME, L"", L"3_game_files"},
        {IDD_OPTIONS, L"", L"4_options"},
        {IDD_OPTIONS, L"pc_off", L"4b_options_changed"},
        {IDD_SUMMARY, L"", L"5_summary"},
        {IDD_SUMMARY, L"pc_off", L"5b_summary_changed"},
        {IDD_PROGRESS, L"", L"6_progress"},
        {IDD_READY, L"ready", L"7_ready"},
        {IDD_STOP, L"stop", L"8_stopped"},
        {IDD_STOP, L"stop_vk", L"8b_stopped_vulkan_sdk"},
    };
    const Shot uninstall[] = {
        {IDD_UN_WELCOME, L"", L"u1_welcome"},
        {IDD_UN_WELCOME, L"running", L"u1b_welcome_running"},
        {IDD_UN_WELCOME, L"no_record", L"u1c_welcome_no_record"},
        {IDD_UN_KEEP, L"", L"u2_keep"},
        {IDD_UN_SUMMARY, L"", L"u3_summary"},
        {IDD_PROGRESS, L"", L"u4_progress"},
        {IDD_UN_DONE, L"kept", L"u5_done_kept"},
        {IDD_UN_DONE, L"gone", L"u5b_done_removed"},
        {IDD_STOP, L"unstop", L"u6_stopped"},
    };
    CreateDirectoryW(g.snapDir.c_str(), nullptr);
    const Shot* shots = g.uninstall ? uninstall : install;
    size_t nShots = g.uninstall ? _countof(uninstall) : _countof(install);
    for (size_t si = 0; si < nShots; si++) {
        const Shot& s = shots[si];
        sample_state(s.state);
        go(s.page);
        pump(150);
        HWND p = page_hwnd(s.page);
        if (p) SendMessageW(p, WM_APP_REFRESH, 0, 0);
        if (s.page == IDD_PROGRESS) wiz_buttons(0, PSWIZB_CANCEL);
        pump(250);
        wstring path = join(g.snapDir, wstring(s.name) + L".png");
        bool ok = snapshot(path);
        RECT r;
        GetWindowRect(g.sheet, &r);
        fwprintf(stdout, L"%s %s (%ldx%ld)\n", ok ? L"wrote" : L"FAILED", path.c_str(), r.right - r.left, r.bottom - r.top);
        if (wstring(s.state) == L"prereq_missing") { run_checks(); }
    }
    fflush(stdout);
}

// ------------------------------------------------------------------------------------------------------
static int CALLBACK sheet_callback(HWND h, UINT m, LPARAM) {
    trace(m == PSCB_INITIALIZED ? L"sheet: initialized" : L"sheet: callback");
    if (m == PSCB_INITIALIZED) {
        g.sheet = h;
        if ((g.offscreen || g.preview) && !GetEnvironmentVariableW(L"WRC_SETUP_ONSCREEN", nullptr, 0)) {
            LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
            SetWindowLongPtrW(h, GWL_EXSTYLE, (ex | WS_EX_TOOLWINDOW) & ~WS_EX_APPWINDOW);
            SetWindowPos(h, nullptr, -6000, 200, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
    return 0;
}
static void usage() {
    MessageBoxW(nullptr,
                L"setup.exe                      the installation wizard\n"
                L"setup.exe --preview <dir> [--preview-dpi 96]   every page as PNG (sample data)\n\n"
                L"Tests:\n"
                L"  --auto                       press Next by itself (answers below)\n"
                L"  --extracted | --game-folder <dir> [--in-place]\n"
                L"  --user <dir>  --jobs <n>  --pc-off fps,res,fullscreen  --pc-on ao,gi,shadows\n"
                L"  --shortcut-dir <dir>  (shortcuts there instead of the desktop / Start menu)\n"
                L"  --start-game  --snap <dir>  --offscreen  --root <package folder>\n"
                L"  --cancel-after <s>  (presses Cancel during the run)\n"
                L"  --register | --no-register  (the Settings > Apps entry; --auto: off unless --register)\n"
                L"  --engine-args \"<more setup.ps1 / uninstall.ps1 arguments>\"\n\n"
                L"setup.exe --uninstall [--root <install folder>]   the uninstall wizard\n"
                L"  --auto [--keep saves,game|none] [--snap <dir>] [--offscreen]   (tests)\n"
                L"  --result-file <file>   writes \"exit <code>\" there at the end (also the %TEMP% copy's)\n"
                L"setup.exe --uninstall --preview <dir>             its pages as PNG (sample data)",
                T_NAME L" setup", MB_OK);
}

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE, LPWSTR, int) {
    g.hi = hi;
    (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_WIN95_CLASSES | ICC_LINK_CLASS | ICC_PROGRESS_CLASS | ICC_UPDOWN_CLASS};
    InitCommonControlsEx(&icc);
    wchar_t self[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, self, _countof(self));
    g.exeDir = parent(self);

    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    wstring root;
    Choices cli;
    bool cliSrc = false, cliPcOff = false, cliInPlace = false;
    wstring pcOff, pcOn;
    int cliRegister = -1;
    for (int i = 1; i < argc; i++) {
        wstring a = argv[i];
        auto next = [&]() { return i + 1 < argc ? wstring(argv[++i]) : wstring(); };
        auto fwd = [&](const wstring& v) { g.fwdArgs += L" " + q(v); return v; };  // (the uninstaller's copy gets them too)
        if (a == L"--preview") { g.preview = true; g.snapDir = next(); }
        else if (a == L"--preview-dpi") g.previewDpi = UINT(_wtoi(next().c_str()));
        else if (a == L"--auto") { g.autoMode = true; g.fwdArgs += L" --auto"; }
        else if (a == L"--snap") { g.fwdArgs += L" --snap"; g.snapDir = fwd(next()); }
        else if (a == L"--offscreen") { g.offscreen = true; g.fwdArgs += L" --offscreen"; }
        else if (a == L"--keep") { g.fwdArgs += L" --keep"; g.autoKeep = fwd(next()); }
        else if (a == L"--result-file") { g.fwdArgs += L" --result-file"; g.resultFile = fwd(next()); }
        else if (a == L"--root") root = next();
        else if (a == L"--game-folder") { cli.src = Src::Copy; cli.folder = next(); cliSrc = true; }
        else if (a == L"--in-place") cliInPlace = true;
        else if (a == L"--extracted") { cli.src = Src::Extracted; cliSrc = true; }
        else if (a == L"--user") cli.userdir = next();
        else if (a == L"--jobs") cli.jobs = _wtoi(next().c_str());
        else if (a == L"--pc-off") { pcOff = L"," + next() + L","; cliPcOff = true; }
        else if (a == L"--pc-on") pcOn = L"," + next() + L",";
        else if (a == L"--shortcut-dir") g.shortcutDir = next();
        else if (a == L"--start-game") g.startGame = true;
        else if (a == L"--engine-args") g.engineExtra = next();
        else if (a == L"--cancel-after") g.cancelAfter = _wtoi(next().c_str());
        else if (a == L"--uninstall") g.uninstall = true;
        else if (a == L"--from-temp") g.fromTemp = true;
        else if (a == L"--register") cliRegister = 1;
        else if (a == L"--no-register") cliRegister = 0;
        else { usage(); return 2; }
    }
    LocalFree(argv);
    if (cliInPlace && cli.src == Src::Copy && !cli.folder.empty()) cli.src = Src::InPlace;
    // the package folder: the one holding tools\installer\setup.ps1 (setup.exe sits at its top); the uninstaller
    // also accepts a folder with an install record (a half-removed installation, after a failed run)
    if (root.empty()) {
        for (wstring d = g.exeDir; !d.empty(); d = parent(d)) {
            if (exists(join(d, L"tools\\installer\\setup.ps1"))) { root = d; break; }
            if (g.uninstall && exists(join(d, L"gamedata\\install_manifest.ini"))) { root = d; break; }
            if (d.size() <= 3) break;
        }
    }
    if (root.empty() || (!g.uninstall && !exists(join(root, L"tools\\installer\\setup.ps1")))) {
        MessageBoxW(nullptr, L"setup.exe must stay in the folder it was unpacked with (it needs tools\\installer\\setup.ps1 next to it).",
                    T_NAME L" setup", MB_OK | MB_ICONERROR);
        return 2;
    }
    g.root = full_path(root);
    while (g.root.size() > 3 && g.root.back() == L'\\') g.root.pop_back();
    {
        string v = read_file(join(g.root, L"VERSION.txt"), 512);
        g.version = trim(widen(v));
        if (g.version.empty()) g.version = T_NAME L" for Windows (development folder " + g.root + L")";
    }
    load_expected();
    load_choices();
    if (cliSrc) { g.ch.src = cli.src; g.ch.folder = cli.folder; }
    if (cli.userdir != L"userdata") g.ch.userdir = cli.userdir;
    if (cli.jobs > 0) g.ch.jobs = cli.jobs;
    if (cliPcOff) {
        auto off = [&](const wchar_t* k) { return pcOff.find(L"," + wstring(k) + L",") != wstring::npos; };
        g.ch.fps60 = !off(L"fps");
        g.ch.fullscreen = !off(L"fullscreen");
        g.ch.res = off(L"res") ? 5 : 0;
    }
    if (cliPcOff || !pcOn.empty()) {
        auto on = [&](const wchar_t* k) { return pcOn.find(L"," + wstring(k) + L",") != wstring::npos; };
        g.ch.ao = on(L"ao");
        g.ch.gi = on(L"gi");
        g.ch.shadows = on(L"shadows");
    }
    // the Settings > Apps entry: on by default; test runs (--auto) leave this PC's registry alone unless --register
    g.registerApp = cliRegister >= 0 ? cliRegister == 1 : !g.autoMode;

    // the uninstaller runs from a copy in %TEMP%, so that it can remove the folder it came from
    if (g.uninstall) {
        g_stepNames = kUnStepNames;
        g_stepDesc = kUnStepDesc;
        g_nSteps = 4;
        if (!g.fromTemp && !g.preview) {
            // (this process ends at once, also in tests: waiting here would hold setup.exe, which the uninstall
            // removes, and the copy would find "a process running from the folder"; tests read --result-file)
            remove_old_temp_copies();
            HANDLE p = relaunch_from_temp();
            if (p) CloseHandle(p);
            CoUninitialize();
            return p ? 0 : 2;
        }
        g.unScript = g.fromTemp ? join(g.exeDir, L"uninstall.ps1") : join(g.root, L"tools\\installer\\uninstall.ps1");
    }

    if (g.preview && g.previewDpi && g.previewDpi < 120)  // 100 %: the window thinks in 96 DPI
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_UNAWARE);
    if (g.preview && !g.uninstall) run_checks();
    if (!g.preview) CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g.taskbar));

    struct P { int id; DLGPROC proc; const wchar_t* title; };
    const P pages[] = {
        {IDD_WELCOME, welcome_proc, L"Install " T_NAME L" for Windows"},
        {IDD_PREREQ, prereq_proc, L"Check what the setup needs"},
        {IDD_GAME, game_proc, L"Choose your game files"},
        {IDD_OPTIONS, options_proc, L"Choose the options"},
        {IDD_SUMMARY, summary_proc, L"Ready to install"},
        {IDD_PROGRESS, progress_proc, L"Building " T_NAME},
        {IDD_READY, ready_proc, T_NAME L" is ready"},
        {IDD_STOP, stop_proc, L"The setup stopped"},
    };
    const P unpages[] = {
        {IDD_UN_WELCOME, un_welcome_proc, L"Uninstall " T_NAME L" for Windows"},
        {IDD_UN_KEEP, un_keep_proc, L"Choose what to keep"},
        {IDD_UN_SUMMARY, un_summary_proc, L"Ready to uninstall"},
        {IDD_PROGRESS, progress_proc, L"Uninstalling " T_NAME},
        {IDD_UN_DONE, un_done_proc, T_NAME L" is uninstalled"},
        {IDD_STOP, stop_proc, L"The uninstall stopped"},
    };
    const P* pg = g.uninstall ? unpages : pages;
    int nPages = g.uninstall ? int(_countof(unpages)) : int(_countof(pages));
    HPROPSHEETPAGE hp[16];
    for (int i = 0; i < nPages; i++) {
        PROPSHEETPAGEW p{sizeof(p)};
        p.dwFlags = PSP_USEHEADERTITLE;
        p.hInstance = hi;
        p.pszTemplate = MAKEINTRESOURCEW(pg[i].id);
        p.pfnDlgProc = pg[i].proc;
        p.pszHeaderTitle = pg[i].title;
        hp[i] = CreatePropertySheetPageW(&p);
    }
    PROPSHEETHEADERW ph{sizeof(ph)};
    // (modal: an Aero wizard ignores PSH_MODELESS; the preview runs from a thread timer inside its loop)
    ph.dwFlags = PSH_WIZARD | PSH_AEROWIZARD | PSH_USECALLBACK | PSH_NOCONTEXTHELP | PSH_USEICONID;
    ph.hInstance = nullptr;
    ph.pszIcon = MAKEINTRESOURCEW(32512);  // (the standard application icon: the package has no game art)
    ph.pszCaption = g.uninstall ? T_NAME L" for Windows - Uninstall" : T_NAME L" for Windows - Setup";
    ph.nPages = UINT(nPages);
    ph.phpage = hp;
    ph.pfnCallback = sheet_callback;
    if (g.preview)
        SetTimer(nullptr, 0, 300, [](HWND, UINT, UINT_PTR id, DWORD) {
            KillTimer(nullptr, id);
            preview_all();
            g.exitResult = 0;
            PropSheet_PressButton(g.sheet, PSBTN_CANCEL);
        });
    INT_PTR r = PropertySheetW(&ph);
    trace(L"main: sheet closed");
    if (r < 0) return 3;
    if (r > 0 && g.exitResult == 2) g.exitResult = 0;
    stop_engine();
    if (g.reader.joinable()) {
        if (g.pipeRd) CancelIoEx(g.pipeRd, nullptr);
        g.reader.join();
    }
    if (g.logf) fclose(g.logf);
    if (g.taskbar) g.taskbar->Release();
    if (!g.resultFile.empty()) {  // (tests: the exit code, also of the uninstaller's %TEMP% copy)
        FILE* f = nullptr;
        _wfopen_s(&f, g.resultFile.c_str(), L"w");
        if (f) { fprintf(f, "exit %d\n", g.exitResult); fclose(f); }
    }
    CoUninitialize();
    return g.exitResult;
}
