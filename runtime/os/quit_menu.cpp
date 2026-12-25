// "Quit to Desktop" in the main menu (WRC_QUIT_MENU=1; docs/INPUT.md "Quit to Desktop").
//
// The title menu script ("TitleMenu") builds its Flash movie with one call per button,
//   ass_FlashMovieCallYB(movie, "vAddButton", <text entry>, enabled)
// and names the menu right after the last one: ass_FlashMovieSetVarY(movie, "m_szTitle", <UI-MainMenu-1>). There
// one more button goes in, through the same native, so the movie lays it out, highlights and clicks it like its own.
// The movie reports back with ExternalInterface.call(name, values ...) to one engine callback, which posts it to
// the script: on_gain_focus(index) and selection_made(index). The script has no entry for ours, so
//   - selection_made of it never reaches the script: the program ends (once no save file is being written);
//   - on_gain_focus of it reaches the script as another button's, and the help text the script then
//     sets is replaced by ours.
// Found with WRC_NATIVE_TRACE=3 (runs quitmenu1 / 2 / 5). Every function's bytes are checked first.
#include "os/quit_menu.h"

#include <windows.h>

#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>

#include "core/log.h"
#include "ios/ios.h"
#include "os/guest_call.h"

namespace wrc::os {
namespace {
constexpr uint32_t kCallYB = 0x8007C440, kSetVarY = 0x8007DE24, kCallY = 0x8007D0E4;  // strat natives
constexpr uint32_t kExternal = 0x800F23F8;  // ExternalInterface callback: (this, GFxMovieView*, name, values, count)
constexpr uint32_t kValueSize = 0x10, kValueNumber = 8, kNumber = 3;  // GFxValue: type, a number is a double at + 8
constexpr uint32_t kMovies = 0x8062E0C8;     // 512 x {handle, movie}; the movie's GFxMovieView is at + 0x14
constexpr uint32_t kMovieView = 0x14;
// Free low memory (nothing of the SDK or the game is there): our two text entries and their strings.
constexpr uint32_t kTexts = 0x80001800, kTextsSize = 0x400;

// A text entry is a table of (pointer, 0): id, then English, French, German, Spanish, Italian. UTF-8.
constexpr int kLanguages = 6;
const char* const kLabel[kLanguages] = {"WRC-Quit", "Quit to Desktop", "Quitter vers le bureau", "Zum Desktop beenden",
                                        "Salir al escritorio", "Esci al desktop"};
const char* const kHelp[kLanguages] = {"WRC-Quit-Help",
                                       "Close the game and return to Windows.",
                                       "Fermer le jeu et revenir \xC3\xA0 Windows.",
                                       "Das Spiel schlie\xC3\x9F" "en und zu Windows zur\xC3\xBC" "ckkehren.",
                                       "Cierra el juego y vuelve a Windows.",
                                       "Chiudi il gioco e torna a Windows."};

GuestFn g_call_yb = nullptr, g_set_var_y = nullptr, g_call_y = nullptr, g_external = nullptr;
uint32_t g_movie = 0;    // handle of the movie buttons were last added to
int g_buttons = 0;       // so far
int g_quit = -1;         // our button's index in it
bool g_on_quit = false;  // highlighted
int g_last_change = -1;  // the button the script was last told about
bool g_quitting = false;

bool guest_ptr(uint32_t ea) {
  return (ea >= 0x80000000u && ea < 0x81800000u - 256) || (ea >= 0x90000000u && ea < 0x94000000u - 256);
}
std::string text(uint32_t ea) {
  if (!guest_ptr(ea)) return "";
  const char* s = reinterpret_cast<const char*>(host(ea));
  return std::string(s, strnlen(s, 128));
}
// The Flash name's last part: "vSetHelpText" of "_level0.Common.vSetHelpText".
bool names(uint32_t ea, const char* name) {
  const std::string s = text(ea);
  const size_t dot = s.rfind('.');
  return s.compare(dot == std::string::npos ? 0 : dot + 1, std::string::npos, name) == 0;
}
std::string text_id(CPU& c, uint32_t entry) { return guest_ptr(entry) && !(entry & 3) ? text(rd32(c, entry)) : ""; }

uint32_t view_of(CPU& c, uint32_t movie) {
  const uint32_t e = kMovies + (movie & 511) * 8;
  if (rd32(c, e) != movie) return 0;
  const uint32_t m = rd32(c, e + 4);
  return guest_ptr(m) ? rd32(c, m + kMovieView) : 0;
}

// Writes both entries (each time: nothing guards that memory) and returns the one asked for.
uint32_t our_text(CPU& c, bool help) {
  uint32_t s = kTexts + 2 * 80;  // the game's entries are 10 pairs
  for (uint32_t i = 0; i < 40; ++i) wr32(c, kTexts + 4 * i, 0);
  for (int e = 0; e < 2; ++e)
    for (int l = 0; l < kLanguages; ++l) {
      const char* t = (e ? kHelp : kLabel)[l];
      const uint32_t n = uint32_t(std::strlen(t)) + 1;
      if (s + n > kTexts + kTextsSize) fatal("quit menu: texts too long");
      std::memcpy(host(s), t, n);
      wr32(c, kTexts + uint32_t(e) * 80 + uint32_t(l) * 8, s);
      s += n;
    }
  return kTexts + (help ? 80 : 0);
}

void call_yb(CPU& c) {  // args at r4: movie, function, text entry, flag
  const uint32_t a = c.r[4];
  if (names(rd32(c, a + 4), "vAddButton")) {
    const uint32_t movie = rd32(c, a);
    if (movie != g_movie) {
      g_movie = movie;
      g_buttons = 0;
      g_quit = g_last_change = -1;
      g_on_quit = false;
    }
    ++g_buttons;
  }
  g_call_yb(c);
}

void set_var_y(CPU& c) {  // args at r4: movie, variable, text entry
  const uint32_t a = c.r[4], movie = rd32(c, a);
  if (movie == g_movie && g_buttons && g_quit < 0 && names(rd32(c, a + 4), "m_szTitle") &&
      text_id(c, rd32(c, a + 8)) == "UI-MainMenu-1") {
    const CPU save = c;
    const uint32_t args = (c.r[1] - 0x80) & ~31u, name = args + 0x20;
    std::memcpy(host(name), "vAddButton", 11);
    wr32(c, args, movie);
    wr32(c, args + 4, name);
    wr32(c, args + 8, our_text(c, false));
    wr32(c, args + 12, 1);
    c.r[1] = args - 0x20;
    call_guest(c, kCallYB, {save.r[3], args, args});  // counts itself
    c = save;
    g_quit = g_buttons - 1;
    log_write(LogLevel::Info, "quit menu: button %d added to the main menu", g_quit);
  }
  g_set_var_y(c);
}

void call_y(CPU& c) {  // args at r4: movie, function, text entry
  const uint32_t a = c.r[4];
  if (g_on_quit && rd32(c, a) == g_movie && names(rd32(c, a + 4), "vSetHelpText")) {
    const uint32_t entry = rd32(c, a + 8);
    wr32(c, a + 8, our_text(c, true));
    g_call_y(c);
    wr32(c, a + 8, entry);
    return;
  }
  g_call_y(c);
}

double number(CPU& c, uint32_t value) {
  return std::bit_cast<double>(uint64_t(rd32(c, value + kValueNumber)) << 32 | rd32(c, value + kValueNumber + 4));
}

void external_call(CPU& c) {
  if (g_quit < 0 || c.r[4] != view_of(c, g_movie)) return g_external(c);
  const std::string name = text(c.r[5]);
  const uint32_t values = c.r[6], count = c.r[7];
  const double index = count && guest_ptr(values) && rd32(c, values) == kNumber ? number(c, values) : -1;
  if (g_quitting) return native_return(c);
  if (name == "selection_made" && index == g_quit) {
    log_write(LogLevel::Info, "quit menu: Quit to Desktop chosen");
    g_quitting = true;
    return native_return(c);
  }
  if (name == "on_gain_focus" && index >= 0) {
    g_on_quit = index == g_quit;
    if (g_on_quit) {  // as a button the script was not told about last, so that it reacts
      g_last_change = g_last_change == 0 ? 1 : 0;
      const uint64_t d = std::bit_cast<uint64_t>(double(g_last_change));
      wr32(c, values + kValueNumber, uint32_t(d >> 32));
      wr32(c, values + kValueNumber + 4, uint32_t(d));
    } else {
      g_last_change = int(index);
    }
  }
  g_external(c);
}
}  // namespace

void quit_menu_poll() {
  if (!g_quitting || ios::nand_writing()) return;
  // The launcher's menu asks for a code of its own, to close as well instead of coming back.
  const char* e = std::getenv("WRC_QUIT_CODE");
  log_write(LogLevel::Info, "quit to desktop: stopping");
  std::fflush(nullptr);
  TerminateProcess(GetCurrentProcess(), UINT(e ? std::atoi(e) : 0));  // as closing the window does (launcher/window.cpp)
}

void quit_menu_init() {
  const char* on = std::getenv("WRC_QUIT_MENU");
  if (!on || *on != '1') return;
  struct Hook {
    uint32_t fn;
    GuestFn* orig;
    GuestFn hook;
    std::initializer_list<uint32_t> code;
  };
  const Hook hooks[] = {
      {kCallYB, &g_call_yb, call_yb, {0x3CA08053, 0x38A50388, 0x38A500E7, 0x48000004, 0x80C40000, 0x3C608063, 0x3863E0C8, 0x54C71D38}},
      {kSetVarY, &g_set_var_y, set_var_y, {0x80A40000, 0x3C608063, 0x3863E0C8, 0x54A61D38, 0x7C03302E, 0x7C050040, 0x40820010, 0x7C633214}},
      {kCallY, &g_call_y, call_y, {0x3CA08053, 0x38A50388, 0x38A50165, 0x48000004, 0x80C40000, 0x3C608063, 0x3863E0C8, 0x54C71D38}},
      {kExternal, &g_external, external_call, {0x9421FFE0, 0x7C0802A6, 0x7C832378, 0x90010024, 0x93E1001C, 0x7CFF3B78, 0x93C10018, 0x7CDE3378, 0x93A10014}},
  };
  CPU& c = *new CPU{};  // reads only
  bool ok = true;
  for (const Hook& h : hooks) {
    uint32_t at = h.fn;
    for (uint32_t w : h.code) ok &= rd32(c, at) == w, at += 4;
    *h.orig = lookup(h.fn);  // a native registered before (input.cpp's use prompts) stays in the chain
    ok &= *h.orig != nullptr;
  }
  delete &c;
  if (!ok) {
    log_write(LogLevel::Error, "quit menu: the menu's functions differ: not this build, no Quit to Desktop");
    return;
  }
  for (const Hook& h : hooks) register_native(h.fn, h.hook);
  log_write(LogLevel::Info, "quit menu: Quit to Desktop in the main menu (WRC_QUIT_MENU=1)");
}

}  // namespace wrc::os
