// PC input -> virtual Wii Remote + Nunchuk (RemoteState, runtime/input/wiimote.h).
// Sources: a pad script (WRC_PAD_SCRIPT, headless / automated runs), keyboard + mouse from the
// window, Xbox and PlayStation controllers (pads.h), with the bindings of bindings.h. Headless runs use only the script (never the player's
// devices). Default bindings: docs/INPUT.md.
#pragma once
#include <cstdint>

#include "input/wiimote.h"

namespace wrc::input {

void input_init(bool devices);  // devices = false: script only

// The device the player used last: its button pictures (gpu/prompts.h) and its page of the controls (F1).
enum Device { kDeviceKeyboard = 0, kDeviceXbox = 1, kDevicePlayStation = 2, kDevices = 3 };
int last_device();
int selftest_menus();  // every button picture's input sends that button
bool in_gameplay();  // gameplay bindings in force (false: the menus' own)

// Window thread (launcher/window.cpp).
void input_key(uint32_t vk, bool down);
void input_mouse_button(int button, bool down);  // 0 left, 1 right, 2 middle, 3 / 4 extra
void input_mouse_pos(float x, float y, bool inside);  // 0..1 inside the game picture
void input_focus(bool focused);
// Mouse look (WRC_MOUSELOOK=1): the window captures the mouse and sends raw motion; motion moves
// the Wii pointer away from the centre in proportion to its speed, so the game turns while the
// mouse moves; left button = B (fire), right = A while captured.
bool input_mouselook_enabled();
void input_set_captured(bool captured, bool manual);  // manual (F2): menu / gameplay mode follows
int input_take_capture_request();  // window thread: 1 capture, -1 release (mode changes), 0 none
void input_mouse_delta(int dx, int dy);

// Dev (runtime/os/corpses.cpp aim helper): a body yaw (game units, 4096 per turn) direct aim
// writes into the player strat instead of turning by the mouse; NaN = none.
void input_set_yaw_override(float yaw);

// Guest thread, 100 Hz (Bluetooth tick): fills the remote's state.
void input_poll(RemoteState& st);

}  // namespace wrc::input
