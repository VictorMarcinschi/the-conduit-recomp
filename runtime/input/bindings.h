// What each action of the game is bound to. One table feeds the input layer (input.cpp), the F1 overlay
// (controls_overlay.cpp) and the button pictures (gpu/prompts.cpp), so all three always agree.
// WRC_KEYS changes keyboard / mouse bindings, WRC_PAD controller ones:
//   WRC_KEYS="crouch=C,melee=V|Mouse4"   WRC_PAD="crouch=RS,ase=B"
// "|" separates two inputs of one action, "none" unbinds it. Names: key_name / pad_name.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace wrc::input {

enum Action {
  kActForward, kActBackward, kActLeft, kActRight,
  kActShoot, kActZoom, kActJump, kActCrouch, kActReload, kActUse, kActMelee, kActGrenade,
  kActLock, kActAse, kActNextWeapon, kActNextGrenade, kActSpin, kActScore, kActPause,
  kActions
};

struct ActionInfo {
  const char* id;     // for WRC_KEYS / WRC_PAD and the front end's config
  const char* label;  // what it does, as the overlay shows it
  const char* keys;   // default keyboard / mouse inputs
  const char* pad;    // default controller inputs ("" = on the sticks, or none)
};
const ActionInfo& action_info(int action);
// "Use" presses jump or reload, whichever the game asks for, so it may share a key with either.
inline bool may_share(int a, int b) {
  const auto pair = [](int x, int y) { return x == kActUse && (y == kActJump || y == kActReload); };
  return pair(a, b) || pair(b, a);
}

constexpr uint32_t kMouseBase = 0x100;  // input code of mouse button 0 (left), 1 right, 2 middle, 3 / 4 side
constexpr uint32_t kPadLT = 1u << 20, kPadRT = 1u << 21;  // the triggers as button bits beside PadButton's

struct Binding {
  uint32_t key[2] = {0, 0};  // virtual-key code or kMouseBase + button; 0 = none
  uint32_t pad[2] = {0, 0};  // PadButton bit or kPadLT / kPadRT; 0 = none
};
const Binding& binding(int action);
// What sends the action's button in menus. The menus have inputs of their own (select, back, delete, D-pad: input.cpp)
// that come first, so an action keeps only its other inputs there; an action whose button the menus have no
// input for (Z "View Player Stats", C, 1, 2, +, the stick, the shakes) and that is left with none gets a free one.
// Empty for actions whose button the menus send themselves. The pictures and the F1 page show this too.
const Binding& menu_binding(int action);
bool menu_own_key(uint32_t code);   // left / right mouse, Enter, Space, Esc, Backspace, arrows
bool menu_own_pad(uint32_t bit);    // A, B, X, D-pad
bool menu_action_key(uint32_t code);  // in some action's menu_binding
void bindings_override(const char* keys, const char* pad);  // self-tests: the table for these WRC_KEYS / WRC_PAD

// Short names. pad style: 0 Xbox, 1 PlayStation.
std::string key_name(uint32_t code);
std::string pad_name(uint32_t bit, int style);
uint32_t key_code(const std::string& name);  // 0 = unknown
uint32_t pad_code(const std::string& name);  // either style's name

// The menus' own inputs, the same whatever the game's actions are bound to (input.cpp): select, back, and the
// Minus button (delete a letter).
constexpr uint32_t kMenuSelectKey = 0x0D, kMenuBackKey = 0x1B, kMenuMinusKey = 0x08;  // Enter, Esc, Backspace

int selftest_bindings();

}  // namespace wrc::input
