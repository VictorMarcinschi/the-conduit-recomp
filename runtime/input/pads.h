// Game controllers: Xbox pads through XInput, PlayStation pads (DualShock 4, DualSense) through Windows'
// HID interface, over USB or Bluetooth, no driver or library needed. Both give one PadState with buttons by
// position (the bottom face button is kPadA on every pad). Report layouts: the Linux kernel's
// hid-playstation documentation of the devices' HID reports (facts only).
#pragma once
#include <cstdint>

namespace wrc::input {

enum PadButton : uint32_t {  // XInput's bits
  kPadUp = 0x1, kPadDown = 0x2, kPadLeft = 0x4, kPadRight = 0x8, kPadStart = 0x10, kPadBack = 0x20,
  kPadLS = 0x40, kPadRS = 0x80, kPadLB = 0x100, kPadRB = 0x200,
  kPadA = 0x1000, kPadB = 0x2000, kPadX = 0x4000, kPadY = 0x8000,
  kPadTouch = 0x10000,  // PlayStation: touchpad click
};
enum PadStyle { kStyleXbox = 0, kStylePlayStation = 1 };

struct PadState {
  bool connected = false;
  int style = kStyleXbox;
  uint32_t buttons = 0;
  float lx = 0, ly = 0, rx = 0, ry = 0;  // -1..1, up and right positive, raw (no dead zone)
  float lt = 0, rt = 0;                  // 0..1
};

void pads_init();            // starts the reader thread for PlayStation pads
void pads_shutdown();        // stops it
PadState pads_read();        // the state now: every connected pad together

// The report parsers, for the self-test. False when the report is not an input report.
bool parse_dualshock4(const uint8_t* r, uint32_t n, PadState& s);
bool parse_dualsense(const uint8_t* r, uint32_t n, PadState& s);
int selftest_pads();

}  // namespace wrc::input
