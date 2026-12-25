// Button pictures: the game's Wii Remote / Nunchuk buttons are drawn as keyboard and mouse keys, Xbox or
// PlayStation buttons, for the device the player used last and with the bindings in force
// (input/bindings.h). Each of the game's pictures is a pair of small textures, the colours and a coverage mask,
// recognised by the renderer's content hash of the colours (prompts.cpp: hashes only, nothing from the disc); the
// replacement is drawn here at run time (shapes and Windows' Bahnschrift) at eight times the size, so it
// stays sharp at 4K. docs/PROMPTS.md.
//
// WRC_PROMPTS=1 turns it on (a PC default in windowed runs, =0 off). WRC_PROMPTS_DEVICE=keyboard | xbox |
// playstation (default: the device used last); flip (test aid): each by turns, 5 s each.
#pragma once
#include <cstdint>
#include <vector>

namespace wrc::gpu::prompts {

enum Device { kKeyboard = 0, kXbox = 1, kPlayStation = 2, kDevices = 3 };  // input::Device's values
constexpr uint32_t kIconScale = 8;  // icon pixels per picture pixel

bool on();
// The prompt a texture's colours are, or -1: content hash (renderer hash64 of the GX bytes), GX format, size, levels.
int kind_of(uint64_t hash, uint32_t fmt, uint32_t w, uint32_t h, uint32_t levels);
int kinds();
// The device whose icons are shown now (WRC_PROMPTS_DEVICE, else the source, else keyboard).
int device();
// In gameplay a button stands for its action; in menus A selects, B goes back, Minus deletes a letter.
bool gameplay();
// The game sets where these come from (input::last_device, input::in_gameplay); gxreplay leaves them unset.
void set_sources(int (*device)(), bool (*gameplay)());

struct Icon {
  uint32_t w = 0, h = 0;
  std::vector<uint32_t> px;  // R8G8B8A8 (little-endian words: R in the low byte), rows top-down, upright
};
// The icon for a prompt kind on a device, drawn at the first request and kept. Any thread.
const Icon& icon(int kind, int dev, bool play);
// The inputs that icon shows (codes of input/bindings.h): one, or four for the D-pad and the stick (up, left, down,
// right). 0: nothing bound, or the controller's stick itself. --selftest menus presses each of them.
struct Shown {
  uint32_t c[4] = {0, 0, 0, 0};
  int n = 1;
};
Shown shown_inputs(int kind, int dev, bool play);
// Short names for logs.
const char* kind_name(int kind);
const char* device_name(int dev);

// --selftest prompts: every icon as PNG into dir; checks that each has ink and stays inside its picture.
int selftest(const char* dir);

}  // namespace wrc::gpu::prompts
