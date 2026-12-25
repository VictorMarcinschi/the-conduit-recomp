// The action table and its overrides: see bindings.h.
#include "input/bindings.h"

#include <windows.h>

#include <cstdlib>
#include <cstring>

#include "core/log.h"
#include "input/pads.h"

namespace wrc::input {
namespace {
const ActionInfo kInfo[kActions] = {
    {"forward", "Move forward", "W", ""},
    {"backward", "Move back", "S", ""},
    {"left", "Move left", "A", ""},
    {"right", "Move right", "D", ""},
    {"shoot", "Shoot", "Mouse1", "RT"},
    {"zoom", "Zoom in / out", "Mouse2|3", "Down"},
    {"jump", "Jump", "Space|Enter", "A"},
    {"crouch", "Crouch", "Ctrl", "B"},
    {"reload", "Reload; pick up a weapon (hold)", "R", "X"},
    {"use", "Use: open crates, pick up a weapon", "E", ""},
    {"melee", "Melee", "Mouse3", "LB"},
    {"grenade", "Throw a grenade", "G", "RB"},
    {"lock", "Target lock", "1", "LT"},
    {"ase", "All-Seeing Eye", "Shift", "RS"},
    {"next_weapon", "Next weapon", "Q|2", "Right"},
    {"next_grenade", "Next grenade", "4", "Left"},
    {"spin", "Quick turn", "Alt", "Up"},
    {"score", "Mission info / scores", "Tab", "Back"},
    {"pause", "Pause", "Esc", "Start"},
};

struct Name {
  const char* name;
  uint32_t code;
};
const Name kKeys[] = {
    {"Mouse1", kMouseBase}, {"Mouse2", kMouseBase + 1}, {"Mouse3", kMouseBase + 2}, {"Mouse4", kMouseBase + 3},
    {"Mouse5", kMouseBase + 4}, {"Shift", VK_SHIFT}, {"Ctrl", VK_CONTROL}, {"Alt", VK_MENU}, {"Space", VK_SPACE},
    {"Tab", VK_TAB}, {"Enter", VK_RETURN}, {"Esc", VK_ESCAPE}, {"Backspace", VK_BACK}, {"Delete", VK_DELETE},
    {"Insert", VK_INSERT}, {"Home", VK_HOME}, {"End", VK_END}, {"PageUp", VK_PRIOR}, {"PageDown", VK_NEXT},
    {"CapsLock", VK_CAPITAL}, {"LeftArrow", VK_LEFT}, {"RightArrow", VK_RIGHT}, {"UpArrow", VK_UP}, {"DownArrow", VK_DOWN},
    {"Num0", VK_NUMPAD0}, {"Num1", VK_NUMPAD1}, {"Num2", VK_NUMPAD2}, {"Num3", VK_NUMPAD3}, {"Num4", VK_NUMPAD4},
    {"Num5", VK_NUMPAD5}, {"Num6", VK_NUMPAD6}, {"Num7", VK_NUMPAD7}, {"Num8", VK_NUMPAD8}, {"Num9", VK_NUMPAD9},
};
struct PadName {
  uint32_t bit;
  const char *xbox, *ps;
};
const PadName kPads[] = {
    {kPadA, "A", "Cross"}, {kPadB, "B", "Circle"}, {kPadX, "X", "Square"}, {kPadY, "Y", "Triangle"},
    {kPadLB, "LB", "L1"}, {kPadRB, "RB", "R1"}, {kPadLT, "LT", "L2"}, {kPadRT, "RT", "R2"},
    {kPadLS, "LS", "L3"}, {kPadRS, "RS", "R3"}, {kPadStart, "Start", "Options"}, {kPadBack, "Back", "Create"},
    {kPadUp, "Up", "Up"}, {kPadDown, "Down", "Down"}, {kPadLeft, "Left", "Left"}, {kPadRight, "Right", "Right"},
    {kPadTouch, "Touchpad", "Touchpad"},
};

template <class F>
void split(const std::string& s, char sep, F f) {
  for (size_t b = 0; b <= s.size();) {
    size_t e = s.find(sep, b);
    if (e == std::string::npos) e = s.size();
    std::string p = s.substr(b, e - b);
    while (!p.empty() && p.front() == ' ') p.erase(p.begin());
    while (!p.empty() && p.back() == ' ') p.pop_back();
    if (!p.empty()) f(p);
    b = e + 1;
  }
}

bool parse_inputs(const std::string& v, bool pad, uint32_t out[2]) {
  uint32_t r[2] = {0, 0};
  int n = 0;
  bool ok = true;
  split(v, '|', [&](const std::string& p) {
    if (!_stricmp(p.c_str(), "none")) return;
    const uint32_t c = pad ? pad_code(p) : key_code(p);
    if (!c || n == 2) ok = false;
    else r[n++] = c;
  });
  if (ok) out[0] = r[0], out[1] = r[1];
  return ok;
}

// The menu side of the table (bindings.h, menu_binding).
constexpr bool kept_in_menus(int a) { return a <= kActRight || (a >= kActCrouch && a <= kActAse) || a == kActScore || a == kActPause; }
constexpr bool needed_in_menus(int a) { return kept_in_menus(a) && a != kActReload && a != kActUse; }  // Minus: Backspace / X

struct Table {
  Binding b[kActions], menu[kActions];
  void build_menu() {
    auto side = [](Binding& x, int pad) -> uint32_t* { return pad ? x.pad : x.key; };
    for (int pad = 0; pad < 2; ++pad) {
      for (int a = 0; a < kActions; ++a) {
        uint32_t* m = side(menu[a], pad);
        m[0] = m[1] = 0;
        if (!kept_in_menus(a)) continue;
        int n = 0;
        for (int i = 0; i < 2; ++i) {
          const uint32_t c = side(b[a], pad)[i];
          if (c && !(pad ? menu_own_pad(c) : menu_own_key(c))) m[n++] = c;
        }
      }
      auto in = [&](Binding* t, uint32_t c) {
        for (int a = 0; a < kActions; ++a)
          if (side(t[a], pad)[0] == c || side(t[a], pad)[1] == c) return true;
        return false;
      };
      for (int a = pad ? int(kActShoot) : 0; a < kActions; ++a) {  // moving is on the controller's stick
        uint32_t* m = side(menu[a], pad);
        if (!needed_in_menus(a) || m[0]) continue;
        // The default input, then any other: first one bound to nothing, else one that does nothing in menus.
        std::string list = pad ? kInfo[a].pad : kInfo[a].keys;
        list += pad ? "|Y|LT|RT|LB|RB|RS|Back|Start" : a == kActPause ? "|P" : "";
        if (!pad) list += "|Z|C|X|V|B|N|M|F|T|Y|U|I|O|H|J|K|L|P";
        for (int pass = 0; pass < 2 && !m[0]; ++pass)
          split(list, '|', [&](const std::string& s) {
            const uint32_t c = pad ? pad_code(s) : key_code(s);
            if (!m[0] && c && !(pad ? menu_own_pad(c) : menu_own_key(c)) && !in(menu, c) && (pass || !in(b, c))) m[0] = c;
          });
      }
    }
  }
  Table(const char* keys, const char* pads) {
    for (int a = 0; a < kActions; ++a) {
      parse_inputs(kInfo[a].keys, false, b[a].key);
      parse_inputs(kInfo[a].pad, true, b[a].pad);
    }
    for (int pad = 0; pad < 2; ++pad) {
      const char* e = pad ? pads : keys;
      if (!e) continue;
      split(e, ',', [&](const std::string& item) {
        const size_t eq = item.find('=');
        for (int a = 0; eq != std::string::npos && a < kActions; ++a)
          if (item.compare(0, eq, kInfo[a].id) == 0 && parse_inputs(item.substr(eq + 1), pad, pad ? b[a].pad : b[a].key)) {
            log_write(LogLevel::Info, "input: binding %s", item.c_str());
            return;
          }
        log_write(LogLevel::Warn, "input: binding '%s' not understood: the default stays", item.c_str());
      });
    }
    build_menu();
  }
};
Table& table() {
  static Table t(std::getenv("WRC_KEYS"), std::getenv("WRC_PAD"));
  return t;
}
}  // namespace

const ActionInfo& action_info(int a) { return kInfo[a]; }
const Binding& binding(int a) { return table().b[a]; }
const Binding& menu_binding(int a) { return table().menu[a]; }
bool menu_own_key(uint32_t c) {
  return c == kMouseBase || c == kMouseBase + 1 || c == VK_RETURN || c == VK_SPACE || c == VK_ESCAPE || c == VK_BACK ||
         (c >= VK_LEFT && c <= VK_DOWN);
}
bool menu_own_pad(uint32_t bit) { return (bit & (kPadA | kPadB | kPadX | kPadUp | kPadDown | kPadLeft | kPadRight)) != 0; }
bool menu_action_key(uint32_t c) {
  for (int a = 0; a < kActions; ++a)
    if (c && (menu_binding(a).key[0] == c || menu_binding(a).key[1] == c)) return true;
  return false;
}
void bindings_override(const char* keys, const char* pad) { table() = Table(keys, pad); }

std::string key_name(uint32_t c) {
  if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return std::string(1, char(c));
  for (const Name& n : kKeys)
    if (n.code == c) return n.name;
  return c ? "Key " + std::to_string(c) : "";
}
uint32_t key_code(const std::string& s) {
  if (s.size() == 1) {
    const char c = char(std::toupper(static_cast<unsigned char>(s[0])));
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return uint32_t(c);
  }
  for (const Name& n : kKeys)
    if (!_stricmp(n.name, s.c_str())) return n.code;
  if (!_strnicmp(s.c_str(), "Key ", 4)) return uint32_t(std::atoi(s.c_str() + 4)) & 255;
  return 0;
}
std::string pad_name(uint32_t bit, int style) {
  for (const PadName& n : kPads)
    if (n.bit == bit) return style ? n.ps : n.xbox;
  return "";
}
uint32_t pad_code(const std::string& s) {
  for (const PadName& n : kPads)
    if (!_stricmp(n.xbox, s.c_str()) || !_stricmp(n.ps, s.c_str())) return n.bit;
  return 0;
}

int selftest_bindings() {
  int bad = 0;
  for (int a = 0; a < kActions; ++a) {
    uint32_t t[2];
    if (!parse_inputs(kInfo[a].keys, false, t) || !t[0]) ++bad;
    if (!parse_inputs(kInfo[a].pad, true, t)) ++bad;
    for (int b = 0; b < a; ++b)  // no default input does two things at a time
      if (!may_share(a, b)) for (int i = 0; i < 2; ++i)
        for (int j = 0; j < 2; ++j) {
          uint32_t x[2], y[2];
          parse_inputs(kInfo[a].keys, false, x), parse_inputs(kInfo[b].keys, false, y);
          if (x[i] && x[i] == y[j]) ++bad;
          parse_inputs(kInfo[a].pad, true, x), parse_inputs(kInfo[b].pad, true, y);
          if (x[i] && x[i] == y[j]) ++bad;
        }
  }
  for (const Name& n : kKeys) bad += key_code(key_name(n.code)) != n.code;
  for (const PadName& n : kPads) bad += pad_code(pad_name(n.bit, 0)) != n.bit || pad_code(pad_name(n.bit, 1)) != n.bit;
  log_write(bad ? LogLevel::Error : LogLevel::Info, "bindings self-test: %s", bad ? "FAIL" : "PASS");
  return bad;
}

}  // namespace wrc::input
